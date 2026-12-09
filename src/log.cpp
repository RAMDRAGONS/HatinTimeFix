#include "log.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace logx
{
	static FILE* file = nullptr;
	static std::mutex mutex;
	static LARGE_INTEGER freq;
	static LARGE_INTEGER start;

	bool open(const std::wstring& path)
	{
		QueryPerformanceFrequency(&freq);
		QueryPerformanceCounter(&start);
		file = _wfopen(path.c_str(), L"w");
		return file != nullptr;
	}

	void close()
	{
		std::lock_guard lock(mutex);
		if (file != nullptr)
		{
			fclose(file);
			file = nullptr;
		}
	}

	double now()
	{
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return static_cast<double>(t.QuadPart - start.QuadPart) / static_cast<double>(freq.QuadPart);
	}

	void write(const char* fmt, ...)
	{
		std::lock_guard lock(mutex);
		if (file == nullptr)
		{
			return;
		}
		fprintf(file, "[%9.3f] ", now());
		va_list args;
		va_start(args, fmt);
		vfprintf(file, fmt, args);
		va_end(args);
		fputc('\n', file);
		// The game can be killed without DLL detach running.
		fflush(file);
	}

	std::string narrow(const wchar_t* s)
	{
		if (s == nullptr)
		{
			return {};
		}
		const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
		if (n <= 1)
		{
			return {};
		}
		std::string out(static_cast<size_t>(n - 1), '\0');
		WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
		return out;
	}

	std::string describe_address(uintptr_t address)
	{
		HMODULE module = nullptr;
		char path[MAX_PATH] = "?";
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(address), &module))
		{
			GetModuleFileNameA(module, path, MAX_PATH);
		}
		const char* name = path;
		for (const char* p = path; *p != '\0'; ++p)
		{
			if (*p == '\\' || *p == '/')
			{
				name = p + 1;
			}
		}
		char text[MAX_PATH + 32];
		std::snprintf(text, sizeof(text), "%s+0x%llx", name,
			static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(module)));
		return text;
	}

	void capture_exe_stack(uint32_t* frames, size_t count)
	{
		static const uintptr_t exe_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
		static const uintptr_t exe_end = [] {
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(exe_base);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(exe_base + dos->e_lfanew);
			return exe_base + nt->OptionalHeader.SizeOfImage;
		}();
		void* raw[16];
		const USHORT n = RtlCaptureStackBackTrace(1, 16, raw, nullptr);
		size_t used = 0;
		for (USHORT i = 0; i < n && used < count; ++i)
		{
			const auto a = reinterpret_cast<uintptr_t>(raw[i]);
			if (a >= exe_base && a < exe_end)
			{
				frames[used++] = static_cast<uint32_t>(a - exe_base);
			}
		}
		for (; used < count; ++used)
		{
			frames[used] = 0;
		}
	}

	std::string describe_exe_stack(const uint32_t* frames, size_t count)
	{
		std::string text;
		char buf[16];
		for (size_t i = 0; i < count && frames[i] != 0; ++i)
		{
			std::snprintf(buf, sizeof(buf), text.empty() ? "%x" : " < %x", frames[i]);
			text += buf;
		}
		return text.empty() ? std::string("(outside the exe)") : text;
	}
}
