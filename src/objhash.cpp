#include "objhash.h"

#include "log.h"
#include "sigscan.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace objhash
{
	namespace
	{
		constexpr uint32_t old_bins = 0x8000;
		constexpr uint32_t new_bins = 1u << 20;
		constexpr uint32_t table_stride = old_bins * sizeof(void*); // GObjHashOuter follows GObjHash
		constexpr size_t expected_sites = 40;
		constexpr intptr_t mask_reach = 0x20;

		enum class Kind
		{
			mask,       // and reg, 7FFFh: imm32
			image_disp, // [imagebase + index*8 + disp32]: the table's RVA
			rip_disp,   // lea reg, [rip + disp32]
			size,       // mov r8d, 40000h before memset: table bytes
		};

		struct Site
		{
			uintptr_t address;
			uint8_t length;
			uint8_t operand; // offset of the imm32 or disp32
			Kind kind;
			bool outer;      // which table
		};

		uint32_t read32(const uint8_t* p)
		{
			uint32_t v;
			std::memcpy(&v, p, sizeof(v));
			return v;
		}

		bool is_rex_w(uint8_t b)
		{
			return b >= 0x48 && b <= 0x4F;
		}

		bool is_mov_or_lea(uint8_t b)
		{
			return b == 0x8B || b == 0x89 || b == 0x8D;
		}

		// `and reg, 7FFFh` in its three encodings; returns the instruction length or 0.
		size_t mask_at(const uint8_t* p, const uint8_t* end)
		{
			static const uint8_t imm[] = { 0xFF, 0x7F, 0x00, 0x00 };
			auto imm_at = [&](const uint8_t* q) { return q + 4 <= end && std::memcmp(q, imm, 4) == 0; };
			if (p[0] == 0x25 && imm_at(p + 1))
			{
				return 5;
			}
			if (p[0] == 0x81 && p + 1 < end && (p[1] & 0xF8) == 0xE0 && imm_at(p + 2))
			{
				return 6;
			}
			if (p[0] == 0x41 && p + 2 < end && p[1] == 0x81 && (p[2] & 0xF8) == 0xE0 && imm_at(p + 3))
			{
				return 7;
			}
			return 0;
		}

		// Every instruction that addresses the tables or masks an index into them: HashObject,
		// UnhashObject, Rename, the object constructor, LoadPackage's duplicate check, both
		// StaticFindObjectFast variants, and the reset in StaticExit. Table operands are found by
		// value; the bucket masks sit within a few instructions of the table access they feed.
		bool find_sites(uintptr_t base, uintptr_t& name_table, std::vector<Site>& sites)
		{
			const uint8_t* text = nullptr;
			size_t size = 0;
			if (!sigscan::main_text(text, size))
			{
				logx::write("object hash: no .text section");
				return false;
			}
			const uint8_t* const end = text + size;

			sigscan::Pattern anchor;
			sigscan::parse("25 FF 7F 00 00 48 8D 1D", anchor); // StaticFindObjectFastInternal: and eax, 7FFFh; lea rbx, GObjHash
			const std::vector<size_t> hits = sigscan::find_all(text, size, anchor);
			if (hits.size() != 1)
			{
				logx::write("object hash: %zu table anchors, need exactly 1", hits.size());
				return false;
			}
			name_table = sigscan::rip_target(reinterpret_cast<uintptr_t>(text) + hits[0] + 5, 3, 7);
			const uint32_t rvas[2] = { static_cast<uint32_t>(name_table - base), static_cast<uint32_t>(name_table - base + table_stride) };

			for (const uint8_t* p = text + 4; p + 6 <= end; ++p)
			{
				const uint32_t disp = read32(p);
				for (int outer = 0; outer < 2; ++outer)
				{
					if (disp != rvas[outer])
					{
						continue;
					}
					// [base + index*scale + disp32]: REX, opcode, ModRM (mod 10, rm 100), SIB.
					if (is_rex_w(p[-4]) && is_mov_or_lea(p[-3]) && (p[-2] >> 6) == 2 && (p[-2] & 7) == 4)
					{
						sites.push_back({ reinterpret_cast<uintptr_t>(p - 4), 8, 4, Kind::image_disp, outer != 0 });
					}
					else if (is_rex_w(p[-3]) && is_mov_or_lea(p[-2]) && (p[-1] >> 6) == 2 && (p[-1] & 7) != 4)
					{
						sites.push_back({ reinterpret_cast<uintptr_t>(p - 3), 7, 3, Kind::image_disp, outer != 0 });
					}
				}
				// lea reg, [rip + disp32]
				if ((p[-3] == 0x48 || p[-3] == 0x4C) && p[-2] == 0x8D && (p[-1] & 0xC7) == 0x05)
				{
					const uintptr_t insn = reinterpret_cast<uintptr_t>(p - 3);
					const uintptr_t target = sigscan::rip_target(insn, 3, 7);
					for (int outer = 0; outer < 2; ++outer)
					{
						if (target != base + rvas[outer])
						{
							continue;
						}
						sites.push_back({ insn, 7, 3, Kind::rip_disp, outer != 0 });
						static const uint8_t memset_size[] = { 0x41, 0xB8, 0x00, 0x00, 0x04, 0x00 };
						if (p + 4 + sizeof(memset_size) <= end && std::memcmp(p + 4, memset_size, sizeof(memset_size)) == 0)
						{
							sites.push_back({ insn + 7, 6, 2, Kind::size, outer != 0 });
						}
					}
				}
			}

			std::vector<Site> accesses;
			for (const Site& site : sites)
			{
				const bool reset = site.kind == Kind::rip_disp
					&& std::any_of(sites.begin(), sites.end(), [&](const Site& s) { return s.kind == Kind::size && s.address == site.address + site.length; });
				if (site.kind != Kind::size && !reset)
				{
					accesses.push_back(site);
				}
			}
			std::vector<uintptr_t> masks;
			for (const Site& access : accesses)
			{
				const uint8_t* from = std::max(text, reinterpret_cast<const uint8_t*>(access.address) - mask_reach);
				const uint8_t* to = std::min(end, reinterpret_cast<const uint8_t*>(access.address) + mask_reach);
				for (const uint8_t* p = from; p < to; ++p)
				{
					const size_t length = mask_at(p, end);
					const auto address = reinterpret_cast<uintptr_t>(p);
					if (length == 0)
					{
						continue;
					}
					// The REX form contains the plain form one byte in.
					p += length - 1;
					if (std::find(masks.begin(), masks.end(), address) != masks.end())
					{
						continue;
					}
					masks.push_back(address);
					const Site& nearest = *std::min_element(accesses.begin(), accesses.end(), [&](const Site& a, const Site& b) {
						return std::llabs(static_cast<long long>(a.address - address)) < std::llabs(static_cast<long long>(b.address - address));
					});
					sites.push_back({ address, static_cast<uint8_t>(length), static_cast<uint8_t>(length - 4), Kind::mask, nearest.outer });
				}
			}

			if (sites.size() != expected_sites)
			{
				logx::write("object hash: found %zu table sites, expected %zu", sites.size(), expected_sites);
				return false;
			}
			return true;
		}

		std::vector<uint8_t> with_imm32(const Site& site, uint32_t value)
		{
			std::vector<uint8_t> code(reinterpret_cast<const uint8_t*>(site.address), reinterpret_cast<const uint8_t*>(site.address) + site.length);
			std::memcpy(code.data() + site.operand, &value, 4);
			return code;
		}
	}

	void enlarge()
	{
		uintptr_t base = 0;
		uintptr_t end = 0;
		sigscan::main_image(base, end);
		uintptr_t name_table = 0;
		std::vector<Site> sites;
		if (!find_sites(base, name_table, sites))
		{
			logx::write("object hash: left at %u buckets", old_bins);
			return;
		}
		for (uintptr_t table_address : { name_table, name_table + table_stride })
		{
			const auto* table = reinterpret_cast<const void* const*>(table_address);
			for (uint32_t i = 0; i < old_bins; ++i)
			{
				if (table[i] != nullptr)
				{
					logx::write("object hash: objects already hashed; left at %u buckets", old_bins);
					return;
				}
			}
		}
		const size_t table_bytes = static_cast<size_t>(new_bins) * sizeof(void*);
		auto* tables = static_cast<uint8_t*>(sigscan::allocate_near(base, end, 2 * table_bytes, PAGE_READWRITE));
		if (tables == nullptr)
		{
			logx::write("object hash: no memory within reach of the image; left at %u buckets", old_bins);
			return;
		}
		for (const Site& site : sites)
		{
			const uintptr_t address = site.address;
			const auto table = reinterpret_cast<uintptr_t>(tables + (site.outer ? table_bytes : 0));
			uint32_t value = 0;
			switch (site.kind)
			{
			case Kind::mask:
				value = new_bins - 1;
				break;
			case Kind::image_disp:
				value = static_cast<uint32_t>(table - base);
				break;
			case Kind::rip_disp:
				value = static_cast<uint32_t>(static_cast<int32_t>(table - (address + site.length)));
				break;
			case Kind::size:
				value = static_cast<uint32_t>(table_bytes);
				break;
			}
			sigscan::write_code(address, with_imm32(site, value));
		}
		logx::write("object hash: %u buckets per table (was %u)", new_bins, old_bins);
	}
}
