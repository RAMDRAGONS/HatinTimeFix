#pragma once

#include <cstdint>
#include <string>

namespace logx
{
	bool open(const std::wstring& path);
	void close();

	// Seconds since the log was opened.
	double now();

	void write(const char* fmt, ...) __attribute__((format(gnu_printf, 1, 2)));

	std::string narrow(const wchar_t* s);

	// "module.dll+0xRVA" for a code address.
	std::string describe_address(uintptr_t address);

	// The caller's return addresses inside HatinTimeGame.exe, innermost first, as RVAs;
	// entries past the last one found stay 0.
	void capture_exe_stack(uint32_t* frames, size_t count);

	// "rva < rva < rva" for a captured stack.
	std::string describe_exe_stack(const uint32_t* frames, size_t count);
}
