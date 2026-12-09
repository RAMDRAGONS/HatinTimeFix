#include "crashlog.h"

#include "log.h"

#include <windows.h>

#include <atomic>
#include <cstdint>

namespace crashlog
{
	namespace
	{
		std::atomic<int> reported { 0 };
		constexpr int max_reports = 4;

		bool fatal(DWORD code)
		{
			switch (code)
			{
			case EXCEPTION_ACCESS_VIOLATION:
			case EXCEPTION_ILLEGAL_INSTRUCTION:
			case EXCEPTION_PRIV_INSTRUCTION:
			case EXCEPTION_INT_DIVIDE_BY_ZERO:
			case EXCEPTION_STACK_OVERFLOW:
			case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
			case STATUS_HEAP_CORRUPTION:
				return true;
			default:
				return false;
			}
		}

		// First-chance, so an exception the game catches itself is logged too; it still
		// goes on to the engine's handlers unchanged.
		LONG CALLBACK handler(EXCEPTION_POINTERS* info)
		{
			const EXCEPTION_RECORD* record = info->ExceptionRecord;
			if (!fatal(record->ExceptionCode) || reported.fetch_add(1) >= max_reports)
			{
				return EXCEPTION_CONTINUE_SEARCH;
			}
			const CONTEXT& c = *info->ContextRecord;
			const auto pc = reinterpret_cast<uintptr_t>(record->ExceptionAddress);
			logx::write("crash: exception 0x%08lx at %s (thread %lu)", record->ExceptionCode, logx::describe_address(pc).c_str(), GetCurrentThreadId());
			if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2)
			{
				const char* kind = record->ExceptionInformation[0] == 0 ? "reading" : record->ExceptionInformation[0] == 1 ? "writing" : "executing";
				logx::write("crash: %s address %016llx", kind, static_cast<unsigned long long>(record->ExceptionInformation[1]));
			}
			logx::write("crash: rax %016llx rbx %016llx rcx %016llx rdx %016llx", c.Rax, c.Rbx, c.Rcx, c.Rdx);
			logx::write("crash: rsi %016llx rdi %016llx rbp %016llx rsp %016llx", c.Rsi, c.Rdi, c.Rbp, c.Rsp);
			logx::write("crash: r8  %016llx r9  %016llx r10 %016llx r11 %016llx", c.R8, c.R9, c.R10, c.R11);
			logx::write("crash: r12 %016llx r13 %016llx r14 %016llx r15 %016llx", c.R12, c.R13, c.R14, c.R15);
			if (record->ExceptionCode == EXCEPTION_STACK_OVERFLOW)
			{
				return EXCEPTION_CONTINUE_SEARCH;
			}

			CONTEXT walk = c;
			for (int frame = 0; frame < 32 && walk.Rip != 0; ++frame)
			{
				logx::write("crash:   #%-2d %s", frame, logx::describe_address(walk.Rip).c_str());
				// Return addresses point past the call; look up the call itself.
				const DWORD64 lookup = frame == 0 ? walk.Rip : walk.Rip - 1;
				DWORD64 base = 0;
				RUNTIME_FUNCTION* function = RtlLookupFunctionEntry(lookup, &base, nullptr);
				if (function == nullptr)
				{
					walk.Rip = *reinterpret_cast<const DWORD64*>(walk.Rsp);
					walk.Rsp += 8;
				}
				else
				{
					void* handler_data = nullptr;
					DWORD64 establisher = 0;
					RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, lookup, function, &walk, &handler_data, &establisher, nullptr);
				}
				if (walk.Rsp == 0 || (walk.Rsp & 7) != 0)
				{
					break;
				}
			}
			return EXCEPTION_CONTINUE_SEARCH;
		}
	}

	void install()
	{
		AddVectoredExceptionHandler(1, &handler);
	}
}
