#include "screenpass.h"

#include "log.h"

#include <d3dcommon.h>

#include <algorithm>

namespace screenpass
{
	namespace
	{
		constexpr DWORD sampler_count = 5;

		using CompileShaderFn = HRESULT(WINAPI*)(LPCSTR source, UINT size, const void* defines, void* include, LPCSTR function, LPCSTR profile,
			DWORD flags, void** code, void** errors, void** constants);

		CompileShaderFn compiler()
		{
			// The game imports it, so it is always there.
			static const CompileShaderFn function = [] {
				const HMODULE d3dx = LoadLibraryW(L"d3dx9_43.dll");
				return d3dx != nullptr ? reinterpret_cast<CompileShaderFn>(reinterpret_cast<void*>(GetProcAddress(d3dx, "D3DXCompileShader"))) : nullptr;
			}();
			return function;
		}
	}

	bool Target::create(IDirect3DDevice9* device, UINT width, UINT height, D3DFORMAT format, UINT levels)
	{
		return SUCCEEDED(device->CreateTexture(width, height, levels, D3DUSAGE_RENDERTARGET, format, D3DPOOL_DEFAULT, &texture, nullptr))
			&& SUCCEEDED(texture->GetSurfaceLevel(0, &surface));
	}

	void Target::destroy()
	{
		release(surface);
		release(texture);
	}

	void Target::copy_level(IDirect3DDevice9* device, UINT level, IDirect3DSurface9* source) const
	{
		IDirect3DSurface9* destination = nullptr;
		if (SUCCEEDED(texture->GetSurfaceLevel(level, &destination)))
		{
			device->StretchRect(source, nullptr, destination, nullptr, D3DTEXF_NONE);
			destination->Release();
		}
	}

	bool compile(const char* owner, std::string_view source, const char* function, const char* profile, std::initializer_list<Define> defines,
		std::vector<uint32_t>& out)
	{
		const CompileShaderFn compile_shader = compiler();
		if (compile_shader == nullptr)
		{
			logx::write("%s: d3dx9_43.dll has no shader compiler", owner);
			return false;
		}
		std::vector<Define> terminated(defines);
		terminated.push_back({ nullptr, nullptr });
		// These are ID3DXBuffers: the same methods, but a 32-bit size.
		void* code = nullptr;
		void* errors = nullptr;
		const HRESULT result = compile_shader(source.data(), static_cast<UINT>(source.size()), terminated.data(), nullptr, function, profile, 0,
			&code, &errors, nullptr);
		auto* compiled = static_cast<ID3DBlob*>(code);
		auto* messages = static_cast<ID3DBlob*>(errors);
		out.clear();
		if (SUCCEEDED(result) && compiled != nullptr)
		{
			const auto* begin = static_cast<const uint32_t*>(compiled->GetBufferPointer());
			out.assign(begin, begin + static_cast<DWORD>(compiled->GetBufferSize()) / 4);
		}
		else
		{
			logx::write("%s: %s did not compile (0x%08lx) %s", owner, function, static_cast<unsigned long>(result),
				messages != nullptr ? static_cast<const char*>(messages->GetBufferPointer()) : "");
		}
		release(compiled);
		release(messages);
		return !out.empty();
	}

	bool compile_vertex(const char* owner, std::vector<uint32_t>& out)
	{
		return compile(owner, "float4 ScreenVertex(float4 Position : POSITION) : POSITION { return Position; }", "ScreenVertex", "vs_3_0", {}, out);
	}

	bool Painter::create(IDirect3DDevice9* device, const std::vector<uint32_t>& vertex)
	{
		const D3DVERTEXELEMENT9 elements[] = {
			{ 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
			D3DDECL_END(),
		};
		device_ = device;
		return SUCCEEDED(device->CreateVertexDeclaration(elements, &declaration_)) && SUCCEEDED(device->CreateVertexShader(words(vertex), &shader_));
	}

	void Painter::destroy()
	{
		destroy_saved_state();
		release(shader_);
		release(declaration_);
		device_ = nullptr;
	}

	bool Painter::create_saved_state()
	{
		return SUCCEEDED(device_->CreateStateBlock(D3DSBT_ALL, &saved_state_));
	}

	void Painter::destroy_saved_state()
	{
		release(saved_state_);
	}

	void Painter::begin()
	{
		saved_state_->Capture();
		device_->GetRenderTarget(0, &old_target_);
		device_->GetDepthStencilSurface(&old_depth_);
		device_->SetDepthStencilSurface(nullptr);
		const struct
		{
			D3DRENDERSTATETYPE state;
			DWORD value;
		} states[] = {
			{ D3DRS_ZENABLE, D3DZB_FALSE }, { D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_ALPHABLENDENABLE, FALSE }, { D3DRS_ALPHATESTENABLE, FALSE },
			{ D3DRS_STENCILENABLE, FALSE }, { D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_FILLMODE, D3DFILL_SOLID },
			{ D3DRS_COLORWRITEENABLE, 0xF }, { D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_SEPARATEALPHABLENDENABLE, FALSE },
			{ D3DRS_BLENDOP, D3DBLENDOP_ADD }, { D3DRS_SRCBLEND, D3DBLEND_ONE }, { D3DRS_DESTBLEND, D3DBLEND_ONE },
		};
		for (const auto& entry : states)
		{
			device_->SetRenderState(entry.state, entry.value);
		}
		for (DWORD sampler = 0; sampler < sampler_count; ++sampler)
		{
			device_->SetSamplerState(sampler, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
			device_->SetSamplerState(sampler, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
			device_->SetSamplerState(sampler, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
			device_->SetSamplerState(sampler, D3DSAMP_MINFILTER, D3DTEXF_POINT);
			device_->SetSamplerState(sampler, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
			device_->SetSamplerState(sampler, D3DSAMP_SRGBTEXTURE, FALSE);
		}
		device_->SetVertexDeclaration(declaration_);
		device_->SetVertexShader(shader_);
	}

	void Painter::end()
	{
		device_->SetRenderTarget(0, old_target_);
		device_->SetDepthStencilSurface(old_depth_);
		saved_state_->Apply();
		release(old_target_);
		release(old_depth_);
	}

	void Painter::draw(IDirect3DSurface9* target, const int32_t (&rect)[4])
	{
		device_->SetRenderTarget(0, target);
		const D3DVIEWPORT9 viewport { static_cast<DWORD>(rect[0]), static_cast<DWORD>(rect[1]), static_cast<DWORD>(rect[2]), static_cast<DWORD>(rect[3]), 0.0f, 1.0f };
		device_->SetViewport(&viewport);
		// One triangle over the whole view, past its edges by more than half a pixel.
		const float vertices[3][4] = { { -1.1f, 1.1f, 0.0f, 1.0f }, { 3.5f, 1.1f, 0.0f, 1.0f }, { -1.1f, -3.5f, 0.0f, 1.0f } };
		device_->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, vertices, sizeof(vertices[0]));
	}

	void Painter::draw_level(IDirect3DSurface9* target, const int32_t (&rect)[4], int level)
	{
		D3DSURFACE_DESC desc {};
		target->GetDesc(&desc);
		const int32_t left = rect[0] >> level;
		const int32_t top = rect[1] >> level;
		draw(target, { left, top, std::max(std::min((rect[0] + rect[2]) >> level, static_cast<int32_t>(desc.Width)) - left, 1),
			std::max(std::min((rect[1] + rect[3]) >> level, static_cast<int32_t>(desc.Height)) - top, 1) });
	}
}
