/*
        FileSystem.c - synchronous Win32 file I/O on top of the memory module.
        Whole-file reads allocate through the caller's gp; module objects
        (streaming handles, iterators) live in one internal gp.
*/

#include "FileSystem.h"

#include <windows.h>
#include <string.h>

// Module state

typedef struct FileSystemState
{
        volatile long Initialized;
        MemoryGp* Gp;
} FileSystemState;

static FileSystemState GlobalFileSystem;

struct FileSystemFile
{
        HANDLE Handle;
        U32 Mode;
};

struct FileSystemIter
{
        HANDLE Find;
        WIN32_FIND_DATAW Data;
        Bool First;
};

// Paths are UTF-8; every OS call goes through these wide converters.

static Bool FileSystemWidePath(const C8* Path, WCHAR* Out, U32 Cap)
{
        int Length;

        if (Path == NULL)
        {
                return false;
        }
        Length = MultiByteToWideChar(CP_UTF8, 0, Path, -1, Out, (int)Cap);
        return Length > 0;
}

static Bool FileSystemUtf8(const WCHAR* Wide, C8* Out, U32 Cap)
{
        int Length;

        if (Wide == NULL)
        {
                return false;
        }
        Length = WideCharToMultiByte(CP_UTF8, 0, Wide, -1, Out, (int)Cap, NULL, NULL);
        return Length > 0;
}

// Module lifetime

Bool FileSystem_Initialize(const FileSystemParams* Params)
{
        MemoryGpParams GpParams;

        if (GlobalFileSystem.Initialized)
        {
                return true;
        }
        if (!Memory_IsInitialized())
        {
                return false;
        }
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = (Params && Params->Name) ? Params->Name : "fs";
        GlobalFileSystem.Gp = MemoryGp_Create(&GpParams);
        if (GlobalFileSystem.Gp == NULL)
        {
                return false;
        }
        GlobalFileSystem.Initialized = 1;
        return true;
}

void FileSystem_Shutdown()
{
        if (!GlobalFileSystem.Initialized)
        {
                return;
        }
        MemoryGp_Destroy(GlobalFileSystem.Gp);
        GlobalFileSystem.Gp = NULL;
        GlobalFileSystem.Initialized = 0;
}

Bool FileSystem_IsInitialized()
{
        return GlobalFileSystem.Initialized != 0;
}

// Streaming I/O

FileSystemFile* FileSystem_Open(STR Path, U32 Mode)
{
        DWORD Access;
        DWORD Disposition;
        WCHAR WidePath[1024];
        HANDLE Handle;
        FileSystemFile* File;

        if (!GlobalFileSystem.Initialized || Path == NULL || Path[0] == '\0')
        {
                return NULL;
        }
        switch (Mode)
        {
        case FileSystemModeRead:
                Access = GENERIC_READ;
                Disposition = OPEN_EXISTING;
                break;
        case FileSystemModeWrite:
                Access = GENERIC_WRITE;
                Disposition = CREATE_ALWAYS;
                break;
        case FileSystemModeAppend:
                Access = FILE_APPEND_DATA | SYNCHRONIZE; // every write lands at the end
                Disposition = OPEN_ALWAYS;
                break;
        default:
                return NULL;
        }
        if (!FileSystemWidePath(Path, WidePath, (U32)(sizeof(WidePath) / sizeof(WidePath[0]))))
        {
                return NULL;
        }
        Handle = CreateFileW(WidePath, Access, FILE_SHARE_READ, NULL,
                Disposition, FILE_ATTRIBUTE_NORMAL, NULL);
        if (Handle == INVALID_HANDLE_VALUE)
        {
                return NULL;
        }
        File = (FileSystemFile*)MemoryGp_Alloc(GlobalFileSystem.Gp,
                (ISize)sizeof(FileSystemFile), MemoryTagEngine);
        if (File == NULL)
        {
                CloseHandle(Handle);
                return NULL;
        }
        File->Handle = Handle;
        File->Mode = Mode;
        if (Mode == FileSystemModeAppend)
        {
                // informational only: FILE_APPEND_DATA writes land at the end anyway
                LARGE_INTEGER Zero;
                Zero.QuadPart = 0;
                SetFilePointerEx(Handle, Zero, NULL, FILE_END);
        }
        return File;
}

Bool FileSystem_Close(FileSystemFile* File)
{
        if (File == NULL)
        {
                return false;
        }
        CloseHandle(File->Handle);
        return MemoryGp_Free(GlobalFileSystem.Gp, File);
}

ISize FileSystem_Size(const FileSystemFile* File)
{
        LARGE_INTEGER Size;

        if (File == NULL || !GetFileSizeEx(File->Handle, &Size))
        {
                return 0;
        }
        return (ISize)Size.QuadPart;
}

U64 FileSystem_Tell(const FileSystemFile* File)
{
        LARGE_INTEGER Zero;
        LARGE_INTEGER Pos;

        if (File == NULL)
        {
                return (U64)-1;
        }
        Zero.QuadPart = 0;
        if (!SetFilePointerEx(File->Handle, Zero, &Pos, FILE_CURRENT))
        {
                return (U64)-1;
        }
        return (U64)Pos.QuadPart;
}

ISize FileSystem_Read(FileSystemFile* File, void* Dst, ISize Size)
{
        ISize Done = 0;

        if (File == NULL || Dst == NULL)
        {
                return 0;
        }
        while (Done < Size)
        {
                DWORD Chunk = (Size - Done > (ISize)0x40000000)
                        ? (DWORD)0x40000000 : (DWORD)(Size - Done);
                DWORD Got = 0;

                if (!ReadFile(File->Handle, (BYTE*)Dst + Done, Chunk, &Got, NULL))
                {
                        break;
                }
                if (Got == 0)
                {
                        break; // end of file
                }
                Done += Got;
        }
        return Done;
}

ISize FileSystem_Write(FileSystemFile* File, const void* Src, ISize Size)
{
        ISize Done = 0;

        if (File == NULL || Src == NULL)
        {
                return 0;
        }
        while (Done < Size)
        {
                DWORD Chunk = (Size - Done > (ISize)0x40000000)
                        ? (DWORD)0x40000000 : (DWORD)(Size - Done);
                DWORD Put = 0;

                if (!WriteFile(File->Handle, (const BYTE*)Src + Done, Chunk, &Put, NULL) || Put == 0)
                {
                        break;
                }
                Done += Put;
        }
        return Done;
}

Bool FileSystem_Seek(FileSystemFile* File, U64 Offset)
{
        LARGE_INTEGER Pos;

        if (File == NULL)
        {
                return false;
        }
        Pos.QuadPart = (LONGLONG)Offset;
        return SetFilePointerEx(File->Handle, Pos, NULL, FILE_BEGIN) != 0;
}

// Whole-file I/O

Bool FileSystem_ReadFile(MemoryGp* Gp, STR Path, ISize* SizeOut, void** DataOut, U32 Tag)
{
        FileSystemFile* File;
        ISize Size;
        void* Data;

        if (SizeOut)
        {
                *SizeOut = 0;
        }
        if (DataOut)
        {
                *DataOut = NULL;
        }
        if (Gp == NULL || Path == NULL || SizeOut == NULL || DataOut == NULL)
        {
                return false;
        }

        File = FileSystem_Open(Path, FileSystemModeRead);
        if (File == NULL)
        {
                return false;
        }
        Size = FileSystem_Size(File);
        if (Size == 0)
        {
                FileSystem_Close(File);
                *SizeOut = 0;
                *DataOut = (void*)(ISize)1; // empty files are readable: callers test Data == NULL as failure
                return true;
        }
        Data = MemoryGp_Alloc(Gp, Size, Tag);
        if (Data == NULL)
        {
                FileSystem_Close(File);
                return false;
        }
        if (FileSystem_Read(File, Data, Size) != Size)
        {
                FileSystem_Close(File);
                MemoryGp_Free(Gp, Data);
                return false;
        }
        FileSystem_Close(File);
        *SizeOut = Size;
        *DataOut = Data;
        return true;
}

Bool FileSystem_WriteFile(STR Path, const void* Data, ISize Size)
{
        FileSystemFile* File;

        if (Path == NULL || (Size > 0 && Data == NULL))
        {
                return false;
        }
        File = FileSystem_Open(Path, FileSystemModeWrite);
        if (File == NULL)
        {
                return false;
        }
        if (FileSystem_Write(File, Data, Size) != Size)
        {
                FileSystem_Close(File);
                return false;
        }
        return FileSystem_Close(File);
}

/* Overwrite Path through a temp file and a replacing rename, so a failed
 * write leaves the previous content intact. */

Bool FileSystem_WriteFileAtomic(STR Path, const void* Data, ISize Size)
{
        C8 Temp[1024];
        ISize Length;
        WCHAR WideTemp[1024];
        WCHAR WidePath[1024];
        Bool Ok;

        if (Path == NULL || Path[0] == '\0')
        {
                return false;
        }
        Length = (ISize)strlen(Path);
        if (Length + 5 >= (ISize)sizeof(Temp))
        {
                return FileSystem_WriteFile(Path, Data, Size); // no room for the suffix: plain write
        }
        memcpy(Temp, Path, (USize)Length + 1);
        Temp[Length] = '.';
        Temp[Length + 1] = 't';
        Temp[Length + 2] = 'm';
        Temp[Length + 3] = 'p';
        Temp[Length + 4] = '\0';
        if (!FileSystemWidePath(Temp, WideTemp, (U32)(sizeof(WideTemp) / sizeof(WideTemp[0])))
                || !FileSystemWidePath(Path, WidePath, (U32)(sizeof(WidePath) / sizeof(WidePath[0]))))
        {
                return false;
        }
        Ok = FileSystem_WriteFile(Temp, Data, Size)
                && MoveFileExW(WideTemp, WidePath, MOVEFILE_REPLACE_EXISTING) != 0;
        if (!Ok)
        {
                DeleteFileW(WideTemp);
        }
        return Ok;
}

Bool FileSystem_AppendFile(STR Path, const void* Data, ISize Size)
{
        FileSystemFile* File;

        if (Path == NULL || (Size > 0 && Data == NULL))
        {
                return false;
        }
        File = FileSystem_Open(Path, FileSystemModeAppend);
        if (File == NULL)
        {
                return false;
        }
        if (FileSystem_Write(File, Data, Size) != Size)
        {
                FileSystem_Close(File);
                return false;
        }
        return FileSystem_Close(File);
}

// Metadata

Bool FileSystem_Exists(STR Path)
{
        DWORD Attr;
        WCHAR WidePath[1024];

        if (Path == NULL || !FileSystemWidePath(Path, WidePath, (U32)(sizeof(WidePath) / sizeof(WidePath[0]))))
        {
                return false;
        }
        Attr = GetFileAttributesW(WidePath);
        return Attr != INVALID_FILE_ATTRIBUTES && (Attr & FILE_ATTRIBUTE_DIRECTORY) == 0; // files only: directory paths read as missing
}

Bool FileSystem_IsDirectory(STR Path)
{
        DWORD Attr;
        WCHAR WidePath[1024];

        if (Path == NULL || !FileSystemWidePath(Path, WidePath, (U32)(sizeof(WidePath) / sizeof(WidePath[0]))))
        {
                return false;
        }
        Attr = GetFileAttributesW(WidePath);
        return Attr != INVALID_FILE_ATTRIBUTES && (Attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

Bool FileSystem_GetSize(STR Path, ISize* SizeOut)
{
        WIN32_FILE_ATTRIBUTE_DATA Info;
        WCHAR WidePath[1024];

        if (SizeOut)
        {
                *SizeOut = 0;
        }
        if (Path == NULL || SizeOut == NULL || !FileSystemWidePath(Path, WidePath, (U32)(sizeof(WidePath) / sizeof(WidePath[0]))))
        {
                return false;
        }
        if (!GetFileAttributesExW(WidePath, GetFileExInfoStandard, &Info)
                || (Info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
                return false;
        }
        *SizeOut = (ISize)((U64)Info.nFileSizeHigh << 32 | Info.nFileSizeLow);
        return true;
}

/* Last write time of a file or directory in 100 nanosecond units since
 * 1601-01-01 (the Win32 FILETIME value); false for a missing path. */

Bool FileSystem_GetLastWriteTime(STR Path, U64* TimeOut)
{
        WIN32_FILE_ATTRIBUTE_DATA Info;
        WCHAR WidePath[1024];

        if (TimeOut != NULL)
        {
                *TimeOut = 0;
        }
        if (Path == NULL || TimeOut == NULL || !FileSystemWidePath(Path, WidePath, (U32)(sizeof(WidePath) / sizeof(WidePath[0]))))
        {
                return false;
        }
        if (!GetFileAttributesExW(WidePath, GetFileExInfoStandard, &Info))
        {
                return false;
        }
        *TimeOut = (U64)Info.ftLastWriteTime.dwHighDateTime << 32 | Info.ftLastWriteTime.dwLowDateTime;
        return true;
}

Bool FileSystem_Delete(STR Path)
{
        WCHAR WidePath[1024];

        return Path != NULL && FileSystemWidePath(Path, WidePath, (U32)(sizeof(WidePath) / sizeof(WidePath[0])))
                && DeleteFileW(WidePath) != 0;
}

Bool FileSystem_CreateDirectory(STR Path)
{
        WCHAR WidePath[1024];

        return Path != NULL && FileSystemWidePath(Path, WidePath, (U32)(sizeof(WidePath) / sizeof(WidePath[0])))
                && CreateDirectoryW(WidePath, NULL) != 0;
}

Bool FileSystem_DeleteDirectory(STR Path)
{
        WCHAR WidePath[1024];

        return Path != NULL && FileSystemWidePath(Path, WidePath, (U32)(sizeof(WidePath) / sizeof(WidePath[0])))
                && RemoveDirectoryW(WidePath) != 0;
}

// Directory enumeration

FileSystemIter* FileSystem_Begin(STR Path)
{
        C8 Pattern[512];
        WCHAR WidePattern[1024];
        FileSystemIter* Iter;
        ISize Len;

        if (!GlobalFileSystem.Initialized || Path == NULL || Path[0] == '\0')
        {
                return NULL;
        }
        Len = FileSystem_PathJoin(Pattern, sizeof(Pattern), Path, "*");
        if (Len == (ISize)-1)
        {
                return NULL;
        }
        if (!FileSystemWidePath(Pattern, WidePattern, (U32)(sizeof(WidePattern) / sizeof(WidePattern[0]))))
        {
                return NULL;
        }
        Iter = (FileSystemIter*)MemoryGp_Alloc(GlobalFileSystem.Gp,
                (ISize)sizeof(FileSystemIter), MemoryTagEngine);
        if (Iter == NULL)
        {
                return NULL;
        }
        Iter->Find = FindFirstFileW(WidePattern, &Iter->Data);
        if (Iter->Find == INVALID_HANDLE_VALUE)
        {
                MemoryGp_Free(GlobalFileSystem.Gp, Iter);
                return NULL;
        }
        Iter->First = true;
        return Iter;
}

Bool FileSystem_Next(FileSystemIter* Iter, FileSystemEntry* Out)
{
        const WCHAR* Name;

        if (Iter == NULL || Out == NULL)
        {
                return false;
        }
        for (;;)
        {
                if (Iter->First)
                {
                        Iter->First = false;
                }
                else if (!FindNextFileW(Iter->Find, &Iter->Data))
                {
                        return false;
                }
                Name = Iter->Data.cFileName;
                if (Name[0] == L'.' && (Name[1] == L'\0' || (Name[1] == L'.' && Name[2] == L'\0')))
                {
                        continue;
                }
                memset(Out, 0, sizeof(*Out));
                if (!FileSystemUtf8(Name, Out->Name, (U32)sizeof(Out->Name)))
                {
                        continue; // undecodable name: skipped, the rest of the folder still lists
                }
                Out->Directory = (Iter->Data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                Out->Size = Out->Directory ? 0
                        : (ISize)((U64)Iter->Data.nFileSizeHigh << 32 | Iter->Data.nFileSizeLow);
                return true;
        }
}

void FileSystem_End(FileSystemIter* Iter)
{
        if (Iter == NULL)
        {
                return;
        }
        FindClose(Iter->Find);
        MemoryGp_Free(GlobalFileSystem.Gp, Iter);
}

// Path helpers

ISize FileSystem_PathJoin(C8* Dst, ISize DstCap, STR Dir, STR Name)
{
        ISize DirLen = 0;
        ISize NameLen = 0;
        ISize Total;
        ISize I;

        if (Dst == NULL || DstCap <= 0)
        {
                return -1;
        }
        Dir = Dir ? Dir : "";
        Name = Name ? Name : "";

        while (Dir[DirLen] != '\0')
        {
                ++DirLen;
        }
        while (Name[NameLen] != '\0')
        {
                ++NameLen;
        }
        Total = DirLen + NameLen;
        if (DirLen > 0 && NameLen > 0
                && Dir[DirLen - 1] != '\\' && Dir[DirLen - 1] != '/')
        {
                ++Total; // separator
        }
        if (Total + 1 > DstCap)
        {
                if (DstCap > 0)
                {
                        Dst[0] = '\0'; // fail closed: callers snprintf from Dst
                }
                return -1;
        }
        for (I = 0; I < DirLen; ++I)
        {
                Dst[I] = Dir[I];
        }
        if (Total > DirLen + NameLen)
        {
                Dst[DirLen] = '\\';
                ++DirLen;
        }
        for (I = 0; I < NameLen; ++I)
        {
                Dst[DirLen + I] = Name[I];
        }
        Dst[Total] = '\0';
        return Total;
}

STR FileSystem_PathFileName(STR Path)
{
        STR Last = NULL;
        STR S;

        if (Path == NULL)
        {
                return NULL;
        }
        for (S = Path; *S != '\0'; ++S)
        {
                if (*S == '\\' || *S == '/')
                {
                        Last = S;
                }
        }
        return Last ? Last + 1 : Path;
}

STR FileSystem_PathExtension(STR Path)
{
        STR Name;
        STR Dot = NULL;
        STR S;

        Name = FileSystem_PathFileName(Path);
        if (Name == NULL)
        {
                return NULL;
        }
        for (S = Name; *S != '\0'; ++S)
        {
                if (*S == '.')
                {
                        Dot = S;
                }
        }
        if (Dot == NULL || Dot == Name)
        {
                return NULL;
        }
        return Dot + 1;
}
