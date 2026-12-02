#pragma once

/*
        Central Logging Module - leveled, categorized messages with a file sink

        Rules
        ================================================================================
        - Call Logging_Initialize() early in the engine startup (it has no
                                        dependencies), from the main thread. Logging_Shutdown() closes the
                                        file; both are safe to call twice.
        - Writes are safe from every thread, including job threads: a message is
                                        formatted into a stack buffer and appended under a try-lock, so a
                                        holder that crashed mid-write can never deadlock a writer - the
                                        message is dropped instead.
        - Params.Path opens one log file (truncated at initialize, appended line
                                        by line). The directory chain of the path is created when missing;
                                        a NULL path runs the module without a file sink. The path is used
                                        as given (relative paths are relative to the working directory).
        - Messages below Params.Level are dropped before formatting; the cost of
                                        a disabled level is one compare. Level and category are plain
                                        enums, unknown values render as "OFF" and "?".
        - Failures never crash: a write to a missing file is dropped. The module
                                        is silent about its own errors.

        Notes
        ================================================================================
        - A message is one line, truncated at 1023 characters: the uptime in
                                        milliseconds, the level, the category, then the formatted text.
        - Logging_MemorySink is the memory module's report sink entry
                                        (Memory_SetReportSink): every memory report line is appended to the
                                        log file and the debugger output as a memory category line. It is
                                        deliberately allocation free and CRT free (WriteFile only) so it
                                        stays valid inside the crash handler; when the lock is held the
                                        line is dropped.
        - The console sink uses printf with the same line format; the debugger
                                        always receives OutputDebugStringA of the line.
        - The crash module stays the crash logger; this module never writes crash
                                        logs.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Logging\Logging.c), built as the
                                        static Kernel.lib. Uses kernel32 only.
*/


#include "../Utils/Types.h"

// Largest formatted message, NUL included.
#define LOGGING_MAX_CHARS 1024

// Message levels, ordered by severity (the file and console show the name).
enum
{
        LoggingLevelTrace = 0,
        LoggingLevelInfo = 1,
        LoggingLevelWarning = 2,
        LoggingLevelError = 3
};

// Message categories.
enum
{
        LoggingCategoryEngine = 0,
        LoggingCategoryMemory = 1,
        LoggingCategoryFileSystem = 2,
        LoggingCategoryRenderer = 3,
        LoggingCategoryAssets = 4,
        LoggingCategoryGame = 5
};

typedef struct LoggingParams
{
        STR Path; // optional log file (created with its directory chain); NULL -> no file
        U32 Level; // minimum level written, 0 -> LoggingLevelTrace
        Bool Console; // also write every message to stdout
} LoggingParams;

/* Open the file sink (truncating an existing one) and reset the state.
* Returns false when the file was asked for and cannot be opened; a NULL
* Params or a NULL path runs without the file. Calling it again while
* initialized returns true without touching the state. */
Bool Logging_Initialize(const LoggingParams* Params);

/* Close the file and reset the state. Safe to call twice. */
void Logging_Shutdown();

Bool Logging_IsInitialized();

/* Format with the CRT printf rules and write the line to the sinks (dropped
* before initialization, when the level is filtered, or when the lock cannot
* be taken). */
void Logging_Write(U32 Level, U32 Category, STR Format, ...);

/* The memory module's report sink entry: append the report line as a memory
* category line. Allocation free, crash-handler safe. */
void Logging_MemorySink(STR Msg);
