#pragma once

#include <cstddef>
#include <cstdint>

struct IDirect3DTexture9;

// Unreal Engine 3 types as laid out in HatinTimeGame.exe (64-bit, TCHAR = UTF-16).
namespace ue3
{
	struct FString
	{
		wchar_t* data;
		int32_t num; // includes the terminator
		int32_t max;

		const wchar_t* c_str() const { return (num != 0 && data != nullptr) ? data : L""; }
		int32_t len() const { return num != 0 ? num - 1 : 0; }
	};
	static_assert(sizeof(FString) == 16);

	template <class T>
	struct TArray
	{
		T* data;
		int32_t num;
		int32_t max;
	};
	static_assert(sizeof(TArray<uint8_t>) == 16);

	// GameMod.uc `struct GameModInfo`, as filled by AGameMod::GetGameModInfoFromFile.
	namespace mod_info
	{
		constexpr size_t size = 468;
		constexpr size_t name = 0;
		constexpr size_t first_map = 80;
		constexpr size_t mod_class = 120;  // UClass*, set once the mod's class is loaded
		constexpr size_t package_path = 240;
		constexpr size_t script_package_name = 304;
		constexpr size_t startup_package_names = 320;
		constexpr size_t flags = 352;
		constexpr size_t workshop_id = 376;

		constexpr uint32_t flag_enabled = 0x1;
		constexpr uint32_t flag_dlc = 0x4000;

		inline const FString& str(const uint8_t* mod, size_t offset)
		{
			return *reinterpret_cast<const FString*>(mod + offset);
		}

		inline const TArray<FString>& str_array(const uint8_t* mod, size_t offset)
		{
			return *reinterpret_cast<const TArray<FString>*>(mod + offset);
		}

		inline uint32_t get_flags(const uint8_t* mod)
		{
			return *reinterpret_cast<const uint32_t*>(mod + flags);
		}
	}

	// UObject (64-bit): vtable, HashNext, ObjectFlags, HashOuterNext, StateFrame, _Linker,
	// _LinkerIndex, Index, NetIndex, Outer, Name, Class, ObjectArchetype.
	namespace frame
	{
		constexpr size_t node = 20; // FFrame::Node, the UFunction or UState being run
		constexpr size_t object = 28;
		constexpr size_t code = 36; // const BYTE*, the next bytecode to run
	}

	namespace function
	{
		constexpr size_t parms_size = 0x88;       // bytes of parameters and locals
		constexpr size_t script = 0x8C;           // bytecode, Script.GetData()
		constexpr size_t script_size = 0x94;      // Script.Num()
		constexpr size_t constructor_link = 0xB8; // first UProperty needing destruction
		constexpr size_t function_flags = 0xD0;
		constexpr size_t func = 0xF0;             // native code, ProcessInternal for script functions
		constexpr uint32_t flag_defined = 0x2;
		constexpr uint32_t flag_native = 0x400;
	}

	// UStruct, which UClass and UFunction derive from.
	namespace structure
	{
		constexpr size_t field_next = 0x60; // UField::Next, on the children
		constexpr size_t children = 0x80;   // first UField declared in it
	}

	namespace property
	{
		constexpr size_t element_size = 0x6C;
		constexpr size_t flags = 0x70;
		constexpr size_t offset = 0x8C;
		constexpr size_t constructor_link_next = 0x98;
		constexpr size_t array_inner = 0xA8;      // UArrayProperty::Inner
		constexpr size_t bool_mask = 0xA8;        // UBoolProperty::BitMask, bit in the uint32 at offset
		constexpr uint32_t flag_need_ctor_link = 0x400000;
		// vtable slots
		constexpr size_t copy_complete_value = 0x2C8 / 8;
		constexpr size_t destroy_value = 0x2E0 / 8;
	}

	namespace url
	{
		constexpr size_t map = 36; // FURL::Map, FString
	}

	namespace system
	{
		constexpr size_t localization_paths = 0x12C; // USystem::LocalizationPaths, TArray<FString>
	}

	namespace object
	{
		constexpr size_t flags = 16;  // EObjectFlags, 64-bit; RF_RootSet 0x4000
		constexpr uint64_t root_set = 0x4000; // in flags: never garbage collected
		constexpr size_t index = 56;  // int32 slot in GObjObjects, -1 once destroyed
		constexpr size_t linker = 40; // ULinkerLoad* the object was loaded by
		constexpr size_t outer = 64;  // UObject*
		constexpr size_t name = 72;   // FName
		constexpr size_t klass = 80;  // UClass*
		constexpr size_t super_struct = 120; // UStruct::SuperStruct, on UClass objects
		constexpr size_t class_cast_flags = 0x128; // on UClass objects
		constexpr uint32_t cast_array_property = 0x200000;
		constexpr size_t is_pending_kill = 0x70 / 8; // vtable slot

		template <class T>
		inline T field(const void* object, size_t offset)
		{
			return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(object) + offset);
		}

		template <class T>
		inline T& ref(void* object, size_t offset)
		{
			return *reinterpret_cast<T*>(static_cast<uint8_t*>(object) + offset);
		}
	}

	// FUntypedBulkData: vtable (GetElementSize at slot 2), BulkDataFlags, ElementCount, ...,
	// the loaded copy, and the archive it is attached to for lazy loading.
	namespace bulk
	{
		constexpr size_t flags = 8;          // uint32
		constexpr size_t element_count = 12; // int32
		constexpr size_t offset_in_file = 16; // uint32, position in the package as the linker reads it
		constexpr size_t size_on_disk = 20;  // int32, payload bytes as stored
		constexpr size_t data = 40;          // void*, null when not in memory
		constexpr size_t attached = 52;      // FArchive*, unaligned
		constexpr size_t owns_data = 60;     // UBOOL: data is freed with the bulk data
		constexpr uint32_t flag_separate_file = 0x1; // BULKDATA_StoreInSeparateFile

		inline uint64_t element_size(const uint8_t* b)
		{
			using Fn = int32_t (*)(const uint8_t*);
			const auto fn = reinterpret_cast<Fn>((*reinterpret_cast<void* const* const*>(b))[2]);
			return static_cast<uint64_t>(fn(b));
		}
	}

	// USoundNodeWave fields read by USoundNodeWave::Serialize and the XAudio2 device.
	namespace sound_wave
	{
		constexpr size_t compressed_pc_data = 280; // FByteBulkData, Ogg Vorbis
	}

	// UTexture2D fields read by UTexture2D::CreateResource and FTexture2DResource.
	namespace texture2d
	{
		constexpr size_t resource = 248;       // UTexture::Resource, null until CreateResource ran
		constexpr size_t source_art = 132;     // UTexture::SourceArt, editor-only source image bulk data
		constexpr size_t lod_group = 198;      // TextureGroup, one byte
		constexpr size_t size_x = 444;         // of the first mip
		constexpr size_t size_y = 448;
		constexpr size_t format = 460;         // EPixelFormat, one byte
		constexpr size_t mips = 312;           // TIndirectArray<FTexture2DMipMap>, each mip begins with its bulk data
		constexpr size_t num_mips = 320;
		constexpr size_t bitfield = 96;        // UTexture flags; 0x100 NeverStream
		constexpr size_t stream_flags = 464;   // bit 1: bIsStreamable
		constexpr uint32_t force_resident = 0x40; // keeps every mip resident, like NeverStream
		constexpr size_t texture_file_cache = 472; // FName TextureFileCacheName
		constexpr size_t requested_mips = 496;
		constexpr size_t resident_mips = 500;
	}

	// FTexture2DResource: per-mip data handed over by CreateResource, uploaded and freed by
	// InitRHI, and the RHI texture InitRHI creates.
	namespace texture2d_resource
	{
		constexpr size_t owner = 96;       // UTexture2D*
		constexpr size_t resource_mem = 104; // preallocated memory; null on PC
		constexpr size_t first_mip = 112;  // first mip uploaded
		constexpr size_t mip_data = 132;   // void*[14], CPU copies until InitRHI uploads them
		constexpr size_t rhi_texture = 360; // FTexture2DRHIRef
	}

	namespace shader
	{
		constexpr size_t code = 44;        // TArray<BYTE> bytecode, kept after the RHI shader is created
		constexpr size_t type = 84;        // FShaderType*
	}

	// FD3D9DynamicRHI vtable offsets.
	namespace rhi
	{
		constexpr size_t add_texture_ref = 1424; // AddRef(FTexture2DRHI*)
		constexpr size_t release_texture = 1632; // Release(FTexture2DRHI*)
		constexpr ptrdiff_t texture_ref_count = -12; // int32 before an FTexture2DRHI pointer
	}

	// An entry of the Windows client's list of game controllers.
	namespace pad
	{
		constexpr size_t size = 972;
		constexpr size_t connected = 672; // UBOOL
	}

	namespace engine
	{
		constexpr size_t game_players = 1756; // TArray<ULocalPlayer*>
	}

	// FD3D9DynamicRHI fields.
	namespace rhi_device
	{
		constexpr size_t direct3d = 44;       // IDirect3D9*
		constexpr size_t direct3d_ex = 52;    // IDirect3D9Ex*, null when not in use
		constexpr size_t device = 60;         // IDirect3DDevice9*
		constexpr size_t viewport_count = 92; // int32, the device is destroyed at 0
	}

	// A texture reference points at the interface part of a TD3D9Texture.
	inline IDirect3DTexture9* d3d9_texture(const uint8_t* reference)
	{
		return reference != nullptr ? *reinterpret_cast<IDirect3DTexture9* const*>(reference - 8) : nullptr;
	}

	// FArchive flags read by FUntypedBulkData::Serialize.
	namespace archive
	{
		constexpr size_t is_loading = 20;          // UBOOL
		constexpr size_t allow_lazy_loading = 100; // UBOOL
		constexpr size_t byte_swapping = 76;       // UBOOL
		constexpr size_t vtable_serialize = 8;     // Serialize(void*, int64)
		constexpr size_t vtable_tell = 80;
		constexpr size_t vtable_seek = 104;
	}

	namespace package
	{
		constexpr size_t flags = 280; // PackageFlags
		constexpr uint32_t cooked = 0x8;
	}

	// ULinkerLoad fields read by ULinkerLoad::CreateLoader.
	namespace linker
	{
		constexpr size_t root = 96;             // UPackage* LinkerRoot
		constexpr size_t filename = 424;        // FString
		constexpr size_t load_flags = 592;      // LoadFlags passed to GetPackageLinker
		constexpr size_t use_time_limit = 1728; // set while async loading creates the linker in slices
		constexpr size_t loader = 1640;  // FArchive*, set once the file is open
		constexpr size_t archive = 456;  // the linker's own FArchive base
		constexpr size_t preload_slot = 4; // FArchive::Preload(UObject*) in that base's vtable
	}
}
