#include "texstream.h"

#include "config.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "preload.h"

#include <windows.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace texstream
{
	namespace
	{
		constexpr uint32_t flag_separate_file = 0x1;
		constexpr uint32_t flag_unused = 0x20;
		constexpr uint32_t flags_compressed = 0x92;   // zlib 0x2, LZO 0x10, LZX 0x80
		constexpr uint8_t group_ui = 16;
		constexpr uint32_t never_stream = 0x100;      // UTexture bitfield at +96
		constexpr int reader_threads = 2;
		constexpr uint32_t max_mips = 14;

		struct Mip
		{
			std::shared_ptr<const std::wstring> package; // file key
			uint32_t offset;
			uint32_t size_on_disk;
			uint32_t bytes;
			uint32_t bulk_flags;
			bool sound;
		};

		bool enabled = false;
		bool groups[256] = {};
		int keep_mips = 7;

		std::mutex mutex;
		std::unordered_map<const uint8_t*, Mip> by_bulk;
		std::unordered_map<std::wstring, std::unordered_map<uint32_t, Mip>> by_file; // key, offset
		std::unordered_map<const uint8_t*, std::shared_ptr<const std::wstring>> linker_files;
		// File name to full key, for streaming requests that name a package by another path;
		// empty when two packages share the name.
		std::unordered_map<std::wstring, std::wstring> by_name;

		std::wstring name_of(const std::wstring& key)
		{
			const size_t slash = key.find_last_of(L"\\/");
			return slash == std::wstring::npos ? key : key.substr(slash + 1);
		}
		std::unordered_map<const uint8_t*, bool> streamable_set; // textures made streamable

		struct Stats
		{
			std::atomic<uint64_t> created_streamable { 0 };
			std::atomic<uint64_t> created_resident { 0 };
			uint64_t textures = 0;
			uint64_t mips = 0;
			uint64_t bytes = 0;
			std::atomic<uint64_t> streamed { 0 };
			std::atomic<uint64_t> streamed_bytes { 0 };
			std::atomic<uint64_t> loaded { 0 };
			std::atomic<uint64_t> loaded_bytes { 0 };
			std::atomic<uint64_t> failures { 0 };
			uint64_t sounds = 0;
			uint64_t sound_bytes = 0;
			std::atomic<uint64_t> sounds_loaded { 0 };
			std::atomic<uint64_t> sounds_loaded_bytes { 0 };
		} stats;

		struct Request
		{
			Mip mip;
			uint8_t* dest;
			uint32_t uncompressed_size;
			volatile int32_t* counter;
		};
		std::mutex queue_mutex;
		std::condition_variable queue_wake;
		std::deque<Request> queue;
		std::atomic<uint64_t> next_id { 0 };

		uint32_t method_of(uint32_t bulk_flags)
		{
			if ((bulk_flags & 0x2) != 0)
			{
				return 1;
			}
			return (bulk_flags & 0x80) != 0 ? 4 : 2;
		}

		// Fills `dest` (the mip's uncompressed size) from the package.
		bool read_mip(const Mip& mip, uint8_t* dest, uint32_t dest_size)
		{
			if ((mip.bulk_flags & flags_compressed) == 0)
			{
				return dest_size == mip.size_on_disk && preload::read_logical(*mip.package, mip.offset, mip.size_on_disk, dest);
			}
			std::vector<uint8_t> packed(mip.size_on_disk);
			return preload::read_logical(*mip.package, mip.offset, mip.size_on_disk, packed.data())
				&& preload::uncompress_chunked(method_of(mip.bulk_flags), packed.data(), packed.size(), dest, dest_size);
		}

		void reader()
		{
			for (;;)
			{
				Request r;
				{
					std::unique_lock lock(queue_mutex);
					queue_wake.wait(lock, [] { return !queue.empty(); });
					r = queue.front();
					queue.pop_front();
				}
				if (!read_mip(r.mip, r.dest, r.uncompressed_size))
				{
					// Black is better than garbage, and the request must still complete.
					std::memset(r.dest, 0, r.uncompressed_size);
					if (stats.failures++ < 20)
					{
						logx::write("texture streaming: reading %u bytes at %u of %ls failed", r.mip.size_on_disk, r.mip.offset, r.mip.package->c_str());
					}
				}
				else
				{
					++stats.streamed;
					stats.streamed_bytes += r.uncompressed_size;
				}
				_InterlockedDecrement(reinterpret_cast<volatile long*>(r.counter));
			}
		}

		// Exact class match: subclasses lay out or fill their bulk data differently.
		bool is_class(std::atomic<const void*>& cache, const void* klass, const wchar_t* name)
		{
			const void* known = cache.load(std::memory_order_relaxed);
			if (known != nullptr)
			{
				return klass == known;
			}
			if (klass == nullptr || game::object_name(klass) != name)
			{
				return false;
			}
			cache.store(klass, std::memory_order_relaxed);
			return true;
		}

		std::atomic<const void*> texture2d_class { nullptr };
		std::atomic<const void*> sound_wave_class { nullptr };

		template <class Fn>
		Fn archive_function(uint8_t* archive, size_t offset)
		{
			return reinterpret_cast<Fn>((*reinterpret_cast<void* const* const*>(archive))[offset / 8]);
		}

		std::shared_ptr<const std::wstring> package_of(const uint8_t* texture)
		{
			const auto* linker = ue3::object::field<const uint8_t*>(texture, ue3::object::linker);
			if (linker == nullptr)
			{
				return nullptr;
			}
			const auto it = linker_files.find(linker);
			if (it != linker_files.end())
			{
				return it->second;
			}
			const auto& filename = ue3::object::field<ue3::FString>(linker, ue3::linker::filename);
			auto key = filename.len() != 0 ? std::make_shared<const std::wstring>(preload::file_key(filename.c_str())) : nullptr;
			linker_files.emplace(linker, key);
			if (key != nullptr)
			{
				const auto [named, added] = by_name.emplace(name_of(*key), *key);
				if (!added && named->second != *key)
				{
					named->second.clear();
				}
			}
			return key;
		}
	}

	bool enable()
	{
		if ((!config::stream_mod_textures && !config::load_mod_sounds_on_demand) || game::sym.uncompress == nullptr)
		{
			return false;
		}
		for (const int g : config::stream_texture_groups)
		{
			if (g >= 0 && g < 256 && g != group_ui && (g < 28 || g > 30))
			{
				groups[g] = true;
			}
		}
		keep_mips = std::max(1, config::stream_keep_mips);
		for (int i = 0; i < reader_threads; ++i)
		{
			std::thread(reader).detach();
		}
		enabled = true;
		return true;
	}

	bool try_defer(uint8_t* bulk, uint8_t* archive, uint8_t* owner, uintptr_t name, uint32_t index)
	{
		if (!enabled || owner == nullptr || ue3::object::field<int32_t>(archive, ue3::archive::is_loading) == 0
			|| ue3::object::field<int32_t>(archive, ue3::archive::byte_swapping) != 0)
		{
			return false;
		}
		// Every bulk data payload passes through here; texture mips carry their mip index,
		// everything else -1.
		const void* klass = ue3::object::field<const void*>(owner, ue3::object::klass);
		bool sound = false;
		if (index < max_mips)
		{
			if (!config::stream_mod_textures || !is_class(texture2d_class, klass, L"Texture2D"))
			{
				return false;
			}
			const auto mips = ue3::object::field<ue3::TArray<uint8_t*>>(owner, ue3::texture2d::mips);
			if (mips.data == nullptr || static_cast<int>(index) >= mips.num - keep_mips || mips.data[index] != bulk
				|| !groups[ue3::object::field<uint8_t>(owner, ue3::texture2d::lod_group)])
			{
				return false;
			}
		}
		else if (config::load_mod_sounds_on_demand && bulk == owner + ue3::sound_wave::compressed_pc_data && is_class(sound_wave_class, klass, L"SoundNodeWave"))
		{
			sound = true;
		}
		else
		{
			return false;
		}

		const auto tell = archive_function<uint32_t (*)(uint8_t*)>(archive, ue3::archive::vtable_tell);
		const auto seek = archive_function<void (*)(uint8_t*, uint32_t)>(archive, ue3::archive::vtable_seek);
		const auto serialize = archive_function<void (*)(uint8_t*, void*, int64_t)>(archive, ue3::archive::vtable_serialize);
		const uint32_t at = tell(archive);
		uint32_t head[2] = {}; // BulkDataFlags, ElementCount
		serialize(archive, head, sizeof(head));
		seek(archive, at);
		if ((head[0] & (flag_separate_file | flag_unused)) != 0 || static_cast<int32_t>(head[1]) <= 0)
		{
			return false;
		}

		std::lock_guard lock(mutex);
		std::shared_ptr<const std::wstring> package = package_of(owner);
		if (package == nullptr)
		{
			return false;
		}
		hooks::original::bulk_serialize(bulk, archive, owner, name, index, 1);
		ue3::object::ref<int32_t>(bulk, ue3::bulk::element_count) = static_cast<int32_t>(head[1]);
		const Mip mip { package, ue3::object::field<uint32_t>(bulk, ue3::bulk::offset_in_file), ue3::object::field<uint32_t>(bulk, ue3::bulk::size_on_disk),
			static_cast<uint32_t>(head[1] * ue3::bulk::element_size(bulk)), ue3::object::field<uint32_t>(bulk, ue3::bulk::flags), sound };
		by_bulk[bulk] = mip;
		if (sound)
		{
			++stats.sounds;
			stats.sound_bytes += mip.bytes;
			return true;
		}
		by_file[*package][mip.offset] = mip;
		if (streamable_set.emplace(owner, true).second)
		{
			++stats.textures;
			// The engine decides streamability in CreateResource; a texture flagged never to
			// stream would keep every mip resident and read the skipped ones synchronously.
			ue3::object::ref<uint32_t>(owner, ue3::texture2d::bitfield) &= ~never_stream;
			ue3::object::ref<uint32_t>(owner, ue3::texture2d::stream_flags) &= ~ue3::texture2d::force_resident;
		}
		++stats.mips;
		stats.bytes += mip.bytes;
		return true;
	}

	bool load(const uint8_t* bulk, void* dest)
	{
		if (!enabled)
		{
			return false;
		}
		Mip mip;
		{
			std::lock_guard lock(mutex);
			const auto it = by_bulk.find(bulk);
			if (it == by_bulk.end())
			{
				return false;
			}
			mip = it->second;
		}
		auto* out = static_cast<uint8_t*>(dest);
		if (!read_mip(mip, out, mip.bytes))
		{
			std::memset(out, 0, mip.bytes);
			if (stats.failures++ < 20)
			{
				logx::write("%ls: loading %u bytes at %u of %ls failed", mip.sound ? L"sounds on demand" : L"texture streaming", mip.size_on_disk, mip.offset,
					mip.package->c_str());
			}
		}
		else if (mip.sound)
		{
			++stats.sounds_loaded;
			stats.sounds_loaded_bytes += mip.bytes;
		}
		else
		{
			++stats.loaded;
			stats.loaded_bytes += mip.bytes;
		}
		return true;
	}

	bool queue_read(const ue3::FString* filename, uint64_t offset, uint32_t size, uint32_t uncompressed_size, void* dest,
		uint32_t compression, volatile int32_t* counter, uint64_t& id)
	{
		if (!enabled || filename == nullptr || filename->len() == 0 || dest == nullptr || counter == nullptr)
		{
			return false;
		}
		const std::wstring key = preload::file_key(filename->c_str());
		Request r {};
		{
			std::lock_guard lock(mutex);
			auto file = by_file.find(key);
			if (file == by_file.end())
			{
				const auto named = by_name.find(name_of(key));
				if (named == by_name.end() || named->second.empty() || (file = by_file.find(named->second)) == by_file.end())
				{
					return false;
				}
			}
			const auto it = file->second.find(static_cast<uint32_t>(offset));
			if (it == file->second.end() || it->second.size_on_disk != size)
			{
				return false;
			}
			r.mip = it->second;
		}
		r.dest = static_cast<uint8_t*>(dest);
		r.uncompressed_size = compression != 0 ? uncompressed_size : size;
		r.counter = counter;
		{
			std::lock_guard lock(queue_mutex);
			queue.push_back(r);
		}
		queue_wake.notify_one();
		// Kept apart from the engine's ids so its cancels never match ours; a cancelled
		// request still completes, which the engine waits for.
		id = (1ull << 62) | ++next_id;
		return true;
	}

	CreateScope::CreateScope(uint8_t* texture)
	{
		if (!enabled)
		{
			return;
		}
		{
			std::lock_guard lock(mutex);
			if (streamable_set.count(texture) == 0)
			{
				return;
			}
		}
		texture_ = texture;
		auto* linker = ue3::object::field<uint8_t*>(texture, ue3::object::linker);
		package_ = linker != nullptr ? ue3::object::field<uint8_t*>(linker, ue3::linker::root) : nullptr;
		if (package_ != nullptr)
		{
			flags_ = ue3::object::field<uint32_t>(package_, ue3::package::flags);
			ue3::object::ref<uint32_t>(package_, ue3::package::flags) = flags_ & ~ue3::package::cooked;
		}
	}

	CreateScope::~CreateScope()
	{
		if (texture_ == nullptr)
		{
			return;
		}
		if (package_ != nullptr)
		{
			ue3::object::ref<uint32_t>(package_, ue3::package::flags) = flags_;
		}
		const uint32_t flags = ue3::object::field<uint32_t>(texture_, ue3::texture2d::stream_flags);
		const int32_t resident = ue3::object::field<int32_t>(texture_, ue3::texture2d::resident_mips);
		if ((flags & 2) != 0 && resident <= keep_mips)
		{
			++stats.created_streamable;
			return;
		}
		if (stats.created_resident++ < 10)
		{
			logx::write("texture streaming: %ls stayed resident: stream flags 0x%x, texture flags 0x%x, %d of %d mips resident, "
						"file cache name %d, package flags 0x%x",
				game::object_name(texture_).c_str(), flags, ue3::object::field<uint32_t>(texture_, ue3::texture2d::bitfield), resident,
				ue3::object::field<int32_t>(texture_, ue3::texture2d::num_mips), ue3::object::field<int32_t>(texture_, ue3::texture2d::texture_file_cache), flags_);
		}
	}

	int pool_size(int configured)
	{
		static int chosen = [] {
			if (config::stream_pool_size_mb > 0)
			{
				return config::stream_pool_size_mb;
			}
			// Half of the video memory; the base game's own setting was sized for its content alone.
			uint64_t vram = 0;
			if (HMODULE dxgi = LoadLibraryW(L"dxgi.dll"))
			{
				using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
				const auto create = reinterpret_cast<CreateFactoryFn>(reinterpret_cast<void*>(GetProcAddress(dxgi, "CreateDXGIFactory1")));
				IDXGIFactory1* factory = nullptr;
				if (create != nullptr && SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
				{
					IDXGIAdapter1* adapter = nullptr;
					DXGI_ADAPTER_DESC1 desc {};
					if (SUCCEEDED(factory->EnumAdapters1(0, &adapter)) && SUCCEEDED(adapter->GetDesc1(&desc)))
					{
						vram = desc.DedicatedVideoMemory;
					}
					if (adapter != nullptr)
					{
						adapter->Release();
					}
					factory->Release();
				}
				FreeLibrary(dxgi);
			}
			const int mb = vram != 0 ? static_cast<int>(std::min<uint64_t>(vram >> 21, 8192)) : 2048;
			logx::write("texture streaming: pool sized to %d MB (%.0f MB of video memory)", mb, static_cast<double>(vram) / 1048576.0);
			return mb;
		}();
		return std::max(configured, chosen);
	}

	void report()
	{
		if (!enabled)
		{
			return;
		}
		if (config::load_mod_sounds_on_demand)
		{
			logx::write("sounds on demand: %llu mod sounds (%.0f MB) left in packages, %llu read when first played (%.0f MB)",
				static_cast<unsigned long long>(stats.sounds), static_cast<double>(stats.sound_bytes) / 1048576.0,
				static_cast<unsigned long long>(stats.sounds_loaded.load()), static_cast<double>(stats.sounds_loaded_bytes.load()) / 1048576.0);
		}
		if (!config::stream_mod_textures)
		{
			return;
		}
		logx::write("texture streaming: %llu came out streamable, %llu stayed fully resident",
			static_cast<unsigned long long>(stats.created_streamable.load()), static_cast<unsigned long long>(stats.created_resident.load()));
		logx::write("texture streaming: %llu mod textures streamable, %llu mips (%.0f MB) left in packages; %llu streamed in (%.0f MB), "
					"%llu read on demand (%.0f MB), %llu failed",
			static_cast<unsigned long long>(stats.textures), static_cast<unsigned long long>(stats.mips), static_cast<double>(stats.bytes) / 1048576.0,
			static_cast<unsigned long long>(stats.streamed.load()), static_cast<double>(stats.streamed_bytes.load()) / 1048576.0,
			static_cast<unsigned long long>(stats.loaded.load()), static_cast<double>(stats.loaded_bytes.load()) / 1048576.0,
			static_cast<unsigned long long>(stats.failures.load()));
	}
}
