#include "census.h"

#include "alloctrack.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "memcrc.h"
#include "modlist.h"
#include "profiler.h"
#include "texstrip.h"
#include "vmtrack.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace census
{
	namespace
	{
		struct Record
		{
			uint8_t* bulk;
			const void* owner;
			uint32_t package;    // index into package_names
			uint64_t bytes;      // ElementCount * ElementSize when serialized
			bool read_inline;    // payload was read into memory during the load
			uint64_t fingerprint; // of the payload as read; 0 when not read
		};

		std::mutex mutex;

		struct ShaderTotals
		{
			uint64_t count = 0;
			uint64_t bytes = 0;
			uint64_t duplicate_count = 0;
			uint64_t duplicate_bytes = 0;
		};
		ShaderTotals shaders;
		// CRC32C and length of every distinct bytecode seen.
		std::unordered_set<uint64_t> shader_codes;
		std::atomic<uint64_t> shader_refs { 0 };
		std::vector<Record> records;
		std::unordered_map<const uint8_t*, size_t> by_bulk;
		// Packages are the mod startup packages being loaded when the payload was read: a
		// script package's forced exports keep their original outermost package, whose name
		// is not a mod package.
		std::vector<std::string> package_names;
		std::unordered_map<std::wstring, uint32_t> package_ids;
		std::unordered_map<const void*, std::string> names;
		double last_report = -1.0e9;

		double mb(uint64_t bytes)
		{
			return static_cast<double>(bytes) / (1024.0 * 1024.0);
		}

		const std::string& cached_name(const void* object)
		{
			auto it = names.find(object);
			if (it == names.end())
			{
				it = names.emplace(object, logx::narrow(game::object_name(object).c_str())).first;
			}
			return it->second;
		}

		bool is_a(const void* klass, const char* base)
		{
			for (const void* c = klass; c != nullptr; c = ue3::object::field<const void*>(c, ue3::object::super_struct))
			{
				if (cached_name(c) == base)
				{
					return true;
				}
			}
			return false;
		}

		// Size plus three 256-byte samples: enough to tell copies of one asset apart from
		// different assets without hashing gigabytes during the load.
		uint64_t fingerprint(const uint8_t* data, uint64_t bytes)
		{
			uint64_t h = 1469598103934665603ull ^ bytes;
			for (const uint64_t offset : { uint64_t { 0 }, bytes / 2, bytes > 256 ? bytes - 256 : 0 })
			{
				for (uint64_t i = offset; i < std::min(bytes, offset + 256); ++i)
				{
					h = (h ^ data[i]) * 1099511628211ull;
				}
			}
			return h | 1;
		}

		uint64_t held(const Record& r)
		{
			return ue3::object::field<const void*>(r.bulk, ue3::bulk::data) != nullptr ? r.bytes : 0;
		}

		struct Totals
		{
			int count = 0;
			uint64_t bytes = 0;
			uint64_t read_inline = 0;
			uint64_t held = 0;
			uint64_t duplicate = 0; // resident and identical to an earlier payload
		};

		struct MaterialMaps
		{
			struct Kind
			{
				uint64_t count = 0;
				double seconds = 0.0;
			};
			Kind fresh;
			Kind registered;
			uint64_t merges = 0;
			uint64_t merges_adding = 0;
			uint64_t shaders_added = 0;
			uint64_t mesh_maps_added = 0;
		} material_maps;
	}

	void on_bulk_serialized(uint8_t* bulk, uint8_t* archive, void* owner)
	{
		if (owner == nullptr || ue3::object::field<int32_t>(archive, ue3::archive::is_loading) == 0)
		{
			return;
		}
		const wchar_t* loading = hooks::loading_package();
		if (loading == nullptr || !modlist::is_mod_startup_package(loading))
		{
			return;
		}
		std::lock_guard lock(mutex);
		auto [id, added] = package_ids.try_emplace(loading, static_cast<uint32_t>(package_names.size()));
		if (added)
		{
			package_names.push_back(logx::narrow(loading));
		}
		const uint32_t package = id->second;
		const int32_t count = ue3::object::field<int32_t>(bulk, ue3::bulk::element_count);
		const uint64_t bytes = count > 0 ? static_cast<uint64_t>(count) * ue3::bulk::element_size(bulk) : 0;
		const auto* data = ue3::object::field<const uint8_t*>(bulk, ue3::bulk::data);
		const Record record { bulk, owner, package, bytes, data != nullptr, data != nullptr && bytes != 0 ? fingerprint(data, bytes) : 0 };
		auto it = by_bulk.find(bulk);
		if (it != by_bulk.end())
		{
			records[it->second] = record;
			return;
		}
		by_bulk.emplace(bulk, records.size());
		records.push_back(record);
	}

	void on_shader_added(const uint8_t* shader)
	{
		const auto& code = ue3::object::field<ue3::TArray<uint8_t>>(shader, ue3::shader::code);
		if (code.data == nullptr || code.num <= 0)
		{
			return;
		}
		const uint64_t bytes = static_cast<uint64_t>(code.num);
		const uint64_t key = static_cast<uint64_t>(memcrc::crc32c(code.data, bytes, 0xFFFFFFFF)) << 32 | (bytes & 0xFFFFFFFF);
		std::lock_guard lock(mutex);
		++shaders.count;
		shaders.bytes += bytes;
		if (!shader_codes.insert(key).second)
		{
			++shaders.duplicate_count;
			shaders.duplicate_bytes += bytes;
		}
	}

	void on_shader_ref()
	{
		shader_refs.fetch_add(1, std::memory_order_relaxed);
	}

	void on_material_map_loaded(bool registered, double seconds)
	{
		std::lock_guard lock(mutex);
		MaterialMaps::Kind& kind = registered ? material_maps.registered : material_maps.fresh;
		++kind.count;
		kind.seconds += seconds;
	}

	void on_material_map_merged(uint64_t shaders_added, uint64_t mesh_maps_added)
	{
		std::lock_guard lock(mutex);
		++material_maps.merges;
		material_maps.merges_adding += shaders_added != 0 || mesh_maps_added != 0;
		material_maps.shaders_added += shaders_added;
		material_maps.mesh_maps_added += mesh_maps_added;
	}

	void report(const char* label)
	{
		std::lock_guard lock(mutex);
		last_report = logx::now();
		const profiler::Memory m = profiler::memory();
		logx::write("==== census: %s ====", label);
		logx::write("process: commit %.0f MB, working set %.0f MB; %lld objects", mb(m.commit), mb(m.working_set),
			static_cast<long long>(game::object_count()));
		if (game::sym.name_to_string == nullptr)
		{
			logx::write("FName::ToString unresolved; no census");
			return;
		}

		Totals all;
		std::map<std::string, Totals> by_class;
		std::vector<Totals> by_package(package_names.size());
		std::unordered_set<const void*> textures;
		for (const Record& r : records)
		{
			if (is_a(ue3::object::field<const void*>(r.owner, ue3::object::klass), "Texture2D"))
			{
				textures.insert(r.owner);
			}
		}
		// Textures drop mips above their LOD limit after loading, freeing those mips' bulk
		// data; only payloads still in a mip array may be read.
		std::unordered_set<const uint8_t*> live_mips;
		for (const void* tex : textures)
		{
			const auto& array = ue3::object::field<ue3::TArray<uint8_t*>>(tex, ue3::texture2d::mips);
			for (int32_t i = 0; i < array.num && array.data != nullptr; ++i)
			{
				live_mips.insert(array.data[i]);
			}
		}
		uint64_t dropped_mips = 0;
		std::unordered_set<uint64_t> fingerprints;
		for (const Record& r : records)
		{
			const bool freed = textures.count(r.owner) != 0 && live_mips.count(r.bulk) == 0;
			dropped_mips += freed ? r.bytes : 0;
			const uint64_t h = freed ? 0 : held(r);
			const bool duplicate = !freed && r.fingerprint != 0 && !fingerprints.insert(r.fingerprint).second;
			for (Totals* t : { &all, &by_class[cached_name(ue3::object::field<const void*>(r.owner, ue3::object::klass))], &by_package[r.package] })
			{
				++t->count;
				t->bytes += r.bytes;
				t->read_inline += r.read_inline ? r.bytes : 0;
				t->held += h;
				t->duplicate += duplicate ? r.bytes : 0;
			}
		}
		logx::write("mod package payloads: %d from %zu packages, %.0f MB; %.0f MB read during load, %.0f MB held now; %.0f MB were texture mips dropped after load",
			all.count, package_names.size(), mb(all.bytes), mb(all.read_inline), mb(all.held), mb(dropped_mips));
		const texstrip::Totals source_art = texstrip::source_art_totals();
		logx::write("texture SourceArt: %.0f MB as stored, from %llu textures, skipped while loading (not included)", mb(source_art.bytes),
			static_cast<unsigned long long>(source_art.textures));
		for (const auto& [name, t] : by_class)
		{
			logx::write("  %-28s %7d payloads %9.1f MB, read %9.1f MB, held %9.1f MB, copies of another payload %9.1f MB", name.c_str(), t.count,
				mb(t.bytes), mb(t.read_inline), mb(t.held), mb(t.duplicate));
		}

		// Split by whether a texture got a render resource (CreateResource frees the CPU
		// copies it uploads), whether it streams, and pixel format.
		struct TextureGroup
		{
			int count = 0;
			uint64_t resident = 0;
			uint64_t held_resident = 0;
			uint64_t held_streamed_out = 0;
			uint64_t pending_upload = 0; // mip data in the resource, waiting for InitRHI
		};
		std::map<std::string, TextureGroup> texture_groups;
		// Resident mip bytes by the mip's larger dimension, as a log2 bucket.
		uint64_t resident_by_size[16] = {};
		for (const void* tex : textures)
		{
			const int32_t size_x = ue3::object::field<int32_t>(tex, ue3::texture2d::size_x);
			const int32_t size_y = ue3::object::field<int32_t>(tex, ue3::texture2d::size_y);
			const auto* resource = ue3::object::field<const uint8_t*>(tex, ue3::texture2d::resource);
			const bool rhi = resource != nullptr && ue3::object::field<const void*>(resource, ue3::texture2d_resource::rhi_texture) != nullptr;
			const bool streamable = (ue3::object::field<uint32_t>(tex, ue3::texture2d::stream_flags) & 2) != 0;
			char key[112];
			snprintf(key, sizeof(key), "%s, %s, LOD group %u", resource == nullptr ? "no resource" : rhi ? "RHI texture" : "no RHI texture yet",
				streamable ? "streamable" : "not streamable", ue3::object::field<uint8_t>(tex, ue3::texture2d::lod_group));
			TextureGroup& g = texture_groups[key];
			++g.count;
			const auto* mips = ue3::object::field<uint8_t* const*>(tex, ue3::texture2d::mips);
			const int32_t num = ue3::object::field<int32_t>(tex, ue3::texture2d::num_mips);
			const int32_t resident = ue3::object::field<int32_t>(tex, ue3::texture2d::resident_mips);
			const auto* pending = resource != nullptr ? reinterpret_cast<void* const*>(resource + ue3::texture2d_resource::mip_data) : nullptr;
			for (int32_t i = 0; i < num && mips != nullptr; ++i)
			{
				auto it = by_bulk.find(mips[i]);
				if (it == by_bulk.end())
				{
					continue;
				}
				const Record& r = records[it->second];
				const bool in_gpu = i >= num - resident;
				g.resident += in_gpu ? r.bytes : 0;
				if (in_gpu)
				{
					const int32_t dim = std::max(std::max(size_x >> i, size_y >> i), 1);
					resident_by_size[std::min(31 - __builtin_clz(static_cast<uint32_t>(dim)), 15)] += r.bytes;
				}
				(in_gpu ? g.held_resident : g.held_streamed_out) += held(r);
				if (pending != nullptr && i < 14 && pending[i] != nullptr)
				{
					g.pending_upload += r.bytes;
				}
			}
		}
		logx::write("mod textures: %zu", textures.size());
		for (const auto& [key, g] : texture_groups)
		{
			logx::write("  %-56s %6d textures, resident mips %8.1f MB; CPU copies: %8.1f MB awaiting upload, bulk held %8.1f MB resident, %8.1f MB streamed out",
				key.c_str(), g.count, mb(g.resident), mb(g.pending_upload), mb(g.held_resident), mb(g.held_streamed_out));
		}
		std::string sizes;
		for (int bucket = 15; bucket >= 0; --bucket)
		{
			if (resident_by_size[bucket] != 0)
			{
				char part[48];
				snprintf(part, sizeof(part), "%s%d: %.0f MB", sizes.empty() ? "" : ", ", 1 << bucket, mb(resident_by_size[bucket]));
				sizes += part;
			}
		}
		logx::write("mod texture mips on the GPU by size: %s", sizes.c_str());
		logx::write("material shader maps: %llu new (%.2f s), %llu already registered (%.2f s deserializing them); %llu merges, %llu added "
					"something: %llu shaders, %llu vertex factory maps",
			static_cast<unsigned long long>(material_maps.fresh.count), material_maps.fresh.seconds,
			static_cast<unsigned long long>(material_maps.registered.count), material_maps.registered.seconds,
			static_cast<unsigned long long>(material_maps.merges), static_cast<unsigned long long>(material_maps.merges_adding),
			static_cast<unsigned long long>(material_maps.shaders_added), static_cast<unsigned long long>(material_maps.mesh_maps_added));
		logx::write("shaders loaded: %llu holding %.0f MB of bytecode; %llu of them (%.0f MB) repeat another shader's bytecode exactly; "
					"%llu shader references read from shader maps",
			static_cast<unsigned long long>(shaders.count), mb(shaders.bytes), static_cast<unsigned long long>(shaders.duplicate_count),
			mb(shaders.duplicate_bytes), static_cast<unsigned long long>(shader_refs.load()));

		std::vector<uint32_t> order(package_names.size());
		for (uint32_t i = 0; i < order.size(); ++i)
		{
			order[i] = i;
		}
		std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return by_package[a].held > by_package[b].held; });
		logx::write("mod packages holding the most payload bytes:");
		for (size_t i = 0; i < std::min<size_t>(15, order.size()); ++i)
		{
			const Totals& t = by_package[order[i]];
			logx::write("  %9.1f MB held of %9.1f MB  %s", mb(t.held), mb(t.bytes), package_names[order[i]].c_str());
		}
		alloctrack::report();
		vmtrack::report();
	}

	void maybe_report(const char* label, double min_interval_seconds)
	{
		if (logx::now() - last_report >= min_interval_seconds)
		{
			report(label);
		}
	}
}
