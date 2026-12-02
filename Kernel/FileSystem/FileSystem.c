/*
        FileSystem.c - synchronous Win32 file I/O on top of the memory module.
        Whole-file reads allocate through the caller's gp; module objects
        (streaming handles, iterators) live in one internal gp.
*/

#include "FileSystem.h"
#include "../Utils/Utils.h"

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
        WIN32_FIND_DATAA Data;
        Bool First;
};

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
        DWORD Share;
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
                Access = FILE_APPEND_DATA | FILE_READ_DATA | SYNCHRONIZE; // every write lands at the end, reads/size/tell work
                Disposition = OPEN_ALWAYS;
                break;
        default:
                return NULL;
        }
        // reads must tolerate a concurrent writer (e.g. a log this process appends to)
        Share = FILE_SHARE_READ | (Mode == FileSystemModeRead ? FILE_SHARE_WRITE : 0);
        Handle = CreateFileA(Path, Access, Share, NULL,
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
                return true; // empty file: NULL buffer, size 0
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
        return Path != NULL && GetFileAttributesA(Path) != INVALID_FILE_ATTRIBUTES;
}

Bool FileSystem_IsDirectory(STR Path)
{
        DWORD Attr;

        if (Path == NULL)
        {
                return false;
        }
        Attr = GetFileAttributesA(Path);
        return Attr != INVALID_FILE_ATTRIBUTES && (Attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

Bool FileSystem_GetSize(STR Path, ISize* SizeOut)
{
        WIN32_FILE_ATTRIBUTE_DATA Info;

        if (SizeOut)
        {
                *SizeOut = 0;
        }
        if (Path == NULL || SizeOut == NULL)
        {
                return false;
        }
        if (!GetFileAttributesExA(Path, GetFileExInfoStandard, &Info)
                || (Info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
                return false;
        }
        *SizeOut = (ISize)((U64)Info.nFileSizeHigh << 32 | Info.nFileSizeLow);
        return true;
}

Bool FileSystem_Delete(STR Path)
{
        return Path != NULL && DeleteFileA(Path) != 0;
}

Bool FileSystem_CreateDirectory(STR Path)
{
        return Path != NULL && CreateDirectoryA(Path, NULL) != 0;
}

Bool FileSystem_DeleteDirectory(STR Path)
{
        return Path != NULL && RemoveDirectoryA(Path) != 0;
}

// Directory enumeration

FileSystemIter* FileSystem_Begin(STR Path)
{
        C8 Pattern[280];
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
        Iter = (FileSystemIter*)MemoryGp_Alloc(GlobalFileSystem.Gp,
                (ISize)sizeof(FileSystemIter), MemoryTagEngine);
        if (Iter == NULL)
        {
                return NULL;
        }
        Iter->Find = FindFirstFileA(Pattern, &Iter->Data);
        if (Iter->Find == INVALID_HANDLE_VALUE)
        {
                DWORD Attributes;

                /* some file systems report no match for an EMPTY directory:
                 * keep the iteration (it yields nothing) only when the
                 * directory itself exists */
                Attributes = (GetLastError() == ERROR_FILE_NOT_FOUND)
                                ? GetFileAttributesA(Path) : INVALID_FILE_ATTRIBUTES;
                if (Attributes == INVALID_FILE_ATTRIBUTES || (Attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
                {
                        MemoryGp_Free(GlobalFileSystem.Gp, Iter);
                        return NULL;
                }
                Iter->First = false; // the invalid handle makes Next yield nothing
                return Iter;
        }
        Iter->First = true;
        return Iter;
}

Bool FileSystem_Next(FileSystemIter* Iter, FileSystemEntry* Out)
{
        const C8* Name;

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
                else if (!FindNextFileA(Iter->Find, &Iter->Data))
                {
                        return false;
                }
                Name = Iter->Data.cFileName;
                if (strcmp(Name, ".") == 0 || strcmp(Name, "..") == 0)
                {
                        continue;
                }
                memset(Out, 0, sizeof(*Out));
                Utils_CopyString(Out->Name, Name, (ISize)sizeof(Out->Name));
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
        if (Iter->Find != INVALID_HANDLE_VALUE) // an empty iteration has no handle
        {
                FindClose(Iter->Find);
        }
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

        DirLen = (ISize)strlen(Dir);
        NameLen = (ISize)strlen(Name);
        Total = DirLen + NameLen;
        if (DirLen > 0 && NameLen > 0
                && Dir[DirLen - 1] != '\\' && Dir[DirLen - 1] != '/')
        {
                ++Total; // separator
        }
        if (Total + 1 > DstCap)
        {
                return -1; // does not fit: Dst stays untouched
        }
        memcpy(Dst, Dir, (USize)DirLen);
        I = DirLen;
        if (Total > DirLen + NameLen)
        {
                Dst[I] = '\\';
                ++I;
        }
        memcpy(Dst + I, Name, (USize)NameLen);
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


/* The directory of the running executable, without the trailing separator
(GetModuleFileNameA, one OS call). Empty when the executable lives in the
drive root; false for bad arguments or when the path does not fit. */
Bool FileSystem_ExeDirectory(C8* Dst, ISize Capacity)
{
        DWORD Size;
        STR Cut;

        if (Dst == NULL || Capacity <= 0)
        {
                return false;
        }
        Size = GetModuleFileNameA(NULL, Dst, (DWORD)Capacity);
        if (Size == 0 || Size >= (DWORD)Capacity)
        {
                Dst[0] = 0;
                return false; // the path does not fit
        }
        Cut = FileSystem_PathFileName(Dst);
        if (Cut != Dst)
        {
                Dst[Cut - Dst - 1] = 0; // cut the file name together with its separator
                return true;
        }
        Dst[0] = 0; // no separator: the executable lives in the drive root
        return true;
}
