#include "dof.h"

#include "config.h"
#include "dofshaders.h"
#include "log.h"
#include "sceneview.h"
#include "screenpass.h"
#include "vtable.h"

#include <windows.h>

#include <d3d9.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <vector>

namespace dof
{
	namespace
	{
		using namespace sceneview;
		using screenpass::release;
		using screenpass::Target;
		using screenpass::words;

		// IDirect3DDevice9 vtable slots.
		constexpr size_t slot_reset = 16;
		constexpr size_t slot_draw_primitive = 81;

		constexpr int color_levels = 3;
		constexpr int default_rings = 4;

		// The disc in the game's sprite texture leaves a margin.
		constexpr float disc_share = 0.78f;

		// Tiles only look two tiles of 16 pixels around them.
		constexpr float largest_radius = 32.0f;

		// The game's last pass multiplies the weight of a layer by 0.4 to get its opacity.
		constexpr float layer_weight = 1.0f / 0.4f;

		struct Prepared // on a background thread
		{
			std::vector<uint32_t> vertex;
			std::vector<uint32_t> radius;
			std::vector<uint32_t> downsample;
			std::vector<uint32_t> tile[2]; // first and second round
			std::vector<uint32_t> spread;
			std::vector<uint32_t> gather[2]; // behind the focused distance, in front
			std::vector<uint32_t> layer[2];
		};

		Prepared prepared;
		std::atomic<bool> prepared_ready { false };

		using ResetFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
		using DrawPrimitiveFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
		vtable::Hook<ResetFn> reset_hook;
		vtable::Hook<DrawPrimitiveFn> draw_primitive_hook;

		IDirect3DDevice9* device = nullptr;
		bool failed = false; // the device cannot do this; not retried until it is recreated

		// The sprites about to be drawn.
		const uint8_t* sprite_view = nullptr;
		Focus sprite_focus {};
		float sprite_size = 0.0f;

		// Size dependent, in video memory: released before every Reset.
		UINT width = 0;
		UINT height = 0;
		Target color; // all levels, with the blur radius
		Target coarse_color[color_levels - 1];
		Target small_tiles;
		Target tiles[2]; // as reduced, and with their surroundings
		Target gathered[2];

		screenpass::Painter painter;
		IDirect3DPixelShader9* radius_shader = nullptr;
		IDirect3DPixelShader9* downsample_shader = nullptr;
		IDirect3DPixelShader9* tile_shader[2] {};
		IDirect3DPixelShader9* spread_shader = nullptr;
		IDirect3DPixelShader9* gather_shader[2] {};
		IDirect3DPixelShader9* layer_shader[2] {};

		DWORD WINAPI prepare(void*)
		{
			const auto compile = [](const char* function, std::vector<uint32_t>& out, const char* first_round = "0", const char* in_front = "0") {
				return screenpass::compile("depth of field", dofshaders::source, function, "ps_3_0", { { "FIRST_ROUND", first_round }, { "IN_FRONT", in_front } }, out);
			};
			const bool ok = screenpass::compile_vertex("depth of field", prepared.vertex) && compile("RadiusPixel", prepared.radius)
				&& compile("DownsamplePixel", prepared.downsample) && compile("TilePixel", prepared.tile[0], "1") && compile("TilePixel", prepared.tile[1])
				&& compile("SpreadPixel", prepared.spread) && compile("GatherPixel", prepared.gather[0]) && compile("GatherPixel", prepared.gather[1], "0", "1")
				&& compile("LayerPixel", prepared.layer[0]) && compile("LayerPixel", prepared.layer[1], "0", "1");
			prepared_ready.store(ok, std::memory_order_release);
			return 0;
		}

		void release_targets()
		{
			for (Target* target : { &color, &small_tiles, &tiles[0], &tiles[1], &gathered[0], &gathered[1] })
			{
				target->destroy();
			}
			for (Target& level : coarse_color)
			{
				level.destroy();
			}
			painter.destroy_saved_state();
			width = 0;
			height = 0;
		}

		void release_everything()
		{
			release_targets();
			painter.destroy();
			release(radius_shader);
			release(downsample_shader);
			release(spread_shader);
			for (int i = 0; i < 2; ++i)
			{
				release(tile_shader[i]);
				release(gather_shader[i]);
				release(layer_shader[i]);
			}
			device = nullptr;
			failed = false;
		}

		bool create_shaders()
		{
			if (radius_shader != nullptr)
			{
				return true;
			}
			const auto create = [](const std::vector<uint32_t>& code, IDirect3DPixelShader9*& shader) {
				return SUCCEEDED(device->CreatePixelShader(words(code), &shader));
			};
			bool ok = painter.create(device, prepared.vertex) && create(prepared.downsample, downsample_shader) && create(prepared.spread, spread_shader);
			for (int i = 0; ok && i < 2; ++i)
			{
				ok = create(prepared.tile[i], tile_shader[i]) && create(prepared.gather[i], gather_shader[i]) && create(prepared.layer[i], layer_shader[i]);
			}
			return ok && create(prepared.radius, radius_shader);
		}

		UINT rounded_up(UINT size, int level)
		{
			return (size + (1u << level) - 1) >> level;
		}

		bool create_targets(UINT new_width, UINT new_height)
		{
			release_targets();
			width = new_width;
			height = new_height;
			bool ok = color.create(device, width, height, D3DFMT_A16B16G16R16F, color_levels)
				&& small_tiles.create(device, rounded_up(width, 2), rounded_up(height, 2), D3DFMT_G16R16F) && painter.create_saved_state();
			for (int i = 0; ok && i < 2; ++i)
			{
				ok = tiles[i].create(device, rounded_up(width, 4), rounded_up(height, 4), D3DFMT_G16R16F)
					&& gathered[i].create(device, width, height, D3DFMT_A16B16G16R16F);
			}
			for (int level = 1; ok && level < color_levels; ++level)
			{
				ok = coarse_color[level - 1].create(device, std::max(width >> level, 1u), std::max(height >> level, 1u), D3DFMT_A16B16G16R16F);
			}
			return ok;
		}

		// The size of a tile and of the texture that the next pass reduces.
		void set_tile_size(UINT source_width, UINT source_height)
		{
			const float size[4] = { 1.0f / static_cast<float>(rounded_up(width, 4)), 1.0f / static_cast<float>(rounded_up(height, 4)),
				1.0f / static_cast<float>(source_width), 1.0f / static_cast<float>(source_height) };
			device->SetPixelShaderConstantF(4, size, 1);
		}

		void set_constants(const int32_t (&rect)[4], float radius, int rings)
		{
			const float w = static_cast<float>(width);
			const float h = static_cast<float>(height);
			const Focus& focus = sprite_focus;
			const float constants[4][4] = {
				{ w, h, 1.0f / w, 1.0f / h },
				{ focus.distance, 1.0f / std::max(focus.range, 0.001f), focus.exponent, std::clamp(focus.least, 0.0f, 1.0f) },
				{ std::min(focus.most_near, 1.0f), std::min(focus.most_far, 1.0f), radius, 0.0f },
				{ (static_cast<float>(rect[0]) + 0.5f) / w, (static_cast<float>(rect[1]) + 0.5f) / h, (static_cast<float>(rect[0] + rect[2]) - 0.5f) / w,
					(static_cast<float>(rect[1] + rect[3]) - 0.5f) / h },
			};
			const float gather[4] = { static_cast<float>(rings), layer_weight, config::dof_debug ? 1.0f : 0.0f, 0.0f };
			device->SetPixelShaderConstantF(0, constants[0], 4);
			device->SetPixelShaderConstantF(5, gather, 1);
		}

		// Expects the color with its blur radius on sampler 1.
		void draw_color_levels(const int32_t (&rect)[4])
		{
			device->SetPixelShader(downsample_shader);
			for (int level = 1; level < color_levels; ++level)
			{
				device->SetTexture(1, level == 1 ? color.texture : coarse_color[level - 2].texture);
				set_tile_size(std::max(width >> (level - 1), 1u), std::max(height >> (level - 1), 1u));
				painter.draw_level(coarse_color[level - 1].surface, rect, level);
			}
			for (int level = 1; level < color_levels; ++level)
			{
				color.copy_level(device, level, coarse_color[level - 1].surface);
			}
		}

		// Leaves the largest radius around each tile on sampler 2.
		void draw_tiles(const int32_t (&rect)[4])
		{
			const auto covered = [&rect](int level) {
				const int32_t round = (1 << level) - 1;
				const int32_t left = rect[0] >> level;
				const int32_t top = rect[1] >> level;
				return std::to_array({ left, top, ((rect[0] + rect[2] + round) >> level) - left, ((rect[1] + rect[3] + round) >> level) - top });
			};
			const auto draw = [&covered](const Target& target, IDirect3DPixelShader9* shader, int level) {
				const auto part = covered(level);
				device->SetPixelShader(shader);
				painter.draw(target.surface, { part[0], part[1], part[2], part[3] });
			};
			device->SetTexture(2, nullptr);
			set_tile_size(width, height);
			draw(small_tiles, tile_shader[0], 2);
			device->SetTexture(2, small_tiles.texture);
			set_tile_size(rounded_up(width, 2), rounded_up(height, 2));
			draw(tiles[0], tile_shader[1], 4);
			device->SetTexture(2, tiles[0].texture);
			draw(tiles[1], spread_shader, 4);
			device->SetTexture(2, tiles[1].texture);
		}

		void log_settings(float radius, int rings)
		{
			static UINT logged[3] {};
			const UINT now[3] = { width, height, static_cast<UINT>(rings) };
			if (std::memcmp(logged, now, sizeof(now)) != 0)
			{
				std::memcpy(logged, now, sizeof(now));
				logx::write("depth of field: %ux%u, %d rings, up to %.1f pixels", width, height, rings, radius);
			}
		}

		// The game has bound the layers side by side, background on the right, and the half size
		// picture for its vertex shader.
		bool draw_layers(IDirect3DTexture9* scene, IDirect3DSurface9* layers)
		{
			D3DSURFACE_DESC from {};
			D3DSURFACE_DESC to {};
			int32_t rect[4];
			std::memcpy(rect, sprite_view + view_rect, sizeof(rect));
			for (int32_t& side : rect)
			{
				side /= 2;
			}
			if (FAILED(scene->GetLevelDesc(0, &from)) || FAILED(layers->GetDesc(&to)) || to.Width < from.Width * 2 || to.Height < from.Height || rect[0] < 0
				|| rect[1] < 0 || rect[2] <= 0 || rect[3] <= 0 || static_cast<UINT>(rect[0] + rect[2]) > from.Width
				|| static_cast<UINT>(rect[1] + rect[3]) > from.Height)
			{
				return false;
			}
			if (!create_shaders() || ((from.Width != width || from.Height != height) && !create_targets(from.Width, from.Height)))
			{
				logx::write("depth of field: could not create the Direct3D resources; the game's own is used");
				release_targets();
				failed = true;
				return false;
			}
			const float radius = std::clamp(sprite_size * 0.5f * disc_share * config::dof_size, 0.01f, largest_radius);
			const int rings = config::dof_rings != 0 ? config::dof_rings : default_rings;
			log_settings(radius, rings);

			painter.begin();
			set_constants(rect, radius, rings);
			device->SetTexture(1, nullptr);
			device->SetTexture(3, nullptr);
			device->SetTexture(0, scene);
			device->SetPixelShader(radius_shader);
			painter.draw(color.surface, rect);
			draw_color_levels(rect);
			device->SetTexture(1, color.texture);
			draw_tiles(rect);

			device->SetSamplerState(1, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
			for (int i = 0; i < 2; ++i)
			{
				device->SetPixelShader(gather_shader[i]);
				painter.draw(gathered[i].surface, rect);
			}
			device->SetSamplerState(3, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
			device->SetSamplerState(3, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
			for (int i = 0; i < 2; ++i)
			{
				device->SetTexture(3, gathered[i].texture);
				device->SetPixelShader(layer_shader[i]);
				painter.draw(layers, { rect[0] + (i == 0 ? static_cast<int32_t>(width) : 0), rect[1], rect[2], rect[3] });
			}
			painter.end();
			return true;
		}

		bool replace_sprites()
		{
			IDirect3DBaseTexture9* bound = nullptr;
			IDirect3DTexture9* scene = nullptr;
			IDirect3DSurface9* layers = nullptr;
			const bool drawn = SUCCEEDED(device->GetTexture(D3DVERTEXTEXTURESAMPLER0, &bound)) && bound != nullptr
				&& SUCCEEDED(bound->QueryInterface(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&scene)))
				&& SUCCEEDED(device->GetRenderTarget(0, &layers)) && draw_layers(scene, layers);
			release(layers);
			release(scene);
			release(bound);
			return drawn;
		}

		HRESULT STDMETHODCALLTYPE detour_reset(IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* parameters)
		{
			if (self == device)
			{
				release_targets();
			}
			return reset_hook.original(self, parameters);
		}

		HRESULT STDMETHODCALLTYPE detour_draw_primitive(IDirect3DDevice9* self, D3DPRIMITIVETYPE type, UINT start, UINT count)
		{
			if (sprite_view != nullptr && self == device && replace_sprites())
			{
				return D3D_OK;
			}
			return draw_primitive_hook.original(self, type, start, count);
		}
	}

	void install()
	{
		if (HANDLE thread = CreateThread(nullptr, 0, &prepare, nullptr, 0, nullptr))
		{
			CloseHandle(thread);
		}
	}

	void device_changed(IDirect3DDevice9* changed)
	{
		if (changed == device)
		{
			return;
		}
		if (device != nullptr)
		{
			release_everything();
		}
		if (changed == nullptr)
		{
			return;
		}
		void** table = *reinterpret_cast<void***>(changed);
		if (reset_hook.install(table, slot_reset, &detour_reset) && draw_primitive_hook.install(table, slot_draw_primitive, &detour_draw_primitive))
		{
			device = changed;
		}
		else
		{
			logx::write("depth of field: could not hook the Direct3D device; the game's own is used");
		}
	}

	void begin_sprites(const uint8_t* view, const Focus& focus, float size)
	{
		if (device != nullptr && config::dof_enabled && !failed && prepared_ready.load(std::memory_order_acquire))
		{
			sprite_view = view;
			sprite_focus = focus;
			sprite_size = size;
		}
	}

	void end_sprites()
	{
		sprite_view = nullptr;
	}
}
