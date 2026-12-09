#include "memcrc.h"

#include "log.h"

#include <cpuid.h>
#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <mutex>

namespace memcrc
{
	namespace
	{
		const uint32_t* base = nullptr;
		// tables[k][i]: CRC contribution of byte i followed by k zero bytes.
		uint32_t tables[16][256];
		std::atomic<bool> ready { false };
		std::once_flag built;

		// Carry-less multiply folding constants, x^n mod P for the engine's polynomial.
		bool use_clmul = false;
		uint64_t k128_lo, k128_hi, k512_lo, k512_hi;

		uint32_t load_be(const uint8_t* p)
		{
			return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 | p[3];
		}

		uint32_t bytewise(const uint32_t* table, const uint8_t* p, size_t n, uint32_t crc)
		{
			for (size_t i = 0; i < n; ++i)
			{
				crc = (crc << 8) ^ table[(crc >> 24) ^ p[i]];
			}
			return crc;
		}

		// Register in, register out (no inversion).
		uint32_t sliced(const uint8_t* p, size_t n, uint32_t crc)
		{
			const auto& t = tables;
			while (n >= 16)
			{
				const uint32_t a = crc ^ load_be(p);
				const uint32_t b = load_be(p + 4);
				const uint32_t c = load_be(p + 8);
				const uint32_t d = load_be(p + 12);
				crc = t[15][a >> 24] ^ t[14][(a >> 16) & 0xFF] ^ t[13][(a >> 8) & 0xFF] ^ t[12][a & 0xFF]
					^ t[11][b >> 24] ^ t[10][(b >> 16) & 0xFF] ^ t[9][(b >> 8) & 0xFF] ^ t[8][b & 0xFF]
					^ t[7][c >> 24] ^ t[6][(c >> 16) & 0xFF] ^ t[5][(c >> 8) & 0xFF] ^ t[4][c & 0xFF]
					^ t[3][d >> 24] ^ t[2][(d >> 16) & 0xFF] ^ t[1][(d >> 8) & 0xFF] ^ t[0][d & 0xFF];
				p += 16;
				n -= 16;
			}
			return bytewise(t[0], p, n, crc);
		}

		uint64_t x_pow_mod(unsigned n, uint64_t poly)
		{
			uint64_t r = 1;
			for (unsigned i = 0; i < n; ++i)
			{
				r <<= 1;
				if ((r & 0x100000000ull) != 0)
				{
					r ^= poly;
				}
			}
			return r;
		}

		__attribute__((target("pclmul,ssse3"))) __m128i load(const uint8_t* p)
		{
			const __m128i swap = _mm_setr_epi8(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);
			return _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), swap);
		}

		__attribute__((target("pclmul,ssse3"))) __m128i fold(__m128i x, __m128i k, __m128i next)
		{
			return _mm_xor_si128(_mm_xor_si128(_mm_clmulepi64_si128(x, k, 0x11), _mm_clmulepi64_si128(x, k, 0x00)), next);
		}

		// The message as one polynomial, first byte highest: folding 128-bit blocks keeps a
		// 128-bit value congruent to everything read so far, and the register is the CRC
		// of those 16 bytes. Starting the register at `crc` equals XORing it into the
		// first four bytes. Consumes whole 16-byte blocks; needs n >= 64.
		__attribute__((target("pclmul,ssse3"))) uint32_t folded(const uint8_t*& p, size_t& n, uint32_t crc)
		{
			__m128i x0 = _mm_xor_si128(load(p), _mm_set_epi32(static_cast<int>(crc), 0, 0, 0));
			__m128i x1 = load(p + 16);
			__m128i x2 = load(p + 32);
			__m128i x3 = load(p + 48);
			p += 64;
			n -= 64;
			const __m128i k512 = _mm_set_epi64x(static_cast<long long>(k512_hi), static_cast<long long>(k512_lo));
			while (n >= 64)
			{
				x0 = fold(x0, k512, load(p));
				x1 = fold(x1, k512, load(p + 16));
				x2 = fold(x2, k512, load(p + 32));
				x3 = fold(x3, k512, load(p + 48));
				p += 64;
				n -= 64;
			}
			const __m128i k128 = _mm_set_epi64x(static_cast<long long>(k128_hi), static_cast<long long>(k128_lo));
			__m128i x = fold(fold(fold(x0, k128, x1), k128, x2), k128, x3);
			while (n >= 16)
			{
				x = fold(x, k128, load(p));
				p += 16;
				n -= 16;
			}
			alignas(16) uint8_t bytes[16];
			_mm_store_si128(reinterpret_cast<__m128i*>(bytes), x);
			std::reverse(bytes, bytes + 16);
			return sliced(bytes, 16, 0);
		}

		bool cpu_has_clmul()
		{
			unsigned a, b, c, d;
			return __get_cpuid(1, &a, &b, &c, &d) && (c & bit_PCLMUL) != 0 && (c & bit_SSSE3) != 0;
		}

		void build()
		{
			for (int i = 0; i < 256; ++i)
			{
				tables[0][i] = base[i];
			}
			for (int k = 1; k < 16; ++k)
			{
				for (int i = 0; i < 256; ++i)
				{
					const uint32_t previous = tables[k - 1][i];
					tables[k][i] = (previous << 8) ^ base[previous >> 24];
				}
			}
			if (cpu_has_clmul())
			{
				// An MSB-first table holds the polynomial at index 1.
				const uint64_t poly = 0x100000000ull | base[1];
				k128_lo = x_pow_mod(128, poly);
				k128_hi = x_pow_mod(192, poly);
				k512_lo = x_pow_mod(512, poly);
				k512_hi = x_pow_mod(576, poly);
				uint8_t sample[300];
				uint32_t state = 0x12345678;
				for (uint8_t& byte : sample)
				{
					state = state * 1664525u + 1013904223u;
					byte = static_cast<uint8_t>(state >> 24);
				}
				bool same = true;
				for (size_t n = 64; n <= sizeof(sample) && same; n += 37)
				{
					const uint8_t* p = sample;
					size_t left = n;
					const uint32_t crc = folded(p, left, 0x9E3779B9u);
					same = sliced(p, left, crc) == sliced(sample, n, 0x9E3779B9u);
				}
				use_clmul = same;
			}
			logx::write("appMemCrc: %s", use_clmul ? "carry-less multiply folding" : "slicing by 16");
			ready.store(true, std::memory_order_release);
		}
	}

	void set_table(const uint32_t* table)
	{
		base = table;
	}

	uint32_t compute(const void* data, int32_t length, uint32_t crc)
	{
		const auto* p = static_cast<const uint8_t*>(data);
		size_t n = length > 0 ? static_cast<size_t>(length) : 0;
		crc = ~crc;
		if (!ready.load(std::memory_order_acquire))
		{
			// The engine fills its table during init; until then use it as it stands.
			if (base[1] == 0)
			{
				return ~bytewise(base, p, n, crc);
			}
			std::call_once(built, &build);
		}
		if (use_clmul && n >= 64)
		{
			crc = folded(p, n, crc);
		}
		return ~sliced(p, n, crc);
	}

	__attribute__((target("sse4.2"))) uint32_t crc32c(const void* data, size_t length, uint32_t crc)
	{
		const auto* p = static_cast<const uint8_t*>(data);
		uint64_t c = crc;
		for (; length >= 8; p += 8, length -= 8)
		{
			uint64_t v;
			std::memcpy(&v, p, 8);
			c = _mm_crc32_u64(c, v);
		}
		for (; length != 0; ++p, --length)
		{
			c = _mm_crc32_u8(static_cast<uint32_t>(c), *p);
		}
		return static_cast<uint32_t>(c);
	}
}
