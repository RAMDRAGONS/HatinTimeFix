#include "preload.h"

#include "alloctrack.h"
#include "config.h"
#include "game.h"
#include "log.h"
#include "modlist.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace preload
{
	namespace
	{
		constexpr uint32_t package_tag = 0x9E2A83C1;
		constexpr uint32_t store_compressed = 0x2000000; // PKG_StoreCompressed
		constexpr uint32_t default_block_size = 0x20000;
		constexpr uint32_t task_bytes = 4u << 20;         // uncompressed bytes per worker task
		constexpr size_t header_read = 1u << 20;
		constexpr DWORD read_piece = 16u << 20;
		constexpr size_t preload_entry_size = 44;         // TMap pair: FString key, counter*, buffer*, size, hash next
		constexpr int speculative_grace = 4;              // claims after its mod's package before an unused prefetch is dropped
		constexpr int manifest_slack = 16;                // recorded loads this far behind the replay before a missed one is dropped
		constexpr char manifest_header[] = "HatinTimeFix load order 1";

		enum class State : uint8_t
		{
			Queued,
			Reading,
			Decompressing,
			Ready,
			Failed,
			Claimed,
		};

		struct Chunk
		{
			uint32_t uncompressed_offset;
			uint32_t uncompressed_size;
			uint32_t compressed_offset;
			uint32_t compressed_size;
		};

		// The FPackageFileSummary fields up to the compressed chunk table, as written by this
		// engine version.
		struct Summary
		{
			uint32_t flags_at;
			uint32_t compression_flags_at;
			uint32_t after_chunks;
			uint32_t compression;
			std::vector<Chunk> chunks;
		};

		struct Job;
		using JobPtr = std::shared_ptr<Job>;

		struct Job
		{
			std::wstring path; // as the engine names the file
			std::wstring key;  // full path, lower case
			bool mod = false;
			bool speculative = false;
			bool on_demand = false;
			bool requested = false;  // the engine asked for it as a startup package
			int manifest_index = -1; // position in the recorded load order

			// Guarded by `mutex`.
			State state = State::Queued;
			bool urgent = false;
			bool abandoned = false;
			uint64_t charged = 0;
			int claim_deadline = INT_MAX;
			std::vector<JobPtr> prefetches;
			const char* failure = nullptr;

			uint64_t file_size = 0;
			uint8_t* raw = nullptr; // VirtualAlloc
			uint8_t* image = nullptr; // GMalloc; the linker's memory reader frees it
			uint32_t image_size = 0;
			uint32_t compression = 0;
			std::atomic<int> tasks_left { 0 };
			std::atomic<bool> task_failed { false };
			double read_seconds = 0.0;
		};

		struct Task
		{
			JobPtr job;
			const uint8_t* src;
			uint8_t* dst;
			const int32_t* blocks; // (compressed, uncompressed) size pairs
			int count;
		};

		std::mutex mutex;
		std::condition_variable reader_wake;
		std::condition_variable worker_wake;
		std::condition_variable job_done;
		std::deque<JobPtr> queue;
		std::unordered_map<std::wstring, JobPtr> jobs;
		std::deque<Task> urgent_tasks;
		std::deque<Task> tasks;
		uint64_t charged_total = 0;
		bool started = false;
		bool startup_done = false;
		int claims = 0;
		std::unordered_set<std::wstring> scanned_mod_roots;
		std::unordered_set<std::wstring> refused; // failed once; left to the engine from then on
		DWORD game_thread = 0;
		int worker_count = 0;

		// The order images were claimed during the previous startup, replayed as the read
		// order so every read is one the load will use.
		std::wstring manifest_path;
		bool manifest_loaded = false;
		int manifest_cursor = -1;
		std::vector<std::wstring> recorded;
		std::wstring last_request;

		struct Stats
		{
			int queued = 0;
			int claimed = 0;
			int compressed = 0;
			int on_demand = 0;
			int prefetched = 0;
			int prefetch_claimed = 0;
			int dropped = 0;
			int failed = 0;
			int not_ours = 0;
			int planned = 0;
			int planned_claimed = 0;
			uint64_t file_bytes = 0;
			uint64_t image_bytes = 0;
			uint64_t dropped_bytes = 0;
			double read_seconds = 0.0;
			double wait_seconds = 0.0;
			double longest_wait = 0.0;
			std::wstring longest_wait_path;
		} stats;
		std::atomic<uint64_t> decompress_ns { 0 };

		uint64_t window_bytes()
		{
			return config::mod_preload_window_mb > 0 ? static_cast<uint64_t>(config::mod_preload_window_mb) << 20 : 0;
		}

		std::wstring key_of(const wchar_t* path)
		{
			wchar_t full[MAX_PATH * 2];
			const DWORD n = GetFullPathNameW(path, static_cast<DWORD>(std::size(full)), full, nullptr);
			return modlist::lower(n != 0 && n < std::size(full) ? full : path);
		}

		template <class T>
		bool read_at(const uint8_t* data, size_t size, size_t offset, T& out)
		{
			if (offset + sizeof(T) > size)
			{
				return false;
			}
			std::memcpy(&out, data + offset, sizeof(T));
			return true;
		}

		bool parse_summary(const uint8_t* data, size_t size, uint64_t file_size, Summary& s)
		{
			uint32_t tag = 0;
			int32_t folder = 0;
			if (!read_at(data, size, 0, tag) || tag != package_tag || !read_at(data, size, 12, folder) || folder < -1024 || folder > 1024)
			{
				return false;
			}
			size_t offset = 16 + (folder >= 0 ? static_cast<size_t>(folder) : static_cast<size_t>(-folder) * 2);
			s.flags_at = static_cast<uint32_t>(offset);
			// PackageFlags, then Name/Export/Import counts and offsets, DependsOffset,
			// ImportExportGuidsOffset, Import/ExportGuidsCount, ThumbnailTableOffset, Guid.
			offset += 4 + 44 + 16;
			int32_t generations = 0;
			if (!read_at(data, size, offset, generations) || generations < 0 || generations > 4096)
			{
				return false;
			}
			offset += 4 + static_cast<size_t>(generations) * 12;
			offset += 8; // EngineVersion, CookedContentVersion
			s.compression_flags_at = static_cast<uint32_t>(offset);
			int32_t count = 0;
			if (!read_at(data, size, offset, s.compression) || !read_at(data, size, offset + 4, count) || count < 0 || count > 65536)
			{
				return false;
			}
			offset += 8;
			s.chunks.resize(static_cast<size_t>(count));
			for (Chunk& c : s.chunks)
			{
				if (!read_at(data, size, offset, c))
				{
					return false;
				}
				offset += sizeof(Chunk);
			}
			s.after_chunks = static_cast<uint32_t>(offset);

			uint32_t flags = 0;
			read_at(data, size, s.flags_at, flags);
			if (s.chunks.empty())
			{
				return (flags & store_compressed) == 0;
			}
			const uint32_t method = s.compression & 0xF;
			if ((flags & store_compressed) == 0 || (method != 1 && method != 2))
			{
				return false;
			}
			uint64_t expected = s.chunks[0].uncompressed_offset;
			for (const Chunk& c : s.chunks)
			{
				if (c.uncompressed_offset != expected || static_cast<uint64_t>(c.compressed_offset) + c.compressed_size > file_size
					|| c.compressed_offset < s.after_chunks)
				{
					return false;
				}
				expected += c.uncompressed_size;
			}
			return expected <= 0xFFFFFFF0ull && s.compression_flags_at + 8 <= s.chunks[0].uncompressed_offset;
		}

		// The image's summary: the original one without the chunk table and the
		// StoreCompressed flag, padded to where the uncompressed data starts.
		void write_image_summary(const Job& job, const Summary& s)
		{
			const uint32_t data_start = s.chunks[0].uncompressed_offset;
			uint32_t first_compressed = UINT32_MAX;
			for (const Chunk& c : s.chunks)
			{
				first_compressed = std::min(first_compressed, c.compressed_offset);
			}
			std::memcpy(job.image, job.raw, s.compression_flags_at);
			const uint32_t zero[2] = {};
			std::memcpy(job.image + s.compression_flags_at, zero, sizeof(zero));
			const uint32_t tail_at = s.compression_flags_at + 8;
			const uint32_t tail = std::min(data_start - tail_at, first_compressed - s.after_chunks);
			std::memcpy(job.image + tail_at, job.raw + s.after_chunks, tail);
			std::memset(job.image + tail_at + tail, 0, data_start - tail_at - tail);
			uint32_t flags = 0;
			std::memcpy(&flags, job.image + s.flags_at, 4);
			flags &= ~store_compressed;
			std::memcpy(job.image + s.flags_at, &flags, 4);
		}

		void uncharge(Job& job, uint64_t bytes)
		{
			bytes = std::min(bytes, job.charged);
			job.charged -= bytes;
			charged_total -= bytes;
		}

		// Caller holds `mutex`.
		void release_buffers(Job& job)
		{
			if (job.raw != nullptr)
			{
				VirtualFree(job.raw, 0, MEM_RELEASE);
				job.raw = nullptr;
			}
			if (job.image != nullptr)
			{
				game::sym.app_free(job.image);
				job.image = nullptr;
			}
			uncharge(job, job.charged);
		}

		// Caller holds `mutex`.
		void finish(Job& job, const char* failure)
		{
			if (failure != nullptr || job.abandoned)
			{
				job.failure = failure != nullptr ? failure : "abandoned";
				release_buffers(job);
				job.state = State::Failed;
			}
			else
			{
				job.state = State::Ready;
			}
			job_done.notify_all();
			reader_wake.notify_one();
		}

		bool uncompress_block(uint32_t flags, uint8_t* dst, uint32_t dst_size, const uint8_t* src, uint32_t src_size)
		{
			// LZO initialises itself on its first call; let that one finish alone.
			static std::once_flag first;
			bool done = false;
			bool ok = false;
			std::call_once(first, [&] {
				ok = game::sym.uncompress(flags, dst, dst_size, src, src_size) != 0;
				done = true;
			});
			if (!done)
			{
				ok = game::sym.uncompress(flags, dst, dst_size, src, src_size) != 0;
			}
			return ok;
		}

		void run_task(const Task& t)
		{
			Job& job = *t.job;
			if (!job.task_failed.load(std::memory_order_relaxed))
			{
				const auto start = std::chrono::steady_clock::now();
				const uint8_t* src = t.src;
				uint8_t* dst = t.dst;
				for (int i = 0; i < t.count; ++i)
				{
					const auto compressed = static_cast<uint32_t>(t.blocks[i * 2]);
					const auto uncompressed = static_cast<uint32_t>(t.blocks[i * 2 + 1]);
					if (!uncompress_block(job.compression, dst, uncompressed, src, compressed))
					{
						job.task_failed = true;
						break;
					}
					src += compressed;
					dst += uncompressed;
				}
				decompress_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
			}
			if (job.tasks_left.fetch_sub(1) == 1)
			{
				std::lock_guard lock(mutex);
				if (job.raw != nullptr)
				{
					uncharge(job, job.file_size);
					VirtualFree(job.raw, 0, MEM_RELEASE);
					job.raw = nullptr;
				}
				finish(job, job.task_failed ? "corrupt compressed block" : nullptr);
			}
		}

		void worker()
		{
			alloctrack::ZoneScope zone("[package image]");
			for (;;)
			{
				Task task;
				{
					std::unique_lock lock(mutex);
					worker_wake.wait(lock, [] { return !urgent_tasks.empty() || !tasks.empty(); });
					std::deque<Task>& from = !urgent_tasks.empty() ? urgent_tasks : tasks;
					task = std::move(from.front());
					from.pop_front();
				}
				run_task(task);
			}
		}

		// Splits every chunk into tasks of whole compression blocks. Caller holds `mutex`.
		const char* schedule(const JobPtr& job, const Summary& s)
		{
			std::vector<Task> made;
			for (const Chunk& c : s.chunks)
			{
				const uint8_t* at = job->raw + c.compressed_offset;
				const uint8_t* end = at + c.compressed_size;
				uint32_t header[4];
				if (c.compressed_size < sizeof(header))
				{
					return "truncated chunk";
				}
				std::memcpy(header, at, sizeof(header));
				if (header[0] != package_tag)
				{
					return "chunk tag";
				}
				const uint32_t block_size = header[1] == package_tag ? default_block_size : header[1];
				if (block_size == 0 || header[3] != c.uncompressed_size)
				{
					return "chunk header";
				}
				const uint64_t block_count = (static_cast<uint64_t>(header[3]) + block_size - 1) / block_size;
				const auto* blocks = reinterpret_cast<const int32_t*>(at + sizeof(header));
				const uint8_t* src = at + sizeof(header) + block_count * 8;
				if (src > end)
				{
					return "chunk block table";
				}
				uint8_t* dst = job->image + c.uncompressed_offset;
				uint64_t produced = 0;
				uint64_t consumed = 0;
				for (uint64_t i = 0; i < block_count;)
				{
					Task t { job, src + consumed, dst + produced, blocks + i * 2, 0 };
					uint64_t task_out = 0;
					while (i < block_count && (t.count == 0 || task_out + static_cast<uint32_t>(blocks[i * 2 + 1]) <= task_bytes))
					{
						const int32_t compressed = blocks[i * 2];
						const int32_t uncompressed = blocks[i * 2 + 1];
						if (compressed < 0 || uncompressed < 0)
						{
							return "negative block size";
						}
						consumed += static_cast<uint32_t>(compressed);
						task_out += static_cast<uint32_t>(uncompressed);
						++t.count;
						++i;
					}
					produced += task_out;
					made.push_back(std::move(t));
				}
				if (produced != c.uncompressed_size || src + consumed > end)
				{
					return "block sizes";
				}
			}
			// With no tasks nothing would ever finish the job and its load would wait forever.
			if (made.empty())
			{
				return "no blocks";
			}
			job->tasks_left = static_cast<int>(made.size());
			std::deque<Task>& to = job->urgent ? urgent_tasks : tasks;
			for (Task& t : made)
			{
				to.push_back(std::move(t));
			}
			worker_wake.notify_all();
			return nullptr;
		}

		bool read_exact(HANDLE file, uint8_t* to, uint64_t size)
		{
			while (size != 0)
			{
				const DWORD piece = static_cast<DWORD>(std::min<uint64_t>(size, read_piece));
				DWORD got = 0;
				if (!ReadFile(file, to, piece, &got, nullptr) || got == 0)
				{
					return false;
				}
				to += got;
				size -= got;
			}
			return true;
		}

		std::wstring mod_root(const std::wstring& path)
		{
			std::wstring dir = path;
			for (int level = 0; level < 4; ++level)
			{
				const size_t slash = dir.find_last_of(L"\\/");
				if (slash == std::wstring::npos)
				{
					break;
				}
				dir.resize(slash);
				if (GetFileAttributesW((dir + L"\\modinfo.ini").c_str()) != INVALID_FILE_ATTRIBUTES)
				{
					return dir;
				}
			}
			return {};
		}

		// Mod shader caches load as nested packages while the mod's own package loads, so
		// they are read right behind it. Reader thread; takes `mutex`.
		void queue_shader_caches(const JobPtr& parent)
		{
			const std::wstring root = mod_root(parent->path);
			{
				std::lock_guard lock(mutex);
				if (root.empty() || !scanned_mod_roots.insert(modlist::lower(root.c_str())).second)
				{
					return;
				}
			}
			const std::wstring dir = root + L"\\Shadercache\\";
			WIN32_FIND_DATAW found;
			HANDLE find = FindFirstFileW((dir + L"ModShaderCache-*-PC-D3D-SM3.upk").c_str(), &found);
			if (find == INVALID_HANDLE_VALUE)
			{
				return;
			}
			std::vector<JobPtr> made;
			do
			{
				auto job = std::make_shared<Job>();
				job->path = dir + found.cFileName;
				job->key = key_of(job->path.c_str());
				job->speculative = true;
				made.push_back(std::move(job));
			} while (FindNextFileW(find, &found));
			FindClose(find);

			std::lock_guard lock(mutex);
			auto at = std::find_if(queue.begin(), queue.end(), [](const JobPtr& j) { return !j->urgent; });
			for (JobPtr& job : made)
			{
				if (jobs.count(job->key) != 0)
				{
					continue;
				}
				jobs[job->key] = job;
				parent->prefetches.push_back(job);
				if (parent->state == State::Claimed)
				{
					job->claim_deadline = claims + speculative_grace;
				}
				at = queue.insert(at, job) + 1;
				++stats.prefetched;
			}
			reader_wake.notify_one();
		}

		void read_job(const JobPtr& job)
		{
			const double start = logx::now();
			const char* failure = nullptr;
			HANDLE file = CreateFileW(job->path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
				OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
			LARGE_INTEGER size {};
			std::vector<uint8_t> head;
			Summary summary {};
			if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 0xFFFFFFF0ll)
			{
				failure = "open";
			}
			else
			{
				job->file_size = static_cast<uint64_t>(size.QuadPart);
				head.resize(static_cast<size_t>(std::min<uint64_t>(job->file_size, header_read)));
				if (!read_exact(file, head.data(), head.size()))
				{
					failure = "read";
				}
				else if (!parse_summary(head.data(), head.size(), job->file_size, summary))
				{
					failure = "unsupported summary";
				}
			}

			if (failure == nullptr)
			{
				const bool compressed = !summary.chunks.empty();
				const uint64_t image_size = compressed
					? static_cast<uint64_t>(summary.chunks.back().uncompressed_offset) + summary.chunks.back().uncompressed_size
					: job->file_size;
				{
					std::lock_guard lock(mutex);
					const uint64_t charge = image_size + (compressed ? job->file_size : 0);
					job->charged += charge;
					charged_total += charge;
				}
				job->image = static_cast<uint8_t*>(game::sym.app_malloc(static_cast<uint32_t>(image_size), 16));
				job->image_size = static_cast<uint32_t>(image_size);
				uint8_t* into = job->image;
				if (compressed)
				{
					job->raw = static_cast<uint8_t*>(VirtualAlloc(nullptr, job->file_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
					into = job->raw;
				}
				if (job->image == nullptr || into == nullptr)
				{
					failure = "out of memory";
				}
				else
				{
					std::memcpy(into, head.data(), head.size());
					if (!read_exact(file, into + head.size(), job->file_size - head.size()))
					{
						failure = "read";
					}
				}
				job->compression = summary.compression;
			}
			if (file != INVALID_HANDLE_VALUE)
			{
				CloseHandle(file);
			}
			job->read_seconds = logx::now() - start;

			{
				std::lock_guard lock(mutex);
				stats.read_seconds += job->read_seconds;
				stats.file_bytes += job->file_size;
				if (failure == nullptr && job->raw != nullptr)
				{
					write_image_summary(*job, summary);
					job->state = State::Decompressing;
					++stats.compressed;
					// Nothing is queued unless the whole chunk layout checked out.
					failure = schedule(job, summary);
					if (failure != nullptr)
					{
						finish(*job, failure);
					}
				}
				else
				{
					finish(*job, failure);
				}
			}
			if (failure == nullptr && job->mod && !job->speculative && job->manifest_index < 0)
			{
				queue_shader_caches(job);
			}
		}

		JobPtr next_job(std::unique_lock<std::mutex>& lock)
		{
			for (;;)
			{
				auto urgent = std::find_if(queue.begin(), queue.end(), [](const JobPtr& j) { return j->urgent; });
				if (urgent != queue.end())
				{
					JobPtr job = *urgent;
					queue.erase(urgent);
					return job;
				}
				if (!queue.empty() && charged_total < window_bytes())
				{
					JobPtr job = queue.front();
					queue.pop_front();
					return job;
				}
				reader_wake.wait(lock);
			}
		}

		void reader()
		{
			alloctrack::ZoneScope zone("[package image]");
			for (;;)
			{
				JobPtr job;
				{
					std::unique_lock lock(mutex);
					job = next_job(lock);
					job->state = State::Reading;
				}
				read_job(job);
			}
		}

		// Caller holds `mutex`.
		void start_threads()
		{
			if (started)
			{
				return;
			}
			started = true;
			const unsigned hardware = std::max(2u, std::thread::hardware_concurrency());
			worker_count = static_cast<int>(std::clamp(hardware - 2, 1u, 12u));
			std::thread(reader).detach();
			for (int i = 0; i < worker_count; ++i)
			{
				std::thread(worker).detach();
			}
		}

		bool available()
		{
			const auto& s = game::sym;
			return config::mod_preload_window_mb >= 0 && s.app_malloc != nullptr && s.app_free != nullptr && s.uncompress != nullptr
				&& s.preload_map != nullptr && s.preload_map_add != nullptr && s.preload_map_find != nullptr;
		}

		// Unclaimed prefetches whose mod has moved on are dropped. Caller holds `mutex`.
		void drop_expired(bool everything)
		{
			for (auto it = jobs.begin(); it != jobs.end();)
			{
				Job& job = *it->second;
				const bool missed = job.manifest_index >= 0 && !job.requested && !job.urgent && job.manifest_index + manifest_slack < manifest_cursor;
				const bool expired = everything || missed || (job.speculative && job.claim_deadline < claims);
				if (!expired)
				{
					++it;
					continue;
				}
				if (job.state == State::Queued)
				{
					queue.erase(std::remove(queue.begin(), queue.end(), it->second), queue.end());
				}
				else if (job.state == State::Reading || job.state == State::Decompressing)
				{
					job.abandoned = true;
				}
				if (job.state != State::Failed)
				{
					++stats.dropped;
					stats.dropped_bytes += job.image_size;
				}
				if (job.state == State::Ready)
				{
					release_buffers(job);
				}
				it = jobs.erase(it);
			}
			reader_wake.notify_one();
		}

		std::wstring widen(const std::string& s)
		{
			const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
			std::wstring out(static_cast<size_t>(n), L'\0');
			MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
			return out;
		}

		std::vector<std::wstring> read_manifest()
		{
			std::vector<std::wstring> paths;
			HANDLE file = CreateFileW(manifest_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
			if (file == INVALID_HANDLE_VALUE)
			{
				return paths;
			}
			LARGE_INTEGER size {};
			std::string text;
			if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (64 << 20))
			{
				text.resize(static_cast<size_t>(size.QuadPart));
				DWORD got = 0;
				if (!ReadFile(file, text.data(), static_cast<DWORD>(text.size()), &got, nullptr) || got != text.size())
				{
					text.clear();
				}
			}
			CloseHandle(file);
			size_t at = 0;
			bool header = true;
			while (at < text.size())
			{
				size_t end = text.find('\n', at);
				if (end == std::string::npos)
				{
					end = text.size();
				}
				std::string line = text.substr(at, end - at);
				at = end + 1;
				if (!line.empty() && line.back() == '\r')
				{
					line.pop_back();
				}
				if (header)
				{
					if (line != manifest_header)
					{
						return {};
					}
					header = false;
				}
				else if (!line.empty())
				{
					paths.push_back(widen(line));
				}
			}
			return paths;
		}

		void write_manifest(const std::vector<std::wstring>& paths)
		{
			std::string text = std::string(manifest_header) + "\n";
			for (const std::wstring& p : paths)
			{
				text += logx::narrow(p.c_str()) + "\n";
			}
			const std::wstring temp = manifest_path + L".tmp";
			HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
			if (file == INVALID_HANDLE_VALUE)
			{
				return;
			}
			DWORD wrote = 0;
			const bool ok = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &wrote, nullptr) && wrote == text.size();
			CloseHandle(file);
			if (!ok || !MoveFileExW(temp.c_str(), manifest_path.c_str(), MOVEFILE_REPLACE_EXISTING))
			{
				DeleteFileW(temp.c_str());
			}
		}

		// Queues the previous startup's loads in their order. Caller holds `mutex`.
		void load_manifest()
		{
			manifest_loaded = true;
			if (manifest_path.empty())
			{
				return;
			}
			const std::vector<std::wstring> paths = read_manifest();
			for (const std::wstring& path : paths)
			{
				if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
				{
					continue;
				}
				auto job = std::make_shared<Job>();
				job->path = path;
				job->key = key_of(path.c_str());
				if (jobs.count(job->key) != 0)
				{
					continue;
				}
				job->manifest_index = stats.planned++;
				jobs[job->key] = job;
				queue.push_back(job);
			}
		}

		void register_image(const ue3::FString& filename, uint8_t* image, uint32_t size)
		{
			uint8_t value[20] {};
			const void* pair[2] = { &filename, value };
			int32_t index = -1;
			game::sym.preload_map_add(game::sym.preload_map, &index, pair, nullptr);
			uint8_t* entry = *static_cast<uint8_t**>(game::sym.preload_map) + preload_entry_size * static_cast<size_t>(index);
			auto* counter = static_cast<int32_t*>(game::sym.app_malloc(4, 8));
			*counter = 0;
			*reinterpret_cast<int32_t**>(entry + 16) = counter;
			*reinterpret_cast<uint8_t**>(entry + 24) = image;
			*reinterpret_cast<int32_t*>(entry + 32) = static_cast<int32_t>(size);
		}
	}

	void set_manifest_path(const std::wstring& path)
	{
		manifest_path = path;
	}

	bool on_preload_request(const wchar_t* package_name)
	{
		if (!available() || startup_done)
		{
			return false;
		}
		std::wstring path;
		if (!game::find_package_file(package_name, path) || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
		{
			// The engine reports missing packages itself.
			return false;
		}
		auto job = std::make_shared<Job>();
		job->path = path;
		job->key = key_of(path.c_str());
		job->mod = modlist::is_mod_startup_package(package_name);

		std::lock_guard lock(mutex);
		if (game_thread == 0)
		{
			game_thread = GetCurrentThreadId();
		}
		if (!manifest_loaded)
		{
			load_manifest();
		}
		++stats.queued;
		start_threads();
		reader_wake.notify_one();
		auto known = jobs.find(job->key);
		if (known != jobs.end())
		{
			known->second->requested = true;
			known->second->mod = job->mod;
			last_request = job->key;
			return true;
		}
		job->requested = true;
		jobs[job->key] = job;
		// A package the recorded order does not know (a new mod) goes right after the
		// startup package the engine asked for before it.
		auto after = std::find_if(queue.begin(), queue.end(), [](const JobPtr& j) { return j->key == last_request; });
		queue.insert(after != queue.end() ? after + 1 : queue.end(), job);
		last_request = job->key;
		return true;
	}

	bool provide(uint8_t* linker)
	{
		if (!available())
		{
			return false;
		}
		const auto& filename = *reinterpret_cast<const ue3::FString*>(linker + ue3::linker::filename);
		const std::wstring key = key_of(filename.c_str());

		int32_t existing = -1;
		game::sym.preload_map_find(game::sym.preload_map, &existing, &filename);

		std::unique_lock lock(mutex);
		auto it = jobs.find(key);
		JobPtr job;
		if (existing != -1)
		{
			// The engine preloaded this one itself.
			++stats.not_ours;
			if (it != jobs.end())
			{
				it->second->speculative = true;
				it->second->claim_deadline = INT_MIN;
				drop_expired(false);
			}
			return false;
		}
		if (it != jobs.end())
		{
			job = it->second;
		}
		else
		{
			const bool on_demand = config::preload_on_demand && (game_thread == 0 || GetCurrentThreadId() == game_thread)
				&& *reinterpret_cast<const int32_t*>(linker + ue3::linker::use_time_limit) == 0
				&& (*reinterpret_cast<const uint32_t*>(linker + ue3::linker::load_flags) & 0x40000) == 0
				&& GetFileAttributesW(filename.c_str()) != INVALID_FILE_ATTRIBUTES;
			if (!on_demand || refused.count(key) != 0)
			{
				return false;
			}
			job = std::make_shared<Job>();
			job->path = filename.c_str();
			job->key = key;
			job->on_demand = true;
			jobs[key] = job;
			queue.push_front(job);
			++stats.on_demand;
			start_threads();
		}
		if (!job->urgent)
		{
			job->urgent = true;
			reader_wake.notify_one();
		}

		const double start = logx::now();
		job_done.wait(lock, [&] { return job->state == State::Ready || job->state == State::Failed; });
		const double waited = logx::now() - start;
		stats.wait_seconds += waited;
		if (waited > stats.longest_wait)
		{
			stats.longest_wait = waited;
			stats.longest_wait_path = job->path;
		}
		jobs.erase(key);
		if (job->state == State::Failed)
		{
			refused.insert(key);
			if (stats.failed++ < 20)
			{
				logx::write("preload: %s: %s; the engine loads it itself", logx::narrow(job->path.c_str()).c_str(), job->failure);
			}
			return false;
		}
		job->state = State::Claimed;
		uncharge(*job, job->charged);
		++claims;
		++stats.claimed;
		if (job->manifest_index >= 0)
		{
			manifest_cursor = std::max(manifest_cursor, job->manifest_index);
			++stats.planned_claimed;
		}
		if (!startup_done)
		{
			recorded.push_back(job->path);
		}
		stats.image_bytes += job->image_size;
		if (job->speculative)
		{
			++stats.prefetch_claimed;
		}
		for (const JobPtr& prefetch : job->prefetches)
		{
			prefetch->claim_deadline = claims + speculative_grace;
		}
		drop_expired(false);
		uint8_t* image = job->image;
		const uint32_t size = job->image_size;
		job->image = nullptr;
		lock.unlock();

		register_image(filename, image, size);
		return true;
	}

	void on_startup_packages_done()
	{
		if (!available())
		{
			return;
		}
		std::vector<std::wstring> order;
		{
			std::lock_guard lock(mutex);
			startup_done = true;
			drop_expired(true);
			order.swap(recorded);
		}
		if (!order.empty() && !manifest_path.empty())
		{
			write_manifest(order);
		}
		report();
	}

	void report()
	{
		std::lock_guard lock(mutex);
		if (stats.queued == 0 && stats.on_demand == 0)
		{
			return;
		}
		if (stats.planned != 0)
		{
			logx::write("preload: replayed the recorded load order: %d of its %d packages were loaded", stats.planned_claimed, stats.planned);
		}
		logx::write("preload: %d startup packages queued, %d mod shader caches prefetched (%d used, %d dropped, %.1f MB), %d loaded on demand, %d failed, %d left to the engine",
			stats.queued, stats.prefetched, stats.prefetch_claimed, stats.dropped, stats.dropped_bytes / 1048576.0, stats.on_demand, stats.failed, stats.not_ours);
		logx::write("preload: %d images handed to linkers, %.1f MB read in %.1f s, %.1f MB uncompressed (%d were compressed); %d threads decompressed for %.1f s",
			stats.claimed, stats.file_bytes / 1048576.0, stats.read_seconds, stats.image_bytes / 1048576.0, stats.compressed, worker_count,
			static_cast<double>(decompress_ns.load()) / 1e9);
		logx::write("preload: game thread waited %.1f s for images (longest %.2f s, %s)", stats.wait_seconds, stats.longest_wait,
			logx::narrow(stats.longest_wait_path.c_str()).c_str());
	}

	std::wstring file_key(const wchar_t* path)
	{
		return key_of(path);
	}

	bool uncompress_chunked(uint32_t method, const uint8_t* src, size_t src_size, uint8_t* dst, size_t dst_size)
	{
		uint32_t header[4];
		if (game::sym.uncompress == nullptr || src_size < sizeof(header))
		{
			return false;
		}
		std::memcpy(header, src, sizeof(header));
		const uint32_t block_size = header[1] == package_tag ? default_block_size : header[1];
		if (header[0] != package_tag || block_size == 0 || header[3] != dst_size)
		{
			return false;
		}
		const uint64_t block_count = (static_cast<uint64_t>(header[3]) + block_size - 1) / block_size;
		if (sizeof(header) + block_count * 8 > src_size)
		{
			return false;
		}
		const auto* blocks = reinterpret_cast<const int32_t*>(src + sizeof(header));
		size_t in = sizeof(header) + static_cast<size_t>(block_count) * 8;
		size_t out = 0;
		for (uint64_t i = 0; i < block_count; ++i)
		{
			const int32_t compressed = blocks[i * 2];
			const int32_t uncompressed = blocks[i * 2 + 1];
			if (compressed < 0 || uncompressed < 0 || in + static_cast<size_t>(compressed) > src_size || out + static_cast<size_t>(uncompressed) > dst_size
				|| !uncompress_block(method, dst + out, static_cast<uint32_t>(uncompressed), src + in, static_cast<uint32_t>(compressed)))
			{
				return false;
			}
			in += static_cast<size_t>(compressed);
			out += static_cast<size_t>(uncompressed);
		}
		return out == dst_size;
	}

	namespace
	{
		struct Layout
		{
			bool valid = false;
			Summary summary; // no chunks: the file is stored as the engine reads it
		};
		std::mutex layout_mutex;
		std::unordered_map<std::wstring, std::shared_ptr<const Layout>> layouts;

		struct File
		{
			HANDLE handle = INVALID_HANDLE_VALUE;
			explicit File(const std::wstring& path)
				: handle(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr))
			{
			}
			~File()
			{
				if (handle != INVALID_HANDLE_VALUE)
				{
					CloseHandle(handle);
				}
			}
			File(const File&) = delete;
			File& operator=(const File&) = delete;

			bool read(uint64_t offset, uint8_t* to, uint64_t size) const
			{
				LARGE_INTEGER at;
				at.QuadPart = static_cast<LONGLONG>(offset);
				return handle != INVALID_HANDLE_VALUE && SetFilePointerEx(handle, at, nullptr, FILE_BEGIN) && read_exact(handle, to, size);
			}
		};

		std::shared_ptr<const Layout> layout_of(const std::wstring& key, const File& file)
		{
			{
				std::lock_guard lock(layout_mutex);
				const auto it = layouts.find(key);
				if (it != layouts.end())
				{
					return it->second;
				}
			}
			auto layout = std::make_shared<Layout>();
			LARGE_INTEGER size {};
			if (GetFileSizeEx(file.handle, &size))
			{
				std::vector<uint8_t> head(static_cast<size_t>(std::min<uint64_t>(header_read, static_cast<uint64_t>(size.QuadPart))));
				layout->valid = file.read(0, head.data(), head.size()) && parse_summary(head.data(), head.size(), static_cast<uint64_t>(size.QuadPart), layout->summary);
			}
			std::lock_guard lock(layout_mutex);
			return layouts.emplace(key, std::move(layout)).first->second;
		}
	}

	bool read_logical(const std::wstring& key, uint64_t offset, uint32_t size, uint8_t* out)
	{
		const File file(key);
		if (file.handle == INVALID_HANDLE_VALUE)
		{
			return false;
		}
		const std::shared_ptr<const Layout> layout = layout_of(key, file);
		if (!layout->valid)
		{
			return false;
		}
		const Summary& s = layout->summary;
		if (s.chunks.empty())
		{
			return file.read(offset, out, size);
		}
		const uint64_t end = offset + size;
		uint64_t covered = offset;
		std::vector<int32_t> table;
		std::vector<uint8_t> packed;
		std::vector<uint8_t> unpacked;
		for (const Chunk& c : s.chunks)
		{
			const uint64_t c_begin = c.uncompressed_offset;
			const uint64_t c_end = c_begin + c.uncompressed_size;
			if (c_end <= offset || c_begin >= end)
			{
				continue;
			}
			// Chunks run to a megabyte or more while most reads here are a few kilobytes, so
			// only the blocks that overlap the read are decompressed.
			uint32_t header[4];
			if (!file.read(c.compressed_offset, reinterpret_cast<uint8_t*>(header), sizeof(header)) || header[0] != package_tag
				|| header[3] != c.uncompressed_size)
			{
				return false;
			}
			const uint32_t block_size = header[1] == package_tag ? default_block_size : header[1];
			if (block_size == 0)
			{
				return false;
			}
			const uint64_t block_count = (static_cast<uint64_t>(header[3]) + block_size - 1) / block_size;
			const uint64_t chunk_end = c.compressed_offset + c.compressed_size;
			if (sizeof(header) + block_count * 8 > c.compressed_size)
			{
				return false;
			}
			table.resize(static_cast<size_t>(block_count) * 2);
			if (!file.read(c.compressed_offset + sizeof(header), reinterpret_cast<uint8_t*>(table.data()), table.size() * sizeof(int32_t)))
			{
				return false;
			}
			uint64_t in = c.compressed_offset + sizeof(header) + table.size() * sizeof(int32_t);
			uint64_t block_begin = c_begin;
			for (uint64_t i = 0; i < block_count && block_begin < end; ++i)
			{
				const int32_t compressed = table[i * 2];
				const int32_t uncompressed = table[i * 2 + 1];
				if (compressed < 0 || uncompressed < 0 || static_cast<uint32_t>(uncompressed) > block_size
					|| in + static_cast<uint64_t>(compressed) > chunk_end || block_begin + static_cast<uint64_t>(uncompressed) > c_end)
				{
					return false;
				}
				const uint64_t block_end = block_begin + static_cast<uint64_t>(uncompressed);
				if (block_end > offset)
				{
					packed.resize(static_cast<size_t>(compressed));
					unpacked.resize(static_cast<size_t>(uncompressed));
					if (!file.read(in, packed.data(), packed.size())
						|| !uncompress_block(s.compression & 0xF, unpacked.data(), static_cast<uint32_t>(uncompressed), packed.data(), static_cast<uint32_t>(compressed)))
					{
						return false;
					}
					const uint64_t from = std::max(offset, block_begin);
					const uint64_t to = std::min(end, block_end);
					std::memcpy(out + (from - offset), unpacked.data() + (from - block_begin), static_cast<size_t>(to - from));
					covered = std::max(covered, to);
				}
				in += static_cast<uint64_t>(compressed);
				block_begin = block_end;
			}
		}
		// Bytes before the first chunk are the summary, which the engine never asks for here.
		return covered == end && offset >= s.chunks.front().uncompressed_offset;
	}
}
