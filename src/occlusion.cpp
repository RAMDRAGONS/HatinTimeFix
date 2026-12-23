#include "occlusion.h"

#include "config.h"
#include "log.h"
#include "occlusionshaders.h"
#include "sceneview.h"
#include "screenpass.h"
#include "vtable.h"

#include <windows.h>

#include <d3d9.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>

namespace occlusion
{
	namespace
	{
		using namespace sceneview;
		using screenpass::release;
		using screenpass::Target;
		using screenpass::words;

		// FAmbientOcclusionSceneProxy fields.
		constexpr size_t proxy_color = 12;       // FLinearColor
		constexpr size_t proxy_radius = 44;      // float
		constexpr size_t proxy_quality = 48;     // int32, 0 High, 1 Medium, 2 Low

		// IDirect3DDevice9 vtable slots.
		constexpr size_t slot_reset = 16;
		constexpr size_t slot_create_depth_stencil_surface = 29;
		// IDirect3D9 and IDirect3D9Ex vtable slots.
		constexpr size_t slot_create_device = 16;
		constexpr size_t slot_create_device_ex = 20;

		struct Samples
		{
			int directions;
			int steps;
		};
		constexpr Samples level_defaults[] = { { 3, 4 }, { 2, 3 }, { 2, 2 } };
		constexpr Samples bounce_defaults[] = { { 2, 8 }, { 2, 6 }, { 1, 6 } };

		constexpr D3DFORMAT depth_texture_format = static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z'));
		constexpr int depth_levels = 5;

		// The share of the radius over which occlusion fades out.
		constexpr float falloff_range = 0.615f;
		constexpr float base_power = 2.2f;

		// The farthest bounce light is looked for, in half size pixels per pixel of the view's height.
		constexpr float bounce_reach = 0.125f;

		// How thick things are taken to be, as a share of the distance. Thinner leaves gaps between
		// the samples on a wall.
		constexpr float bounce_thickness = 0.5f;

		// XeGTAO, and the same with occluders of limited thickness.
		constexpr int methods = 2;

		struct Prepared // on a background thread
		{
			std::vector<uint32_t> vertex;
			std::vector<uint32_t> depth[2]; // from scene color, from the depth buffer
			std::vector<uint32_t> downsample;
			std::vector<uint32_t> occlusion[methods][2]; // from either depth
			std::vector<uint32_t> blur;
			std::vector<uint32_t> apply[2]; // with bounce light in the second
			std::vector<uint32_t> radiance;
			std::vector<uint32_t> bounce;
			std::vector<uint32_t> bounce_blur;
			std::vector<uint32_t> bounce_debug;
		};

		Prepared prepared;
		std::atomic<bool> prepared_ready { false };

		using ResetFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
		using CreateDepthStencilSurfaceFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL,
			IDirect3DSurface9**, HANDLE*);
		using CreateDeviceFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
		using CreateDeviceExFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9Ex*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*,
			IDirect3DDevice9Ex**);
		vtable::Hook<ResetFn> reset_hook;
		vtable::Hook<CreateDepthStencilSurfaceFn> create_depth_stencil_surface_hook;
		vtable::Hook<CreateDeviceFn> create_device_hook;
		vtable::Hook<CreateDeviceExFn> create_device_ex_hook;

		IDirect3DDevice9* device = nullptr;
		bool failed = false; // the device cannot do this; not retried until it is recreated

		// The world's targets, held between its base pass and its end.
		IDirect3DSurface9* scene_color = nullptr;
		IDirect3DSurface9* scene_depth = nullptr;

		// Size dependent, in video memory: released before every Reset.
		UINT width = 0;
		UINT height = 0;
		Target color_copy; // only for bounce light, or when the depth buffer cannot be read
		Target depth;      // all levels
		Target coarse_depth[depth_levels - 1];
		Target term;
		Target blurred;
		Target radiance;   // these two only for bounce light, at half size
		Target bounced[2];

		screenpass::Painter painter;
		IDirect3DPixelShader9* depth_shader[2] {};
		IDirect3DPixelShader9* downsample_shader = nullptr;
		IDirect3DPixelShader9* occlusion_shader[methods][2] {};
		IDirect3DPixelShader9* blur_shader = nullptr;
		IDirect3DPixelShader9* apply_shader[2] {};
		IDirect3DPixelShader9* radiance_shader = nullptr;
		IDirect3DPixelShader9* bounce_shader = nullptr;
		IDirect3DPixelShader9* bounce_blur_shader = nullptr;
		IDirect3DPixelShader9* bounce_debug_shader = nullptr;

		DWORD WINAPI prepare(void*)
		{
			const auto compile = [](const char* function, const char* hardware_depth, const char* thickness_aware, std::vector<uint32_t>& out, const char* bounce_light = "0") {
				return screenpass::compile("ambient occlusion", occlusionshaders::source, function, "ps_3_0",
					{ { "HARDWARE_DEPTH", hardware_depth }, { "THICKNESS_AWARE", thickness_aware }, { "BOUNCE_LIGHT", bounce_light } }, out);
			};
			const bool ok = screenpass::compile_vertex("ambient occlusion", prepared.vertex) && compile("DepthPixel", "0", "0", prepared.depth[0])
				&& compile("DepthPixel", "1", "0", prepared.depth[1]) && compile("DownsamplePixel", "1", "0", prepared.downsample)
				&& compile("OcclusionPixel", "0", "0", prepared.occlusion[0][0]) && compile("OcclusionPixel", "1", "0", prepared.occlusion[0][1])
				&& compile("OcclusionPixel", "0", "1", prepared.occlusion[1][0]) && compile("OcclusionPixel", "1", "1", prepared.occlusion[1][1])
				&& compile("BlurPixel", "1", "0", prepared.blur) && compile("ApplyPixel", "1", "0", prepared.apply[0])
				&& compile("ApplyPixel", "1", "0", prepared.apply[1], "1") && compile("RadiancePixel", "1", "0", prepared.radiance)
				&& compile("BouncePixel", "1", "0", prepared.bounce) && compile("BounceBlurPixel", "1", "0", prepared.bounce_blur)
				&& compile("BounceDebugPixel", "1", "0", prepared.bounce_debug);
			prepared_ready.store(ok, std::memory_order_release);
			return 0;
		}

		void destroy_sized()
		{
			for (Target* target : { &color_copy, &depth, &term, &blurred, &radiance, &bounced[0], &bounced[1] })
			{
				target->destroy();
			}
			for (Target& level : coarse_depth)
			{
				level.destroy();
			}
			painter.destroy_saved_state();
		}

		void release_targets()
		{
			release(scene_color);
			release(scene_depth);
			destroy_sized();
			width = 0;
			height = 0;
		}

		void release_everything()
		{
			release_targets();
			painter.destroy();
			for (int i = 0; i < 2; ++i)
			{
				release(depth_shader[i]);
				release(apply_shader[i]);
				for (auto& method : occlusion_shader)
				{
					release(method[i]);
				}
			}
			release(downsample_shader);
			release(blur_shader);
			release(radiance_shader);
			release(bounce_shader);
			release(bounce_blur_shader);
			release(bounce_debug_shader);
			device = nullptr;
			failed = false;
		}

		bool create_shaders()
		{
			if (apply_shader[0] != nullptr)
			{
				return true;
			}
			const auto create = [](const std::vector<uint32_t>& code, IDirect3DPixelShader9*& shader) {
				return SUCCEEDED(device->CreatePixelShader(words(code), &shader));
			};
			bool ok = painter.create(device, prepared.vertex) && create(prepared.downsample, downsample_shader);
			for (int i = 0; ok && i < 2; ++i)
			{
				ok = create(prepared.apply[i], apply_shader[i]) && create(prepared.depth[i], depth_shader[i]) && create(prepared.occlusion[0][i], occlusion_shader[0][i])
					&& create(prepared.occlusion[1][i], occlusion_shader[1][i]);
			}
			return ok && create(prepared.blur, blur_shader) && create(prepared.radiance, radiance_shader) && create(prepared.bounce, bounce_shader)
				&& create(prepared.bounce_blur, bounce_blur_shader) && create(prepared.bounce_debug, bounce_debug_shader);
		}

		bool create_targets(UINT new_width, UINT new_height)
		{
			destroy_sized();
			width = new_width;
			height = new_height;
			bool ok = depth.create(device, width, height, D3DFMT_R32F, depth_levels) && term.create(device, width, height, D3DFMT_G16R16F)
				&& blurred.create(device, width, height, D3DFMT_G16R16F) && painter.create_saved_state();
			for (int level = 1; ok && level < depth_levels; ++level)
			{
				ok = coarse_depth[level - 1].create(device, std::max(width >> level, 1u), std::max(height >> level, 1u), D3DFMT_R32F);
			}
			return ok;
		}

		// The depth buffer's texture, or null when it cannot be read.
		IDirect3DTexture9* depth_buffer_texture(const D3DSURFACE_DESC& color)
		{
			D3DSURFACE_DESC desc {};
			IDirect3DTexture9* texture = nullptr;
			if (scene_depth == nullptr || FAILED(scene_depth->GetDesc(&desc)) || desc.Format != depth_texture_format || desc.Width != color.Width
				|| desc.Height != color.Height || FAILED(scene_depth->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&texture))))
			{
				return nullptr;
			}
			return texture;
		}

		bool copy_scene_color(D3DFORMAT format)
		{
			return (color_copy.texture != nullptr || color_copy.create(device, width, height, format))
				&& SUCCEEDED(device->StretchRect(scene_color, nullptr, color_copy.surface, nullptr, D3DTEXF_NONE));
		}

		HRESULT STDMETHODCALLTYPE detour_reset(IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* parameters)
		{
			if (self == device)
			{
				release_targets();
			}
			return reset_hook.original(self, parameters);
		}

		// Shaders can only read depth buffers of this format, which is otherwise the same as the
		// game's.
		HRESULT STDMETHODCALLTYPE detour_create_depth_stencil_surface(IDirect3DDevice9* self, UINT surface_width, UINT surface_height, D3DFORMAT format,
			D3DMULTISAMPLE_TYPE samples, DWORD sample_quality, BOOL discard, IDirect3DSurface9** surface, HANDLE* shared)
		{
			if (self == device && config::occlusion_method != 0 && format == D3DFMT_D24S8 && samples == D3DMULTISAMPLE_NONE && surface != nullptr && shared == nullptr)
			{
				IDirect3DTexture9* texture = nullptr;
				if (SUCCEEDED(device->CreateTexture(surface_width, surface_height, 1, D3DUSAGE_DEPTHSTENCIL, depth_texture_format, D3DPOOL_DEFAULT, &texture, nullptr)))
				{
					// The surface keeps its texture alive.
					const HRESULT result = texture->GetSurfaceLevel(0, surface);
					texture->Release();
					if (SUCCEEDED(result))
					{
						return result;
					}
				}
			}
			return create_depth_stencil_surface_hook.original(self, surface_width, surface_height, format, samples, sample_quality, discard, surface, shared);
		}

		HRESULT STDMETHODCALLTYPE detour_create_device(IDirect3D9* self, UINT adapter, D3DDEVTYPE type, HWND window, DWORD flags,
			D3DPRESENT_PARAMETERS* parameters, IDirect3DDevice9** created)
		{
			const HRESULT result = create_device_hook.original(self, adapter, type, window, flags, parameters, created);
			if (SUCCEEDED(result) && created != nullptr)
			{
				device_changed(*created);
			}
			return result;
		}

		HRESULT STDMETHODCALLTYPE detour_create_device_ex(IDirect3D9Ex* self, UINT adapter, D3DDEVTYPE type, HWND window, DWORD flags,
			D3DPRESENT_PARAMETERS* parameters, D3DDISPLAYMODEEX* mode, IDirect3DDevice9Ex** created)
		{
			const HRESULT result = create_device_ex_hook.original(self, adapter, type, window, flags, parameters, mode, created);
			if (SUCCEEDED(result) && created != nullptr)
			{
				device_changed(*created);
			}
			return result;
		}

		void set_sampling_constants(const uint8_t* view, UINT pass_width, UINT pass_height, float radius)
		{
			const float w = static_cast<float>(pass_width);
			const float h = static_cast<float>(pass_height);
			float scale_bias[4];
			std::memcpy(scale_bias, view + view_position_scale_bias, sizeof(scale_bias));
			const float scale[2] = { inverse_projection_scale(view, 0) / scale_bias[0], inverse_projection_scale(view, 1) / scale_bias[1] };
			const float falloff = falloff_range * radius;
			const float constants[2][4] = {
				{ w, h, 1.0f / w, 1.0f / h },
				{ scale[0], scale[1], -scale_bias[3] * scale[0], -scale_bias[2] * scale[1] },
			};
			const float radius_params[4] = { radius, -1.0f / falloff, radius / falloff, std::fabs(scale[0]) / w };
			device->SetPixelShaderConstantF(0, constants[0], 2);
			device->SetPixelShaderConstantF(4, radius_params, 1);
		}

		float occlusion_distance(const uint8_t* proxy)
		{
			return std::max(read<float>(proxy, proxy_radius) * config::occlusion_radius, 0.001f);
		}

		void set_constants(const uint8_t* proxy, const uint8_t* view, const int32_t (&rect)[4], int directions, int steps)
		{
			const float w = static_cast<float>(width);
			const float h = static_cast<float>(height);
			set_sampling_constants(view, width, height, occlusion_distance(proxy));
			const float bounds[4] = { (static_cast<float>(rect[0]) + 0.5f) / w, (static_cast<float>(rect[1]) + 0.5f) / h,
				(static_cast<float>(rect[0] + rect[2]) - 0.5f) / w, (static_cast<float>(rect[1] + rect[3]) - 0.5f) / h };
			const float samples[4] = { static_cast<float>(directions), static_cast<float>(steps), base_power * config::occlusion_strength, config::occlusion_thickness };
			// Black shows the occlusion itself.
			float apply[4] {};
			if (!config::occlusion_debug)
			{
				std::memcpy(apply, proxy + proxy_color, 3 * sizeof(float));
			}
			apply[3] = read<float>(proxy, proxy_minimum);
			device->SetPixelShaderConstantF(2, reinterpret_cast<const float*>(view + view_depth_encoding), 1);
			device->SetPixelShaderConstantF(3, bounds, 1);
			device->SetPixelShaderConstantF(5, samples, 1);
			device->SetPixelShaderConstantF(6, apply, 1);
		}

		// The part of a level of half, quarter and so on size that a view covers.
		void draw_level(IDirect3DSurface9* target, const int32_t (&rect)[4], int level)
		{
			D3DSURFACE_DESC desc {};
			target->GetDesc(&desc);
			const int32_t left = rect[0] >> level;
			const int32_t top = rect[1] >> level;
			const int32_t part[4] = { left, top, std::max(std::min((rect[0] + rect[2]) >> level, static_cast<int32_t>(desc.Width)) - left, 1),
				std::max(std::min((rect[1] + rect[3]) >> level, static_cast<int32_t>(desc.Height)) - top, 1) };
			painter.draw(target, part);
		}

		void draw_depth_levels(const int32_t (&rect)[4])
		{
			device->SetPixelShader(downsample_shader);
			for (int level = 1; level < depth_levels; ++level)
			{
				const Target& source = level == 1 ? depth : coarse_depth[level - 2];
				const Target& target = coarse_depth[level - 1];
				D3DSURFACE_DESC from {};
				source.surface->GetDesc(&from);
				const float size[4] = { 1.0f / static_cast<float>(from.Width), 1.0f / static_cast<float>(from.Height), 0.0f, 0.0f };
				device->SetPixelShaderConstantF(7, size, 1);
				device->SetTexture(0, source.texture);
				draw_level(target.surface, rect, level);
			}
			// A level cannot be drawn while another one of the same texture is read.
			for (int level = 1; level < depth_levels; ++level)
			{
				IDirect3DSurface9* surface = nullptr;
				if (SUCCEEDED(depth.texture->GetSurfaceLevel(level, &surface)))
				{
					device->StretchRect(coarse_depth[level - 1].surface, nullptr, surface, nullptr, D3DTEXF_NONE);
					surface->Release();
				}
			}
		}

		bool create_bounce_targets()
		{
			const UINT w = std::max(width / 2, 1u);
			const UINT h = std::max(height / 2, 1u);
			return bounced[1].texture != nullptr
				|| (radiance.create(device, w, h, D3DFMT_A16B16G16R16F) && bounced[0].create(device, w, h, D3DFMT_A16B16G16R16F)
					&& bounced[1].create(device, w, h, D3DFMT_A16B16G16R16F));
		}

		// Leaves the light at half size on sampler 4. Expects the depth levels on sampler 1.
		void draw_bounce_light(const uint8_t* proxy, const uint8_t* view, const int32_t (&rect)[4])
		{
			const UINT w = std::max(width / 2, 1u);
			const UINT h = std::max(height / 2, 1u);
			const float texel[2] = { 1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h) };
			set_sampling_constants(view, w, h, config::bounce_distance);
			const float bounce[4] = { texel[0], texel[1], config::bounce_strength, static_cast<float>(rect[3]) * bounce_reach };
			device->SetPixelShaderConstantF(8, bounce, 1);
			const Samples& defaults = bounce_defaults[std::clamp(read<int32_t>(proxy, proxy_quality), 0, 2)];
			const float samples[4] = { static_cast<float>(config::bounce_directions != 0 ? config::bounce_directions : defaults.directions),
				static_cast<float>(config::bounce_steps != 0 ? config::bounce_steps : defaults.steps), 0.0f, config::bounce_distance * bounce_thickness };
			device->SetPixelShaderConstantF(5, samples, 1);
			const float source[4] = { 1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height), 0.0f, 0.0f };
			device->SetPixelShaderConstantF(7, source, 1);
			device->SetTexture(0, color_copy.texture);
			device->SetTexture(3, nullptr);
			device->SetTexture(4, nullptr);
			device->SetPixelShader(radiance_shader);
			draw_level(radiance.surface, rect, 1);

			device->SetTexture(3, radiance.texture);
			device->SetPixelShader(bounce_shader);
			draw_level(bounced[0].surface, rect, 1);

			device->SetPixelShader(bounce_blur_shader);
			// The first round evens out the 4x4 pattern of the samples, the wider one what is left.
			for (const float stride : { 1.0f, 3.0f })
			{
				for (int pass = 0; pass < 2; ++pass)
				{
					const float along[4] = { 0.0f, 0.0f, pass == 0 ? texel[0] * stride : 0.0f, pass == 0 ? 0.0f : texel[1] * stride };
					device->SetPixelShaderConstantF(7, along, 1);
					// Unbound first: a texture cannot be read and drawn to at once.
					device->SetTexture(4, nullptr);
					device->SetRenderTarget(0, bounced[1 - pass].surface);
					device->SetTexture(4, bounced[pass].texture);
					draw_level(bounced[1 - pass].surface, rect, 1);
				}
			}
			device->SetTexture(4, bounced[0].texture);
			set_sampling_constants(view, width, height, occlusion_distance(proxy));
		}

		void log_settings(int method, bool hardware_depth, int directions, int steps)
		{
			static int logged[6] {};
			const int now[6] = { static_cast<int>(width), static_cast<int>(height), hardware_depth, directions, steps, method };
			if (std::memcmp(logged, now, sizeof(now)) != 0)
			{
				std::memcpy(logged, now, sizeof(now));
				logx::write("ambient occlusion: %s, %dx%d, %d directions of %d steps, %s", method == 1 ? "XeGTAO" : "GT-VBAO", now[0], now[1], directions,
					steps, hardware_depth ? "depth buffer" : "16-bit depth");
			}
		}
	}

	void install()
	{
		if (HANDLE thread = CreateThread(nullptr, 0, &prepare, nullptr, 0, nullptr))
		{
			CloseHandle(thread);
		}
	}

	void before_device_creation(IDirect3D9* direct3d, IDirect3D9Ex* direct3d_ex)
	{
		if (direct3d != nullptr)
		{
			create_device_hook.install(*reinterpret_cast<void***>(direct3d), slot_create_device, &detour_create_device);
		}
		if (direct3d_ex != nullptr)
		{
			create_device_ex_hook.install(*reinterpret_cast<void***>(direct3d_ex), slot_create_device_ex, &detour_create_device_ex);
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
		if (reset_hook.install(table, slot_reset, &detour_reset)
			&& create_depth_stencil_surface_hook.install(table, slot_create_depth_stencil_surface, &detour_create_depth_stencil_surface))
		{
			device = changed;
		}
		else
		{
			logx::write("ambient occlusion: could not hook the Direct3D device; the game's own is used");
		}
	}

	void begin_base_pass(uint32_t group)
	{
		if (device == nullptr || group != world_group)
		{
			return;
		}
		release(scene_color);
		release(scene_depth);
		if (config::occlusion_method != 0 && !failed && prepared_ready.load(std::memory_order_acquire))
		{
			device->GetRenderTarget(0, &scene_color);
			device->GetDepthStencilSurface(&scene_depth);
		}
	}

	void end_group(uint32_t group)
	{
		if (group == world_group)
		{
			release(scene_color);
			release(scene_depth);
		}
	}

	void prepare_view(uint8_t* view)
	{
		if (config::occlusion_in_all_levels)
		{
			view[view_effect_flags] |= 1;
		}
	}

	bool render(const uint8_t* proxy, const uint8_t* view)
	{
		if (scene_color == nullptr || failed)
		{
			return false;
		}
		int32_t rect[4];
		std::memcpy(rect, view + view_rect, sizeof(rect));
		D3DSURFACE_DESC desc {};
		if (FAILED(scene_color->GetDesc(&desc)) || rect[0] < 0 || rect[1] < 0 || rect[2] <= 0 || rect[3] <= 0
			|| static_cast<UINT>(rect[0] + rect[2]) > desc.Width || static_cast<UINT>(rect[1] + rect[3]) > desc.Height
			|| read<float>(view, view_origin + 12) <= 0.0f)
		{
			return false;
		}
		IDirect3DTexture9* depth_buffer = depth_buffer_texture(desc);
		if (!create_shaders() || ((desc.Width != width || desc.Height != height) && !create_targets(desc.Width, desc.Height))
			|| ((depth_buffer == nullptr || config::bounce_light) && !copy_scene_color(desc.Format)) || (config::bounce_light && !create_bounce_targets()))
		{
			logx::write("ambient occlusion: could not create the Direct3D resources; the game's own is used");
			release(depth_buffer);
			release_targets();
			failed = true;
			return false;
		}
		const bool hardware_depth = depth_buffer != nullptr;
		const auto& defaults = level_defaults[std::clamp(read<int32_t>(proxy, proxy_quality), 0, 2)];
		const int directions = config::occlusion_directions != 0 ? config::occlusion_directions : defaults.directions;
		const int steps = config::occlusion_steps != 0 ? config::occlusion_steps : defaults.steps;
		const int method = std::clamp(config::occlusion_method, 1, methods);
		log_settings(method, hardware_depth, directions, steps);

		painter.begin();
		set_constants(proxy, view, rect, directions, steps);
		device->SetTexture(1, nullptr);
		device->SetTexture(2, nullptr);
		device->SetTexture(0, hardware_depth ? depth_buffer : color_copy.texture);
		device->SetPixelShader(depth_shader[hardware_depth]);
		painter.draw(depth.surface, rect);
		draw_depth_levels(rect);

		device->SetTexture(0, nullptr);
		device->SetTexture(1, depth.texture);
		device->SetSamplerState(1, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
		device->SetPixelShader(occlusion_shader[method - 1][hardware_depth]);
		painter.draw(term.surface, rect);

		device->SetTexture(2, term.texture);
		device->SetPixelShader(blur_shader);
		painter.draw(blurred.surface, rect);

		const bool bounce = config::bounce_light && !config::occlusion_debug;
		const bool bounce_alone = bounce && config::bounce_debug;
		const bool replace = config::occlusion_debug || bounce_alone;
		if (bounce)
		{
			draw_bounce_light(proxy, view, rect);
			device->SetTexture(0, color_copy.texture);
		}
		device->SetTexture(2, blurred.texture);
		device->SetPixelShader(bounce_alone ? bounce_debug_shader : apply_shader[bounce]);
		device->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
		device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		device->SetRenderState(D3DRS_SRCBLEND, replace ? D3DBLEND_ONE : D3DBLEND_ZERO);
		device->SetRenderState(D3DRS_DESTBLEND, replace ? D3DBLEND_ZERO : D3DBLEND_SRCCOLOR);
		painter.draw(scene_color, rect);
		painter.end();
		release(depth_buffer);
		return true;
	}
}
