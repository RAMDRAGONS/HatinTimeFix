#pragma once

#include <cstddef>
#include <cstdint>

// appMemCrc processes one byte per table lookup. The shader cache hashes every shader's
// bytecode with it on each insert and again on every rehash, which makes it one of the
// hottest functions during startup. This computes the same CRC sixteen bytes at a time,
// or with carry-less multiplication where the CPU has it.
namespace memcrc
{
	// Replacement for appMemCrc(Data, Length, CRC); `table` is the engine's CRC table.
	void set_table(const uint32_t* table);
	uint32_t compute(const void* data, int32_t length, uint32_t crc);

	// Hardware CRC32C (Castagnoli); needs SSE4.2. `crc` is the running value, not inverted.
	uint32_t crc32c(const void* data, size_t length, uint32_t crc);
}
