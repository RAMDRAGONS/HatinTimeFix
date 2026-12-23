#include "reflections.h"

#include "config.h"
#include "log.h"
#include "reflectionpatch.h"
#include "reflectionshaders.h"

#include <windows.h>

#include <d3d9.h>
#include <d3dcommon.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <random>
#include <unordered_map>
#include <vector>

namespace reflections
{
	namespace
	{
		// FSceneRenderer fields.
		constexpr size_t renderer_show_flags = 48;    // uint64, the second word
		constexpr size_t renderer_views = 108;        // TArray<FViewInfo>
		constexpr size_t renderer_view_count = 116;   // int32
		constexpr size_t renderer_is_capture = 260;   // UBOOL
		constexpr uint64_t unlit_show_flags = 0x20008008; // views the November builds left alone
		constexpr size_t view_size = 5120;            // sizeof(FViewInfo)

		// FViewInfo fields.
		constexpr size_t view_state = 8;              // FSceneViewStateInterface*
		constexpr size_t view_rect = 112;             // int32 x, y, width, height
		constexpr size_t view_matrix = 144;           // FMatrix, world to view
		constexpr size_t view_projection = 208;       // FMatrix
		constexpr size_t view_translated_view_projection = 592; // FMatrix
		constexpr size_t view_pre_view_translation = 720; // FVector
		constexpr size_t view_origin = 1008;          // FVector4, w 0 for orthographic views
		constexpr size_t view_depth_encoding = 1360;  // FVector4, MinZ_MaxZRatio in shaders
		constexpr size_t view_position_scale_bias = 1376; // FVector4, ScreenPositionScaleBias in shaders

		// IDirect3DDevice9 vtable slots.
		constexpr size_t slot_reset = 16;
		constexpr size_t slot_set_pixel_shader = 107;

		constexpr int max_views = 4;
		constexpr int quality_levels = 3;
		constexpr struct
		{
			int rays;
			int steps;
		} level_defaults[quality_levels] = { { 1, 16 }, { 2, 32 }, { 1, 64 } };
		constexpr UINT noise_size = 64;

		template <class T>
		T read(const uint8_t* object, size_t offset)
		{
			T value;
			std::memcpy(&value, object + offset, sizeof(T));
			return value;
		}

		template <class T>
		void release(T*& object)
		{
			if (object != nullptr)
			{
				object->Release();
				object = nullptr;
			}
		}

		struct Target
		{
			IDirect3DTexture9* texture = nullptr;
			IDirect3DSurface9* surface = nullptr;

			bool create(IDirect3DDevice9* device, UINT width, UINT height)
			{
				return SUCCEEDED(device->CreateTexture(width, height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &texture, nullptr))
					&& SUCCEEDED(texture->GetSurfaceLevel(0, &surface));
			}

			void destroy()
			{
				release(surface);
				release(texture);
			}
		};

		struct Prepared // on a background thread
		{
			std::vector<uint32_t> vertex;
			std::vector<uint32_t> trace[quality_levels];
			std::vector<uint32_t> blur;
			std::vector<uint32_t> debug;
			std::vector<uint8_t> noise; // A8R8G8B8
		};

		// What a view looked like when its reflections were traced.
		struct ViewRecord
		{
			float translated_view_projection[4][4];
			float pre_view_translation[3];
			float position_scale_bias[4];
			int32_t rect[4];
		};

		struct ShaderEntry
		{
			IDirect3DPixelShader9* patched = nullptr; // null: keep the game's
			uint32_t sampler = 0;
			bool writes_surface = false;
		};

		Prepared prepared;
		std::atomic<bool> prepared_ready { false };

		using ResetFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
		using SetPixelShaderFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DPixelShader9*);
		ResetFn original_reset = nullptr;
		SetPixelShaderFn original_set_pixel_shader = nullptr;

		IDirect3DDevice9* device = nullptr;
		bool failed = false; // the device cannot do this; not retried until it is recreated

		// Size dependent, in video memory: released before every Reset.
		UINT width = 0;
		UINT height = 0;
		D3DMULTISAMPLE_TYPE samples = D3DMULTISAMPLE_NONE;
		DWORD sample_quality = 0;
		Target scene;             // copy of the finished frame, depth in alpha
		Target surface;           // reflective surfaces
		IDirect3DSurface9* multisampled_surface = nullptr;
		Target traced;            // Very High only, before the blur
		Target history;           // what materials sample
		IDirect3DTexture9* noise = nullptr;
		IDirect3DStateBlock9* saved_state = nullptr;

		IDirect3DVertexShader9* vertex_shader = nullptr;
		IDirect3DPixelShader9* trace_shader[quality_levels] {};
		IDirect3DPixelShader9* blur_shader = nullptr;
		IDirect3DPixelShader9* debug_shader = nullptr;
		IDirect3DVertexDeclaration9* vertex_declaration = nullptr;

		// Holds a reference to every key, so an address is never reused for another shader.
		std::unordered_map<IDirect3DPixelShader9*, ShaderEntry> shaders;
		uint32_t used_samplers = 0;
		uint32_t frames_until_prune = 0;

		const uint8_t* current_renderer = nullptr; // while its base pass and lights draw
		bool in_base_pass = false;
		bool writing_surfaces = false;
		IDirect3DSurface9* scene_color = nullptr;  // the base pass's target, held until it is copied
		int32_t view_count = 0;
		int32_t view_origins[max_views][2] {};
		float view_constants[max_views][reflectionpatch::constant_count][4] {};

		const void* history_owner = nullptr; // view state of the first view in the history
		int64_t history_owner_area = 0;
		ULONGLONG history_time = 0;
		int32_t history_view_count = 0;
		ViewRecord history_views[max_views] {};

		// Reflections older than this were left by another scene.
		constexpr ULONGLONG history_lifetime_ms = 250;

		using CompileShaderFn = HRESULT(WINAPI*)(LPCSTR source, UINT size, const void* defines, void* include, LPCSTR function, LPCSTR profile,
			DWORD flags, void** code, void** errors, void** constants);

		bool compile(CompileShaderFn compile_shader, const char* function, const char* profile, const char* quality, std::vector<uint32_t>& out)
		{
			const struct
			{
				const char* name;
				const char* value;
			} defines[] = { { "SSR_QUALITY", quality }, { nullptr, nullptr } };
			// These are ID3DXBuffers: the same methods, but a 32-bit size.
			void* code = nullptr;
			void* errors = nullptr;
			const HRESULT result = compile_shader(reflectionshaders::source, sizeof(reflectionshaders::source) - 1, defines, nullptr, function, profile, 0,
				&code, &errors, nullptr);
			auto* compiled = static_cast<ID3DBlob*>(code);
			auto* messages = static_cast<ID3DBlob*>(errors);
			if (SUCCEEDED(result) && compiled != nullptr)
			{
				const auto* words = static_cast<const uint32_t*>(compiled->GetBufferPointer());
				out.assign(words, words + static_cast<DWORD>(compiled->GetBufferSize()) / 4);
			}
			else
			{
				logx::write("reflections: %s did not compile (0x%08lx) %s", function, static_cast<unsigned long>(result),
					messages != nullptr ? static_cast<const char*>(messages->GetBufferPointer()) : "");
			}
			release(compiled);
			release(messages);
			return !out.empty();
		}

		// Tiled noise with little low frequency content, two channels. Swaps white noise values
		// around while that raises their distance to similar neighbors.
		void fill_noise(std::vector<uint8_t>& pixels)
		{
			constexpr int size = static_cast<int>(noise_size);
			constexpr int reach = 3;
			std::mt19937 random(1);
			std::uniform_real_distribution<float> uniform(0.0f, 1.0f);
			std::vector<float> values(noise_size * noise_size);
			pixels.assign(noise_size * noise_size * 4, 0);
			float falloff[2 * reach + 1][2 * reach + 1];
			for (int y = -reach; y <= reach; ++y)
			{
				for (int x = -reach; x <= reach; ++x)
				{
					falloff[y + reach][x + reach] = x == 0 && y == 0 ? 0.0f : std::exp(-static_cast<float>(x * x + y * y) / 4.2f);
				}
			}
			const auto energy = [&](int cx, int cy, float value) {
				float sum = 0.0f;
				for (int y = -reach; y <= reach; ++y)
				{
					for (int x = -reach; x <= reach; ++x)
					{
						const float other = values[((cy + y) & (size - 1)) * size + ((cx + x) & (size - 1))];
						sum += falloff[y + reach][x + reach] * std::exp(-std::fabs(value - other) * 4.0f);
					}
				}
				return sum;
			};
			for (int channel = 0; channel < 2; ++channel)
			{
				for (float& value : values)
				{
					value = uniform(random);
				}
				for (int swap = 0; swap < size * size * 8; ++swap)
				{
					const int a = static_cast<int>(random() % (noise_size * noise_size));
					const int b = static_cast<int>(random() % (noise_size * noise_size));
					const float before = energy(a % size, a / size, values[a]) + energy(b % size, b / size, values[b]);
					std::swap(values[a], values[b]);
					const float after = energy(a % size, a / size, values[a]) + energy(b % size, b / size, values[b]);
					if (after > before)
					{
						std::swap(values[a], values[b]);
					}
				}
				for (int y = 0; y < size; ++y)
				{
					for (int x = 0; x < size; ++x)
					{
						// Red is byte 2, green byte 1.
						pixels[(y * size + x) * 4 + 2 - channel] = static_cast<uint8_t>(values[y * size + x] * 255.0f);
					}
				}
			}
		}

		DWORD WINAPI prepare(void*)
		{
			// The game imports it, so it is always there.
			const HMODULE d3dx = LoadLibraryW(L"d3dx9_43.dll");
			const auto compile_shader = d3dx != nullptr
				? reinterpret_cast<CompileShaderFn>(reinterpret_cast<void*>(GetProcAddress(d3dx, "D3DXCompileShader")))
				: nullptr;
			if (compile_shader == nullptr)
			{
				logx::write("reflections: d3dx9_43.dll has no shader compiler; off");
				return 0;
			}
			const char* const names[quality_levels] = { "1", "2", "3" };
			bool ok = compile(compile_shader, "ScreenVertex", "vs_3_0", "1", prepared.vertex) && compile(compile_shader, "BlurPixel", "ps_3_0", "3", prepared.blur)
				&& compile(compile_shader, "DebugPixel", "ps_3_0", "1", prepared.debug);
			for (int i = 0; ok && i < quality_levels; ++i)
			{
				ok = compile(compile_shader, "TracePixel", "ps_3_0", names[i], prepared.trace[i]);
			}
			fill_noise(prepared.noise);
			prepared_ready.store(ok, std::memory_order_release);
			return 0;
		}

		void release_targets()
		{
			scene.destroy();
			surface.destroy();
			release(multisampled_surface);
			traced.destroy();
			history.destroy();
			release(noise);
			release(saved_state);
			release(scene_color);
			width = 0;
			height = 0;
			history_owner = nullptr;
			history_view_count = 0;
		}

		void release_everything()
		{
			release_targets();
			release(vertex_shader);
			for (IDirect3DPixelShader9*& shader : trace_shader)
			{
				release(shader);
			}
			release(blur_shader);
			release(debug_shader);
			release(vertex_declaration);
			for (auto& [original, entry] : shaders)
			{
				release(entry.patched);
				original->Release();
			}
			shaders.clear();
			current_renderer = nullptr;
			in_base_pass = false;
			writing_surfaces = false;
			device = nullptr;
			failed = false;
		}

		// Drops shaders the game itself has let go of.
		void prune_shaders()
		{
			for (auto it = shaders.begin(); it != shaders.end();)
			{
				it->first->AddRef();
				if (it->first->Release() == 1)
				{
					release(it->second.patched);
					it->first->Release();
					it = shaders.erase(it);
				}
				else
				{
					++it;
				}
			}
		}

		const ShaderEntry& find_shader(IDirect3DPixelShader9* original)
		{
			const auto [it, added] = shaders.try_emplace(original);
			ShaderEntry& entry = it->second;
			if (!added)
			{
				return entry;
			}
			original->AddRef();
			UINT size = 0;
			if (FAILED(original->GetFunction(nullptr, &size)) || size < 8)
			{
				return entry;
			}
			std::vector<uint32_t> code(size / 4);
			reflectionpatch::Patched patched;
			if (SUCCEEDED(original->GetFunction(code.data(), &size))
				&& reflectionpatch::patch(code.data(), code.size(), patched) == reflectionpatch::Result::patched)
			{
				if (FAILED(device->CreatePixelShader(reinterpret_cast<const DWORD*>(patched.code.data()), &entry.patched)))
				{
					entry.patched = nullptr;
				}
				entry.sampler = patched.sampler;
				entry.writes_surface = patched.writes_surface;
			}
			return entry;
		}

		bool create_noise()
		{
			// The game's device can be a Direct3D 9Ex one, which has no managed pool.
			if (FAILED(device->CreateTexture(noise_size, noise_size, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &noise, nullptr)))
			{
				return false;
			}
			D3DLOCKED_RECT locked {};
			if (FAILED(noise->LockRect(0, &locked, nullptr, 0)))
			{
				return false;
			}
			for (UINT y = 0; y < noise_size; ++y)
			{
				std::memcpy(static_cast<uint8_t*>(locked.pBits) + y * locked.Pitch, prepared.noise.data() + y * noise_size * 4, noise_size * 4);
			}
			noise->UnlockRect(0);
			return true;
		}

		bool create_shaders()
		{
			if (vertex_shader != nullptr)
			{
				return true;
			}
			const auto words = [](const std::vector<uint32_t>& code) {
				return reinterpret_cast<const DWORD*>(code.data());
			};
			const D3DVERTEXELEMENT9 elements[] = {
				{ 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
				D3DDECL_END(),
			};
			bool ok = SUCCEEDED(device->CreateVertexDeclaration(elements, &vertex_declaration))
				&& SUCCEEDED(device->CreatePixelShader(words(prepared.blur), &blur_shader))
				&& SUCCEEDED(device->CreatePixelShader(words(prepared.debug), &debug_shader));
			for (int i = 0; ok && i < quality_levels; ++i)
			{
				ok = SUCCEEDED(device->CreatePixelShader(words(prepared.trace[i]), &trace_shader[i]));
			}
			return ok && SUCCEEDED(device->CreateVertexShader(words(prepared.vertex), &vertex_shader));
		}

		bool create_targets(const D3DSURFACE_DESC& desc)
		{
			release_targets();
			width = desc.Width;
			height = desc.Height;
			samples = desc.MultiSampleType;
			sample_quality = desc.MultiSampleQuality;
			bool ok = scene.create(device, width, height) && surface.create(device, width, height) && traced.create(device, width, height)
				&& history.create(device, width, height) && create_noise() && SUCCEEDED(device->CreateStateBlock(D3DSBT_ALL, &saved_state));
			if (ok && samples != D3DMULTISAMPLE_NONE)
			{
				ok = SUCCEEDED(device->CreateRenderTarget(width, height, D3DFMT_A16B16G16R16F, samples, sample_quality, FALSE, &multisampled_surface, nullptr));
			}
			if (ok)
			{
				// Views smaller than the target leave the rest as it is here: no reflections.
				device->ColorFill(history.surface, nullptr, 0);
				device->ColorFill(surface.surface, nullptr, 0);
				logx::write("reflections: %ux%u, %d samples", width, height, static_cast<int>(samples));
			}
			return ok;
		}

		bool ready_for(const D3DSURFACE_DESC& desc)
		{
			if (failed)
			{
				return false;
			}
			if (desc.Format != D3DFMT_A16B16G16R16F)
			{
				logx::write("reflections: scene color has format %d instead of 16-bit floating point; off", static_cast<int>(desc.Format));
				failed = true;
				return false;
			}
			if (!create_shaders()
				|| ((desc.Width != width || desc.Height != height || desc.MultiSampleType != samples || desc.MultiSampleQuality != sample_quality)
					&& !create_targets(desc)))
			{
				logx::write("reflections: could not create the Direct3D resources; off");
				release_targets();
				failed = true;
				return false;
			}
			return true;
		}

		ViewRecord record_view(const uint8_t* view)
		{
			ViewRecord record;
			std::memcpy(record.translated_view_projection, view + view_translated_view_projection, sizeof(record.translated_view_projection));
			std::memcpy(record.pre_view_translation, view + view_pre_view_translation, sizeof(record.pre_view_translation));
			std::memcpy(record.position_scale_bias, view + view_position_scale_bias, sizeof(record.position_scale_bias));
			std::memcpy(record.rect, view + view_rect, sizeof(record.rect));
			return record;
		}

		void fill_view_constants(const ViewRecord& now, const ViewRecord* last, float (&out)[reflectionpatch::constant_count][4])
		{
			using namespace reflectionpatch;
			const float numbers[4] = { 0.0f, -1.0f, 0.1f, 0.8f };
			const float fade[4] = { -1.0f / roughness_limit, 1.0f, 0.001f, 1.0f };
			const float start[4] = { 0.0f, 0.0f, 0.0f, 1000.0f };
			std::memcpy(out[constant_numbers], numbers, sizeof(numbers));
			std::memcpy(out[constant_fade], fade, sizeof(fade));
			std::memcpy(out[constant_surface], start, sizeof(start));
			for (int row = 0; row < 4; ++row)
			{
				out[constant_depth][row] = now.translated_view_projection[row][3];
			}
			if (last == nullptr)
			{
				// A negative w puts every point behind the last camera.
				const float nowhere[4] = { 0.0f, 0.0f, 0.0f, -1.0f };
				std::memcpy(out[constant_history_u], nowhere, sizeof(nowhere));
				std::memcpy(out[constant_history_v], nowhere, sizeof(nowhere));
				std::memcpy(out[constant_history_w], nowhere, sizeof(nowhere));
				return;
			}
			// Positions are relative to the camera, which moved between the frames.
			float matrix[4][4];
			std::memcpy(matrix, last->translated_view_projection, sizeof(matrix));
			for (int column = 0; column < 4; ++column)
			{
				for (int row = 0; row < 3; ++row)
				{
					matrix[3][column] += (last->pre_view_translation[row] - now.pre_view_translation[row]) * matrix[row][column];
				}
			}
			const float* scale_bias = last->position_scale_bias;
			for (int row = 0; row < 4; ++row)
			{
				out[constant_history_u][row] = matrix[row][0] * scale_bias[0] + matrix[row][3] * scale_bias[3];
				out[constant_history_v][row] = matrix[row][1] * scale_bias[1] + matrix[row][3] * scale_bias[2];
				out[constant_history_w][row] = matrix[row][3];
			}
		}

		void write_surfaces(bool on)
		{
			if (writing_surfaces != on)
			{
				writing_surfaces = on;
				device->SetRenderState(D3DRS_COLORWRITEENABLE1, on ? 0xF : 0);
			}
		}

		const float (*current_view_constants())[4]
		{
			int32_t index = 0;
			if (view_count > 1)
			{
				D3DVIEWPORT9 viewport {};
				device->GetViewport(&viewport);
				for (int32_t i = 0; i < view_count; ++i)
				{
					if (view_origins[i][0] == static_cast<int32_t>(viewport.X) && view_origins[i][1] == static_cast<int32_t>(viewport.Y))
					{
						index = i;
					}
				}
			}
			return view_constants[index];
		}

		HRESULT STDMETHODCALLTYPE detour_set_pixel_shader(IDirect3DDevice9* self, IDirect3DPixelShader9* shader)
		{
			if (current_renderer == nullptr || self != device)
			{
				return original_set_pixel_shader(self, shader);
			}
			if (shader == nullptr)
			{
				if (in_base_pass)
				{
					write_surfaces(false);
				}
				return original_set_pixel_shader(self, shader);
			}
			const ShaderEntry& entry = find_shader(shader);
			if (in_base_pass)
			{
				write_surfaces(entry.patched != nullptr && entry.writes_surface);
			}
			if (entry.patched == nullptr)
			{
				return original_set_pixel_shader(self, shader);
			}
			// The game sets textures and all their sampler states with every shader that uses
			// them, so nothing here needs to be put back.
			const DWORD sampler = entry.sampler;
			used_samplers |= 1u << sampler;
			device->SetTexture(sampler, history.texture);
			device->SetSamplerState(sampler, D3DSAMP_ADDRESSU, D3DTADDRESS_BORDER);
			device->SetSamplerState(sampler, D3DSAMP_ADDRESSV, D3DTADDRESS_BORDER);
			device->SetSamplerState(sampler, D3DSAMP_BORDERCOLOR, 0);
			device->SetSamplerState(sampler, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
			device->SetSamplerState(sampler, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
			device->SetSamplerState(sampler, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
			device->SetSamplerState(sampler, D3DSAMP_SRGBTEXTURE, FALSE);
			device->SetPixelShaderConstantF(reflectionpatch::first_constant, current_view_constants()[0], reflectionpatch::constant_count);
			return original_set_pixel_shader(self, entry.patched);
		}

		HRESULT STDMETHODCALLTYPE detour_reset(IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* parameters)
		{
			if (self == device)
			{
				release_targets();
			}
			return original_reset(self, parameters);
		}

		template <class Fn>
		bool replace_slot(void** vtable, size_t slot, Fn replacement, Fn& original)
		{
			void* const target = reinterpret_cast<void*>(replacement);
			if (vtable[slot] == target)
			{
				return true;
			}
			DWORD protection = 0;
			if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &protection))
			{
				return false;
			}
			original = reinterpret_cast<Fn>(vtable[slot]);
			vtable[slot] = target;
			VirtualProtect(&vtable[slot], sizeof(void*), protection, &protection);
			return true;
		}

		void stop_patching()
		{
			current_renderer = nullptr;
			for (DWORD sampler = 0; used_samplers != 0; ++sampler, used_samplers >>= 1)
			{
				if ((used_samplers & 1) != 0)
				{
					device->SetTexture(sampler, nullptr);
				}
			}
		}

		// The main view's state object, or null for renderers without reflections: captures,
		// previews and debug views.
		const void* main_view_state(const uint8_t* scene_renderer)
		{
			const int32_t count = read<int32_t>(scene_renderer, renderer_view_count);
			if (count < 1 || count > max_views || read<int32_t>(scene_renderer, renderer_is_capture) != 0
				|| (read<uint64_t>(scene_renderer, renderer_show_flags) & unlit_show_flags) != 0)
			{
				return nullptr;
			}
			const auto* views = read<const uint8_t*>(scene_renderer, renderer_views);
			for (int32_t i = 0; i < count; ++i)
			{
				const uint8_t* view = views + i * view_size;
				if (read<const void*>(view, view_state) == nullptr || read<float>(view, view_origin + 12) <= 0.0f
					|| read<int32_t>(view, view_rect + 8) <= 0 || read<int32_t>(view, view_rect + 12) <= 0)
				{
					return nullptr;
				}
			}
			return read<const void*>(views, view_state);
		}

		void draw(IDirect3DSurface9* target, IDirect3DPixelShader9* shader, const int32_t (&rect)[4])
		{
			device->SetRenderTarget(0, target);
			const D3DVIEWPORT9 viewport { static_cast<DWORD>(rect[0]), static_cast<DWORD>(rect[1]), static_cast<DWORD>(rect[2]), static_cast<DWORD>(rect[3]), 0.0f, 1.0f };
			device->SetViewport(&viewport);
			original_set_pixel_shader(device, shader);
			// One triangle over the whole view, past its edges by more than half a pixel.
			const float vertices[3][4] = { { -1.1f, 1.1f, 0.0f, 1.0f }, { 3.5f, 1.1f, 0.0f, 1.0f }, { -1.1f, -3.5f, 0.0f, 1.0f } };
			device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, vertices, sizeof(vertices[0]));
		}

		void set_pass_state()
		{
			const struct
			{
				D3DRENDERSTATETYPE state;
				DWORD value;
			} states[] = {
				{ D3DRS_ZENABLE, D3DZB_FALSE }, { D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_ALPHABLENDENABLE, FALSE }, { D3DRS_ALPHATESTENABLE, FALSE },
				{ D3DRS_STENCILENABLE, FALSE }, { D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_FILLMODE, D3DFILL_SOLID },
				{ D3DRS_COLORWRITEENABLE, 0xF }, { D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_CLIPPLANEENABLE, 0 },
				// Rays after the first are added.
				{ D3DRS_SEPARATEALPHABLENDENABLE, FALSE }, { D3DRS_BLENDOP, D3DBLENDOP_ADD }, { D3DRS_SRCBLEND, D3DBLEND_ONE }, { D3DRS_DESTBLEND, D3DBLEND_ONE },
			};
			for (const auto& entry : states)
			{
				device->SetRenderState(entry.state, entry.value);
			}
			for (DWORD sampler = 0; sampler < 4; ++sampler)
			{
				const DWORD address = sampler == 2 ? D3DTADDRESS_WRAP : D3DTADDRESS_CLAMP;
				device->SetSamplerState(sampler, D3DSAMP_ADDRESSU, address);
				device->SetSamplerState(sampler, D3DSAMP_ADDRESSV, address);
				device->SetSamplerState(sampler, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
				device->SetSamplerState(sampler, D3DSAMP_MINFILTER, D3DTEXF_POINT);
				device->SetSamplerState(sampler, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
				device->SetSamplerState(sampler, D3DSAMP_SRGBTEXTURE, FALSE);
			}
			device->SetVertexDeclaration(vertex_declaration);
			device->SetVertexShader(vertex_shader);
			device->SetTexture(0, scene.texture);
			device->SetTexture(1, surface.texture);
			device->SetTexture(2, noise);
		}

		void set_pass_constants(const uint8_t* view, const ViewRecord& record)
		{
			float constants[9][4] {};
			const float w = static_cast<float>(width);
			const float h = static_cast<float>(height);
			float projection[4][4];
			float to_view[4][4];
			std::memcpy(projection, view + view_projection, sizeof(projection));
			std::memcpy(to_view, view + view_matrix, sizeof(to_view));
			const float size[4] = { w, h, 1.0f / w, 1.0f / h };
			std::memcpy(constants[0], size, sizeof(size));
			std::memcpy(constants[1], record.position_scale_bias, sizeof(record.position_scale_bias));
			std::memcpy(constants[2], view + view_depth_encoding, sizeof(constants[2]));
			constants[3][0] = projection[0][0] != 0.0f ? 1.0f / projection[0][0] : 1.0f;
			constants[3][1] = projection[1][1] != 0.0f ? 1.0f / projection[1][1] : 1.0f;
			for (int axis = 0; axis < 3; ++axis)
			{
				constants[4][axis] = to_view[2][axis];
				for (int row = 0; row < 3; ++row)
				{
					constants[6 + axis][row] = to_view[row][axis];
				}
			}
			constants[4][3] = config::reflection_height;
			constants[5][0] = (static_cast<float>(record.rect[0]) + 0.5f) / w;
			constants[5][1] = (static_cast<float>(record.rect[1]) + 0.5f) / h;
			constants[5][2] = (static_cast<float>(record.rect[0] + record.rect[2]) - 0.5f) / w;
			constants[5][3] = (static_cast<float>(record.rect[1] + record.rect[3]) - 0.5f) / h;
			device->SetPixelShaderConstantF(0, constants[0], 9);
		}

		void log_settings(int quality, int rays, int steps)
		{
			static int logged[4] {};
			const int now[4] = { quality, rays, steps, static_cast<int>(config::reflection_height) };
			if (std::memcmp(logged, now, sizeof(now)) != 0)
			{
				std::memcpy(logged, now, sizeof(now));
				logx::write("reflections: quality %d, rays %d, steps %d, height %d", now[0], now[1], now[2], now[3]);
			}
		}

		void trace(const uint8_t* scene_renderer)
		{
			if (FAILED(device->StretchRect(scene_color, nullptr, scene.surface, nullptr, D3DTEXF_NONE))
				|| (multisampled_surface != nullptr && FAILED(device->StretchRect(multisampled_surface, nullptr, surface.surface, nullptr, D3DTEXF_NONE))))
			{
				logx::write("reflections: could not copy the frame; off");
				failed = true;
				return;
			}
			IDirect3DSurface9* old_target = nullptr;
			IDirect3DSurface9* old_depth = nullptr;
			saved_state->Capture();
			device->GetRenderTarget(0, &old_target);
			device->GetDepthStencilSurface(&old_depth);
			device->SetDepthStencilSurface(nullptr);
			set_pass_state();
			const int quality = config::reflection_quality;
			// Low does not scatter its rays, so more of them would all be the same.
			const int rays = config::reflection_rays != 0 && quality > 1 ? config::reflection_rays : level_defaults[quality - 1].rays;
			const int steps = config::reflection_steps != 0 ? config::reflection_steps : level_defaults[quality - 1].steps;
			log_settings(quality, rays, steps);
			const auto* views = read<const uint8_t*>(scene_renderer, renderer_views);
			for (int32_t i = 0; i < view_count; ++i)
			{
				const uint8_t* view = views + i * view_size;
				const ViewRecord record = record_view(view);
				set_pass_constants(view, record);
				device->SetTexture(3, nullptr);
				const bool blur = quality == quality_levels;
				for (int ray = 0; ray < rays; ++ray)
				{
					const float settings[4] = { static_cast<float>(config::reflection_debug), static_cast<float>(ray), static_cast<float>(steps), 1.0f / static_cast<float>(rays) };
					device->SetPixelShaderConstantF(9, settings, 1);
					device->SetRenderState(D3DRS_ALPHABLENDENABLE, ray != 0);
					draw(blur ? traced.surface : history.surface, trace_shader[quality - 1], record.rect);
				}
				device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
				if (blur)
				{
					device->SetTexture(3, traced.texture);
					draw(history.surface, blur_shader, record.rect);
				}
				if (config::reflection_debug != 0)
				{
					device->SetTexture(3, history.texture);
					device->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
					draw(scene_color, debug_shader, record.rect);
					device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
				}
				history_views[i] = record;
			}
			device->SetRenderTarget(0, old_target);
			device->SetDepthStencilSurface(old_depth);
			saved_state->Apply();
			release(old_target);
			release(old_depth);
			history_view_count = view_count;
			history_time = GetTickCount64();
		}
	}

	void install()
	{
		if (HANDLE thread = CreateThread(nullptr, 0, &prepare, nullptr, 0, nullptr))
		{
			CloseHandle(thread);
		}
	}

	void before_device_update(uint8_t* rhi)
	{
		// Without viewports the game destroys the device.
		if (device != nullptr && read<int32_t>(rhi, rhi_viewport_count) == 0)
		{
			release_everything();
		}
	}

	void after_device_update(uint8_t* rhi)
	{
		auto* current = read<IDirect3DDevice9*>(rhi, rhi_device);
		if (current == nullptr || current == device)
		{
			return;
		}
		release_everything();
		void** vtable = *reinterpret_cast<void***>(current);
		if (replace_slot(vtable, slot_reset, &detour_reset, original_reset)
			&& replace_slot(vtable, slot_set_pixel_shader, &detour_set_pixel_shader, original_set_pixel_shader))
		{
			device = current;
		}
		else
		{
			logx::write("reflections: could not hook the Direct3D device; off");
		}
	}

	void begin_base_pass(const uint8_t* scene_renderer, uint32_t group)
	{
		if (device == nullptr)
		{
			return;
		}
		if (current_renderer != nullptr)
		{
			stop_patching();
		}
		release(scene_color);
		config::reload_reflections();
		if (group != world_group || config::reflection_quality < 1 || failed || !prepared_ready.load(std::memory_order_acquire))
		{
			return;
		}
		const void* state = main_view_state(scene_renderer);
		if (state == nullptr)
		{
			return;
		}
		view_count = read<int32_t>(scene_renderer, renderer_view_count);
		const auto* views = read<const uint8_t*>(scene_renderer, renderer_views);

		// One history for the largest view, so smaller scenes drawn in the same frame do not
		// replace it.
		int64_t area = 0;
		for (int32_t i = 0; i < view_count; ++i)
		{
			area += static_cast<int64_t>(read<int32_t>(views + i * view_size, view_rect + 8)) * read<int32_t>(views + i * view_size, view_rect + 12);
		}
		const bool fresh = GetTickCount64() - history_time < history_lifetime_ms;
		if (history_owner != nullptr && history_owner != state && fresh && area <= history_owner_area)
		{
			return;
		}
		D3DSURFACE_DESC desc {};
		if (FAILED(device->GetRenderTarget(0, &scene_color)) || FAILED(scene_color->GetDesc(&desc)))
		{
			release(scene_color);
			return;
		}
		// Creating the targets forgets the scene's surface along with them.
		scene_color->AddRef();
		IDirect3DSurface9* const target = scene_color;
		const bool usable = ready_for(desc);
		release(scene_color);
		if (!usable)
		{
			target->Release();
			return;
		}
		scene_color = target;
		const bool has_history = history_owner == state && fresh && history_view_count == view_count;
		history_owner = state;
		history_owner_area = area;
		for (int32_t i = 0; i < view_count; ++i)
		{
			const ViewRecord record = record_view(views + i * view_size);
			view_origins[i][0] = record.rect[0];
			view_origins[i][1] = record.rect[1];
			fill_view_constants(record, has_history ? &history_views[i] : nullptr, view_constants[i]);
		}
		if (frames_until_prune-- == 0)
		{
			frames_until_prune = 1800;
			prune_shaders();
		}
		writing_surfaces = true;
		write_surfaces(false);
		device->SetRenderTarget(1, multisampled_surface != nullptr ? multisampled_surface : surface.surface);
		current_renderer = scene_renderer;
		in_base_pass = true;
	}

	void end_base_pass()
	{
		if (!in_base_pass)
		{
			return;
		}
		in_base_pass = false;
		device->SetRenderTarget(1, nullptr);
		device->SetRenderState(D3DRS_COLORWRITEENABLE1, 0xF);
	}

	void before_translucency(uint32_t group)
	{
		if (current_renderer != nullptr && group == world_group)
		{
			stop_patching();
		}
	}

	void after_translucency(const uint8_t* scene_renderer, uint32_t group)
	{
		if (group != world_group || scene_color == nullptr)
		{
			return;
		}
		trace(scene_renderer);
		release(scene_color);
	}
}
