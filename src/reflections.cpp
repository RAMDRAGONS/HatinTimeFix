#include "reflections.h"

#include "config.h"
#include "game.h"
#include "log.h"
#include "reflectioncapture.h"
#include "reflectionpatch.h"
#include "reflectionshaders.h"
#include "sceneview.h"
#include "screenpass.h"
#include "ue3.h"
#include "vtable.h"

#include <windows.h>

#include <d3d9.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace reflections
{
	namespace
	{
		using namespace sceneview;
		using screenpass::release;
		using screenpass::Target;
		using screenpass::words;

		// IDirect3DDevice9 vtable slots.
		constexpr size_t slot_reset = 16;
		constexpr size_t slot_draw_indexed_primitive = 82;
		constexpr size_t slot_set_pixel_shader = 107;

		constexpr int max_views = 4;
		constexpr D3DFORMAT target_format = D3DFMT_A16B16G16R16F; // the game's scene color too

		// Up to this many steps, building the tiles costs more than skipping with them saves.
		constexpr int max_steps_without_tiles = 64;

		struct Prepared // on a background thread
		{
			std::vector<uint32_t> vertex;
			std::vector<uint32_t> normal;
			std::vector<uint32_t> smooth;
			std::vector<uint32_t> current_scene[2]; // from the depth buffer, from the surfaces
			std::vector<uint32_t> first_tile;
			std::vector<uint32_t> next_tile;
		};

		// What a view looked like when its surfaces were recorded or its reflections were traced.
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
			IDirect3DPixelShader9* surface = nullptr; // draws only the surface, once it was needed
			bool surface_is_normal = false; // as the game stores it
			uint32_t sampler = 0;
			bool writes_surface = false;
			bool from_same_pixel = false; // the rays have to be this frame's
			bool is_march = false;
			int32_t tile_sampler = -1;
			bool scatters = false;
			reflectionpatch::Tuning tuning; // of a ray march
		};

		Prepared prepared;
		std::atomic<bool> prepared_ready { false };

		using ResetFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
		using DrawIndexedPrimitiveFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
		using SetPixelShaderFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DPixelShader9*);
		vtable::Hook<ResetFn> reset_hook;
		vtable::Hook<DrawIndexedPrimitiveFn> draw_indexed_primitive_hook;
		vtable::Hook<SetPixelShaderFn> set_pixel_shader_hook;

		IDirect3DDevice9* device = nullptr;
		bool failed = false; // the device cannot do this; not retried until it is recreated

		// Size dependent, in video memory: released before every Reset.
		UINT width = 0;
		UINT height = 0;
		D3DMULTISAMPLE_TYPE samples = D3DMULTISAMPLE_NONE;
		DWORD sample_quality = 0;
		Target surface; // reflective surfaces of the last base pass
		IDirect3DSurface9* multisampled_surface = nullptr;

		UINT scene_width = 0; // that the tiles were made for
		UINT scene_height = 0;
		Target tiles; // greatest 1 / depth, a mip level per tile size
		Target scratch_tiles[reflectionpatch::tile_levels]; // the first is unused
		Target scratch_color;
		Target last_color; // of the world, without what is drawn over it
		IDirect3DSurface9* scene_target = nullptr; // while the world draws

		screenpass::Painter painter;
		bool has_saved_state = false;
		IDirect3DPixelShader9* normal_shader = nullptr;
		IDirect3DPixelShader9* smooth_shader = nullptr;
		IDirect3DPixelShader9* current_scene_shader[2] {};
		IDirect3DPixelShader9* first_tile_shader = nullptr;
		IDirect3DPixelShader9* next_tile_shader = nullptr;

		// Holds a reference to every key, so an address is never reused for another shader.
		std::unordered_map<IDirect3DPixelShader9*, ShaderEntry> materials;
		std::unordered_map<IDirect3DPixelShader9*, ShaderEntry> marches;
		uint32_t used_samplers = 0;
		uint32_t frames_until_prune = 0;

		bool patching = false; // while the world's base pass and lights draw
		bool in_base_pass = false; // with a target for the surfaces
		bool drawing_surfaces = false; // the extra base pass that only fills the surface target
		bool drawing_normals = false;  // right into the game's target for them
		bool writing_surfaces = false; // the current shader does
		bool surface_is_stored = false; // the surface target has what the record says
		IDirect3DPixelShader9* drawn_shader = nullptr; // the game's, in the extra base pass; borrowed
		IDirect3DTexture9* histories[max_views] {}; // the game's reflections; borrowed
		bool history_is_current[max_views] {};
		int32_t view_count = 0;
		int32_t view_origins[max_views][2] {};
		float view_constants[max_views][reflectionpatch::constant_count][4] {};

		// A frame that something was kept of.
		struct FrameRecord
		{
			const void* owner = nullptr; // view state of the first view
			int64_t area = 0;
			ULONGLONG time = 0;
			int32_t count = 0;
			ViewRecord views[max_views] {};
		};
		FrameRecord surfaces; // that the surface target was drawn in
		FrameRecord colors;   // that last_color is from

		uint8_t* marching = nullptr; // scene renderer whose rays the game traces
		bool march_is_early = false; // before the base pass has drawn this frame's surfaces
		const uint8_t* drawn_renderer = nullptr; // whose surfaces an extra pass has already drawn
		bool has_tiles = false; // of the scene the game traces rays in
		bool tracing = false; // the reflective surfaces are drawn, only the passes over them are left
		bool scattered = false; // the rays traced so far
		bool game_surfaces = false; // the game has drawn reflective surfaces of its own
		bool found_surfaces = false; // there is anything reflective at all
		float game_height = 0.0f;

		// Records older than this were left by another scene.
		constexpr ULONGLONG record_lifetime_ms = 250;

		DWORD WINAPI prepare(void*)
		{
			const bool ok = screenpass::compile_vertex("reflections", prepared.vertex)
				&& screenpass::compile("reflections", reflectionshaders::source, "NormalPixel", "ps_3_0", {}, prepared.normal)
				&& screenpass::compile("reflections", reflectionshaders::source, "SmoothPixel", "ps_3_0", {}, prepared.smooth)
				&& screenpass::compile("reflections", reflectionshaders::source, "CurrentScenePixel", "ps_3_0", { { "SURFACE_DEPTH", "0" } }, prepared.current_scene[0])
				&& screenpass::compile("reflections", reflectionshaders::source, "CurrentScenePixel", "ps_3_0", { { "SURFACE_DEPTH", "1" } }, prepared.current_scene[1])
				&& screenpass::compile("reflections", reflectionshaders::source, "FirstTilePixel", "ps_3_0", {}, prepared.first_tile)
				&& screenpass::compile("reflections", reflectionshaders::source, "NextTilePixel", "ps_3_0", {}, prepared.next_tile);
			prepared_ready.store(ok, std::memory_order_release);
			return 0;
		}

		void release_targets()
		{
			surface.destroy();
			release(multisampled_surface);
			width = 0;
			height = 0;
			surfaces.owner = nullptr;
			drawn_renderer = nullptr;
		}

		void release_tiles()
		{
			tiles.destroy();
			for (Target& target : scratch_tiles)
			{
				target.destroy();
			}
			scene_width = 0;
			scene_height = 0;
		}

		void release_video_memory()
		{
			reflectioncapture::release_video_memory();
			release_targets();
			release_tiles();
			scratch_color.destroy();
			last_color.destroy();
			release(scene_target);
			colors.owner = nullptr;
			painter.destroy_saved_state();
			has_saved_state = false;
		}

		void release_shaders(std::unordered_map<IDirect3DPixelShader9*, ShaderEntry>& shaders)
		{
			for (auto& [original, entry] : shaders)
			{
				release(entry.patched);
				release(entry.surface);
				original->Release();
			}
			shaders.clear();
		}

		void release_everything()
		{
			release_video_memory();
			painter.destroy();
			release(normal_shader);
			release(smooth_shader);
			release(current_scene_shader[0]);
			release(current_scene_shader[1]);
			release(first_tile_shader);
			release(next_tile_shader);
			release_shaders(materials);
			release_shaders(marches);
			patching = false;
			in_base_pass = false;
			drawing_surfaces = false;
			writing_surfaces = false;
			marching = nullptr;
			tracing = false;
			device = nullptr;
			failed = false;
		}

		// Drops shaders the game itself has let go of.
		void prune_shaders()
		{
			for (auto it = materials.begin(); it != materials.end();)
			{
				it->first->AddRef();
				if (it->first->Release() == 1)
				{
					release(it->second.patched);
					release(it->second.surface);
					it->first->Release();
					it = materials.erase(it);
				}
				else
				{
					++it;
				}
			}
		}

		std::vector<uint32_t> read_code(IDirect3DPixelShader9* shader)
		{
			UINT size = 0;
			if (FAILED(shader->GetFunction(nullptr, &size)) || size < 8)
			{
				return {};
			}
			std::vector<uint32_t> code(size / 4);
			if (FAILED(shader->GetFunction(code.data(), &size)))
			{
				return {};
			}
			return code;
		}

		IDirect3DPixelShader9* create_shader(const std::vector<uint32_t>& code)
		{
			IDirect3DPixelShader9* shader = nullptr;
			return !code.empty() && SUCCEEDED(device->CreatePixelShader(words(code), &shader)) ? shader : nullptr;
		}

		const ShaderEntry& find_material(IDirect3DPixelShader9* original)
		{
			const auto [it, added] = materials.try_emplace(original);
			ShaderEntry& entry = it->second;
			if (!added)
			{
				return entry;
			}
			original->AddRef();
			const std::vector<uint32_t> code = read_code(original);
			reflectionpatch::Patched patched;
			if (reflectionpatch::patch(code.data(), code.size(), patched) == reflectionpatch::Result::patched)
			{
				entry.patched = create_shader(patched.code);
				entry.sampler = patched.sampler;
				entry.writes_surface = patched.writes_surface;
				entry.from_same_pixel = patched.from_same_pixel;
			}
			return entry;
		}

		// Null for materials that do not reflect.
		IDirect3DPixelShader9* find_surface(IDirect3DPixelShader9* original)
		{
			find_material(original);
			ShaderEntry& entry = materials.find(original)->second;
			if (entry.writes_surface && (entry.surface == nullptr || entry.surface_is_normal != drawing_normals))
			{
				release(entry.surface);
				entry.surface_is_normal = drawing_normals;
				const std::vector<uint32_t> code = read_code(original);
				reflectionpatch::Patched patched;
				if (reflectionpatch::patch(code.data(), code.size(), patched) == reflectionpatch::Result::patched)
				{
					entry.surface = create_shader(drawing_normals ? patched.normal_code : patched.surface_code);
				}
				// Not tried again if that failed.
				entry.writes_surface = entry.surface != nullptr;
			}
			return entry.surface;
		}

		void bind_tiles(DWORD sampler)
		{
			used_samplers |= 1u << sampler;
			device->SetTexture(sampler, tiles.texture);
			device->SetSamplerState(sampler, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
			device->SetSamplerState(sampler, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
			device->SetSamplerState(sampler, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
			device->SetSamplerState(sampler, D3DSAMP_MINFILTER, D3DTEXF_POINT);
			device->SetSamplerState(sampler, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
			device->SetSamplerState(sampler, D3DSAMP_MIPMAPLODBIAS, 0);
			device->SetSamplerState(sampler, D3DSAMP_MAXMIPLEVEL, 0);
			device->SetSamplerState(sampler, D3DSAMP_SRGBTEXTURE, FALSE);
			D3DSURFACE_DESC desc {};
			tiles.surface->GetDesc(&desc);
			const float w = static_cast<float>(scene_width);
			const float h = static_cast<float>(scene_height);
			const float constants[4] = { w / static_cast<float>(desc.Width << reflectionpatch::first_tile_level),
				h / static_cast<float>(desc.Height << reflectionpatch::first_tile_level), 1.0f / w, 1.0f / h };
			device->SetPixelShaderConstantF(reflectionpatch::march_tiles, constants, 1);
		}

		// The game's ray march with the current settings, or the shader itself if it is another one.
		IDirect3DPixelShader9* find_march(IDirect3DPixelShader9* original)
		{
			const reflectionpatch::Tuning tuning { static_cast<uint32_t>(config::reflection_steps), config::reflection_rays == 1,
				config::reflections_skip_unneeded, has_tiles, config::reflections_vary_steps, config::reflections_pass_behind, config::reflections_sharp_contacts };
			const auto [it, added] = marches.try_emplace(original);
			ShaderEntry& entry = it->second;
			std::vector<uint32_t> code;
			if (added)
			{
				original->AddRef();
				code = read_code(original);
				entry.is_march = reflectionpatch::is_march(code.data(), code.size());
			}
			if (entry.is_march && !(entry.tuning == tuning))
			{
				if (code.empty())
				{
					code = read_code(original);
				}
				release(entry.patched);
				entry.tuning = tuning;
				// The changes to the steps need more of the shader to look as expected, and make
				// it longer than Direct3D 9 guarantees to run.
				reflectionpatch::Tuning simpler = tuning;
				simpler.skip_empty = false;
				simpler.vary_steps = false;
				simpler.pass_behind = false;
				simpler.sharp_contacts = false;
				for (const reflectionpatch::Tuning& attempt : { tuning, simpler })
				{
					reflectionpatch::March tuned;
					if (reflectionpatch::tune_march(code.data(), code.size(), attempt, tuned))
					{
						entry.patched = create_shader(tuned.code);
						entry.tile_sampler = tuned.tile_sampler;
						entry.scatters = tuned.scatters;
					}
					if (entry.patched != nullptr)
					{
						logx::write("reflections: adjusted the ray march, steps %d, rays %d, skip unneeded work %d, skip empty space %d, vary steps %d, pass behind %d, sharp contacts %d",
							config::reflection_steps, config::reflection_rays, attempt.skip_unneeded ? 1 : 0, attempt.skip_empty ? 1 : 0, attempt.vary_steps ? 1 : 0, attempt.pass_behind ? 1 : 0, attempt.sharp_contacts ? 1 : 0);
						break;
					}
				}
				if (entry.patched == nullptr)
				{
					logx::write("reflections: ray march not as expected, left alone");
				}
			}
			if (entry.patched == nullptr)
			{
				return original;
			}
			scattered = scattered || entry.scatters;
			if (entry.tile_sampler >= 0)
			{
				bind_tiles(static_cast<DWORD>(entry.tile_sampler));
			}
			return entry.patched;
		}

		bool create_targets(const D3DSURFACE_DESC& desc)
		{
			release_targets();
			width = desc.Width;
			height = desc.Height;
			samples = desc.MultiSampleType;
			sample_quality = desc.MultiSampleQuality;
			bool ok = surface.create(device, width, height, target_format);
			if (ok && samples != D3DMULTISAMPLE_NONE)
			{
				ok = SUCCEEDED(device->CreateRenderTarget(width, height, target_format, samples, sample_quality, FALSE, &multisampled_surface, nullptr));
			}
			if (ok)
			{
				device->ColorFill(surface.surface, nullptr, 0);
				logx::write("reflections: %ux%u, %d samples", width, height, static_cast<int>(samples));
			}
			return ok;
		}

		bool ready_to_paint()
		{
			if (!prepared_ready.load(std::memory_order_acquire))
			{
				return false;
			}
			if (next_tile_shader == nullptr)
			{
				if (!painter.create(device, prepared.vertex))
				{
					failed = true;
					return false;
				}
				normal_shader = create_shader(prepared.normal);
				smooth_shader = create_shader(prepared.smooth);
				current_scene_shader[0] = create_shader(prepared.current_scene[0]);
				current_scene_shader[1] = create_shader(prepared.current_scene[1]);
				first_tile_shader = create_shader(prepared.first_tile);
				next_tile_shader = create_shader(prepared.next_tile);
			}
			has_saved_state = has_saved_state || painter.create_saved_state();
			failed = !has_saved_state || normal_shader == nullptr || smooth_shader == nullptr || current_scene_shader[0] == nullptr || current_scene_shader[1] == nullptr
				|| first_tile_shader == nullptr || next_tile_shader == nullptr;
			return !failed;
		}

		bool ready_for(const D3DSURFACE_DESC& desc)
		{
			if (desc.Format != target_format)
			{
				logx::write("reflections: scene color has format %d instead of 16-bit floating point; only on the game's materials", static_cast<int>(desc.Format));
				failed = true;
				return false;
			}
			if (!ready_to_paint()
				|| ((desc.Width != width || desc.Height != height || desc.MultiSampleType != samples || desc.MultiSampleQuality != sample_quality)
					&& !create_targets(desc)))
			{
				logx::write("reflections: could not create the Direct3D resources; only on the game's materials");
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

		// Rows that take a position relative to the camera now to texture coordinates * w and w of
		// another frame.
		void fill_reprojection(const float (&pre_view_translation)[3], const ViewRecord& other, float (&u)[4], float (&v)[4], float (&w)[4])
		{
			float matrix[4][4];
			std::memcpy(matrix, other.translated_view_projection, sizeof(matrix));
			for (int column = 0; column < 4; ++column)
			{
				for (int row = 0; row < 3; ++row)
				{
					matrix[3][column] += (other.pre_view_translation[row] - pre_view_translation[row]) * other.translated_view_projection[row][column];
				}
			}
			const float* scale_bias = other.position_scale_bias;
			for (int row = 0; row < 4; ++row)
			{
				u[row] = matrix[row][0] * scale_bias[0] + matrix[row][3] * scale_bias[3];
				v[row] = matrix[row][1] * scale_bias[1] + matrix[row][3] * scale_bias[2];
				w[row] = matrix[row][3];
			}
		}

		// The game's reflections of a view, if it has traced any.
		IDirect3DTexture9* find_history(const uint8_t* view, ViewRecord& traced)
		{
			const auto* state = read<const uint8_t*>(view, view_state);
			if (read<int32_t>(state, state_reflections_valid) == 0)
			{
				return nullptr;
			}
			traced = record_view(view);
			std::memcpy(traced.translated_view_projection, state + state_reflections_view_projection, sizeof(traced.translated_view_projection));
			std::memcpy(traced.pre_view_translation, state + state_reflections_pre_view_translation, sizeof(traced.pre_view_translation));
			return ue3::d3d9_texture(read<const uint8_t*>(state, state_reflections));
		}

		void fill_view_constants(const ViewRecord& now, const ViewRecord* traced, float (&out)[reflectionpatch::constant_count][4])
		{
			using namespace reflectionpatch;
			const float numbers[4] = { 0.0f, -1.0f, 0.1f, 0.8f };
			const float fade[4] = { -1.0f / roughness_limit, 1.0f, 0.001f, 1.0f };
			const float start[4] = { 0.0f, 0.0f, 0.0f, 1000.0f };
			const float w = static_cast<float>(width);
			const float h = static_cast<float>(height);
			const float screen[4] = { 1.0f / w, 1.0f / h, 0.5f / w, 0.5f / h };
			std::memcpy(out[constant_numbers], numbers, sizeof(numbers));
			std::memcpy(out[constant_fade], fade, sizeof(fade));
			std::memcpy(out[constant_surface], start, sizeof(start));
			std::memcpy(out[constant_screen], screen, sizeof(screen));
			for (int row = 0; row < 4; ++row)
			{
				out[constant_depth][row] = now.translated_view_projection[row][3];
			}
			if (traced != nullptr)
			{
				fill_reprojection(now.pre_view_translation, *traced, out[constant_history_u], out[constant_history_v], out[constant_history_w]);
				return;
			}
			// A negative w puts every point behind the camera.
			const float nowhere[4] = { 0.0f, 0.0f, 0.0f, -1.0f };
			std::memcpy(out[constant_history_u], nowhere, sizeof(nowhere));
			std::memcpy(out[constant_history_v], nowhere, sizeof(nowhere));
			std::memcpy(out[constant_history_w], nowhere, sizeof(nowhere));
		}

		void write_surfaces(bool on)
		{
			if (writing_surfaces != on)
			{
				writing_surfaces = on;
				device->SetRenderState(drawing_surfaces ? D3DRS_COLORWRITEENABLE : D3DRS_COLORWRITEENABLE1, on ? 0xF : 0);
			}
		}

		int32_t current_view()
		{
			if (view_count > 1)
			{
				D3DVIEWPORT9 viewport {};
				device->GetViewport(&viewport);
				for (int32_t i = 0; i < view_count; ++i)
				{
					if (view_origins[i][0] == static_cast<int32_t>(viewport.X) && view_origins[i][1] == static_cast<int32_t>(viewport.Y))
					{
						return i;
					}
				}
			}
			return 0;
		}

		HRESULT STDMETHODCALLTYPE detour_set_pixel_shader(IDirect3DDevice9* self, IDirect3DPixelShader9* shader)
		{
			if (self != device || (!patching && !tracing && !drawing_surfaces))
			{
				return set_pixel_shader_hook.original(self, shader);
			}
			if (drawing_surfaces)
			{
				IDirect3DPixelShader9* const surface_shader = shader != nullptr ? find_surface(shader) : nullptr;
				const bool writes = surface_shader != nullptr;
				write_surfaces(writes);
				drawn_shader = shader;
				if (writes)
				{
					device->SetPixelShaderConstantF(reflectionpatch::first_constant, view_constants[current_view()][0], reflectionpatch::constant_count);
				}
				return set_pixel_shader_hook.original(self, writes ? surface_shader : shader);
			}
			if (tracing)
			{
				return set_pixel_shader_hook.original(self, shader != nullptr ? find_march(shader) : nullptr);
			}
			if (shader == nullptr)
			{
				if (in_base_pass)
				{
					write_surfaces(false);
				}
				return set_pixel_shader_hook.original(self, shader);
			}
			const ShaderEntry& entry = find_material(shader);
			const int32_t view = current_view();
			const bool reflects = entry.patched != nullptr && (!entry.from_same_pixel || history_is_current[view]);
			if (in_base_pass)
			{
				write_surfaces(reflects && entry.writes_surface && !entry.from_same_pixel);
			}
			if (!reflects)
			{
				return set_pixel_shader_hook.original(self, shader);
			}
			// The game sets textures and all their sampler states with every shader that uses
			// them, so nothing here needs to be put back.
			const DWORD sampler = entry.sampler;
			used_samplers |= 1u << sampler;
			device->SetTexture(sampler, histories[view]);
			device->SetSamplerState(sampler, D3DSAMP_ADDRESSU, D3DTADDRESS_BORDER);
			device->SetSamplerState(sampler, D3DSAMP_ADDRESSV, D3DTADDRESS_BORDER);
			device->SetSamplerState(sampler, D3DSAMP_BORDERCOLOR, 0);
			device->SetSamplerState(sampler, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
			device->SetSamplerState(sampler, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
			device->SetSamplerState(sampler, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
			device->SetSamplerState(sampler, D3DSAMP_SRGBTEXTURE, FALSE);
			device->SetPixelShaderConstantF(reflectionpatch::first_constant, view_constants[view][0], reflectionpatch::constant_count);
			return set_pixel_shader_hook.original(self, entry.patched);
		}

		HRESULT STDMETHODCALLTYPE detour_draw_indexed_primitive(IDirect3DDevice9* self, D3DPRIMITIVETYPE type, INT base_vertex, UINT min_vertex, UINT vertices,
			UINT start_index, UINT primitives)
		{
			const auto draw = [&] { return draw_indexed_primitive_hook.original(self, type, base_vertex, min_vertex, vertices, start_index, primitives); };
			if (self != device || (!drawing_surfaces && !in_base_pass))
			{
				game_surfaces = game_surfaces || (self == device && marching != nullptr && !tracing);
				return draw();
			}
			if (drawing_surfaces && reflectioncapture::active())
			{
				reflectioncapture::add_draw(primitives, drawn_shader, writing_surfaces);
			}
			if (!writing_surfaces)
			{
				return drawing_surfaces ? D3D_OK : draw();
			}
			// What is blended over a surface, such as a decal, cannot be mixed into its record.
			DWORD blending = FALSE;
			device->GetRenderState(D3DRS_ALPHABLENDENABLE, &blending);
			if (blending == FALSE)
			{
				found_surfaces = found_surfaces || drawing_surfaces;
				return draw();
			}
			if (drawing_surfaces)
			{
				return D3D_OK;
			}
			write_surfaces(false);
			const HRESULT result = draw();
			write_surfaces(true);
			return result;
		}

		HRESULT STDMETHODCALLTYPE detour_reset(IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* parameters)
		{
			if (self == device)
			{
				release_video_memory();
			}
			return reset_hook.original(self, parameters);
		}

		void unbind_textures()
		{
			for (DWORD sampler = 0; used_samplers != 0; ++sampler, used_samplers >>= 1)
			{
				if ((used_samplers & 1) != 0)
				{
					device->SetTexture(sampler, nullptr);
				}
			}
		}

		void stop_patching()
		{
			patching = false;
			unbind_textures();
		}

		const uint8_t* get_view(const uint8_t* scene_renderer, int32_t index)
		{
			return read<const uint8_t*>(scene_renderer, renderer_views) + index * game::sym.view_size;
		}

		// The main view's state object, or null for renderers the game traces no rays for: captures,
		// previews and debug views.
		const void* main_view_state(const uint8_t* scene_renderer)
		{
			const int32_t count = read<int32_t>(scene_renderer, renderer_view_count);
			if (count < 1 || count > max_views || read<int32_t>(scene_renderer, renderer_is_capture) != 0
				|| (read<uint64_t>(scene_renderer, renderer_show_flags) & unlit_show_flags) != 0)
			{
				return nullptr;
			}
			for (int32_t i = 0; i < count; ++i)
			{
				const uint8_t* view = get_view(scene_renderer, i);
				if (read<const void*>(view, view_state) == nullptr || read<float>(view, view_origin + 12) <= 0.0f
					|| read<int32_t>(view, view_rect + 8) <= 0 || read<int32_t>(view, view_rect + 12) <= 0)
				{
					return nullptr;
				}
			}
			return read<const void*>(get_view(scene_renderer, 0), view_state);
		}

		int64_t view_area(const uint8_t* scene_renderer)
		{
			int64_t area = 0;
			for (int32_t i = 0; i < read<int32_t>(scene_renderer, renderer_view_count); ++i)
			{
				const uint8_t* view = get_view(scene_renderer, i);
				area += static_cast<int64_t>(read<int32_t>(view, view_rect + 8)) * read<int32_t>(view, view_rect + 12);
			}
			return area;
		}

		// There is one record for the largest view, so smaller scenes drawn in the same frame do
		// not replace it.
		bool may_replace(const FrameRecord& record, const uint8_t* scene_renderer)
		{
			return record.owner == nullptr || record.owner == main_view_state(scene_renderer) || GetTickCount64() - record.time >= record_lifetime_ms
				|| view_area(scene_renderer) > record.area;
		}

		void fill_record(FrameRecord& record, const uint8_t* scene_renderer)
		{
			record.owner = main_view_state(scene_renderer);
			record.area = view_area(scene_renderer);
			record.time = GetTickCount64();
			record.count = read<int32_t>(scene_renderer, renderer_view_count);
			for (int32_t i = 0; i < record.count; ++i)
			{
				record.views[i] = record_view(get_view(scene_renderer, i));
			}
		}

		bool is_last_frame_of(const FrameRecord& record, const uint8_t* scene_renderer)
		{
			return record.owner != nullptr && record.owner == main_view_state(scene_renderer)
				&& record.count == read<int32_t>(scene_renderer, renderer_view_count) && GetTickCount64() - record.time < record_lifetime_ms;
		}

		// For the shaders that find what a pixel shows in a recorded frame.
		void set_reprojection_constants(const uint8_t* view, const ViewRecord& now, const ViewRecord& recorded, const D3DSURFACE_DESC& size_of)
		{
			float constants[14][4] {};
			const float w = static_cast<float>(size_of.Width);
			const float h = static_cast<float>(size_of.Height);
			const float size[4] = { w, h, 1.0f / w, 1.0f / h };
			std::memcpy(constants[0], size, sizeof(size));
			std::memcpy(constants[1], now.position_scale_bias, sizeof(now.position_scale_bias));
			std::memcpy(constants[2], view + view_depth_encoding, sizeof(constants[2]));
			constants[3][0] = inverse_projection_scale(view, 0);
			constants[3][1] = inverse_projection_scale(view, 1);

			// The camera only rotates between view space and the world around it.
			float to_view[4][4];
			std::memcpy(to_view, view + view_matrix, sizeof(to_view));
			float reprojection[3][4];
			fill_reprojection(now.pre_view_translation, recorded, reprojection[0], reprojection[1], reprojection[2]);
			for (int axis = 0; axis < 3; ++axis)
			{
				for (int component = 0; component < 3; ++component)
				{
					for (int row = 0; row < 3; ++row)
					{
						constants[4 + axis][component] += to_view[row][component] * reprojection[axis][row];
					}
					constants[7 + axis][component] = to_view[axis][component];
					constants[10 + axis][component] = to_view[component][axis];
				}
				constants[4 + axis][3] = reprojection[axis][3];
				constants[7 + axis][3] = recorded.pre_view_translation[axis] - now.pre_view_translation[axis];
			}
			constants[13][0] = static_cast<float>(recorded.rect[0]) / w;
			constants[13][1] = static_cast<float>(recorded.rect[1]) / h;
			constants[13][2] = static_cast<float>(recorded.rect[0] + recorded.rect[2]) / w;
			constants[13][3] = static_cast<float>(recorded.rect[1] + recorded.rect[3]) / h;
			device->SetPixelShaderConstantF(0, constants[0], 14);
		}

		// For the shaders that draw normals. The other constants stay as they are.
		void fill_normal_constants(const uint8_t* view, const ViewRecord& now, const D3DSURFACE_DESC& target, float (&out)[reflectionpatch::constant_count][4])
		{
			using namespace reflectionpatch;
			const float* const scale_bias = now.position_scale_bias;
			const float scale_x = inverse_projection_scale(view, 0) / scale_bias[0];
			const float scale_y = inverse_projection_scale(view, 1) / scale_bias[1];
			const float w = static_cast<float>(target.Width);
			const float h = static_cast<float>(target.Height);
			const float pixel[4] = { scale_x / w, scale_y / h, (0.5f / w - scale_bias[3]) * scale_x, (0.5f / h - scale_bias[2]) * scale_y };
			std::memcpy(out[constant_view_pixel], pixel, sizeof(pixel));
			float to_view[4][4];
			std::memcpy(to_view, view + view_matrix, sizeof(to_view));
			for (int component = 0; component < 3; ++component)
			{
				out[constant_view_x][component] = to_view[component][0];
				out[constant_view_y][component] = to_view[component][1];
				out[constant_view_z][component] = to_view[component][2];
			}
			out[constant_view_x][3] = 0.5f;
			out[constant_view_y][3] = 0.0f;
			out[constant_view_z][3] = -1e-5f;
		}

		// The views whose surfaces are about to be drawn.
		void record_views(const uint8_t* scene_renderer)
		{
			fill_record(surfaces, scene_renderer);
			view_count = surfaces.count;
			for (int32_t i = 0; i < view_count; ++i)
			{
				const uint8_t* view = get_view(scene_renderer, i);
				const ViewRecord& now = surfaces.views[i];
				view_origins[i][0] = now.rect[0];
				view_origins[i][1] = now.rect[1];
				ViewRecord traced;
				histories[i] = find_history(view, traced);
				history_is_current[i] = histories[i] != nullptr
					&& std::memcmp(traced.translated_view_projection, now.translated_view_projection, sizeof(now.translated_view_projection)) == 0
					&& std::memcmp(traced.pre_view_translation, now.pre_view_translation, sizeof(now.pre_view_translation)) == 0;
				fill_view_constants(now, histories[i] != nullptr ? &traced : nullptr, view_constants[i]);
			}
		}

		// Leaves the surface target bound.
		void clear_surfaces()
		{
			device->SetRenderTarget(0, multisampled_surface != nullptr ? multisampled_surface : surface.surface);
			DWORD scissor = FALSE;
			device->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor);
			device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
			device->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
			device->SetRenderState(D3DRS_SCISSORTESTENABLE, scissor);
		}

		bool resolve_surfaces()
		{
			if (multisampled_surface != nullptr && FAILED(device->StretchRect(multisampled_surface, nullptr, surface.surface, nullptr, D3DTEXF_NONE)))
			{
				logx::write("reflections: could not resolve the multisampled surfaces; only on the game's materials");
				failed = true;
				return false;
			}
			return true;
		}

		bool create_tiles(const D3DSURFACE_DESC& scene)
		{
			using namespace reflectionpatch;
			release_tiles();
			scene_width = scene.Width;
			scene_height = scene.Height;
			// Sizes that halve evenly down to the last level.
			constexpr UINT largest = 1u << (first_tile_level + tile_levels - 1);
			const UINT tiles_wide = (scene.Width + largest - 1) / largest << (tile_levels - 1);
			const UINT tiles_high = (scene.Height + largest - 1) / largest << (tile_levels - 1);
			bool ok = tiles.create(device, tiles_wide, tiles_high, D3DFMT_R32F, tile_levels);
			for (UINT level = 1; ok && level < tile_levels; ++level)
			{
				ok = scratch_tiles[level].create(device, tiles_wide >> level, tiles_high >> level, D3DFMT_R32F);
			}
			return ok;
		}

		bool build_tiles(IDirect3DTexture9* scene)
		{
			using namespace reflectionpatch;
			D3DSURFACE_DESC desc {};
			if (scene == nullptr || FAILED(scene->GetLevelDesc(0, &desc)) || !ready_to_paint())
			{
				return false;
			}
			if ((desc.Width != scene_width || desc.Height != scene_height) && !create_tiles(desc))
			{
				logx::write("reflections: could not create the depth tiles, so empty space is not skipped");
			}
			if (scratch_tiles[tile_levels - 1].surface == nullptr)
			{
				return false;
			}
			painter.begin();
			float constants[3][4] {};
			std::memcpy(constants[2], get_view(marching, 0) + view_depth_encoding, sizeof(constants[2]));
			UINT source_width = desc.Width;
			UINT source_height = desc.Height;
			tiles.surface->GetDesc(&desc);
			for (UINT level = 0; level < tile_levels; ++level)
			{
				constants[0][2] = 1.0f / static_cast<float>(source_width);
				constants[0][3] = 1.0f / static_cast<float>(source_height);
				source_width = desc.Width >> level;
				source_height = desc.Height >> level;
				device->SetPixelShaderConstantF(0, constants[0], 3);
				device->SetTexture(0, level == 0 ? scene : level == 1 ? tiles.texture : scratch_tiles[level - 1].texture);
				set_pixel_shader_hook.original(device, level == 0 ? first_tile_shader : next_tile_shader);
				painter.draw(level == 0 ? tiles.surface : scratch_tiles[level].surface, { 0, 0, static_cast<int32_t>(source_width), static_cast<int32_t>(source_height) });
				if (level != 0)
				{
					tiles.copy_level(device, level, scratch_tiles[level].surface);
				}
			}
			painter.end();
			return true;
		}

		bool has_size(IDirect3DTexture9* texture, UINT wanted_width, UINT wanted_height)
		{
			D3DSURFACE_DESC desc {};
			return texture != nullptr && SUCCEEDED(texture->GetLevelDesc(0, &desc)) && desc.Width == wanted_width && desc.Height == wanted_height;
		}

		bool fit_target(Target& target, const D3DSURFACE_DESC& desc)
		{
			if (has_size(target.texture, desc.Width, desc.Height))
			{
				return true;
			}
			target.destroy();
			if (!target.create(device, desc.Width, desc.Height, target_format))
			{
				target.destroy();
				return false;
			}
			return true;
		}

		// The bound depth buffer, or null when shaders cannot read it.
		IDirect3DTexture9* depth_buffer_texture(const D3DSURFACE_DESC& scene)
		{
			IDirect3DSurface9* depth = nullptr;
			IDirect3DTexture9* texture = nullptr;
			D3DSURFACE_DESC desc {};
			if (FAILED(device->GetDepthStencilSurface(&depth)))
			{
				return nullptr;
			}
			if (SUCCEEDED(depth->GetDesc(&desc)) && desc.Format == screenpass::depth_texture_format && desc.Width == scene.Width && desc.Height == scene.Height)
			{
				depth->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&texture));
			}
			depth->Release();
			return texture;
		}

		// Before the base pass, scene color still has the depth and the colors of whatever was drawn
		// last, but the game traces its rays with this frame's camera.
		void update_scene(IDirect3DTexture9* scene, bool surfaces_are_current)
		{
			D3DSURFACE_DESC desc {};
			IDirect3DSurface9* target = nullptr;
			if (FAILED(scene->GetLevelDesc(0, &desc)) || desc.Format != target_format || !ready_to_paint())
			{
				return;
			}
			IDirect3DTexture9* const depth = depth_buffer_texture(desc);
			const bool move_colors = config::reflections_current_colors && is_last_frame_of(colors, marching) && has_size(last_color.texture, desc.Width, desc.Height);
			// Then nothing of the scene itself is read.
			const bool in_place = move_colors && depth != nullptr;
			if ((depth == nullptr && !surfaces_are_current) || (!in_place && !fit_target(scratch_color, desc)) || FAILED(scene->GetSurfaceLevel(0, &target)))
			{
				if (depth != nullptr)
				{
					depth->Release();
				}
				return;
			}
			painter.begin();
			device->SetTexture(0, in_place ? nullptr : scene);
			device->SetTexture(1, move_colors ? last_color.texture : scene);
			device->SetTexture(2, depth != nullptr ? depth : surface.texture);
			if (move_colors)
			{
				device->SetSamplerState(1, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
				device->SetSamplerState(1, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
			}
			set_pixel_shader_hook.original(device, current_scene_shader[depth != nullptr ? 0 : 1]);
			for (int32_t i = 0; i < read<int32_t>(marching, renderer_view_count); ++i)
			{
				const uint8_t* view = get_view(marching, i);
				const ViewRecord now = record_view(view);
				set_reprojection_constants(view, now, move_colors ? colors.views[i] : now, desc);
				painter.draw(in_place ? target : scratch_color.surface, now.rect);
				if (!in_place)
				{
					const RECT rect { now.rect[0], now.rect[1], now.rect[0] + now.rect[2], now.rect[1] + now.rect[3] };
					device->StretchRect(scratch_color.surface, &rect, target, &rect, D3DTEXF_NONE);
				}
			}
			painter.end();
			target->Release();
			if (depth != nullptr)
			{
				depth->Release();
			}
		}

		// Draws the reflective surfaces of this frame over its finished depth, so the rays do not
		// have to start from those of the last one.
		bool draw_surfaces(IDirect3DTexture9* scene, DrawFn draw_base_pass)
		{
			IDirect3DSurface9* depth = nullptr;
			if (FAILED(device->GetDepthStencilSurface(&depth)))
			{
				return false;
			}
			D3DSURFACE_DESC scene_desc {};
			D3DSURFACE_DESC desc {};
			const bool usable = SUCCEEDED(depth->GetDesc(&desc)) && SUCCEEDED(scene->GetLevelDesc(0, &scene_desc))
				&& desc.Width == scene_desc.Width && desc.Height == scene_desc.Height;
			depth->Release();
			desc.Format = scene_desc.Format;

			// Only with multisampling, or a depth buffer that cannot be read, do the surfaces have
			// to be stored first.
			IDirect3DSurface9* normal_target = nullptr;
			if (IDirect3DTexture9* const depth_texture = depth_buffer_texture(scene_desc); depth_texture != nullptr)
			{
				depth_texture->Release();
				IDirect3DTexture9* const normals = ue3::d3d9_texture(read<const uint8_t*>(game::sym.scene_targets, targets_reflection_normal));
				if (has_size(normals, scene_desc.Width, scene_desc.Height))
				{
					normals->GetSurfaceLevel(0, &normal_target);
				}
			}
			drawing_normals = normal_target != nullptr;
			IDirect3DSurface9* old_target = nullptr;
			if (!usable || !(drawing_normals ? ready_to_paint() : ready_for(desc)) || FAILED(device->GetRenderTarget(0, &old_target)))
			{
				release(normal_target);
				return false;
			}
			record_views(marching);
			surface_is_stored = !drawing_normals;
			if (drawing_normals)
			{
				for (int32_t i = 0; i < view_count; ++i)
				{
					fill_normal_constants(get_view(marching, i), surfaces.views[i], scene_desc, view_constants[i]);
				}
				device->SetRenderTarget(0, normal_target);
				release(normal_target);
			}
			else
			{
				clear_surfaces();
			}
			drawing_surfaces = true;
			writing_surfaces = true;
			write_surfaces(false);
			draw_base_pass(marching, world_group);
			drawing_surfaces = false;
			writing_surfaces = false;
			// The base pass ends with all channels on.
			device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
			device->SetRenderTarget(0, old_target);
			release(old_target);
			if (!drawing_normals && !resolve_surfaces())
			{
				return false;
			}
			drawn_renderer = marching;
			return true;
		}

		// Adds the recorded surfaces to the game's own reflective ones.
		void add_surfaces(IDirect3DTexture9* scene)
		{
			IDirect3DTexture9* const normals = ue3::d3d9_texture(read<const uint8_t*>(game::sym.scene_targets, targets_reflection_normal));
			IDirect3DSurface9* target = nullptr;
			if (!has_size(scene, width, height) || !has_size(normals, width, height) || FAILED(normals->GetSurfaceLevel(0, &target)))
			{
				return;
			}
			D3DSURFACE_DESC size {};
			scene->GetLevelDesc(0, &size);
			painter.begin();
			device->SetTexture(0, scene);
			device->SetTexture(1, surface.texture);
			set_pixel_shader_hook.original(device, normal_shader);
			for (int32_t i = 0; i < surfaces.count; ++i)
			{
				const uint8_t* view = get_view(marching, i);
				const ViewRecord now = record_view(view);
				set_reprojection_constants(view, now, surfaces.views[i], size);
				painter.draw(target, now.rect);
			}
			painter.end();
			target->Release();
		}

		// Over the reflections the game has just traced.
		void smooth_reflections(const uint8_t* scene_renderer)
		{
			IDirect3DTexture9* const scene = ue3::d3d9_texture(read<const uint8_t*>(game::sym.scene_targets, targets_scene_color));
			IDirect3DTexture9* const normals = ue3::d3d9_texture(read<const uint8_t*>(game::sym.scene_targets, targets_reflection_normal));
			D3DSURFACE_DESC desc {};
			if (scene == nullptr || FAILED(scene->GetLevelDesc(0, &desc)) || !has_size(normals, desc.Width, desc.Height) || !ready_to_paint()
				|| !fit_target(scratch_color, desc))
			{
				return;
			}
			const float w = static_cast<float>(desc.Width);
			const float h = static_cast<float>(desc.Height);
			painter.begin();
			for (int32_t i = 0; i < read<int32_t>(scene_renderer, renderer_view_count); ++i)
			{
				const uint8_t* view = get_view(scene_renderer, i);
				if (read<const void*>(view, view_state) == nullptr)
				{
					continue;
				}
				ViewRecord traced;
				IDirect3DTexture9* const reflections = find_history(view, traced);
				IDirect3DSurface9* target = nullptr;
				if (!has_size(reflections, desc.Width, desc.Height) || FAILED(reflections->GetSurfaceLevel(0, &target)))
				{
					continue;
				}
				// The scattered rays of a surface with roughness 0.2 spread over some 40 pixels at
				// 1440p. Half of that already covers enough of them.
				float constants[5][4] = { { w, h, 1.0f / w, 1.0f / h }, {}, {}, { inverse_projection_scale(view, 0), inverse_projection_scale(view, 1) },
					{ 500.0f * h / 1440.0f, 24.0f * h / 1440.0f, 0.125f } };
				std::memcpy(constants[1], traced.position_scale_bias, sizeof(constants[1]));
				std::memcpy(constants[2], view + view_depth_encoding, sizeof(constants[2]));
				device->SetTexture(0, scene);
				device->SetTexture(1, normals);
				set_pixel_shader_hook.original(device, smooth_shader);
				for (const bool last : { false, true })
				{
					constants[4][2] = last ? 0.5f : 0.125f;
					device->SetPixelShaderConstantF(0, constants[0], 5);
					device->SetTexture(2, last ? scratch_color.texture : reflections);
					painter.draw(last ? target : scratch_color.surface, traced.rect);
				}
				device->SetTexture(2, nullptr);
				target->Release();
			}
			painter.end();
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
		if (device != nullptr && read<int32_t>(rhi, ue3::rhi_device::viewport_count) == 0)
		{
			release_everything();
		}
	}

	void after_device_update(uint8_t* rhi)
	{
		auto* current = read<IDirect3DDevice9*>(rhi, ue3::rhi_device::device);
		if (current == nullptr || current == device)
		{
			return;
		}
		release_everything();
		void** table = *reinterpret_cast<void***>(current);
		if (reset_hook.install(table, slot_reset, &detour_reset)
			&& draw_indexed_primitive_hook.install(table, slot_draw_indexed_primitive, &detour_draw_indexed_primitive)
			&& set_pixel_shader_hook.install(table, slot_set_pixel_shader, &detour_set_pixel_shader))
		{
			device = current;
		}
		else
		{
			logx::write("reflections: could not hook the Direct3D device; only on the game's materials");
		}
	}

	void begin_base_pass(const uint8_t* scene_renderer, uint32_t group)
	{
		if (device == nullptr)
		{
			return;
		}
		if (patching)
		{
			stop_patching();
		}
		const bool has_surfaces = group == world_group && drawn_renderer == scene_renderer;
		if (group == world_group)
		{
			drawn_renderer = nullptr;
			release(scene_target);
			if (config::reflections_current_colors && march_is_early && found_surfaces && !failed && game::sym.reflections_enabled() != 0 && main_view_state(scene_renderer) != nullptr
				&& may_replace(colors, scene_renderer))
			{
				device->GetRenderTarget(0, &scene_target);
			}
		}
		if (group != world_group || !config::reflections_on_all_materials || failed || !prepared_ready.load(std::memory_order_acquire)
			|| game::sym.reflections_enabled() == 0)
		{
			return;
		}
		if (main_view_state(scene_renderer) == nullptr)
		{
			return;
		}
		if (frames_until_prune-- == 0)
		{
			frames_until_prune = 1800;
			prune_shaders();
		}
		if (has_surfaces)
		{
			record_views(scene_renderer);
			patching = true;
			return;
		}

		if (!may_replace(surfaces, scene_renderer))
		{
			return;
		}
		IDirect3DSurface9* scene_color = nullptr;
		D3DSURFACE_DESC desc {};
		const bool usable = SUCCEEDED(device->GetRenderTarget(0, &scene_color)) && SUCCEEDED(scene_color->GetDesc(&desc)) && ready_for(desc);
		if (!usable)
		{
			release(scene_color);
			return;
		}
		record_views(scene_renderer);
		surface_is_stored = true;
		clear_surfaces();
		device->SetRenderTarget(0, scene_color);
		release(scene_color);
		writing_surfaces = true;
		write_surfaces(false);
		device->SetRenderTarget(1, multisampled_surface != nullptr ? multisampled_surface : surface.surface);
		patching = true;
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
		resolve_surfaces();
	}

	void before_translucency(uint32_t group)
	{
		if (patching && group == world_group)
		{
			stop_patching();
		}
	}

	void end_group(const uint8_t* scene_renderer, uint32_t group)
	{
		if (scene_target == nullptr || group != world_group)
		{
			return;
		}
		D3DSURFACE_DESC desc {};
		if (main_view_state(scene_renderer) != nullptr && SUCCEEDED(scene_target->GetDesc(&desc)) && desc.Format == target_format && fit_target(last_color, desc)
			&& SUCCEEDED(device->StretchRect(scene_target, nullptr, last_color.surface, nullptr, D3DTEXF_NONE)))
		{
			fill_record(colors, scene_renderer);
		}
		release(scene_target);
	}

	void begin_march(uint8_t* scene_renderer, bool before_base_pass)
	{
		if (device == nullptr)
		{
			return;
		}
		marching = scene_renderer;
		march_is_early = before_base_pass;
		if (main_view_state(scene_renderer) != nullptr)
		{
			reflectioncapture::begin_frame(device);
		}
		has_tiles = false;
		scattered = false;
		game_surfaces = false;
		found_surfaces = false;
		game_height = *game::sym.reflection_height;
		if (config::reflection_height > 0.0f)
		{
			*game::sym.reflection_height = config::reflection_height;
		}
	}

	void end_march()
	{
		if (marching != nullptr)
		{
			if (tracing)
			{
				tracing = false;
				const bool capturing = reflectioncapture::active() && main_view_state(marching) != nullptr;
				if (capturing)
				{
					reflectioncapture::add_inputs();
				}
				unbind_textures();
				if (scattered && found_surfaces && config::reflections_smooth && !failed)
				{
					smooth_reflections(marching);
				}
				if (capturing)
				{
					const uint8_t* const view = get_view(marching, 0);
					ViewRecord traced;
					reflectioncapture::add_frame(view, game::sym.view_size,
						{ ue3::d3d9_texture(read<const uint8_t*>(game::sym.scene_targets, targets_scene_color)),
							ue3::d3d9_texture(read<const uint8_t*>(game::sym.scene_targets, targets_reflection_normal)), surface.texture, find_history(view, traced) });
				}
			}
			marching = nullptr;
			*game::sym.reflection_height = game_height;
		}
	}

	void scene_color_resolved(DrawFn draw_base_pass)
	{
		// The extra base pass must not start another one.
		if (marching == nullptr || tracing || drawing_surfaces)
		{
			return;
		}
		tracing = true;
		IDirect3DTexture9* const scene = ue3::d3d9_texture(read<const uint8_t*>(game::sym.scene_targets, targets_scene_color));
		if (failed || scene == nullptr || !prepared_ready.load(std::memory_order_acquire) || main_view_state(marching) == nullptr)
		{
			return;
		}
		const bool all_materials = config::reflections_on_all_materials;
		const bool surfaces_are_current = all_materials && config::reflections_current_surfaces && march_is_early && draw_surfaces(scene, draw_base_pass);
		const bool has_stored = all_materials && !failed && surface_is_stored && is_last_frame_of(surfaces, marching);
		// Current ones were counted while they were drawn.
		found_surfaces = found_surfaces || game_surfaces || (has_stored && !surfaces_are_current);
		if (!found_surfaces || failed)
		{
			return;
		}
		if (march_is_early && (all_materials || config::reflections_current_colors))
		{
			update_scene(scene, surfaces_are_current);
		}
		if (has_stored && !failed)
		{
			add_surfaces(scene);
		}
		has_tiles = config::reflections_skip_empty && config::reflection_steps > max_steps_without_tiles && !failed && build_tiles(scene);
	}
}
