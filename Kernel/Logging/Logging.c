/*
        Logging.c - the leveled, categorized message sinks (see Logging.h).
*/

#include "Logging.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <windows.h>

typedef struct LoggingState
{
        Bool Initialized;
        void* File; // the Win32 file handle, NULL without a file sink
        Bool Console;
        U32 Level;
} LoggingState;

static LoggingState GlobalLogging;
static SRWLOCK LoggingLock = SRWLOCK_INIT; // try-locked, see the header rules

static STR LoggingLevelName(U32 Level)
{
        switch (Level)
        {
        case LoggingLevelTrace:
                return "TRACE";
        case LoggingLevelInfo:
                return "INFO";
        case LoggingLevelWarning:
                return "WARN";
        case LoggingLevelError:
                return "ERROR";
        default:
                return "OFF";
        }
}

static STR LoggingCategoryName(U32 Category)
{
        switch (Category)
        {
        case LoggingCategoryEngine:
                return "Engine";
        case LoggingCategoryMemory:
                return "Memory";
        case LoggingCategoryFileSystem:
                return "FileSystem";
        case LoggingCategoryRenderer:
                return "Renderer";
        case LoggingCategoryAssets:
                return "Assets";
        case LoggingCategoryGame:
                return "Game";
        default:
                return "?";
        }
}

/* Build the "[uptime ms] [LEVEL] [Category] " line prefix. Returns the
* prefix length (bounded by Cap). */
static ISize LoggingPrefix(C8* Dst, ISize Cap, U32 Level, U32 Category)
{
        return (ISize)snprintf(Dst, (USize)Cap, "[%llu ms] [%s] [%s] ", (unsigned long long)GetTickCount64(), LoggingLevelName(Level), LoggingCategoryName(Category));
}

/* Append one finished line to every sink. The caller holds the lock. */
static void LoggingAppendLine(const C8* Line, ISize Length)
{
        DWORD Written;

        if (GlobalLogging.File != NULL)
        {
                WriteFile((HANDLE)GlobalLogging.File, Line, (DWORD)Length, &Written, NULL);
        }
        if (GlobalLogging.Console)
        {
                printf("%s", Line);
        }
        OutputDebugStringA(Line);
}

/* Create every missing directory level of the parent of Path (plain Win32,
* allocation free, failures are ignored - the file create reports them). */
static void LoggingCreateDirectories(STR Path)
{
        C8 Dir[512];
        ISize I;
        ISize Length;

        if (Path == NULL)
        {
                return;
        }
        Length = (ISize)strlen(Path);
        if (Length <= 0 || Length >= (ISize)sizeof(Dir))
        {
                return;
        }
        memcpy(Dir, Path, Length + 1);
        for (I = 0; I < Length; I++)
        {
                if (Dir[I] == '\\' || Dir[I] == '/')
                {
                        C8 Separator = Dir[I];

                        Dir[I] = '\0';
                        CreateDirectoryA(Dir, NULL); // an existing level just fails, ignored
                        Dir[I] = Separator;
                }
        }
}

Bool Logging_Initialize(const LoggingParams* Params)
{
        LoggingState* State = &GlobalLogging;
        LoggingParams Defaults;

        if (State->Initialized)
        {
                return true;
        }
        memset(&Defaults, 0, sizeof(Defaults));
        if (Params == NULL)
        {
                Params = &Defaults;
        }
        memset(State, 0, sizeof(*State));
        State->Console = Params->Console;
        State->Level = Params->Level;
        if (Params->Path != NULL)
        {
                HANDLE File;

                LoggingCreateDirectories(Params->Path);
                File = CreateFileA(Params->Path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                if (File == INVALID_HANDLE_VALUE)
                {
                        return false; // the file was asked for and cannot be written
                }
                State->File = File;
        }
        State->Initialized = true;
        return true;
}

void Logging_Shutdown()
{
        if (GlobalLogging.File != NULL)
        {
                CloseHandle((HANDLE)GlobalLogging.File);
        }
        memset(&GlobalLogging, 0, sizeof(GlobalLogging));
}

Bool Logging_IsInitialized()
{
        return GlobalLogging.Initialized;
}

void Logging_Write(U32 Level, U32 Category, STR Format, ...)
{
        C8 Line[LOGGING_MAX_CHARS];
        va_list Arguments;
        ISize Length;

        if (!GlobalLogging.Initialized || Level < GlobalLogging.Level || Format == NULL)
        {
                return;
        }
        Length = LoggingPrefix(Line, (ISize)sizeof(Line), Level, Category);
        if (Length <= 0 || Length >= (ISize)sizeof(Line) - 2)
        {
                return;
        }
        va_start(Arguments, Format);
        vsnprintf(Line + Length, (USize)(sizeof(Line) - Length - 2), Format, Arguments);
        va_end(Arguments);
        Length = (ISize)strlen(Line); // vsnprintf keeps it NUL terminated and bounded
        if (Length <= 0 || Length >= (ISize)sizeof(Line) - 2)
        {
                Length = (ISize)sizeof(Line) - 3; // truncated: cut before the appended newline
        }
        Line[Length] = '\n';
        Line[Length + 1] = '\0';
        if (TryAcquireSRWLockExclusive(&LoggingLock) != 0)
        {
                LoggingAppendLine(Line, Length + 1);
                ReleaseSRWLockExclusive(&LoggingLock);
        }
}

void Logging_MemorySink(STR Msg)
{
        C8 Line[LOGGING_MAX_CHARS];
        ISize Length;
        ISize Size;

        if (!GlobalLogging.Initialized || Msg == NULL)
        {
                return;
        }
        Length = LoggingPrefix(Line, (ISize)sizeof(Line), LoggingLevelWarning, LoggingCategoryMemory);
        Size = (ISize)strlen(Msg);
        if (Size > 0 && Msg[Size - 1] == '\n')
        {
                Size--; // the report line carries its own newline
        }
        if (Size > (ISize)sizeof(Line) - Length - 2)
        {
                Size = (ISize)sizeof(Line) - Length - 2; // truncated
        }
        if (Size < 0)
        {
                return;
        }
        memcpy(Line + Length, Msg, (USize)Size);
        Line[Length + Size] = '\n';
        Line[Length + Size + 1] = '\0';
        if (TryAcquireSRWLockExclusive(&LoggingLock) != 0)
        {
                LoggingAppendLine(Line, Length + Size + 1);
                ReleaseSRWLockExclusive(&LoggingLock);
        }
}
