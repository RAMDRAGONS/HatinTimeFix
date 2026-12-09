#include "cubecapture.h"

#include "log.h"
#include "sigscan.h"

#include <windows.h>

#include <cstring>
#include <unordered_map>
#include <vector>

namespace cubecapture
{
	namespace
	{
		// FSceneCaptureProbe fields read by its UpdateRequired.
		constexpr size_t last_capture_time = 96; // float, world time of the last capture
		constexpr size_t time_between = 100;     // float, 1 / FrameRate; 0 captures once

		// The face loop in CaptureScene: `mov r12d, esi` starts it at face 0 and
		// `cmp r12d, 6` ends it.
		constexpr uintptr_t loop_start = 0x1FB;
		constexpr uintptr_t loop_end = 0x5A0;
		const std::vector<uint8_t> start_code { 0x44, 0x8B, 0xE6, 0x66, 0x44, 0x0F, 0x6F, 0x15 };
		const std::vector<uint8_t> end_code { 0x41, 0x83, 0xFC, 0x06, 0x48, 0x8B, 0x5D, 0x98, 0x0F, 0x8C };

		// In the stub page, so the stubs reach them RIP-relative. Faces [first, last).
		volatile int32_t* first_face = nullptr;
		volatile int32_t* last_face = nullptr;

		std::unordered_map<const uint8_t*, int32_t> next_face; // rendering thread only

		void put32(std::vector<uint8_t>& code, int32_t value)
		{
			const size_t at = code.size();
			code.resize(at + 4);
			std::memcpy(code.data() + at, &value, 4);
		}

		// disp32 from the end of an instruction of `length` bytes at `at` to `target`.
		int32_t rel(uintptr_t at, size_t length, uintptr_t target)
		{
			return static_cast<int32_t>(static_cast<intptr_t>(target) - static_cast<intptr_t>(at + length));
		}
	}

	bool install(uintptr_t capture_scene)
	{
		const uintptr_t start = capture_scene + loop_start;
		const uintptr_t end = capture_scene + loop_end;
		if (!sigscan::bytes_at(start, start_code) || !sigscan::bytes_at(end, end_code))
		{
			logx::write("cube capture: CaptureScene's face loop is not where expected; left alone");
			return false;
		}
		uintptr_t base = 0;
		uintptr_t image_end = 0;
		sigscan::main_image(base, image_end);
		auto* page = static_cast<uint8_t*>(sigscan::allocate_near(base, image_end, 4096, PAGE_EXECUTE_READWRITE));
		if (page == nullptr)
		{
			return false;
		}
		first_face = reinterpret_cast<volatile int32_t*>(page);
		last_face = reinterpret_cast<volatile int32_t*>(page + 4);
		*first_face = 0;
		*last_face = 6;
		const auto first_at = reinterpret_cast<uintptr_t>(first_face);
		const auto last_at = reinterpret_cast<uintptr_t>(last_face);

		// mov r12d, [first]; movdqa xmm10, [original constant]; jmp back
		const uintptr_t stub1 = reinterpret_cast<uintptr_t>(page) + 16;
		const uintptr_t xmm_constant = sigscan::rip_target(start + 3, 5, 9);
		std::vector<uint8_t> code { 0x44, 0x8B, 0x25 };
		put32(code, rel(stub1, 7, first_at));
		code.insert(code.end(), { 0x66, 0x44, 0x0F, 0x6F, 0x15 });
		put32(code, rel(stub1 + 7, 9, xmm_constant));
		code.push_back(0xE9);
		put32(code, rel(stub1 + 16, 5, start + 12));

		// cmp r12d, [last]; mov rbx, [rbp-0x68]; jl loop body; jmp past the loop
		const uintptr_t stub2 = stub1 + code.size();
		const uintptr_t loop_body = sigscan::rip_target(end + 8, 2, 6);
		std::vector<uint8_t> code2 { 0x44, 0x3B, 0x25 };
		put32(code2, rel(stub2, 7, last_at));
		code2.insert(code2.end(), { 0x48, 0x8B, 0x5D, 0x98, 0x0F, 0x8C });
		put32(code2, rel(stub2 + 11, 6, loop_body));
		code2.push_back(0xE9);
		put32(code2, rel(stub2 + 17, 5, end + 14));
		code.insert(code.end(), code2.begin(), code2.end());
		std::memcpy(page + 16, code.data(), code.size());
		FlushInstructionCache(GetCurrentProcess(), page, 4096);

		// jmp rel32, then nops over the rest of the replaced instructions.
		const auto jump = [](uintptr_t at, uintptr_t to, size_t length) {
			std::vector<uint8_t> bytes(length, 0x90);
			bytes[0] = 0xE9;
			const int32_t d = rel(at, 5, to);
			std::memcpy(bytes.data() + 1, &d, 4);
			return bytes;
		};
		const std::vector<uint8_t> jump1 = jump(start, stub1, 12);
		const std::vector<uint8_t> jump2 = jump(end, stub2, 14);
		if (!sigscan::write_code(start, jump1) || !sigscan::write_code(end, jump2))
		{
			return false;
		}
		logx::write("cube capture: scene capture cube maps render one face per update");
		return true;
	}

	Scope::Scope(uint8_t* probe)
	{
		if (first_face == nullptr)
		{
			return;
		}
		float& interval = *reinterpret_cast<float*>(probe + time_between);
		const float last = *reinterpret_cast<const float*>(probe + last_capture_time);
		// Captured once (interval 0), and the first capture, keep all six faces so the cube
		// is never partly empty.
		if (interval <= 0.0f || last <= 0.0f)
		{
			return;
		}
		probe_ = probe;
		interval_ = interval;
		last_capture_ = last;
		interval = interval_ / 6.0f;
		const int32_t face = next_face[probe];
		*first_face = face;
		*last_face = face + 1;
	}

	Scope::~Scope()
	{
		if (probe_ == nullptr)
		{
			return;
		}
		*first_face = 0;
		*last_face = 6;
		*reinterpret_cast<float*>(probe_ + time_between) = interval_;
		if (*reinterpret_cast<const float*>(probe_ + last_capture_time) != last_capture_)
		{
			int32_t& face = next_face[probe_];
			face = (face + 1) % 6;
		}
	}
}
