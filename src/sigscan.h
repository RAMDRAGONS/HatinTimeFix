#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace sigscan
{
	struct Pattern
	{
		std::vector<uint8_t> bytes;
		std::vector<bool> mask; // true: byte must match
	};

	// "48 8B ? ? 0F" style; the first byte may not be a wildcard.
	bool parse(const char* text, Pattern& out);

	std::vector<size_t> find_all(const uint8_t* data, size_t size, const Pattern& pattern);

	// Target of a RIP-relative operand whose disp32 sits `disp_offset` bytes into an
	// instruction of `insn_len` bytes at `insn`.
	uintptr_t rip_target(uintptr_t insn, size_t disp_offset, size_t insn_len);

	bool bytes_at(uintptr_t address, const std::vector<uint8_t>& expected);

	// The game executable's mapped range.
	void main_image(uintptr_t& base, uintptr_t& end);

	// The game executable's .text section; false when it has none.
	bool main_text(const uint8_t*& data, size_t& size);

	// Memory within rel32 reach (2 GB) of an image spanning [image_base, image_end).
	void* allocate_near(uintptr_t image_base, uintptr_t image_end, size_t bytes, uint32_t protect);

	// Overwrites code at `address`.
	bool write_code(uintptr_t address, const std::vector<uint8_t>& bytes);
}
