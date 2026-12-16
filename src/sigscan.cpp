#include "sigscan.h"

#include <windows.h>

#include <cstring>

namespace sigscan
{
	static int hex_nibble(char c)
	{
		if (c >= '0' && c <= '9')
		{
			return c - '0';
		}
		if (c >= 'a' && c <= 'f')
		{
			return c - 'a' + 10;
		}
		if (c >= 'A' && c <= 'F')
		{
			return c - 'A' + 10;
		}
		return -1;
	}

	bool parse(const char* text, Pattern& out)
	{
		out.bytes.clear();
		out.mask.clear();
		for (const char* p = text; *p != '\0';)
		{
			if (*p == ' ')
			{
				++p;
				continue;
			}
			if (*p == '?')
			{
				out.bytes.push_back(0);
				out.mask.push_back(false);
				p += p[1] == '?' ? 2 : 1;
				continue;
			}
			const int hi = hex_nibble(p[0]);
			const int lo = hi >= 0 ? hex_nibble(p[1]) : -1;
			if (hi < 0 || lo < 0)
			{
				return false;
			}
			out.bytes.push_back(static_cast<uint8_t>(hi << 4 | lo));
			out.mask.push_back(true);
			p += 2;
		}
		return !out.bytes.empty() && out.mask.front();
	}

	std::vector<size_t> find_all(const uint8_t* data, size_t size, const Pattern& pattern)
	{
		std::vector<size_t> hits;
		const size_t n = pattern.bytes.size();
		if (n == 0 || size < n)
		{
			return hits;
		}
		const uint8_t* cur = data;
		const uint8_t* last = data + (size - n);
		while (cur <= last)
		{
			cur = static_cast<const uint8_t*>(memchr(cur, pattern.bytes[0], static_cast<size_t>(last - cur) + 1));
			if (cur == nullptr)
			{
				break;
			}
			bool match = true;
			for (size_t i = 1; i < n; ++i)
			{
				if (pattern.mask[i] && cur[i] != pattern.bytes[i])
				{
					match = false;
					break;
				}
			}
			if (match)
			{
				hits.push_back(static_cast<size_t>(cur - data));
			}
			++cur;
		}
		return hits;
	}

	uintptr_t rip_target(uintptr_t insn, size_t disp_offset, size_t insn_len)
	{
		int32_t disp;
		memcpy(&disp, reinterpret_cast<const void*>(insn + disp_offset), sizeof(disp));
		return insn + insn_len + static_cast<intptr_t>(disp);
	}

	bool bytes_at(uintptr_t address, const std::vector<uint8_t>& expected)
	{
		return memcmp(reinterpret_cast<const void*>(address), expected.data(), expected.size()) == 0;
	}

	void main_image(uintptr_t& base, uintptr_t& end)
	{
		base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
		end = base + nt->OptionalHeader.SizeOfImage;
	}

	bool main_text(const uint8_t*& data, size_t& size)
	{
		const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
		const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
		for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
		{
			if (memcmp(section->Name, ".text", 6) == 0)
			{
				data = base + section->VirtualAddress;
				size = section->Misc.VirtualSize;
				return true;
			}
		}
		return false;
	}

	void* allocate_near(uintptr_t image_base, uintptr_t image_end, size_t bytes, uint32_t protect)
	{
		constexpr uintptr_t granularity = 0x10000;
		const uintptr_t limit = image_base + 0x7F000000 - bytes;
		for (uintptr_t at = (image_end + granularity - 1) & ~(granularity - 1); at < limit; at += granularity)
		{
			if (void* p = VirtualAlloc(reinterpret_cast<void*>(at), bytes, MEM_RESERVE | MEM_COMMIT, protect))
			{
				return p;
			}
		}
		return nullptr;
	}

	bool write_code(uintptr_t address, const std::vector<uint8_t>& bytes)
	{
		auto* target = reinterpret_cast<void*>(address);
		DWORD old = 0;
		if (!VirtualProtect(target, bytes.size(), PAGE_EXECUTE_READWRITE, &old))
		{
			return false;
		}
		memcpy(target, bytes.data(), bytes.size());
		VirtualProtect(target, bytes.size(), old, &old);
		FlushInstructionCache(GetCurrentProcess(), target, bytes.size());
		return true;
	}
}
