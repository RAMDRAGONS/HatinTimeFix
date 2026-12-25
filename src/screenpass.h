#pragma once

#include <windows.h>

#include <d3d9.h>

#include <cstdint>
#include <initializer_list>
#include <string_view>
#include <vector>

// Full-screen Direct3D 9 passes with shaders compiled while the game runs.
namespace screenpass
{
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
		IDirect3DSurface9* surface = nullptr; // the first level

		bool create(IDirect3DDevice9* device, UINT width, UINT height, D3DFORMAT format, UINT levels = 1);
		void destroy();

		// A level cannot be drawn while another one of the same texture is read, so the smaller
		// ones are drawn elsewhere and copied in.
		void copy_level(IDirect3DDevice9* device, UINT level, IDirect3DSurface9* source) const;
	};

	// A depth buffer that shaders can read.
	constexpr D3DFORMAT depth_texture_format = static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z'));

	struct Define
	{
		const char* name;
		const char* value;
	};

	// Thread-safe. Logs under `owner` and returns false on failure.
	bool compile(const char* owner, std::string_view source, const char* function, const char* profile, std::initializer_list<Define> defines,
		std::vector<uint32_t>& out);

	inline const DWORD* words(const std::vector<uint32_t>& code)
	{
		return reinterpret_cast<const DWORD*>(code.data());
	}

	// Draws over a rectangle of a target, and keeps the game's device state across the passes.
	class Painter
	{
	public:
		// `vertex` comes from compile_vertex().
		bool create(IDirect3DDevice9* device, const std::vector<uint32_t>& vertex);
		void destroy();

		// Holds video memory: released before every Reset.
		bool create_saved_state();
		void destroy_saved_state();

		// Between these the depth buffer is unbound, nothing is blended, and every sampler in use
		// reads nearest texels.
		void begin();
		void end();

		void draw(IDirect3DSurface9* target, const int32_t (&rect)[4]);

		// The part of a level of half, quarter and so on size that a rectangle covers.
		void draw_level(IDirect3DSurface9* target, const int32_t (&rect)[4], int level);

	private:
		IDirect3DDevice9* device_ = nullptr;
		IDirect3DVertexShader9* shader_ = nullptr;
		IDirect3DVertexDeclaration9* declaration_ = nullptr;
		IDirect3DStateBlock9* saved_state_ = nullptr;
		IDirect3DSurface9* old_target_ = nullptr;
		IDirect3DSurface9* old_depth_ = nullptr;
	};

	bool compile_vertex(const char* owner, std::vector<uint32_t>& out);
}
