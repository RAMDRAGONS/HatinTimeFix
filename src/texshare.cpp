#include "texshare.h"

#include "game.h"
#include "log.h"
#include "memcrc.h"

#include <cpuid.h>

#include <algorithm>
#include <cstring>
#include <atomic>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace texshare
{
	namespace
	{
		constexpr int max_mips = 14; // FTexture2DResource::MipData

		struct Key
		{
			uint64_t content;
			uint64_t bytes;
			uint32_t size_x, size_y, format, num_mips, flags;

			bool operator==(const Key&) const = default;
		};

		struct KeyHash
		{
			size_t operator()(const Key& k) const
			{
				return static_cast<size_t>(k.content ^ (k.bytes * 0x9E3779B97F4A7C15ull) ^ (static_cast<uint64_t>(k.size_x) << 32 | k.size_y)
					^ (static_cast<uint64_t>(k.format) << 40 | static_cast<uint64_t>(k.num_mips) << 20 | k.flags));
			}
		};

		bool enabled = false;
		std::mutex mutex;
		std::vector<const uint8_t*> mod_textures;
		bool prepared = false;

		// Content hash of a texture with a possible twin, over the mips it uploads.
		struct Prepared
		{
			int first;
			int num;
			uint64_t content;
			uint64_t bytes;
		};
		std::unordered_map<const uint8_t*, Prepared> candidates; // by FTexture2DResource*
		// Each entry holds a reference of its own, so a texture stays shareable after the
		// resource that created it releases it.
		std::unordered_map<Key, void*, KeyHash> shared;
		// The key each resource last initialized with, to drop entries nothing uses anymore.
		std::unordered_map<const uint8_t*, Key> resource_keys;
		uint64_t shared_textures = 0;
		uint64_t shared_bytes = 0;
		uint64_t hashed_bytes = 0;
		double hash_seconds = 0.0;

		struct Pending
		{
			uint8_t* resource = nullptr;
			uint64_t content = 0;
			uint64_t bytes = 0;
			bool has_key = false;
			bool took_shared = false;
			Key key {};
		};
		// InitRHI and the CreateTexture2D it calls run on the rendering thread.
		thread_local Pending pending;

		uint8_t* owner_of(const uint8_t* resource)
		{
			return ue3::object::field<uint8_t*>(resource, ue3::texture2d_resource::owner);
		}

		void** mip_data(uint8_t* resource)
		{
			return reinterpret_cast<void**>(resource + ue3::texture2d_resource::mip_data);
		}

		const uint8_t* mip_bulk(const uint8_t* texture, int i)
		{
			return ue3::object::field<const uint8_t* const*>(texture, ue3::texture2d::mips)[i];
		}

		uint64_t mip_bytes(const uint8_t* texture, int i)
		{
			const uint8_t* bulk = mip_bulk(texture, i);
			const int32_t count = ue3::object::field<int32_t>(bulk, ue3::bulk::element_count);
			return count > 0 ? static_cast<uint64_t>(count) * ue3::bulk::element_size(bulk) : 0;
		}

		// Number of mips when every mip from the first uploaded one has a CPU copy, else -1.
		int resident_range(uint8_t* resource, int& first)
		{
			const uint8_t* texture = owner_of(resource);
			first = ue3::object::field<int32_t>(resource, ue3::texture2d_resource::first_mip);
			const int num = ue3::object::field<int32_t>(texture, ue3::texture2d::num_mips);
			if (first < 0 || num > max_mips || first >= num)
			{
				return -1;
			}
			for (int i = first; i < num; ++i)
			{
				if (mip_data(resource)[i] == nullptr || mip_bytes(texture, i) == 0)
				{
					return -1;
				}
			}
			return num;
		}

		uint64_t mix(uint64_t h, uint64_t v)
		{
			h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
			return h * 0xFF51AFD7ED558CCDull;
		}

		// Two CRCs with different polynomials per mip: different data only matches when the
		// difference is a multiple of both. Chunks keep the second pass in cache.
		uint64_t content_hash(uint8_t* resource, int first, int num, uint64_t& bytes)
		{
			constexpr size_t chunk = 128 * 1024;
			const uint8_t* texture = owner_of(resource);
			uint64_t h = 0;
			bytes = 0;
			for (int i = first; i < num; ++i)
			{
				const auto* data = static_cast<const uint8_t*>(mip_data(resource)[i]);
				const uint64_t size = mip_bytes(texture, i);
				uint32_t a = 0;
				uint32_t b = 0xFFFFFFFF;
				for (uint64_t at = 0; at < size; at += chunk)
				{
					const size_t n = static_cast<size_t>(std::min<uint64_t>(chunk, size - at));
					a = memcrc::compute(data + at, static_cast<int32_t>(n), a);
					b = memcrc::crc32c(data + at, n, b);
				}
				h = mix(mix(h, size), static_cast<uint64_t>(a) << 32 | b);
				bytes += size;
			}
			return h;
		}

		uint64_t sample_hash(uint8_t* resource, int first, int num)
		{
			const uint8_t* texture = owner_of(resource);
			uint64_t h = mix(mix(mix(0, ue3::object::field<uint32_t>(texture, ue3::texture2d::size_x)), ue3::object::field<uint32_t>(texture, ue3::texture2d::size_y)),
				static_cast<uint64_t>(ue3::object::field<uint8_t>(texture, ue3::texture2d::format)) << 16 | static_cast<uint64_t>(first) << 8 | static_cast<uint64_t>(num));
			for (int i = first; i < num; ++i)
			{
				const auto* data = static_cast<const uint8_t*>(mip_data(resource)[i]);
				const uint64_t size = mip_bytes(texture, i);
				h = mix(h, size);
				for (const uint64_t at : { uint64_t { 0 }, size / 2, size > 64 ? size - 64 : 0 })
				{
					const size_t n = static_cast<size_t>(std::min<uint64_t>(64, size - at));
					h = mix(h, memcrc::crc32c(data + at, n, 0xFFFFFFFF));
				}
			}
			return h;
		}

		bool is_plain_texture2d(const uint8_t* texture)
		{
			return game::object_name(ue3::object::field<const void*>(texture, ue3::object::klass)) == L"Texture2D";
		}

		// Frees a mip's CPU copy the way FTexture2DResource::GetData does after uploading it.
		void release_mip(uint8_t* resource, int i)
		{
			void*& data = mip_data(resource)[i];
			if (ue3::object::field<int32_t>(mip_bulk(owner_of(resource), i), ue3::bulk::owns_data) != 0)
			{
				game::sym.app_free(data);
			}
			data = nullptr;
		}

		void rhi_call(void* rhi, size_t offset, void* texture)
		{
			reinterpret_cast<void (*)(void*, void*)>((*static_cast<void* const* const*>(rhi))[offset / 8])(rhi, texture);
		}

		int32_t ref_count(void* texture)
		{
			return *reinterpret_cast<volatile int32_t*>(static_cast<uint8_t*>(texture) + ue3::rhi::texture_ref_count);
		}

		// Caller holds `mutex`.
		void forget_resource(void* rhi, const uint8_t* resource)
		{
			const auto previous = resource_keys.find(resource);
			if (previous == resource_keys.end())
			{
				return;
			}
			const auto it = shared.find(previous->second);
			resource_keys.erase(previous);
			// ReleaseRHI dropped the resource's own reference before this InitRHI, so a
			// count of one is the table's and no other texture shares it.
			if (it != shared.end() && ref_count(it->second) == 1)
			{
				rhi_call(rhi, ue3::rhi::release_texture, it->second);
				shared.erase(it);
			}
		}
	}

	void enable(const uint32_t* crc_table)
	{
		unsigned a, b, c, d;
		if (!__get_cpuid(1, &a, &b, &c, &d) || (c & bit_SSE4_2) == 0)
		{
			logx::write("texture sharing: off, the CPU lacks CRC32C");
			return;
		}
		memcrc::set_table(crc_table);
		enabled = true;
	}

	void note_texture(const uint8_t* texture)
	{
		if (!enabled)
		{
			return;
		}
		std::lock_guard lock(mutex);
		if (!prepared)
		{
			mod_textures.push_back(texture);
		}
	}

	void prepare()
	{
		if (!enabled)
		{
			return;
		}
		const double start = logx::now();
		std::vector<const uint8_t*> textures;
		{
			std::lock_guard lock(mutex);
			prepared = true;
			textures.swap(mod_textures);
		}
		std::sort(textures.begin(), textures.end());
		textures.erase(std::unique(textures.begin(), textures.end()), textures.end());

		struct Entry
		{
			uint8_t* resource;
			int first;
			int num;
			Prepared result;
		};
		std::unordered_map<uint64_t, std::vector<Entry>> groups;
		size_t eligible = 0;
		for (const uint8_t* texture : textures)
		{
			auto* resource = ue3::object::field<uint8_t*>(texture, ue3::texture2d::resource);
			// A texture already on the GPU or uploading into preallocated memory is not part
			// of the upload that follows the device's creation.
			if (resource == nullptr || owner_of(resource) != texture || !is_plain_texture2d(texture)
				|| ue3::object::field<const void*>(resource, ue3::texture2d_resource::rhi_texture) != nullptr
				|| ue3::object::field<const void*>(resource, ue3::texture2d_resource::resource_mem) != nullptr)
			{
				continue;
			}
			int first = 0;
			const int num = resident_range(resource, first);
			if (num < 0)
			{
				continue;
			}
			++eligible;
			groups[sample_hash(resource, first, num)].push_back(Entry { resource, first, num, {} });
		}

		std::vector<Entry*> work;
		for (auto& [key, members] : groups)
		{
			if (members.size() >= 2)
			{
				for (Entry& e : members)
				{
					work.push_back(&e);
				}
			}
		}
		std::atomic<size_t> next { 0 };
		const auto worker = [&] {
			for (size_t i = next++; i < work.size(); i = next++)
			{
				Entry& e = *work[i];
				uint64_t bytes = 0;
				const uint64_t content = content_hash(e.resource, e.first, e.num, bytes);
				e.result = Prepared { e.first, e.num, content, bytes };
			}
		};
		const unsigned hash_threads = std::clamp<unsigned>(std::thread::hardware_concurrency(), 1, 16);
		std::vector<std::thread> threads;
		for (unsigned t = 1; t < hash_threads; ++t)
		{
			threads.emplace_back(worker);
		}
		worker();
		for (std::thread& t : threads)
		{
			t.join();
		}

		std::lock_guard lock(mutex);
		for (const Entry* e : work)
		{
			candidates.emplace(e->resource, e->result);
			hashed_bytes += e->result.bytes;
		}
		hash_seconds = logx::now() - start;
		logx::write("texture sharing: %zu of %zu mod textures may have an identical copy; hashed %.0f MB on %u threads in %.2f s",
			work.size(), eligible, static_cast<double>(hashed_bytes) / 1048576.0, hash_threads, hash_seconds);
	}

	InitScope::InitScope(uint8_t* resource)
	{
		pending = Pending {};
		void* rhi = *game::sym.dynamic_rhi;
		if (!enabled || rhi == nullptr)
		{
			return;
		}
		std::lock_guard lock(mutex);
		forget_resource(rhi, resource);
		const auto it = candidates.find(resource);
		if (it == candidates.end() || *game::sym.keep_texture_mip_data != 0)
		{
			return;
		}
		// The hash covers the mips that were resident when it was taken.
		int first = 0;
		if (resident_range(resource, first) != it->second.num || first != it->second.first)
		{
			return;
		}
		pending.resource = resource;
		pending.content = it->second.content;
		pending.bytes = it->second.bytes;
	}

	InitScope::~InitScope()
	{
		const Pending p = pending;
		pending = Pending {};
		if (p.resource == nullptr || !p.has_key)
		{
			return;
		}
		void* texture = ue3::object::field<void*>(p.resource, ue3::texture2d_resource::rhi_texture);
		void* rhi = *game::sym.dynamic_rhi;
		if (texture == nullptr || rhi == nullptr)
		{
			return;
		}
		std::lock_guard lock(mutex);
		if (!p.took_shared && shared.emplace(p.key, texture).second)
		{
			rhi_call(rhi, ue3::rhi::add_texture_ref, texture);
		}
		resource_keys[p.resource] = p.key;
	}

	bool try_share(void* rhi, void** out, uint32_t size_x, uint32_t size_y, uint32_t format, uint32_t num_mips, uint32_t flags)
	{
		Pending& p = pending;
		if (p.resource == nullptr || p.has_key)
		{
			return false;
		}
		p.key = Key { p.content, p.bytes, size_x, size_y, format, num_mips, flags };
		p.has_key = true;
		void* texture = nullptr;
		{
			std::lock_guard lock(mutex);
			const auto it = shared.find(p.key);
			if (it == shared.end())
			{
				return false;
			}
			texture = it->second;
			++shared_textures;
			shared_bytes += p.bytes;
		}
		// The caller's reference, as a newly created texture would carry.
		rhi_call(rhi, ue3::rhi::add_texture_ref, texture);
		*out = texture;
		p.took_shared = true;
		int first = 0;
		const int num = resident_range(p.resource, first);
		for (int i = first; i < num; ++i)
		{
			release_mip(p.resource, i);
		}
		return true;
	}

	void report()
	{
		std::lock_guard lock(mutex);
		if (enabled)
		{
			logx::write("texture sharing: %llu textures use an identical texture's GPU copy, %.0f MB of video memory and uploads saved; "
						"%.0f MB hashed in %.2f s",
				static_cast<unsigned long long>(shared_textures), static_cast<double>(shared_bytes) / 1048576.0,
				static_cast<double>(hashed_bytes) / 1048576.0, hash_seconds);
		}
	}
}
