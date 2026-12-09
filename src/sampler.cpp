#include "sampler.h"

#include "game.h"
#include "log.h"
#include "ue3.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sampler
{
	namespace
	{
		// Unwind tables of the modules loaded when sampling starts. Looking functions up
		// here instead of through RtlLookupFunctionEntry keeps the sampler off the loader
		// and heap locks the suspended thread may be holding.
		struct Module
		{
			uintptr_t base;
			uintptr_t end;
			const RUNTIME_FUNCTION* functions;
			size_t count;
		};

		std::vector<Module> modules;
		HANDLE thread = nullptr;
		std::atomic<bool> running { false };

		constexpr size_t max_frames = 64;
		struct EdgeHash
		{
			size_t operator()(const std::pair<uintptr_t, uintptr_t>& e) const { return std::hash<uintptr_t>()(e.first * 0x9E3779B97F4A7C15ull ^ e.second); }
		};

		struct Target
		{
			explicit Target(const char* thread_name)
				: name(thread_name)
			{
			}

			const char* name;
			std::atomic<HANDLE> handle { nullptr };
			// The thread's reserved stack. A thread suspended mid-prologue, in code without
			// unwind data or in a hand-written stub can yield a bogus stack or frame pointer,
			// and RtlVirtualUnwind dereferences whatever it is given.
			ULONG_PTR stack_low = 0;
			ULONG_PTR stack_high = 0;
			std::unordered_map<uintptr_t, uint64_t> self_counts;
			std::unordered_map<uintptr_t, uint64_t> inclusive_counts;
			// (caller, callee) pairs, counted once per sample.
			std::unordered_map<std::pair<uintptr_t, uintptr_t>, uint64_t, EdgeHash> edge_counts;
			uint64_t samples = 0;
			uint64_t truncated = 0;

			void clear()
			{
				self_counts.clear();
				inclusive_counts.clear();
				edge_counts.clear();
				samples = 0;
				truncated = 0;
			}
		};
		Target game("game thread");
		// The game thread spends map loads waiting on it.
		Target render("rendering thread");

		uint64_t script_samples = 0;
		std::unordered_map<const void*, uint64_t> script_self_counts;
		std::unordered_map<const void*, uint64_t> script_inclusive_counts;
		std::mutex control;
		int capture_number = 0;
		double started = 0.0;

		const Module* module_of(uintptr_t address)
		{
			auto it = std::upper_bound(modules.begin(), modules.end(), address, [](uintptr_t a, const Module& m) { return a < m.base; });
			if (it == modules.begin())
			{
				return nullptr;
			}
			--it;
			return address < it->end ? &*it : nullptr;
		}

		const RUNTIME_FUNCTION* function_of(const Module& m, uintptr_t address)
		{
			const auto rva = static_cast<DWORD>(address - m.base);
			const RUNTIME_FUNCTION* first = m.functions;
			const RUNTIME_FUNCTION* last = m.functions + m.count;
			auto it = std::upper_bound(first, last, rva, [](DWORD r, const RUNTIME_FUNCTION& f) { return r < f.BeginAddress; });
			if (it == first)
			{
				return nullptr;
			}
			--it;
			return rva < it->EndAddress ? it : nullptr;
		}

		void load_modules()
		{
			modules.clear();
			HMODULE handles[1024];
			DWORD needed = 0;
			if (!K32EnumProcessModules(GetCurrentProcess(), handles, sizeof(handles), &needed))
			{
				return;
			}
			const size_t n = std::min<size_t>(needed / sizeof(HMODULE), std::size(handles));
			for (size_t i = 0; i < n; ++i)
			{
				const auto base = reinterpret_cast<uintptr_t>(handles[i]);
				const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
				const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
				const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
				modules.push_back({ base, base + nt->OptionalHeader.SizeOfImage,
					reinterpret_cast<const RUNTIME_FUNCTION*>(base + dir.VirtualAddress), dir.Size / sizeof(RUNTIME_FUNCTION) });
			}
			std::sort(modules.begin(), modules.end(), [](const Module& a, const Module& b) { return a.base < b.base; });
		}

		// Function start for a known function, else the address itself (leaf code without
		// unwind data, or a module loaded after sampling began).
		uintptr_t key_of(uintptr_t pc)
		{
			const Module* m = module_of(pc);
			const RUNTIME_FUNCTION* f = m != nullptr ? function_of(*m, pc) : nullptr;
			return f != nullptr ? m->base + f->BeginAddress : pc;
		}

		bool on_stack(const Target& t, DWORD64 address, size_t bytes)
		{
			return address >= t.stack_low && address + bytes <= t.stack_high && (address & 7) == 0;
		}

		// Walks a suspended thread's stack. Touches only the target's stack and the unwind
		// tables, and allocates nothing.
		size_t walk(const Target& t, CONTEXT ctx, uintptr_t* frames)
		{
			size_t n = 0;
			while (n < max_frames)
			{
				const uintptr_t pc = ctx.Rip;
				if (pc == 0 || !on_stack(t, ctx.Rsp, 8))
				{
					break;
				}
				frames[n++] = pc;
				// Return addresses point past the call; look up the call itself.
				const uintptr_t lookup = n == 1 ? pc : pc - 1;
				const Module* m = module_of(lookup);
				if (m == nullptr)
				{
					break;
				}
				const RUNTIME_FUNCTION* f = function_of(*m, lookup);
				if (f == nullptr)
				{
					// Leaf function: the return address is on top of the stack.
					ctx.Rip = *reinterpret_cast<const uintptr_t*>(ctx.Rsp);
					ctx.Rsp += 8;
				}
				else
				{
					// UNWIND_INFO byte 3, low nibble: the frame register, if the function sets one.
					const uint8_t frame_register = *reinterpret_cast<const uint8_t*>(m->base + f->UnwindData + 3) & 0x0F;
					if (frame_register != 0 && !on_stack(t, (&ctx.Rax)[frame_register] & ~DWORD64 { 7 }, 8))
					{
						break;
					}
					void* handler_data = nullptr;
					DWORD64 establisher = 0;
					RtlVirtualUnwind(UNW_FLAG_NHANDLER, m->base, lookup, const_cast<RUNTIME_FUNCTION*>(f), &ctx, &handler_data, &establisher, nullptr);
				}
			}
			return n;
		}

		// Suspends `t`, walks its stack and, for the game thread, copies its script stack.
		size_t capture(Target& t, uintptr_t* frames, const void** script, int32_t& depth)
		{
			const HANDLE handle = t.handle.load(std::memory_order_acquire);
			depth = 0;
			if (handle == nullptr || SuspendThread(handle) == static_cast<DWORD>(-1))
			{
				return 0;
			}
			CONTEXT ctx {};
			ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
			const size_t n = GetThreadContext(handle, &ctx) ? walk(t, ctx, frames) : 0;
			if (script != nullptr)
			{
				const int32_t script_depth = script_stack.depth;
				depth = script_depth < ScriptStack::capacity ? script_depth : ScriptStack::capacity;
				for (int32_t i = 0; i < depth; ++i)
				{
					script[i] = script_stack.functions[i];
				}
			}
			ResumeThread(handle);
			return n;
		}

		struct Scratch
		{
			uintptr_t keys[max_frames];
			std::unordered_set<uintptr_t> seen;
			std::unordered_set<std::pair<uintptr_t, uintptr_t>, EdgeHash> seen_edges;
		};

		void record(Target& t, const uintptr_t* frames, size_t n, Scratch& scratch)
		{
			++t.samples;
			t.truncated += n == max_frames ? 1 : 0;
			++t.self_counts[key_of(frames[0])];
			scratch.seen.clear();
			scratch.seen_edges.clear();
			for (size_t i = 0; i < n; ++i)
			{
				const uintptr_t key = scratch.keys[i] = key_of(i == 0 ? frames[i] : frames[i] - 1);
				if (scratch.seen.insert(key).second)
				{
					++t.inclusive_counts[key];
				}
				if (i > 0 && scratch.seen_edges.insert({ key, scratch.keys[i - 1] }).second)
				{
					++t.edge_counts[{ key, scratch.keys[i - 1] }];
				}
			}
		}

		DWORD WINAPI run(void*)
		{
			uintptr_t frames[max_frames];
			const void* script[ScriptStack::capacity];
			Scratch scratch;
			std::unordered_set<const void*> seen_script;
			while (running.load(std::memory_order_relaxed))
			{
				Sleep(1);
				int32_t depth = 0;
				size_t n = capture(game, frames, script, depth);
				if (n != 0)
				{
					record(game, frames, n, scratch);
				}
				if (n != 0 && depth > 0)
				{
					++script_samples;
					++script_self_counts[script[depth - 1]];
					seen_script.clear();
					for (int32_t i = 0; i < depth; ++i)
					{
						if (seen_script.insert(script[i]).second)
						{
							++script_inclusive_counts[script[i]];
						}
					}
				}
				n = capture(render, frames, nullptr, depth);
				if (n != 0)
				{
					record(render, frames, n, scratch);
				}
			}
			return 0;
		}

		template <class Key>
		std::vector<std::pair<Key, uint64_t>> ranked(const std::unordered_map<Key, uint64_t>& counts)
		{
			std::vector<std::pair<Key, uint64_t>> sorted(counts.begin(), counts.end());
			std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
			return sorted;
		}

		double percent(uint64_t count, uint64_t of)
		{
			return 100.0 * static_cast<double>(count) / static_cast<double>(of);
		}

		void log_top(const Target& t, const char* title, const std::unordered_map<uintptr_t, uint64_t>& counts, size_t count)
		{
			const auto sorted = ranked(counts);
			logx::write("%s:", title);
			for (size_t i = 0; i < std::min(count, sorted.size()); ++i)
			{
				logx::write("  %5.1f%%  %s", percent(sorted[i].second, t.samples), logx::describe_address(sorted[i].first).c_str());
			}
		}

		// The flat lists cannot say where a function's time goes or who keeps calling a hot
		// leaf; the strongest edges around each hot function can.
		void log_edges(const Target& t)
		{
			std::unordered_map<uintptr_t, std::vector<std::pair<uintptr_t, uint64_t>>> callers;
			std::unordered_map<uintptr_t, std::vector<std::pair<uintptr_t, uint64_t>>> callees;
			for (const auto& [edge, count] : t.edge_counts)
			{
				callers[edge.second].push_back({ edge.first, count });
				callees[edge.first].push_back({ edge.second, count });
			}
			const auto log_list = [&t](std::vector<std::pair<uintptr_t, uint64_t>>& list, const char* arrow) {
				std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
				for (size_t i = 0; i < std::min<size_t>(5, list.size()) && percent(list[i].second, t.samples) >= 0.3; ++i)
				{
					logx::write("      %s %5.1f%%  %s", arrow, percent(list[i].second, t.samples), logx::describe_address(list[i].first).c_str());
				}
			};
			logx::write("callers of the hottest functions:");
			const auto self = ranked(t.self_counts);
			for (size_t i = 0; i < std::min<size_t>(15, self.size()); ++i)
			{
				logx::write("  %5.1f%% self  %s", percent(self[i].second, t.samples), logx::describe_address(self[i].first).c_str());
				log_list(callers[self[i].first], "<-");
			}
			logx::write("where hot functions spend their time:");
			const auto inclusive = ranked(t.inclusive_counts);
			for (size_t i = 0; i < std::min<size_t>(60, inclusive.size()); ++i)
			{
				auto& list = callees[inclusive[i].first];
				// A chain link with one dominant child adds nothing its child does not show.
				if (list.size() < 2 || percent(inclusive[i].second, t.samples) < 2.0)
				{
					continue;
				}
				logx::write("  %5.1f%%  %s", percent(inclusive[i].second, t.samples), logx::describe_address(inclusive[i].first).c_str());
				log_list(list, "->");
			}
		}

		std::string script_name(const void* function)
		{
			const void* outer = ue3::object::field<const void*>(function, ue3::object::outer);
			return logx::narrow((game::object_name(outer) + L"." + game::object_name(function)).c_str());
		}

		void log_script_top(const char* title, const std::unordered_map<const void*, uint64_t>& counts, size_t count)
		{
			const auto sorted = ranked(counts);
			logx::write("%s:", title);
			for (size_t i = 0; i < std::min(count, sorted.size()); ++i)
			{
				logx::write("  %5.1f%%  %s", percent(sorted[i].second, game.samples), script_name(sorted[i].first).c_str());
			}
		}

		bool open_current_thread(Target& t)
		{
			HANDLE handle = nullptr;
			if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &handle,
					THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0))
			{
				logx::write("sampler: cannot open the %s (%lu)", t.name, GetLastError());
				return false;
			}
			GetCurrentThreadStackLimits(&t.stack_low, &t.stack_high);
			t.handle.store(handle, std::memory_order_release);
			return true;
		}

		void report(const Target& t, size_t self_lines, size_t inclusive_lines)
		{
			logx::write("---- %s: %llu samples (%llu stacks cut at %zu frames) ----", t.name, static_cast<unsigned long long>(t.samples),
				static_cast<unsigned long long>(t.truncated), max_frames);
			log_top(t, "self time (function the thread was executing)", t.self_counts, self_lines);
			log_top(t, "inclusive time (function anywhere on the stack)", t.inclusive_counts, inclusive_lines);
			log_edges(t);
		}

		DWORD WINAPI watch(void* parameter)
		{
			const int key = static_cast<int>(reinterpret_cast<intptr_t>(parameter));
			bool was_down = false;
			for (;;)
			{
				Sleep(50);
				const bool down = (GetAsyncKeyState(key) & 0x8000) != 0;
				if (down && !was_down)
				{
					if (running)
					{
						char label[32];
						std::snprintf(label, sizeof(label), "hotkey capture %d", capture_number);
						stop_and_report(label);
					}
					else
					{
						++capture_number;
						start();
					}
				}
				was_down = down;
			}
		}
	}

	void set_game_thread()
	{
		if (game.handle.load() == nullptr && open_current_thread(game))
		{
			game_thread_id = GetCurrentThreadId();
		}
	}

	void set_render_thread()
	{
		// The engine can restart its rendering thread; samples go to the newest one.
		std::lock_guard lock(control);
		if (const HANDLE previous = render.handle.exchange(nullptr))
		{
			CloseHandle(previous);
		}
		open_current_thread(render);
	}

	void watch_hotkey(int key)
	{
		HANDLE watcher = CreateThread(nullptr, 0, &watch, reinterpret_cast<void*>(static_cast<intptr_t>(key)), 0, nullptr);
		if (watcher == nullptr)
		{
			logx::write("sampler: cannot watch the capture key (%lu)", GetLastError());
			return;
		}
		CloseHandle(watcher);
		logx::write("sampler: key 0x%02X starts and ends a capture", key);
	}

	bool start()
	{
		std::lock_guard lock(control);
		if (running || game.handle.load() == nullptr)
		{
			return false;
		}
		load_modules();
		game.clear();
		render.clear();
		script_samples = 0;
		script_self_counts.clear();
		script_inclusive_counts.clear();
		started = logx::now();
		running = true;
		thread = CreateThread(nullptr, 0, &run, nullptr, 0, nullptr);
		if (thread == nullptr)
		{
			running = false;
			logx::write("sampler: cannot start (%lu)", GetLastError());
			return false;
		}
		SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL);
		logx::write("sampler: sampling the game thread (%zu modules)", modules.size());
		return true;
	}

	void stop_and_report(const char* label)
	{
		std::lock_guard lock(control);
		if (!running)
		{
			return;
		}
		running = false;
		WaitForSingleObject(thread, INFINITE);
		CloseHandle(thread);
		thread = nullptr;
		if (game.samples == 0)
		{
			logx::write("sampler (%s): no samples", label);
			return;
		}
		logx::write("==== sampler: %s, over %.1f s ====", label, logx::now() - started);
		report(game, 50, 80);
		if (script_samples != 0)
		{
			logx::write("UnrealScript was running in %.1f%% of samples", percent(script_samples, game.samples));
			log_script_top("script self time (innermost UnrealScript function)", script_self_counts, 40);
			log_script_top("script inclusive time (UnrealScript function anywhere on the stack)", script_inclusive_counts, 60);
		}
		if (render.samples != 0)
		{
			report(render, 30, 50);
		}
	}
}
