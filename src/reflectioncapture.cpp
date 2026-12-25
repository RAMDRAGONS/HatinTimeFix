#include "reflectioncapture.h"

#include "config.h"
#include "log.h"
#include "reflectionpatch.h"

#include <windows.h>

#include <d3d9.h>

#include <cstdio>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

namespace reflectioncapture
{
	namespace
	{
		constexpr size_t frame_count = 20;
		constexpr int frame_spacing = 5; // only one in this many is recorded
		constexpr const char* texture_names[] = { "scene", "normals", "surfaces", "reflections" };

		struct Frame
		{
			IDirect3DTexture9* textures[std::size(texture_names)] {};
			std::vector<uint8_t> view;
			std::vector<uint8_t> constants;
			std::string draws;
		};

		struct Shader
		{
			uint32_t hash = 0;
			int result = -1;
		};

		IDirect3DDevice9* device = nullptr; // only while recording
		bool key_was_down = false;
		int until_next = 0;
		std::wstring directory;
		std::vector<Frame> frames;
		Frame current;
		std::unordered_map<IDirect3DPixelShader9*, Shader> shaders;

		std::wstring new_directory()
		{
			wchar_t path[MAX_PATH] {};
			GetModuleFileNameW(nullptr, path, MAX_PATH);
			std::wstring base = path;
			base = base.substr(0, base.find_last_of(L"\\/") + 1) + L"HatinTimeFix.capture";
			CreateDirectoryW(base.c_str(), nullptr);
			for (int i = 1; i < 1000; ++i)
			{
				const std::wstring numbered = base + L"\\" + std::to_wstring(i);
				if (CreateDirectoryW(numbered.c_str(), nullptr))
				{
					return numbered;
				}
				if (GetLastError() != ERROR_ALREADY_EXISTS)
				{
					break;
				}
			}
			return {};
		}

		FILE* create(const std::string& name)
		{
			return _wfopen((directory + L"\\" + std::wstring(name.begin(), name.end())).c_str(), L"wb");
		}

		// Render targets have to be copied to system memory, and most others can be locked.
		IDirect3DSurface9* readable_copy(IDirect3DTexture9* texture, const D3DSURFACE_DESC& desc)
		{
			IDirect3DSurface9* level = nullptr;
			if (FAILED(texture->GetSurfaceLevel(0, &level)))
			{
				return nullptr;
			}
			if ((desc.Usage & D3DUSAGE_RENDERTARGET) == 0)
			{
				return level;
			}
			IDirect3DSurface9* copy = nullptr;
			if (SUCCEEDED(device->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &copy, nullptr))
				&& FAILED(device->GetRenderTargetData(level, copy)))
			{
				copy->Release();
				copy = nullptr;
			}
			level->Release();
			return copy;
		}

		void save_bytes(const std::string& name, const void* data, size_t size)
		{
			if (FILE* const file = create(name))
			{
				fwrite(data, 1, size, file);
				fclose(file);
			}
		}

		void save_texture(const std::string& name, IDirect3DTexture9* texture)
		{
			D3DSURFACE_DESC desc {};
			if (texture == nullptr || FAILED(texture->GetLevelDesc(0, &desc)))
			{
				return;
			}
			IDirect3DSurface9* const surface = readable_copy(texture, desc);
			D3DLOCKED_RECT locked {};
			if (surface != nullptr && SUCCEEDED(surface->LockRect(&locked, nullptr, D3DLOCK_READONLY)))
			{
				const bool blocks = desc.Format == D3DFMT_DXT1 || desc.Format == D3DFMT_DXT3 || desc.Format == D3DFMT_DXT5;
				const uint32_t rows = blocks ? (desc.Height + 3) / 4 : desc.Height;
				const uint32_t header[5] = { desc.Width, desc.Height, static_cast<uint32_t>(desc.Format), static_cast<uint32_t>(locked.Pitch), rows };
				if (FILE* const file = create(name + ".tex"))
				{
					fwrite(header, sizeof(header), 1, file);
					fwrite(locked.pBits, static_cast<size_t>(locked.Pitch), rows, file);
					fclose(file);
				}
				surface->UnlockRect();
			}
			else
			{
				logx::write("reflections: could not read %s, format %u, for the capture", name.c_str(), static_cast<unsigned>(desc.Format));
			}
			if (surface != nullptr)
			{
				surface->Release();
			}
		}

		IDirect3DTexture9* copy_texture(IDirect3DTexture9* texture)
		{
			D3DSURFACE_DESC desc {};
			IDirect3DTexture9* copy = nullptr;
			if (texture == nullptr || FAILED(texture->GetLevelDesc(0, &desc))
				|| FAILED(device->CreateTexture(desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET, desc.Format, D3DPOOL_DEFAULT, &copy, nullptr)))
			{
				return nullptr;
			}
			IDirect3DSurface9* from = nullptr;
			IDirect3DSurface9* to = nullptr;
			if (SUCCEEDED(texture->GetSurfaceLevel(0, &from)) && SUCCEEDED(copy->GetSurfaceLevel(0, &to)))
			{
				device->StretchRect(from, nullptr, to, nullptr, D3DTEXF_NONE);
			}
			if (from != nullptr)
			{
				from->Release();
			}
			if (to != nullptr)
			{
				to->Release();
			}
			return copy;
		}

		void save()
		{
			for (size_t i = 0; i < frames.size(); ++i)
			{
				const std::string prefix = std::to_string(i) + ".";
				const Frame& frame = frames[i];
				save_bytes(prefix + "view", frame.view.data(), frame.view.size());
				save_bytes(prefix + "constants", frame.constants.data(), frame.constants.size());
				save_bytes(prefix + "draws.txt", frame.draws.data(), frame.draws.size());
				for (size_t k = 0; k < std::size(texture_names); ++k)
				{
					save_texture(prefix + texture_names[k], frame.textures[k]);
				}
			}
			logx::write("reflections: saved %zu frames to %s", frames.size(), logx::narrow(directory.c_str()).c_str());
		}
	}

	void begin_frame(IDirect3DDevice9* game_device)
	{
		const bool down = config::reflection_capture_key != 0 && (GetAsyncKeyState(config::reflection_capture_key) & 0x8000) != 0;
		const bool pressed = down && !key_was_down;
		key_was_down = down;
		if (device == nullptr)
		{
			if (!pressed)
			{
				return;
			}
			directory = new_directory();
			if (directory.empty())
			{
				logx::write("reflections: could not create a directory for the capture");
				return;
			}
			device = game_device;
			until_next = 0;
			return;
		}
		until_next = until_next == 0 ? frame_spacing - 1 : until_next - 1;
		if (frames.size() == frame_count)
		{
			save();
			release_video_memory();
		}
	}

	bool active()
	{
		return device != nullptr && until_next == 0;
	}

	void add_draw(uint32_t primitives, IDirect3DPixelShader9* shader, bool records)
	{
		const auto [it, added] = shaders.try_emplace(shader);
		UINT size = 0;
		if (added && shader != nullptr && SUCCEEDED(shader->GetFunction(nullptr, &size)))
		{
			std::vector<uint32_t> code(size / 4);
			shader->GetFunction(code.data(), &size);
			it->second.hash = 2166136261u;
			for (const uint32_t word : code)
			{
				it->second.hash = (it->second.hash ^ word) * 16777619u;
			}
			reflectionpatch::Patched patched;
			it->second.result = static_cast<int>(reflectionpatch::patch(code.data(), code.size(), patched));
		}
		DWORD blending = FALSE;
		device->GetRenderState(D3DRS_ALPHABLENDENABLE, &blending);
		char line[96];
		snprintf(line, sizeof(line), "%u primitives, shader %08x, patch result %d, records %d, blended %d\n", primitives, it->second.hash, it->second.result,
			records ? 1 : 0, blending != FALSE ? 1 : 0);
		current.draws += line;
	}

	void add_inputs()
	{
		current.constants.resize(224 * 4 * sizeof(float));
		device->GetPixelShaderConstantF(0, reinterpret_cast<float*>(current.constants.data()), 224);
		if (!frames.empty())
		{
			return;
		}
		IDirect3DPixelShader9* shader = nullptr;
		UINT size = 0;
		if (SUCCEEDED(device->GetPixelShader(&shader)) && shader != nullptr)
		{
			if (SUCCEEDED(shader->GetFunction(nullptr, &size)))
			{
				std::vector<uint8_t> code(size);
				shader->GetFunction(code.data(), &size);
				save_bytes("march.bin", code.data(), code.size());
			}
			shader->Release();
		}
		for (DWORD sampler = 0; sampler < 16; ++sampler)
		{
			IDirect3DBaseTexture9* bound = nullptr;
			if (SUCCEEDED(device->GetTexture(sampler, &bound)) && bound != nullptr)
			{
				if (bound->GetType() == D3DRTYPE_TEXTURE)
				{
					save_texture("sampler" + std::to_string(sampler), static_cast<IDirect3DTexture9*>(bound));
				}
				bound->Release();
			}
		}
	}

	void add_frame(const uint8_t* view, size_t view_size, const Textures& textures)
	{
		current.view.assign(view, view + view_size);
		IDirect3DTexture9* const sources[] = { textures.scene, textures.normals, textures.surfaces, textures.reflections };
		for (size_t k = 0; k < std::size(sources); ++k)
		{
			current.textures[k] = copy_texture(sources[k]);
		}
		frames.push_back(std::move(current));
		current = {};
	}

	void release_video_memory()
	{
		for (Frame& frame : frames)
		{
			for (IDirect3DTexture9* const texture : frame.textures)
			{
				if (texture != nullptr)
				{
					texture->Release();
				}
			}
		}
		frames.clear();
		current = {};
		shaders.clear();
		device = nullptr;
	}
}
