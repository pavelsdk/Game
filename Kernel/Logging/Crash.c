/*
	Crash.c - unhandled exception filter and crash log writer. Static state
	only; the handler path uses nothing but Win32 calls and bounded buffers.
*/

#include "Crash.h"
#include "../Kernel.h"
#include "../Utils/Utils.h"

#include <windows.h>
#include <tlhelp32.h>
#include <dbghelp.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

#define CRASH_MARK_COUNT 32
#define CRASH_MARK_TEXT 96
#define CRASH_STACK_FRAMES 64
#define CRASH_MODULE_MAX 512
#define CRASH_SYMBOL_NAME 512
#define CRASH_PATH 1024
#define CRASH_FATAL_CODE 0xE0000001u

// dbghelp exports, resolved dynamically at initialization

typedef BOOL(WINAPI* CrashSymInitializeFn)(HANDLE, PCSTR, BOOL);
typedef BOOL(WINAPI* CrashSymCleanupFn)(HANDLE);
typedef DWORD(WINAPI* CrashSymSetOptionsFn)(DWORD);
typedef BOOL(WINAPI* CrashSymFromAddrFn)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
typedef BOOL(WINAPI* CrashSymLineFn)(HANDLE, DWORD64, PDWORD64, PIMAGEHLP_LINE64);
typedef BOOL(WINAPI* CrashStackWalkFn)(DWORD, HANDLE, HANDLE, LPSTACKFRAME64, PVOID, PVOID, PVOID, PVOID, PVOID);
typedef PVOID(WINAPI* CrashSymFunctionTableFn)(HANDLE, DWORD64, DWORD64);
typedef DWORD64(WINAPI* CrashSymModuleBaseFn)(HANDLE, DWORD64);

// Module state

typedef struct CrashState
{
	volatile long Initialized;
	volatile long InHandler;
	Bool Quiet;
	C8 Directory[MAX_PATH];
	C8 FatalReason[CRASH_MARK_TEXT]; // Crash_Fatal text, shown in the log
	C8 LastLog[CRASH_PATH];
	U64 StartTick; // GetTickCount64 at initialization, breadcrumb offsets
	SRWLOCK MarkLock;
	C8 Marks[CRASH_MARK_COUNT][CRASH_MARK_TEXT];
	U64 MarkTicks[CRASH_MARK_COUNT];
	U32 MarkWrite; // next free slot
	U32 MarkTotal; // total recorded (detects the wrap)
	LPTOP_LEVEL_EXCEPTION_FILTER PreviousFilter;
	HMODULE DbgHelp;
	CrashSymInitializeFn SymInitialize;
	CrashSymCleanupFn SymCleanup;
	CrashSymSetOptionsFn SymSetOptions;
	CrashSymFromAddrFn SymFromAddr;
	CrashSymLineFn SymLineFromAddr;
	CrashStackWalkFn StackWalk;
	CrashSymFunctionTableFn SymFunctionTable;
	CrashSymModuleBaseFn SymModuleBase;
} CrashState;

static CrashState GlobalCrash;

// Buffered log writer (Win32 handle, static buffers survive a blown stack)

typedef struct CrashWriter
{
	HANDLE File;
	C8 Buffer[4096];
	ISize Used;
} CrashWriter;

static CrashWriter GlobalCrashWriter;

// Symbol lookup buffer (static for alignment and stack safety)

typedef struct CrashSymbolBuffer
{
	SYMBOL_INFO Info;
	C8 Name[CRASH_SYMBOL_NAME];
} CrashSymbolBuffer;

static CrashSymbolBuffer GlobalCrashSymbol;

// Module snapshot, captured in the handler before anything is written

typedef struct CrashModuleInfo
{
	U64 Base;
	U64 Size;
	C8 Path[MAX_PATH];
} CrashModuleInfo;

static CrashModuleInfo GlobalCrashModules[CRASH_MODULE_MAX];
static U32 GlobalCrashModuleCount;

// Breadcrumb snapshot (copied out under the mark lock before writing)

typedef struct CrashMarkSnapshot
{
	C8 Texts[CRASH_MARK_COUNT][CRASH_MARK_TEXT];
	U64 Ticks[CRASH_MARK_COUNT];
	U32 Write;
	U32 Total;
} CrashMarkSnapshot;

static CrashMarkSnapshot GlobalCrashMarkSnapshot;

// Small helpers

// Directory of the executable (empty string on failure)
static void CrashExeDirectory(C8* Out, ISize Capacity)
{
	C8* Cut;

	Out[0] = '\0';
	GetModuleFileNameA(NULL, Out, (DWORD)Capacity);
	Cut = Out[0] != '\0' ? strrchr(Out, '\\') : NULL;
	if (Cut)
	{
		*Cut = '\0';
	}
}

static STR CrashPathFileName(STR Path)
{
	const C8* Cut = Path ? strrchr(Path, '\\') : NULL;
	const C8* Slash = Path ? strrchr(Path, '/') : NULL;
	if (Slash > Cut)
	{
		Cut = Slash;
	}
	return Cut ? Cut + 1 : Path;
}

static ISize CrashAppend(C8* Dst, ISize Capacity, const C8* Fmt, ...)
{
	va_list Ap;
	ISize Length = strlen(Dst);
	int N;

	if (Length + 1 >= Capacity)
	{
		return Length;
	}
	va_start(Ap, Fmt);
	N = vsnprintf(Dst + Length, Capacity - Length, Fmt, Ap);
	va_end(Ap);
	if (N < 0)
	{
		return Length;
	}
	if (N > (int)(Capacity - Length - 1))
	{
		N = (int)(Capacity - Length - 1); // vsnprintf returns the untruncated length
	}
	return Length + (ISize)N;
}

// Log writer

static void CrashLog_Flush()
{
	C8* Buffer = GlobalCrashWriter.Buffer;
	ISize* Used = &GlobalCrashWriter.Used;
	DWORD Written;

	if (GlobalCrashWriter.File == INVALID_HANDLE_VALUE || *Used == 0)
	{
		return;
	}
	if (!WriteFile(GlobalCrashWriter.File, Buffer, (DWORD)*Used, &Written, NULL))
	{
		GlobalCrashWriter.File = INVALID_HANDLE_VALUE; // keep going silently
	}
	*Used = 0;
}

static void CrashLog_Write(const C8* Text, ISize Size)
{
	if (GlobalCrashWriter.File == INVALID_HANDLE_VALUE)
	{
		return;
	}
	while (Size > 0)
	{
		ISize Room = (ISize)sizeof(GlobalCrashWriter.Buffer) - GlobalCrashWriter.Used;
		ISize Take = Size < Room ? Size : Room;

		memcpy(GlobalCrashWriter.Buffer + GlobalCrashWriter.Used, Text, Take);
		GlobalCrashWriter.Used += Take;
		Text += Take;
		Size -= Take;
		if (GlobalCrashWriter.Used == (ISize)sizeof(GlobalCrashWriter.Buffer))
		{
			CrashLog_Flush();
		}
	}
}

static void CrashLog_Printf(const C8* Fmt, ...)
{
	C8 Line[1024];
	va_list Ap;
	int N;

	va_start(Ap, Fmt);
	N = vsnprintf(Line, sizeof(Line), Fmt, Ap);
	va_end(Ap);
	if (N <= 0)
	{
		return;
	}
	if (N > (int)sizeof(Line) - 1)
	{
		N = (int)sizeof(Line) - 1;
	}
	CrashLog_Write(Line, (ISize)N);
}

static void CrashLog_Section(STR Title)
{
	CrashLog_Flush();
	CrashLog_Printf("\n%s\n--------------------------------------------------------------------------------\n", Title);
}

// Report sink used to capture the memory module leak report into the log

static void CrashSink(STR Msg)
{
	if (Msg)
	{
		CrashLog_Write(Msg, (ISize)strlen(Msg));
	}
}

// Exception naming

static STR CrashExceptionName(U32 Code)
{
	switch (Code)
	{
	case EXCEPTION_ACCESS_VIOLATION: return "ACCESS_VIOLATION";
	case EXCEPTION_IN_PAGE_ERROR: return "IN_PAGE_ERROR";
	case EXCEPTION_DATATYPE_MISALIGNMENT: return "DATATYPE_MISALIGNMENT";
	case EXCEPTION_BREAKPOINT: return "BREAKPOINT";
	case EXCEPTION_SINGLE_STEP: return "SINGLE_STEP";
	case EXCEPTION_ILLEGAL_INSTRUCTION: return "ILLEGAL_INSTRUCTION";
	case EXCEPTION_INT_DIVIDE_BY_ZERO: return "INT_DIVIDE_BY_ZERO";
	case EXCEPTION_INT_OVERFLOW: return "INT_OVERFLOW";
	case EXCEPTION_PRIV_INSTRUCTION: return "PRIV_INSTRUCTION";
	case EXCEPTION_STACK_OVERFLOW: return "STACK_OVERFLOW";
	case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "FLT_DIVIDE_BY_ZERO";
	case EXCEPTION_FLT_INVALID_OPERATION: return "FLT_INVALID_OPERATION";
	case EXCEPTION_FLT_OVERFLOW: return "FLT_OVERFLOW";
	case 0xC0000008u: return "INVALID_HANDLE";
	case 0xC0000017u: return "NO_MEMORY";
	case 0xC0000135u: return "DLL_NOT_FOUND";
	case 0xC0000139u: return "ENTRYPOINT_NOT_FOUND";
	case 0xC0000142u: return "DLL_INIT_FAILED";
	case 0xC0000374u: return "HEAP_CORRUPTION";
	case 0xC0000409u: return "STACK_BUFFER_OVERRUN";
	case CRASH_FATAL_CODE: return "ENGINE_FATAL";
	default: return "UNKNOWN";
	}
}

// Module snapshot

static void CrashCollectModules()
{
	HANDLE Snapshot;
	MODULEENTRY32W Entry;
	C8 ModulePath[MAX_PATH];

	GlobalCrashModuleCount = 0;
	Snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, 0);
	if (Snapshot == INVALID_HANDLE_VALUE)
	{
		return;
	}
	Entry.dwSize = sizeof(Entry);
	if (Module32First(Snapshot, &Entry))
	{
		do
		{
			if (GlobalCrashModuleCount >= CRASH_MODULE_MAX)
			{
				break;
			}
			if (WideCharToMultiByte(CP_UTF8, 0, Entry.szExePath, -1, ModulePath,
				sizeof(ModulePath), NULL, NULL) == 0)
			{
				ModulePath[0] = '\0'; // conversion failed, keep the row but drop the path
			}
			GlobalCrashModules[GlobalCrashModuleCount].Base = (U64)(UPointer)Entry.modBaseAddr;
			GlobalCrashModules[GlobalCrashModuleCount].Size = (U64)Entry.modBaseSize;
			Utils_CopyString(GlobalCrashModules[GlobalCrashModuleCount].Path, ModulePath, MAX_PATH);
			++GlobalCrashModuleCount;
		} while (Module32Next(Snapshot, &Entry));
	}
	CloseHandle(Snapshot);
}

static I32 CrashModuleFor(U64 Address)
{
	U32 I;

	for (I = 0; I < GlobalCrashModuleCount; ++I)
	{
		if (Address >= GlobalCrashModules[I].Base && Address < GlobalCrashModules[I].Base + GlobalCrashModules[I].Size)
		{
			return (I32)I;
		}
	}
	return -1;
}

static void CrashDescribeModule(U64 Address, C8* Out, ISize Capacity)
{
	I32 Index = CrashModuleFor(Address);

	if (Index < 0)
	{
		Utils_CopyString(Out, "unknown", Capacity);
		return;
	}
	snprintf(Out, Capacity, "%s+0x%llx", CrashPathFileName(GlobalCrashModules[Index].Path),
		(unsigned long long)(Address - GlobalCrashModules[Index].Base));
}

// Symbol description (module line and call stack entries)

static void CrashDescribeSymbol(U64 Address, C8* Out, ISize Capacity)
{
	SYMBOL_INFO* Sym = &GlobalCrashSymbol.Info;
	IMAGEHLP_LINE64 Line;
	DWORD64 Displacement = 0;
	C8 Name[CRASH_SYMBOL_NAME];

	Out[0] = '\0';
	if (GlobalCrash.SymFromAddr == NULL)
	{
		return;
	}
	memset(&GlobalCrashSymbol, 0, sizeof(GlobalCrashSymbol));
	Sym->SizeOfStruct = sizeof(SYMBOL_INFO);
	Sym->MaxNameLen = CRASH_SYMBOL_NAME;
	if (!GlobalCrash.SymFromAddr(GetCurrentProcess(), (DWORD64)Address, &Displacement, Sym))
	{
		return;
	}
	Utils_CopyString(Name, Sym->Name, (ISize)sizeof(Name));
	CrashAppend(Out, Capacity, "%s+0x%llx", Name, (unsigned long long)Displacement);
	if (GlobalCrash.SymLineFromAddr != NULL)
	{
		memset(&Line, 0, sizeof(Line));
		Line.SizeOfStruct = sizeof(Line);
		if (GlobalCrash.SymLineFromAddr(GetCurrentProcess(), (DWORD64)Address, &Displacement, &Line))
		{
			CrashAppend(Out, Capacity, "  %s:%u", Line.FileName ? Line.FileName : "?", Line.LineNumber);
		}
	}
}

static void CrashLog_Symbol(U64 Address)
{
	C8 Line[640];
	C8 ModuleText[192];
	C8 SymbolText[384];

	CrashDescribeModule(Address, ModuleText, (ISize)sizeof(ModuleText));
	CrashDescribeSymbol(Address, SymbolText, (ISize)sizeof(SymbolText));
	snprintf(Line, sizeof(Line), "0x%016llx  %s%s%s\n", (unsigned long long)Address, ModuleText,
		SymbolText[0] != '\0' ? "  " : "", SymbolText);
	CrashLog_Write(Line, (ISize)strlen(Line));
}

// Log sections

static void CrashLog_Header(const SYSTEMTIME* Time)
{
	C8 ExePath[MAX_PATH];

	CrashExeDirectory(ExePath, (ISize)sizeof(ExePath));
	CrashLog_Printf("Phosphor Engine crash log\n");
	CrashLog_Printf("================================================================================\n");
	CrashLog_Printf("Date        : %02u.%02u.%04u %02u:%02u:%02u (local)\n",
		Time->wDay, Time->wMonth, Time->wYear, Time->wHour, Time->wMinute, Time->wSecond);
	CrashLog_Printf("Engine      : Phosphor %s build %s, developer preview: %s\n",
		Kernel_GetVersion(), Kernel_GetBuild(), Kernel_IsDeveloperPreview() ? "yes" : "no");
	CrashLog_Printf("Process     : pid %lu, %s\n", GetCurrentProcessId(), ExePath);
	CrashLog_Printf("Modules     : %u captured\n", GlobalCrashModuleCount);
}

static void CrashLog_Exception(const EXCEPTION_POINTERS* Exception)
{
	const EXCEPTION_RECORD* Record = Exception->ExceptionRecord;
	U64 Address = (U64)(UPointer)Record->ExceptionAddress;
	C8 ModuleText[192];
	U32 Code = (U32)Record->ExceptionCode;

	CrashLog_Section("Exception");
	CrashLog_Printf("Code        : 0x%08X (%s)\n", Code, CrashExceptionName(Code));
	CrashLog_Printf("Address     : 0x%016llx\n", (unsigned long long)Address);
	CrashDescribeModule(Address, ModuleText, (ISize)sizeof(ModuleText));
	CrashLog_Printf("Module      : %s\n", ModuleText);
	CrashLog_Printf("Thread      : %lu\n", GetCurrentThreadId());
	CrashLog_Printf("Flags       : 0x%08X\n", Record->ExceptionFlags);
	if ((Code == EXCEPTION_ACCESS_VIOLATION || Code == EXCEPTION_IN_PAGE_ERROR) && Record->NumberParameters >= 2)
	{
		STR Op = Record->ExceptionInformation[0] == 0 ? "read of" :
			Record->ExceptionInformation[0] == 1 ? "write of" :
			Record->ExceptionInformation[0] == 8 ? "execute of (data execution prevention)" : "access of";
		CrashLog_Printf("Access      : %s 0x%016llx\n", Op, (unsigned long long)Record->ExceptionInformation[1]);
	}
	if (Code == CRASH_FATAL_CODE && GlobalCrash.FatalReason[0] != '\0')
	{
		CrashLog_Printf("Reason      : %s\n", GlobalCrash.FatalReason);
	}
	if (Exception->ContextRecord)
	{
#if defined(_M_X64) || defined(__x86_64__)
		CrashLog_Printf("Registers   : rip=0x%016llx rsp=0x%016llx rbp=0x%016llx\n",
			(unsigned long long)Exception->ContextRecord->Rip,
			(unsigned long long)Exception->ContextRecord->Rsp,
			(unsigned long long)Exception->ContextRecord->Rbp);
#elif defined(_M_ARM64) || defined(__aarch64__)
		CrashLog_Printf("Registers   : pc=0x%016llx sp=0x%016llx fp=0x%016llx\n",
			(unsigned long long)Exception->ContextRecord->Pc,
			(unsigned long long)Exception->ContextRecord->Sp,
			(unsigned long long)Exception->ContextRecord->Fp);
#elif defined(_M_IX86) || defined(__i386__)
		CrashLog_Printf("Registers   : eip=0x%08x esp=0x%08x ebp=0x%08x\n",
			(unsigned)Exception->ContextRecord->Eip,
			(unsigned)Exception->ContextRecord->Esp,
			(unsigned)Exception->ContextRecord->Ebp);
#endif
	}
	else
	{
		CrashLog_Printf("Registers   : not available\n");
	}
}

static void CrashLog_Stack(CONTEXT* Context)
{
	STACKFRAME64 Frame;
	CONTEXT Walk;
	DWORD Machine;
	U32 Count = 0;
	U32 I;

	CrashLog_Section("Call stack");
	memset(&Frame, 0, sizeof(Frame));
	memset(&Walk, 0, sizeof(Walk));
	Machine = 0;
	if (Context != NULL)
	{
#if defined(_M_X64) || defined(__x86_64__)
		Machine = IMAGE_FILE_MACHINE_AMD64;
		Walk = *Context;
		Frame.AddrPC.Offset = Walk.Rip;
		Frame.AddrFrame.Offset = Walk.Rbp;
		Frame.AddrStack.Offset = Walk.Rsp;
#elif defined(_M_ARM64) || defined(__aarch64__)
		Machine = IMAGE_FILE_MACHINE_ARM64;
		Walk = *Context;
		Frame.AddrPC.Offset = Walk.Pc;
		Frame.AddrFrame.Offset = Walk.Fp;
		Frame.AddrStack.Offset = Walk.Sp;
#elif defined(_M_IX86) || defined(__i386__)
		Machine = IMAGE_FILE_MACHINE_I386;
		Walk = *Context;
		Frame.AddrPC.Offset = Walk.Eip;
		Frame.AddrFrame.Offset = Walk.Ebp;
		Frame.AddrStack.Offset = Walk.Esp;
#endif
		Frame.AddrPC.Mode = AddrModeFlat;
		Frame.AddrFrame.Mode = AddrModeFlat;
		Frame.AddrStack.Mode = AddrModeFlat;
	}

	if (Machine != 0 && GlobalCrash.StackWalk && GlobalCrash.SymFunctionTable && GlobalCrash.SymModuleBase)
	{
		for (I = 0; I < CRASH_STACK_FRAMES; ++I)
		{
			if (!GlobalCrash.StackWalk(Machine, GetCurrentProcess(), GetCurrentThread(), &Frame, &Walk,
				NULL, GlobalCrash.SymFunctionTable, GlobalCrash.SymModuleBase, NULL))
			{
				break;
			}
			if (Frame.AddrPC.Offset == 0)
			{
				break;
			}
			CrashLog_Printf("%02u  ", I);
			CrashLog_Symbol((U64)Frame.AddrPC.Offset);
			++Count;
		}
	}
	if (Count == 0)
	{
		void* Frames[CRASH_STACK_FRAMES];
		U16 N = CaptureStackBackTrace(0, CRASH_STACK_FRAMES, Frames, NULL);

		for (I = 0; I < N; ++I)
		{
			CrashLog_Printf("%02u  ", I);
			CrashLog_Symbol((U64)(UPointer)Frames[I]);
			++Count;
		}
	}
	if (Count == 0)
	{
		CrashLog_Printf("no stack could be captured\n");
	}
}

static void CrashLog_Marks()
{
	U32 Count;
	U32 First;
	U32 I;

	CrashLog_Section("Breadcrumbs (Crash_Mark)");
	if (!TryAcquireSRWLockExclusive(&GlobalCrash.MarkLock))
	{
		CrashLog_Printf("unavailable (the mark lock is held by a stuck thread)\n");
		return;
	}
	memcpy(GlobalCrashMarkSnapshot.Texts, GlobalCrash.Marks, sizeof(GlobalCrashMarkSnapshot.Texts));
	memcpy(GlobalCrashMarkSnapshot.Ticks, GlobalCrash.MarkTicks, sizeof(GlobalCrashMarkSnapshot.Ticks));
	GlobalCrashMarkSnapshot.Write = GlobalCrash.MarkWrite;
	GlobalCrashMarkSnapshot.Total = GlobalCrash.MarkTotal;
	ReleaseSRWLockExclusive(&GlobalCrash.MarkLock);

	if (GlobalCrashMarkSnapshot.Total == 0)
	{
		CrashLog_Printf("no breadcrumbs were recorded\n");
		return;
	}
	Count = GlobalCrashMarkSnapshot.Total < CRASH_MARK_COUNT ? GlobalCrashMarkSnapshot.Total : CRASH_MARK_COUNT;
	First = GlobalCrashMarkSnapshot.Total > CRASH_MARK_COUNT ? GlobalCrashMarkSnapshot.Write : 0;
	for (I = 0; I < Count; ++I)
	{
		U32 Slot = (First + I) % CRASH_MARK_COUNT;
		F64 Seconds = (F64)(GlobalCrashMarkSnapshot.Ticks[Slot] - GlobalCrash.StartTick) / 1000.0;

		CrashLog_Printf("%10.1fs  %s\n", Seconds, GlobalCrashMarkSnapshot.Texts[Slot]);
	}
}

static void CrashLog_System()
{
	typedef LONG(WINAPI* CrashRtlGetVersionFn)(PRTL_OSVERSIONINFOW);
	CrashRtlGetVersionFn RtlGetVersion;
	HMODULE Ntdll;
	RTL_OSVERSIONINFOW Version;
	SYSTEM_INFO Info;
	MEMORYSTATUSEX Memory;
	C8 Computer[128];
	C8 User[128];
	DWORD Size;
	STR Arch;

	CrashLog_Section("System");
	memset(&Version, 0, sizeof(Version));
	Version.dwOSVersionInfoSize = sizeof(Version);
	Ntdll = GetModuleHandleA("ntdll.dll");
	RtlGetVersion = Ntdll ? (CrashRtlGetVersionFn)(UPointer)GetProcAddress(Ntdll, "RtlGetVersion") : NULL;
	if (RtlGetVersion && RtlGetVersion(&Version) == 0)
	{
		CrashLog_Printf("OS          : Windows %lu.%lu build %lu\n",
			Version.dwMajorVersion, Version.dwMinorVersion, Version.dwBuildNumber);
	}
	else
	{
		CrashLog_Printf("OS          : unknown Windows version\n");
	}
	GetNativeSystemInfo(&Info);
	Arch = Info.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "x64" :
		Info.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL ? "x86" :
		Info.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "ARM64" :
		Info.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM ? "ARM" : "unknown";
	CrashLog_Printf("Processors  : %u x %s\n", Info.dwNumberOfProcessors, Arch);
	memset(&Memory, 0, sizeof(Memory));
	Memory.dwLength = sizeof(Memory);
	if (GlobalMemoryStatusEx(&Memory))
	{
		CrashLog_Printf("Memory      : %llu MiB physical, %llu MiB free\n",
			(unsigned long long)(Memory.ullTotalPhys >> 20), (unsigned long long)(Memory.ullAvailPhys >> 20));
	}
	Size = sizeof(Computer);
	if (!GetComputerNameA(Computer, &Size))
	{
		Utils_CopyString(Computer, "unknown", sizeof(Computer));
	}
	Size = sizeof(User);
	if (!GetUserNameA(User, &Size))
	{
		Utils_CopyString(User, "unknown", sizeof(User));
	}
	CrashLog_Printf("Machine     : %s, user %s\n", Computer, User);
}

static void CrashLog_Modules()
{
	U32 I;

	CrashLog_Section("Modules");
	for (I = 0; I < GlobalCrashModuleCount; ++I)
	{
		CrashLog_Printf("0x%016llx  %9llu B  %s\n",
			(unsigned long long)GlobalCrashModules[I].Base,
			(unsigned long long)GlobalCrashModules[I].Size,
			GlobalCrashModules[I].Path);
	}
	if (GlobalCrashModuleCount == 0)
	{
		CrashLog_Printf("the module list could not be captured\n");
	}
}

static void CrashLog_Memory()
{
	MemoryGlobalStats Stats;
	U32 Tag;
	ISize Leaks;

	CrashLog_Section("Memory module");
	if (!Memory_IsInitialized())
	{
		CrashLog_Printf("the memory module was not initialized\n");
		return;
	}
	memset(&Stats, 0, sizeof(Stats));
	Memory_GetGlobalStats(&Stats);
	CrashLog_Printf("Reserved    : %llu MiB\n", (unsigned long long)(Stats.ReservedBytes >> 20));
	CrashLog_Printf("Committed   : %llu MiB (peak %llu MiB)\n",
		(unsigned long long)(Stats.CommittedBytes >> 20), (unsigned long long)(Stats.PeakCommittedBytes >> 20));
	CrashLog_Printf("Allocators  : %llu alive\n", (unsigned long long)Stats.AllocatorsAlive);
	CrashLog_Printf("Live        : %llu tracked allocations\n", (unsigned long long)Stats.LiveAllocations);
	Leaks = Memory_GetLeakCount();
	CrashLog_Printf("Leaks       : %lld tracked allocations\n", (long long)Leaks);
	for (Tag = MemoryTagUnknown; Tag <= MemoryTagTemp; ++Tag)
	{
		U64 Count = 0;
		U64 Bytes = 0;

		if (Memory_GetTagUsage(Tag, &Count, &Bytes) && Count != 0)
		{
			CrashLog_Printf("  %-9s %6llu allocations, %10llu bytes\n",
				Memory_TagName(Tag), (unsigned long long)Count, (unsigned long long)Bytes);
		}
	}
	CrashLog_Printf("Leak report:\n");
	Memory_SetReportSink(CrashSink);
	Memory_ReportLeaks();
	Memory_SetReportSink(NULL);
}

// Log file and message box

static Bool CrashOpenLog(const SYSTEMTIME* Time)
{
	C8 ExePath[MAX_PATH];
	C8 Directory[CRASH_PATH];
	C8 Path[CRASH_PATH];
	HANDLE File;
	U32 Attempt;

	GlobalCrash.LastLog[0] = '\0';
	CrashExeDirectory(ExePath, (ISize)sizeof(ExePath));
	snprintf(Directory, sizeof(Directory), "%s\\%s", ExePath, GlobalCrash.Directory);
	CreateDirectoryA(Directory, NULL);
	// CREATE_NEW: two processes crashing in the same minute never clobber each other
	File = INVALID_HANDLE_VALUE;
	for (Attempt = 1; Attempt < 100 && File == INVALID_HANDLE_VALUE; ++Attempt)
	{
		if (Attempt == 1)
		{
			snprintf(Path, sizeof(Path), "%s\\CrashLog-%02u%02u-%02u%02u%04u.txt", Directory,
				Time->wHour, Time->wMinute, Time->wDay, Time->wMonth, Time->wYear);
		}
		else
		{
			snprintf(Path, sizeof(Path), "%s\\CrashLog-%02u%02u-%02u%02u%04u-%u.txt", Directory,
				Time->wHour, Time->wMinute, Time->wDay, Time->wMonth, Time->wYear, Attempt);
		}
		File = CreateFileA(Path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
		if (File == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS)
		{
			break; // e.g. a read-only directory: every name would fail the same way
		}
	}
	if (File != INVALID_HANDLE_VALUE) // only report a name that exists
	{
		Utils_CopyString(GlobalCrash.LastLog, Path, sizeof(GlobalCrash.LastLog));
	}
	GlobalCrashWriter.File = File;
	GlobalCrashWriter.Used = 0;
	return File != INVALID_HANDLE_VALUE;
}

static void CrashShowBox(STR Path)
{
	C8 Text[CRASH_PATH + 256];

	if (GlobalCrash.Quiet)
	{
		return;
	}
	if (Path && Path[0] != '\0')
	{
		snprintf(Text, sizeof(Text),
			"The game has crashed.\n\n"
			"A crash log with the information needed to identify the bug was saved to:\n\n"
			"%s\n\n"
			"Please send this file to the developers.", Path);
	}
	else
	{
		snprintf(Text, sizeof(Text),
			"The game has crashed.\n\n"
			"The crash log could not be written.\n\n"
			"Please contact the developers.");
	}
	OutputDebugStringA(Text);
	MessageBoxA(NULL, Text, "Phosphor - Crash", MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
}

// Handler

static void CrashRun(EXCEPTION_POINTERS* Exception)
{
	SYSTEMTIME Time;

	GetLocalTime(&Time);
	CrashCollectModules();
	if (!CrashOpenLog(&Time))
	{
		CrashShowBox(NULL);
		return;
	}
	CrashLog_Header(&Time);
	CrashLog_Exception(Exception);
	CrashLog_Stack(Exception->ContextRecord);
	CrashLog_Marks();
	CrashLog_System();
	CrashLog_Modules();
	CrashLog_Memory();
	CrashLog_Flush();
	CloseHandle(GlobalCrashWriter.File);
	GlobalCrashWriter.File = INVALID_HANDLE_VALUE;
	CrashShowBox(GlobalCrash.LastLog);
}

static LONG WINAPI CrashUnhandledFilter(EXCEPTION_POINTERS* Exception)
{
	if (!GlobalCrash.Initialized || IsDebuggerPresent())
	{
		return EXCEPTION_CONTINUE_SEARCH;
	}
	if (InterlockedCompareExchange(&GlobalCrash.InHandler, 1, 0) != 0)
	{
		return EXCEPTION_CONTINUE_SEARCH;
	}
	__try
	{
		CrashRun(Exception);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
	}
	return EXCEPTION_EXECUTE_HANDLER;
}

// Module lifetime

Bool Crash_Initialize(const CrashParams* Params)
{
	ULONG Guarantee = 64 * 1024;
	HMODULE Module;

	if (GlobalCrash.Initialized)
	{
		return true;
	}
	GlobalCrash.Quiet = (Params && Params->Quiet);
	Utils_CopyString(GlobalCrash.Directory, (Params && Params->Directory) ? Params->Directory : "CrashLogs",
		sizeof(GlobalCrash.Directory));
	GlobalCrash.StartTick = GetTickCount64();
	InitializeSRWLock(&GlobalCrash.MarkLock);
	Module = LoadLibraryA("dbghelp.dll");
	if (Module)
	{
		GlobalCrash.DbgHelp = Module;
		GlobalCrash.SymInitialize = (CrashSymInitializeFn)(UPointer)GetProcAddress(Module, "SymInitialize");
		GlobalCrash.SymCleanup = (CrashSymCleanupFn)(UPointer)GetProcAddress(Module, "SymCleanup");
		GlobalCrash.SymSetOptions = (CrashSymSetOptionsFn)(UPointer)GetProcAddress(Module, "SymSetOptions");
		GlobalCrash.SymFromAddr = (CrashSymFromAddrFn)(UPointer)GetProcAddress(Module, "SymFromAddr");
		GlobalCrash.SymLineFromAddr = (CrashSymLineFn)(UPointer)GetProcAddress(Module, "SymGetLineFromAddr64");
		GlobalCrash.StackWalk = (CrashStackWalkFn)(UPointer)GetProcAddress(Module, "StackWalk64");
		GlobalCrash.SymFunctionTable = (CrashSymFunctionTableFn)(UPointer)GetProcAddress(Module, "SymFunctionTableAccess64");
		GlobalCrash.SymModuleBase = (CrashSymModuleBaseFn)(UPointer)GetProcAddress(Module, "SymGetModuleBase64");
		if (GlobalCrash.SymSetOptions)
		{
			GlobalCrash.SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
		}
		if (GlobalCrash.SymInitialize)
		{
			GlobalCrash.SymInitialize(GetCurrentProcess(), NULL, TRUE);
		}
	}
	SetThreadStackGuarantee(&Guarantee);
	GlobalCrash.PreviousFilter = SetUnhandledExceptionFilter(CrashUnhandledFilter);
	GlobalCrash.Initialized = 1;
	return true;
}

void Crash_Shutdown()
{
	if (!GlobalCrash.Initialized)
	{
		return;
	}
	SetUnhandledExceptionFilter(GlobalCrash.PreviousFilter);
	if (GlobalCrash.SymCleanup)
	{
		GlobalCrash.SymCleanup(GetCurrentProcess());
	}
	if (GlobalCrash.DbgHelp)
	{
		FreeLibrary(GlobalCrash.DbgHelp);
	}
	GlobalCrash.SymInitialize = NULL;
	GlobalCrash.SymCleanup = NULL;
	GlobalCrash.SymSetOptions = NULL;
	GlobalCrash.SymFromAddr = NULL;
	GlobalCrash.SymLineFromAddr = NULL;
	GlobalCrash.StackWalk = NULL;
	GlobalCrash.SymFunctionTable = NULL;
	GlobalCrash.SymModuleBase = NULL;
	GlobalCrash.DbgHelp = NULL;
	GlobalCrash.PreviousFilter = NULL;
	GlobalCrash.Initialized = 0;
}

Bool Crash_IsInitialized()
{
	return GlobalCrash.Initialized != 0;
}

// Breadcrumbs

void Crash_Mark(STR Text)
{
	U32 Slot;

	if (!GlobalCrash.Initialized || Text == NULL)
	{
		return;
	}
	AcquireSRWLockExclusive(&GlobalCrash.MarkLock);
	Slot = GlobalCrash.MarkWrite;
	Utils_CopyString(GlobalCrash.Marks[Slot], Text, CRASH_MARK_TEXT);
	GlobalCrash.MarkTicks[Slot] = GetTickCount64();
	GlobalCrash.MarkWrite = (Slot + 1) % CRASH_MARK_COUNT;
	++GlobalCrash.MarkTotal;
	ReleaseSRWLockExclusive(&GlobalCrash.MarkLock);
}

// Fatal error report

void Crash_Fatal(STR Reason)
{
	if (!GlobalCrash.Initialized)
	{
		fprintf(stderr, "[crash] fatal: %s\n", Reason ? Reason : "?");
		ExitProcess(1);
	}
	Utils_CopyString(GlobalCrash.FatalReason, Reason ? Reason : "fatal engine error", sizeof(GlobalCrash.FatalReason));
	RaiseException(CRASH_FATAL_CODE, EXCEPTION_NONCONTINUABLE, 0, NULL);
}

STR Crash_GetLastLogPath()
{
	return GlobalCrash.LastLog;
}

// Deliberate access violation, to verify the whole handler path.

void Crash_Test()
{
	*(volatile I32*)NULL = 0;
}
