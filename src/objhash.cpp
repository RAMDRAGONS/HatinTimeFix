#include "objhash.h"

#include "log.h"
#include "sigscan.h"

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <vector>

namespace objhash
{
	namespace
	{
		constexpr uint32_t old_bins = 0x8000;
		constexpr uint32_t new_bins = 1u << 20;
		constexpr uint32_t name_table_rva = 0x116DC60;  // GObjHash
		constexpr uint32_t outer_table_rva = 0x11ADC60; // GObjHashOuter

		enum class Kind
		{
			mask,       // and reg, 7FFFh: imm32
			image_disp, // [imagebase + index*8 + disp32]: the table's RVA
			rip_disp,   // lea reg, [rip + disp32]
			size,       // mov r8d, 40000h before memset: table bytes
		};

		struct Site
		{
			uint32_t rva;
			std::vector<uint8_t> bytes;
			uint8_t operand; // offset of the imm32 or disp32
			Kind kind;
			bool outer;      // which table
		};

		// Every instruction of HatinTimeGame.exe that addresses the tables or masks an index
		// into them: HashObject, UnhashObject, Rename, the object constructor, LoadPackage's
		// duplicate check, both StaticFindObjectFast variants, and the reset in StaticExit.
		const std::vector<Site> sites = {
			{ 0x11A6F1, { 0x81, 0xE1, 0xFF, 0x7F, 0x00, 0x00 }, 2, Kind::mask, false },
			{ 0x11A6FF, { 0x49, 0x8B, 0x84, 0xC8, 0x60, 0xDC, 0x16, 0x01 }, 4, Kind::image_disp, false },
			{ 0x11A70B, { 0x49, 0x89, 0xBC, 0xC8, 0x60, 0xDC, 0x16, 0x01 }, 4, Kind::image_disp, false },
			{ 0x11A729, { 0x81, 0xE2, 0xFF, 0x7F, 0x00, 0x00 }, 2, Kind::mask, true },
			{ 0x11A72F, { 0x49, 0x8B, 0x84, 0xD0, 0x60, 0xDC, 0x1A, 0x01 }, 4, Kind::image_disp, true },
			{ 0x11A73B, { 0x49, 0x89, 0xBC, 0xD0, 0x60, 0xDC, 0x1A, 0x01 }, 4, Kind::image_disp, true },
			{ 0x1236A9, { 0x81, 0xE6, 0xFF, 0x7F, 0x00, 0x00 }, 2, Kind::mask, true },
			{ 0x1236AF, { 0x49, 0x8B, 0xB4, 0xF4, 0x60, 0xDC, 0x1A, 0x01 }, 4, Kind::image_disp, true },
			{ 0x12370C, { 0x81, 0xE6, 0xFF, 0x7F, 0x00, 0x00 }, 2, Kind::mask, false },
			{ 0x123712, { 0x49, 0x8B, 0xB4, 0xF4, 0x60, 0xDC, 0x16, 0x01 }, 4, Kind::image_disp, false },
			{ 0x12533E, { 0x81, 0xE1, 0xFF, 0x7F, 0x00, 0x00 }, 2, Kind::mask, false },
			{ 0x12534B, { 0x49, 0x8B, 0x84, 0xC8, 0x60, 0xDC, 0x16, 0x01 }, 4, Kind::image_disp, false },
			{ 0x125357, { 0x49, 0x89, 0xBC, 0xC8, 0x60, 0xDC, 0x16, 0x01 }, 4, Kind::image_disp, false },
			{ 0x125375, { 0x81, 0xE2, 0xFF, 0x7F, 0x00, 0x00 }, 2, Kind::mask, true },
			{ 0x12537B, { 0x49, 0x8B, 0x84, 0xD0, 0x60, 0xDC, 0x1A, 0x01 }, 4, Kind::image_disp, true },
			{ 0x125387, { 0x49, 0x89, 0xBC, 0xD0, 0x60, 0xDC, 0x1A, 0x01 }, 4, Kind::image_disp, true },
			{ 0x127AA8, { 0x81, 0xE1, 0xFF, 0x7F, 0x00, 0x00 }, 2, Kind::mask, false },
			{ 0x127AB5, { 0x49, 0x8B, 0x84, 0xC8, 0x60, 0xDC, 0x16, 0x01 }, 4, Kind::image_disp, false },
			{ 0x127AC1, { 0x49, 0x89, 0xB4, 0xC8, 0x60, 0xDC, 0x16, 0x01 }, 4, Kind::image_disp, false },
			{ 0x127ADF, { 0x81, 0xE2, 0xFF, 0x7F, 0x00, 0x00 }, 2, Kind::mask, true },
			{ 0x127AE5, { 0x49, 0x8B, 0x84, 0xD0, 0x60, 0xDC, 0x1A, 0x01 }, 4, Kind::image_disp, true },
			{ 0x127AF1, { 0x49, 0x89, 0xB4, 0xD0, 0x60, 0xDC, 0x1A, 0x01 }, 4, Kind::image_disp, true },
			{ 0x129BB7, { 0x81, 0xE1, 0xFF, 0x7F, 0x00, 0x00 }, 2, Kind::mask, true },
			{ 0x129BBD, { 0x48, 0x8B, 0xB4, 0xCE, 0x60, 0xDC, 0x1A, 0x01 }, 4, Kind::image_disp, true },
			{ 0x129C19, { 0x25, 0xFF, 0x7F, 0x00, 0x00 }, 1, Kind::mask, false },
			{ 0x129C1E, { 0x48, 0x8B, 0xB4, 0xC6, 0x60, 0xDC, 0x16, 0x01 }, 4, Kind::image_disp, false },
			{ 0x12DBC6, { 0x25, 0xFF, 0x7F, 0x00, 0x00 }, 1, Kind::mask, false },
			{ 0x12DBCB, { 0x48, 0x8D, 0x1D, 0x8E, 0x00, 0x04, 0x01 }, 3, Kind::rip_disp, false },
			{ 0x12DD64, { 0x41, 0x81, 0xE2, 0xFF, 0x7F, 0x00, 0x00 }, 3, Kind::mask, true },
			{ 0x12DD6B, { 0x4A, 0x8B, 0x9C, 0xD3, 0x60, 0xDC, 0x1A, 0x01 }, 4, Kind::image_disp, true },
			{ 0x12DE22, { 0x25, 0xFF, 0x7F, 0x00, 0x00 }, 1, Kind::mask, false },
			{ 0x12DE27, { 0x48, 0x8B, 0x9C, 0xC3, 0x60, 0xDC, 0x16, 0x01 }, 4, Kind::image_disp, false },
			{ 0x134205, { 0x48, 0x8D, 0x0D, 0x54, 0x9A, 0x03, 0x01 }, 3, Kind::rip_disp, false },
			{ 0x13420C, { 0x41, 0xB8, 0x00, 0x00, 0x04, 0x00 }, 2, Kind::size, false },
			{ 0x134219, { 0x48, 0x8D, 0x0D, 0x40, 0x9A, 0x07, 0x01 }, 3, Kind::rip_disp, true },
			{ 0x134220, { 0x41, 0xB8, 0x00, 0x00, 0x04, 0x00 }, 2, Kind::size, true },
			{ 0x13514F, { 0x4D, 0x8D, 0x82, 0x60, 0xDC, 0x16, 0x01 }, 3, Kind::image_disp, false },
			{ 0x13515D, { 0x81, 0xE2, 0xFF, 0x7F, 0x00, 0x00 }, 2, Kind::mask, false },
			{ 0x135190, { 0x49, 0x8D, 0x82, 0x60, 0xDC, 0x1A, 0x01 }, 3, Kind::image_disp, true },
			{ 0x1351AA, { 0x81, 0xE2, 0xFF, 0x7F, 0x00, 0x00 }, 2, Kind::mask, true },
		};

		std::vector<uint8_t> with_imm32(const Site& site, uint32_t value)
		{
			std::vector<uint8_t> code = site.bytes;
			std::memcpy(code.data() + site.operand, &value, 4);
			return code;
		}
	}

	void enlarge()
	{
		uintptr_t base = 0;
		uintptr_t end = 0;
		sigscan::main_image(base, end);
		for (const Site& site : sites)
		{
			if (!sigscan::bytes_at(base + site.rva, site.bytes))
			{
				logx::write("object hash: unexpected code at +0x%x; left at %u buckets", site.rva, old_bins);
				return;
			}
		}
		for (uint32_t rva : { name_table_rva, outer_table_rva })
		{
			const auto* table = reinterpret_cast<const void* const*>(base + rva);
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
			const uintptr_t address = base + site.rva;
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
				value = static_cast<uint32_t>(static_cast<int32_t>(table - (address + site.bytes.size())));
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
