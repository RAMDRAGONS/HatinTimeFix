#include "gpupasses.h"

#include "config.h"
#include "log.h"
#include "memcrc.h"
#include "vtable.h"

#include <windows.h>
#include <d3d9.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace gpupasses
{
	namespace
	{
		// IDirect3DDevice9(Ex) vtable slots.
		constexpr size_t slot_reset = 16;
		constexpr size_t slot_present = 17;
		constexpr size_t slot_set_render_target = 37;
		constexpr size_t slot_set_depth_stencil = 39;
		constexpr size_t slot_draw_primitive = 81;
		constexpr size_t slot_draw_indexed_primitive = 82;
		constexpr size_t slot_draw_primitive_up = 83;
		constexpr size_t slot_draw_indexed_primitive_up = 84;
		constexpr size_t slot_present_ex = 121;

		constexpr size_t frames_in_flight = 8;
		constexpr size_t max_segments = 4000;
		constexpr double report_seconds = 5.0;

		using ResetFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
		using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
		using PresentExFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*, DWORD);
		using SetRenderTargetFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
		using SetDepthStencilFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*);
		using DrawPrimitiveFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
		using DrawIndexedPrimitiveFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
		using DrawPrimitiveUpFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
		using DrawIndexedPrimitiveUpFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT, const void*, UINT);

		vtable::Hook<ResetFn> reset_hook;
		vtable::Hook<PresentFn> present_hook;
		vtable::Hook<PresentExFn> present_ex_hook;
		vtable::Hook<SetRenderTargetFn> set_render_target_hook;
		vtable::Hook<SetDepthStencilFn> set_depth_stencil_hook;
		vtable::Hook<DrawPrimitiveFn> draw_primitive_hook;
		vtable::Hook<DrawIndexedPrimitiveFn> draw_indexed_primitive_hook;
		vtable::Hook<DrawPrimitiveUpFn> draw_primitive_up_hook;
		vtable::Hook<DrawIndexedPrimitiveUpFn> draw_indexed_primitive_up_hook;

		// What tells one pass from the next. Full screen passes are drawn from user memory
		// and named by their shader, everything else by its targets and blending.
		struct Key
		{
			uint32_t width, height, format;
			uint32_t depth_width, depth_height;
			uint32_t shader; // CRC of the bytecode, 0 for meshes
			uint32_t flags;

			bool operator==(const Key&) const = default;
		};
		constexpr uint32_t flag_blend = 1;
		constexpr uint32_t flag_depth_write = 2;
		constexpr uint32_t flag_no_color = 4;
		constexpr uint32_t flag_from_memory = 8;

		struct KeyHash
		{
			size_t operator()(const Key& key) const { return memcrc::crc32c(&key, sizeof(key), 0); }
		};

		struct Segment
		{
			Key key;
			double cpu_ms;
			uint32_t draws;
			uint64_t primitives;
		};

		struct Frame
		{
			std::vector<IDirect3DQuery9*> stamps; // one more than segments
			std::vector<Segment> segments;
			IDirect3DQuery9* disjoint = nullptr;
			IDirect3DQuery9* frequency = nullptr;
			bool pending = false;
		};

		struct Total
		{
			double gpu_ms = 0.0;
			double cpu_ms = 0.0;
			uint64_t segments = 0;
			uint64_t draws = 0;
			uint64_t primitives = 0;
		};

		IDirect3DDevice9* device = nullptr;
		std::array<Frame, frames_in_flight> frames;
		size_t current = 0;
		bool recording = false;
		bool targets_changed = true;
		Key target_key {};
		int64_t segment_start = 0;
		int64_t ticks_per_second = 1;

		std::unordered_map<Key, Total, KeyHash> totals;
		std::unordered_map<IDirect3DPixelShader9*, uint32_t> shader_crcs;
		uint32_t frames_counted = 0;
		uint32_t frames_presented = 0;
		uint32_t frames_overflowed = 0;
		double report_start = 0.0;
		FILE* output = nullptr;

		int64_t ticks()
		{
			LARGE_INTEGER value;
			QueryPerformanceCounter(&value);
			return value.QuadPart;
		}

		void release_query(IDirect3DQuery9*& query)
		{
			if (query != nullptr)
			{
				query->Release();
				query = nullptr;
			}
		}

		bool stamp(Frame& frame, size_t index)
		{
			if (index == frame.stamps.size())
			{
				IDirect3DQuery9* query = nullptr;
				if (FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &query)))
				{
					return false;
				}
				frame.stamps.push_back(query);
			}
			return SUCCEEDED(frame.stamps[index]->Issue(D3DISSUE_END));
		}

		uint32_t shader_crc(IDirect3DPixelShader9* shader)
		{
			if (shader == nullptr)
			{
				return 0;
			}
			const auto known = shader_crcs.find(shader);
			if (known != shader_crcs.end())
			{
				return known->second;
			}
			UINT size = 0;
			std::vector<uint8_t> code;
			if (SUCCEEDED(shader->GetFunction(nullptr, &size)))
			{
				code.resize(size);
				shader->GetFunction(code.data(), &size);
			}
			const uint32_t crc = memcrc::crc32c(code.data(), code.size(), 0);
			shader_crcs.emplace(shader, crc);
			return crc;
		}

		void describe_targets()
		{
			target_key = {};
			D3DSURFACE_DESC desc {};
			IDirect3DSurface9* surface = nullptr;
			if (SUCCEEDED(device->GetRenderTarget(0, &surface)) && surface != nullptr)
			{
				surface->GetDesc(&desc);
				target_key.width = desc.Width;
				target_key.height = desc.Height;
				target_key.format = desc.Format;
				surface->Release();
			}
			surface = nullptr;
			if (SUCCEEDED(device->GetDepthStencilSurface(&surface)) && surface != nullptr)
			{
				surface->GetDesc(&desc);
				target_key.depth_width = desc.Width;
				target_key.depth_height = desc.Height;
				surface->Release();
			}
			targets_changed = false;
		}

		Key describe_draw(bool from_memory)
		{
			if (targets_changed)
			{
				describe_targets();
			}
			Key key = target_key;
			DWORD value = 0;
			device->GetRenderState(D3DRS_ALPHABLENDENABLE, &value);
			key.flags |= value != 0 ? flag_blend : 0;
			device->GetRenderState(D3DRS_ZWRITEENABLE, &value);
			key.flags |= value != 0 ? flag_depth_write : 0;
			device->GetRenderState(D3DRS_COLORWRITEENABLE, &value);
			key.flags |= value == 0 ? flag_no_color : 0;
			if (from_memory)
			{
				key.flags |= flag_from_memory;
				IDirect3DPixelShader9* shader = nullptr;
				device->GetPixelShader(&shader);
				key.shader = shader_crc(shader);
				if (shader != nullptr)
				{
					shader->Release();
				}
			}
			return key;
		}

		void end_segment(Frame& frame)
		{
			const int64_t now = ticks();
			if (!frame.segments.empty())
			{
				frame.segments.back().cpu_ms = static_cast<double>(now - segment_start) * 1000.0 / static_cast<double>(ticks_per_second);
			}
			segment_start = now;
		}

		void before_draw(IDirect3DDevice9* self, UINT primitives, bool from_memory)
		{
			if (self != device || !recording)
			{
				return;
			}
			Frame& frame = frames[current];
			const Key key = describe_draw(from_memory);
			if (frame.segments.empty() || frame.segments.back().key != key)
			{
				if (frame.segments.size() == max_segments || !stamp(frame, frame.segments.size()))
				{
					++frames_overflowed;
					recording = false;
					return;
				}
				end_segment(frame);
				frame.segments.push_back({ key, 0.0, 0, 0 });
			}
			++frame.segments.back().draws;
			frame.segments.back().primitives += primitives;
		}

		template <class T>
		bool result(IDirect3DQuery9* query, T& value)
		{
			return query->GetData(&value, sizeof(value), 0) == S_OK;
		}

		// False while the GPU has not finished the frame.
		bool collect(Frame& frame)
		{
			BOOL disjoint = FALSE;
			UINT64 frequency = 0;
			UINT64 last = 0;
			if (!result(frame.disjoint, disjoint) || !result(frame.frequency, frequency) || !result(frame.stamps[frame.segments.size()], last))
			{
				return false;
			}
			frame.pending = false;
			if (disjoint || frequency == 0)
			{
				return true;
			}
			std::vector<UINT64> times(frame.segments.size() + 1);
			for (size_t i = 0; i < times.size(); ++i)
			{
				if (!result(frame.stamps[i], times[i]))
				{
					return true;
				}
			}
			for (size_t i = 0; i < frame.segments.size(); ++i)
			{
				const Segment& segment = frame.segments[i];
				Total& total = totals[segment.key];
				total.gpu_ms += times[i + 1] > times[i] ? static_cast<double>(times[i + 1] - times[i]) * 1000.0 / static_cast<double>(frequency) : 0.0;
				total.cpu_ms += segment.cpu_ms;
				total.draws += segment.draws;
				total.primitives += segment.primitives;
				++total.segments;
			}
			++frames_counted;
			return true;
		}

		std::wstring module_directory()
		{
			wchar_t path[MAX_PATH] {};
			const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
			const std::wstring full(path, length);
			return full.substr(0, full.find_last_of(L"\\/") + 1);
		}

		// The settings under test, as the game's menu saves them.
		std::string settings()
		{
			static const std::wstring ini = module_directory() + L"..\\..\\HatinTimeGame\\Config\\HatinTimeSystemSettings.ini";
			std::string text;
			for (const wchar_t* name : { L"AmbientOcclusion", L"AmbientOcclusionQuality", L"DepthOfField", L"AdvancedDepthOfField", L"MaxDrawDistanceScale", L"DetailMode",
					 L"MaxShadowResolution", L"bAllowPostprocessMLAA", L"MotionBlurSamples", L"bAllowLightShafts", L"ScreenPercentage" })
			{
				wchar_t value[32] {};
				GetPrivateProfileStringW(L"SystemSettings", name, L"?", value, 32, ini.c_str());
				text += logx::narrow(name) + "=" + logx::narrow(value) + " ";
			}
			char distance[32];
			std::snprintf(distance, sizeof(distance), "DrawDistance=%g ", config::draw_distance);
			return text + distance;
		}

		void report()
		{
			const double now = logx::now();
			if (now - report_start < report_seconds)
			{
				return;
			}
			if (output == nullptr)
			{
				output = _wfopen((module_directory() + L"HatinTimeFix.gpu.tsv").c_str(), L"w");
			}
			if (output != nullptr && frames_counted != 0)
			{
				const double count = frames_counted;
				Total all;
				std::vector<std::pair<Key, Total>> rows(totals.begin(), totals.end());
				for (const auto& [key, total] : rows)
				{
					all.gpu_ms += total.gpu_ms;
					all.cpu_ms += total.cpu_ms;
					all.draws += total.draws;
				}
				std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.gpu_ms > b.second.gpu_ms; });
				std::fprintf(output, "# %.1f\tframe %.2f ms\tgpu %.3f\tcpu %.3f\tdraws %.0f\tframes %u\toverflowed %u\t%s\n", now,
					(now - report_start) * 1000.0 / std::max(frames_presented, 1u), all.gpu_ms / count, all.cpu_ms / count, static_cast<double>(all.draws) / count, frames_counted,
					frames_overflowed, settings().c_str());
				for (const auto& [key, total] : rows)
				{
					std::fprintf(output, "%.4f\t%.4f\t%.1f\t%.1f\t%.0f\t%ux%u\t%u\t%ux%u\t%08x\t%s%s%s%s\n", total.gpu_ms / count, total.cpu_ms / count,
						static_cast<double>(total.segments) / count, static_cast<double>(total.draws) / count, static_cast<double>(total.primitives) / count, key.width, key.height,
						key.format, key.depth_width, key.depth_height, key.shader, (key.flags & flag_blend) != 0 ? "blend " : "", (key.flags & flag_depth_write) != 0 ? "zwrite " : "",
						(key.flags & flag_no_color) != 0 ? "nocolor " : "", (key.flags & flag_from_memory) != 0 ? "quad" : "mesh");
				}
				std::fflush(output);
			}
			totals.clear();
			frames_counted = 0;
			frames_presented = 0;
			frames_overflowed = 0;
			report_start = now;
		}

		void end_frame()
		{
			Frame& frame = frames[current];
			if (recording && !frame.segments.empty() && stamp(frame, frame.segments.size()))
			{
				end_segment(frame);
				frame.frequency->Issue(D3DISSUE_END);
				frame.disjoint->Issue(D3DISSUE_END);
				frame.pending = true;
			}
			recording = false;
			++frames_presented;
		}

		void begin_frame()
		{
			for (size_t i = 1; i <= frames_in_flight; ++i)
			{
				Frame& frame = frames[(current + i) % frames_in_flight];
				if (frame.pending && !collect(frame))
				{
					break;
				}
			}
			report();
			current = (current + 1) % frames_in_flight;
			Frame& frame = frames[current];
			if (frame.pending)
			{
				return;
			}
			frame.segments.clear();
			if ((frame.disjoint == nullptr && FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMPDISJOINT, &frame.disjoint)))
				|| (frame.frequency == nullptr && FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, &frame.frequency))))
			{
				return;
			}
			frame.disjoint->Issue(D3DISSUE_BEGIN);
			segment_start = ticks();
			recording = true;
		}

		HRESULT STDMETHODCALLTYPE detour_reset(IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* parameters)
		{
			if (self == device)
			{
				release_queries();
			}
			return reset_hook.original(self, parameters);
		}

		HRESULT STDMETHODCALLTYPE detour_present(IDirect3DDevice9* self, const RECT* source, const RECT* target, HWND window, const RGNDATA* dirty)
		{
			if (self != device)
			{
				return present_hook.original(self, source, target, window, dirty);
			}
			end_frame();
			const HRESULT status = present_hook.original(self, source, target, window, dirty);
			begin_frame();
			return status;
		}

		HRESULT STDMETHODCALLTYPE detour_present_ex(IDirect3DDevice9* self, const RECT* source, const RECT* target, HWND window, const RGNDATA* dirty, DWORD flags)
		{
			if (self != device)
			{
				return present_ex_hook.original(self, source, target, window, dirty, flags);
			}
			end_frame();
			const HRESULT status = present_ex_hook.original(self, source, target, window, dirty, flags);
			begin_frame();
			return status;
		}

		HRESULT STDMETHODCALLTYPE detour_set_render_target(IDirect3DDevice9* self, DWORD index, IDirect3DSurface9* surface)
		{
			targets_changed = true;
			return set_render_target_hook.original(self, index, surface);
		}

		HRESULT STDMETHODCALLTYPE detour_set_depth_stencil(IDirect3DDevice9* self, IDirect3DSurface9* surface)
		{
			targets_changed = true;
			return set_depth_stencil_hook.original(self, surface);
		}

		HRESULT STDMETHODCALLTYPE detour_draw_primitive(IDirect3DDevice9* self, D3DPRIMITIVETYPE type, UINT start, UINT count)
		{
			before_draw(self, count, false);
			return draw_primitive_hook.original(self, type, start, count);
		}

		HRESULT STDMETHODCALLTYPE detour_draw_indexed_primitive(IDirect3DDevice9* self, D3DPRIMITIVETYPE type, INT base, UINT lowest, UINT vertices, UINT start, UINT count)
		{
			before_draw(self, count, false);
			return draw_indexed_primitive_hook.original(self, type, base, lowest, vertices, start, count);
		}

		HRESULT STDMETHODCALLTYPE detour_draw_primitive_up(IDirect3DDevice9* self, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride)
		{
			before_draw(self, count, true);
			return draw_primitive_up_hook.original(self, type, count, data, stride);
		}

		HRESULT STDMETHODCALLTYPE detour_draw_indexed_primitive_up(IDirect3DDevice9* self, D3DPRIMITIVETYPE type, UINT lowest, UINT vertices, UINT count, const void* indices,
			D3DFORMAT format, const void* data, UINT stride)
		{
			before_draw(self, count, true);
			return draw_indexed_primitive_up_hook.original(self, type, lowest, vertices, count, indices, format, data, stride);
		}
	}

	void release_queries()
	{
		recording = false;
		targets_changed = true;
		for (Frame& frame : frames)
		{
			for (IDirect3DQuery9*& query : frame.stamps)
			{
				release_query(query);
			}
			frame.stamps.clear();
			frame.segments.clear();
			release_query(frame.disjoint);
			release_query(frame.frequency);
			frame.pending = false;
		}
		shader_crcs.clear();
	}

	void device_changed(IDirect3DDevice9* changed)
	{
		if (!config::profile_gpu_passes || changed == device)
		{
			return;
		}
		if (device != nullptr)
		{
			release_queries();
			device = nullptr;
		}
		if (changed == nullptr)
		{
			return;
		}
		LARGE_INTEGER frequency;
		QueryPerformanceFrequency(&frequency);
		ticks_per_second = frequency.QuadPart;
		report_start = logx::now();

		void** table = *reinterpret_cast<void***>(changed);
		bool hooked = reset_hook.install(table, slot_reset, &detour_reset)
			&& present_hook.install(table, slot_present, &detour_present)
			&& set_render_target_hook.install(table, slot_set_render_target, &detour_set_render_target)
			&& set_depth_stencil_hook.install(table, slot_set_depth_stencil, &detour_set_depth_stencil)
			&& draw_primitive_hook.install(table, slot_draw_primitive, &detour_draw_primitive)
			&& draw_indexed_primitive_hook.install(table, slot_draw_indexed_primitive, &detour_draw_indexed_primitive)
			&& draw_primitive_up_hook.install(table, slot_draw_primitive_up, &detour_draw_primitive_up)
			&& draw_indexed_primitive_up_hook.install(table, slot_draw_indexed_primitive_up, &detour_draw_indexed_primitive_up);
		IDirect3DDevice9Ex* extended = nullptr;
		if (hooked && SUCCEEDED(changed->QueryInterface(__uuidof(IDirect3DDevice9Ex), reinterpret_cast<void**>(&extended))))
		{
			hooked = present_ex_hook.install(table, slot_present_ex, &detour_present_ex);
			extended->Release();
		}
		if (hooked)
		{
			device = changed;
		}
		logx::write(hooked ? "gpu passes: timing, results in HatinTimeFix.gpu.tsv" : "gpu passes: could not hook the Direct3D device; off");
	}
}
