#pragma once

// Logs the faulting address, registers and call stack of the first few fatal exceptions,
// since under Proton the engine's own crash handler often leaves nothing behind.
namespace crashlog
{
	void install();
}
