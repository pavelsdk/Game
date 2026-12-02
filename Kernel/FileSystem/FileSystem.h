#pragma once

/*
        Central FileSystem Module

        Rules
        ================================================================================
        - Call Memory_Initialize() first, then FileSystem_Initialize(), from the
                        main thread. FileSystem_Shutdown() before Memory_Shutdown().
        - Every buffer this module hands out comes from the memory module and is
                        freed with the matching allocator free (documented per function).
        - All functions are thread safe (synchronous Win32 I/O); a single handle
                        must not be used from two threads at once (as with the OS handles).
        - Paths are plain ANSI, at most MAX_PATH-1 characters; '\' and '/' are
                        both accepted as separators on input, path helpers emit '\'.
        - Failures never crash: NULL / false / 0. The module is silent.

        Notes
        ================================================================================
        - Whole-file reads allocate exactly the file size through the caller's
                        MemoryGp and tag it for the leak report; free the buffer with
                        MemoryGp_Free. An empty file succeeds with a NULL buffer.
        - Streaming handles and directory iterators live in one internal gp; they
                        are returned by FileSystem_Close / FileSystem_End.
        - Directory iteration never yields "." and "..".
        - Writes are plain overwrites (CREATE_ALWAYS), not atomic renames.
        - Path helpers are pure string functions: no initialization, no I/O.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\FileSystem\FileSystem.c), built as
                        the static Kernel.lib.
*/


#include "../Memory/Memory.h"

// Open modes for FileSystem_Open.
enum
{
        FileSystemModeRead = 0, // existing file only
        FileSystemModeWrite = 1, // truncate or create
        FileSystemModeAppend = 2 // create when missing; position at the end
};

typedef struct FileSystemParams
{
        STR Name; // optional, copied into memory reports ("fs" when NULL)
} FileSystemParams;

/* Create the module's internal gp allocator. Returns false when the memory
* module is not initialized or the allocator cannot be created. Calling it
* again while initialized returns true without touching the state. */
Bool FileSystem_Initialize(const FileSystemParams* Params);

/* Destroy the internal allocator (open handles and live iterators must be
* closed by now; survivors surface in the memory module's shutdown report).
* Safe to call twice. */
void FileSystem_Shutdown();

Bool FileSystem_IsInitialized();

// Whole-file I/O

/* Read the whole file into one allocation of exactly the file size, taken
* from the caller's gp with the given tag. Returns false when the file is
* missing or unreadable, or the allocation fails. On success *SizeOut holds
* the byte count (0 for an empty file, with *DataOut NULL) and *DataOut the
* buffer; the caller owns it and frees it with MemoryGp_Free(Gp, ...). */
Bool FileSystem_ReadFile(MemoryGp* Gp, STR Path, ISize* SizeOut, void** DataOut, U32 Tag);

/* Overwrite Path with Size bytes (truncate or create). Size 0 creates an
* empty file. Returns false on an I/O error. */
Bool FileSystem_WriteFile(STR Path, const void* Data, ISize Size);

/* Append Size bytes to Path (created when missing). */
Bool FileSystem_AppendFile(STR Path, const void* Data, ISize Size);

// Streaming I/O

typedef struct FileSystemFile FileSystemFile;

/* Open Path in one of the FileSystemModeXXX modes. Returns NULL when the
* file cannot be opened in that mode (e.g. reading a missing file). Append
* mode writes land at the end of the file by OS semantics (FILE_APPEND_DATA),
* so appends stay correct even when the file grows between open and write;
* Seek on an append handle moves the read/Tell position but writes still
* append. */
FileSystemFile* FileSystem_Open(STR Path, U32 Mode);

/* Close the OS handle and return the module allocation. Returns false (and
* does nothing) for a NULL file. */
Bool FileSystem_Close(FileSystemFile* File);

// Whole-file size in bytes; 0 for a NULL file or on failure.
ISize FileSystem_Size(const FileSystemFile* File);

// Current byte position; (U64)-1 for a NULL file or on failure.
U64 FileSystem_Tell(const FileSystemFile* File);

/* Read up to Size bytes into Dst from the current position; returns the
* number of bytes actually read (0 at the end of the file). */
ISize FileSystem_Read(FileSystemFile* File, void* Dst, ISize Size);

/* Write Size bytes at the current position; returns the number of bytes
* actually written. */
ISize FileSystem_Write(FileSystemFile* File, const void* Src, ISize Size);

/* Absolute seek from the start of the file. Seeking past the end is legal
* for writing (the file grows on the next write); reads in the gap fail.
* Returns false on a NULL file or an OS error. */
Bool FileSystem_Seek(FileSystemFile* File, U64 Offset);

// Metadata

// True when the path exists (file or directory).
Bool FileSystem_Exists(STR Path);

// True only for an existing directory.
Bool FileSystem_IsDirectory(STR Path);

// Size of an existing file; false for directories, missing paths, failures.
Bool FileSystem_GetSize(STR Path, ISize* SizeOut);

// Delete one file. False for directories or missing paths.
Bool FileSystem_Delete(STR Path);

// Create one directory level (like Win32: parents must exist).
Bool FileSystem_CreateDirectory(STR Path);

// Delete one empty directory.
Bool FileSystem_DeleteDirectory(STR Path);

// Directory enumeration

typedef struct FileSystemEntry
{
        C8 Name[264]; // NUL-terminated base name
        ISize Size; // file size in bytes, 0 for directories
        Bool Directory;
} FileSystemEntry;

typedef struct FileSystemIter FileSystemIter;

/* Start iterating the direct entries of one directory ("." and ".." are
* never returned). Returns NULL when the directory cannot be opened. */
FileSystemIter* FileSystem_Begin(STR Path);

/* Fetch the next entry into Out. Returns false after the last entry. */
Bool FileSystem_Next(FileSystemIter* Iter, FileSystemEntry* Out);

/* Stop iterating and return the module allocation. NULL-safe. */
void FileSystem_End(FileSystemIter* Iter);

// Path helpers (pure string functions, no I/O, no initialization required)

/* Copy "Dir\Name" into Dst without doubling a separator that Dir already
* ends with; an empty Dir copies Name and vice versa. Returns the written
* length (excluding the NUL), or -1 when it does not fit (Dst stays
* untouched). */
ISize FileSystem_PathJoin(C8* Dst, ISize DstCap, STR Dir, STR Name);

/* Base name of the path (the component after the last separator). Returns
* Path itself when it has no separator; NULL for a NULL path. */
STR FileSystem_PathFileName(STR Path);

/* Extension of the last component without the dot ("txt" for "a\b.txt").
* Returns NULL when there is none; a leading dot alone (".gitignore") is a
* name, not an extension. Never fails for a non-NULL path. */
STR FileSystem_PathExtension(STR Path);

// Process paths (one OS call each, no initialization required)

/* The directory of the running executable, without the trailing separator
* ("C:\Game\Bin" for "C:\Game\Bin\Client.exe"). Empty when the executable
* lives in the drive root; false for bad arguments or when the path does not
* fit. */
Bool FileSystem_ExeDirectory(C8* Dst, ISize Capacity);
