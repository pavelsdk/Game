#pragma once

/*
	Central Crash Module - unhandled exception capture and crash logging

	Rules
	================================================================================
	- Call Memory_Initialize() first (the log wants its stats), then
			Crash_Initialize(), before any other engine module so early crashes
			are captured too. Crash_Shutdown() before Memory_Shutdown() (the
			module owns no allocator, so the order is only cosmetic).
	- The handler runs on the thread that crashed, while the process is in
			a broken state: it uses only Win32 calls, static state and bounded
			stack buffers (no engine module, no CRT heap, no allocation at
			all). Everything that could fault is wrapped in a guarded frame,
			so a crash inside the handler still leaves a partial log on disk.
	- Logs land in <exe dir>\<Params.Directory> (default "CrashLogs") as
			CrashLog-HHMM-DDMMYYYY.txt; a second crash in the same minute gets
			a "-2" suffix instead of overwriting.
	- One log is written per process, then the process exits: the filter
			never continues execution after the crash. A debugger attached
			still sees the fault first (the filter steps aside).
	- Crash_Mark is thread safe; every other function is main thread only
			(initialize, shutdown, fatal, test).
	- Failures never crash the process: functions return false / NULL /
			0. The module is silent; errors are not routed through the memory
			module's report sink.

	Notes
	================================================================================
	- The log contains: engine build, the exception (code, address, access
			details, registers), the symbolized call stack (dbghelp.dll is
			loaded dynamically at initialization, like the renderer loads
			the Vulkan loader; raw module+offset lines when symbols are
			unavailable), the breadcrumb ring (the last 32 Crash_Mark entries
			with their age), the system description, the loaded module list
			and the memory module state (global stats, per-tag usage and the
			full leak report captured through a temporary report sink).
	- The memory section is written last: when the crash happened inside
			the memory module a query there could hang, and everything valuable
			is on disk before that. Each section is flushed as it completes.
	- dbghelp is opened with deferred symbols (SYMOPT_DEFERRED_LOADS);
			nothing is linked against dbghelp.lib.
	- Crash_Fatal raises a synthetic 0xE0000001 exception carrying the
			reason; it flows through the same log path as hardware faults and
			never returns.
	- Crash_Test dereferences NULL on purpose; call it once to verify the
			whole path (log file, message box, process exit) on a machine.
	- The crash message box is MessageBoxA (user32), not the Ui module:
			windows must not be touched from a foreign thread, and the Ui
			module may be the thing that crashed. Params.Quiet skips the box.

	Build
	================================================================================
	- Part of the Kernel project (Kernel\Crash\Crash.c); include Crash.h
			and link Kernel.lib / import Kernel.dll.
	- Uses kernel32, user32 (message box) and advapi32 (user name); the
			Client project already links all three.
*/

#include "../Memory/Memory.h"

typedef struct CrashParams
{
	STR Directory; // optional log folder, relative to the executable, "CrashLogs" when NULL
	Bool Quiet; // skip the message box, logs are still written
} CrashParams;

/* Install the unhandled exception filter and load dbghelp. Returns false
* only for an internal failure; a missing dbghelp still installs the filter
* (the log then carries raw addresses). Calling it again while initialized
* returns true without touching the state. */
Bool Crash_Initialize(const CrashParams* Params);

/* Remove the filter (restoring the previous one), close dbghelp and zero the
* state (recorded breadcrumbs are dropped). Safe to call twice. */
void Crash_Shutdown();

Bool Crash_IsInitialized();

// Breadcrumbs (thread safe)

/* Copy Text into the ring (truncated to fit). The last 32 entries with their
* age are written into every crash log. */
void Crash_Mark(STR Text);

// Fatal error report

/* Write a crash log for Reason, show the message box and exit the process.
* Never returns. Before Crash_Initialize it just prints and exits. */
void Crash_Fatal(STR Reason);

// Path of the last written log, "" when none was written this process.

STR Crash_GetLastLogPath();

// Deliberate NULL write, to verify the handler on a machine.

void Crash_Test();
