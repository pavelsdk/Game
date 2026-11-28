/*
        EditorAssets.c - the asset browser panel: a directory tree of the
        working folder, a file list with type icons, texture previews
        through the streaming system and the open / import actions.
*/

#include "Editor.h"
#include "EditorIcons.h"

#include <windows.h> // GetCurrentDirectoryW of the browser root

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// One row of the file list.
typedef struct EditorAssetEntry
{
        C8 Name[264];
        ISize Size;
        Bool Directory;
        U32 Icon;
} EditorAssetEntry;

// Browser state (the editor is a singleton application).
typedef struct EditorAssets
{
        C8 Base[EDITOR_MAX_PATH]; // the working directory at startup, paths are stored relative to it
        C8 Root[EDITOR_MAX_PATH]; // the browsed directory
        C8* Entries; // EditorAssetEntry table, malloc'ed
        U32 EntryCount;
        U32 EntryCapacity;
        F32 Scroll;
        U32 Selected; // index into Entries, EDITOR_NO_SELECTION when none
        C8 SelectedPath[EDITOR_MAX_PATH];
        RendererTexture* Preview; // streamed preview of the selected image
        C8 PreviewPath[EDITOR_MAX_PATH]; // the requested path, success or not: no per-frame retries
} EditorAssets;

static EditorAssets GlobalAssets;

/* Classify one file by its extension. */

static U32 EditorAssetsIcon(STR Name, Bool Directory)
{
        STR Extension = FileSystem_PathExtension(Name);

        if (Directory)
        {
                return EDITOR_ICON_FOLDER;
        }
        if (Extension == NULL)
        {
                return EDITOR_ICON_FILE;
        }
        if (strcmp(Extension, "pmap") == 0)
        {
                return EDITOR_ICON_MAP;
        }
        if (strcmp(Extension, "gltf") == 0 || strcmp(Extension, "glb") == 0)
        {
                return EDITOR_ICON_IMPORT;
        }
        if (strcmp(Extension, "png") == 0 || strcmp(Extension, "jpg") == 0 || strcmp(Extension, "jpeg") == 0
                || strcmp(Extension, "tga") == 0 || strcmp(Extension, "bmp") == 0)
        {
                return EDITOR_ICON_IMAGE;
        }
        if (strcmp(Extension, "json") == 0)
        {
                return EDITOR_ICON_FILETEXT;
        }
        return EDITOR_ICON_FILE;
}

/* Full path of one entry into Out. */

static void EditorAssetsPath(C8* Out, U32 Cap, STR Name);

/* Scan Root into the entry table (directories first, then files). The
 * previous selection is kept when the row is still there after the scan. */

static void EditorAssetsScan(EditorState* State)
{
        FileSystemIter* Iter;
        FileSystemEntry Entry;
        C8 KeepPath[EDITOR_MAX_PATH];
        U32 I;
        U32 J;

        (void)State;
        snprintf(KeepPath, sizeof(KeepPath), "%s", GlobalAssets.SelectedPath);
        GlobalAssets.EntryCount = 0;
        Iter = FileSystem_Begin(GlobalAssets.Root);
        if (Iter == NULL)
        {
                GlobalAssets.Selected = EDITOR_NO_SELECTION;
                GlobalAssets.SelectedPath[0] = '\0';
                return;
        }
        while (FileSystem_Next(Iter, &Entry))
        {
                if (Entry.Name[0] == '.')
                {
                        continue; // hidden entries are skipped before the table grows for them
                }
                if (GlobalAssets.EntryCount >= GlobalAssets.EntryCapacity)
                {
                        U32 NewCapacity = GlobalAssets.EntryCapacity ? GlobalAssets.EntryCapacity * 2 : 128;
                        EditorAssetEntry* NewEntries = (EditorAssetEntry*)realloc(GlobalAssets.Entries, (USize)NewCapacity * sizeof(EditorAssetEntry));

                        if (NewEntries == NULL)
                        {
                                break;
                        }
                        GlobalAssets.Entries = (C8*)NewEntries;
                        GlobalAssets.EntryCapacity = NewCapacity;
                }
                {
                        EditorAssetEntry* Row = (EditorAssetEntry*)(GlobalAssets.Entries)
                                + GlobalAssets.EntryCount;

                        snprintf(Row->Name, sizeof(Row->Name), "%s", Entry.Name);
                        Row->Size = Entry.Size;
                        Row->Directory = Entry.Directory;
                        Row->Icon = EditorAssetsIcon(Entry.Name, Entry.Directory);
                        ++GlobalAssets.EntryCount;
                }
        }
        FileSystem_End(Iter);
        // directories first, both groups by name, case-insensitive (insertion sort, lists are small)
        for (I = 1; I < GlobalAssets.EntryCount; ++I)
        {
                EditorAssetEntry Key;
                EditorAssetEntry* Rows = (EditorAssetEntry*)GlobalAssets.Entries;

                Key = Rows[I];
                J = I;
                while (J > 0 && ((Rows[J - 1].Directory == Key.Directory && _stricmp(Rows[J - 1].Name, Key.Name) > 0)
                        || (!Rows[J - 1].Directory && Key.Directory)))
                {
                        Rows[J] = Rows[J - 1];
                        --J;
                }
                Rows[J] = Key;
        }
        GlobalAssets.Selected = EDITOR_NO_SELECTION;
        GlobalAssets.SelectedPath[0] = '\0';
        if (KeepPath[0] != '\0')
        {
                for (I = 0; I < GlobalAssets.EntryCount; ++I)
                {
                        EditorAssetEntry* Row = (EditorAssetEntry*)(GlobalAssets.Entries) + I;
                        C8 Path[EDITOR_MAX_PATH];

                        EditorAssetsPath(Path, sizeof(Path), Row->Name);
                        if (strcmp(Path, KeepPath) == 0)
                        {
                                GlobalAssets.Selected = I;
                                snprintf(GlobalAssets.SelectedPath, sizeof(GlobalAssets.SelectedPath), "%s", KeepPath);
                                break;
                        }
                }
        }
}

/* Full path of one entry into Out. */

static void EditorAssetsPath(C8* Out, U32 Cap, STR Name)
{
        FileSystem_PathJoin(Out, (ISize)Cap, GlobalAssets.Root, Name);
}

/* Release the streamed preview (on refresh, on reselection and at shutdown). */

static void EditorAssetsDropPreview(void)
{
        if (GlobalAssets.Preview != NULL)
        {
                RendererStreaming_ReleaseTexture(GlobalAssets.Preview);
                GlobalAssets.Preview = NULL;
        }
        GlobalAssets.PreviewPath[0] = '\0';
}

/* One level up from Root: stays put on drive roots and UNC share roots. */

static void EditorAssetsUp(void)
{
        STR Name = FileSystem_PathFileName(GlobalAssets.Root);
        U32 Length;
        U32 Separators;
        U32 I;
        C8 Parent[EDITOR_MAX_PATH];

        if (Name == NULL || Name == GlobalAssets.Root)
        {
                return; // no separator: nothing above
        }
        Length = (U32)(UPointer)(USize)(Name - GlobalAssets.Root);
        if (Length > 1 && (GlobalAssets.Root[Length - 1] == '\\' || GlobalAssets.Root[Length - 1] == '/'))
        {
                --Length; // drop the trailing separator
        }
        if (Length == 2 && GlobalAssets.Root[1] == ':')
        {
                return; // a drive root has no parent
        }
        // a UNC path must keep \\server\share
        Separators = 0;
        for (I = 0; I < Length; ++I)
        {
                if (GlobalAssets.Root[I] == '\\' || GlobalAssets.Root[I] == '/')
                {
                        ++Separators;
                }
        }
        if (GlobalAssets.Root[0] == '\\' && GlobalAssets.Root[1] == '\\' && Separators <= 3)
        {
                return; // still inside \\server\share
        }
        if (Length == 0 || (Length == 1 && (GlobalAssets.Root[0] == '\\' || GlobalAssets.Root[0] == '/')))
        {
                return; // degenerate: stay put
        }
        memcpy(Parent, GlobalAssets.Root, Length);
        Parent[Length] = '\0';
        snprintf(GlobalAssets.Root, sizeof(GlobalAssets.Root), "%s", Parent);
        EditorAssetsDropPreview();
        EditorAssetsScan(NULL);
}

void EditorAssets_Initialize(EditorState* State)
{
        WCHAR WideRoot[EDITOR_MAX_PATH];
        int Length;

        memset(&GlobalAssets, 0, sizeof(GlobalAssets));
        Length = GetCurrentDirectoryW((int)(sizeof(WideRoot) / sizeof(WideRoot[0])), WideRoot);
        if (Length > 0 && WideCharToMultiByte(CP_UTF8, 0, WideRoot, -1, GlobalAssets.Root, sizeof(GlobalAssets.Root), NULL, NULL) < 1)
        {
                GlobalAssets.Root[0] = '\0';
        }
        snprintf(GlobalAssets.Base, sizeof(GlobalAssets.Base), "%s", GlobalAssets.Root);
        EditorAssetsScan(State);
}

void EditorAssets_Shutdown(void)
{
        EditorAssetsDropPreview();
        if (GlobalAssets.Entries != NULL)
        {
                free(GlobalAssets.Entries);
                GlobalAssets.Entries = NULL;
        }
        GlobalAssets.EntryCount = 0;
        GlobalAssets.EntryCapacity = 0;
}

STR EditorAssets_SelectedPath(void)
{
        return GlobalAssets.SelectedPath;
}

STR EditorAssets_BasePath(void)
{
        return GlobalAssets.Base;
}

/* Open one entry: maps load into the viewport, directories descend. */

static void EditorAssetsOpen(EditorState* State, U32 Index)
{
        EditorAssetEntry* Rows = (EditorAssetEntry*)GlobalAssets.Entries;
        EditorAssetEntry* Row;
        C8 Path[EDITOR_MAX_PATH];

        if (Index >= GlobalAssets.EntryCount)
        {
                return;
        }
        Row = &Rows[Index];
        EditorAssetsPath(Path, sizeof(Path), Row->Name);
        if (Row->Directory)
        {
                snprintf(GlobalAssets.Root, sizeof(GlobalAssets.Root), "%s", Path);
                EditorAssetsDropPreview();
                EditorAssetsScan(State);
                return;
        }
        {
                STR Extension = FileSystem_PathExtension(Row->Name);

                if (Extension != NULL && (strcmp(Extension, "pmap") == 0 || strcmp(Extension, "gltf") == 0 || strcmp(Extension, "glb") == 0))
                {
                        EditorWorld_Open(State, Path);
                }
        }
}

// The panel

void EditorAssets_Panel(EditorState* State, EditorRect Bounds)
{
        EditorUi* Ui = &State->Ui;
        EditorRect Header;
        EditorRect List;
        EditorRect Preview;
        EditorAssetEntry* Rows = (EditorAssetEntry*)GlobalAssets.Entries;
        F32 ContentHeight;
        F32 Scroll;

        EditorUi_Rect(Ui, Bounds, Ui->Theme.Panel);

        // the header: up button, refresh, the current directory (the tail of
        // the path stays visible, that is the folder being browsed)
        Header = EditorRectCutTop(&Bounds, EDITOR_UI_TOOLBAR_HEIGHT - 4.0f);
        {
                EditorRect Row = EditorRectShrink(Header, 5.0f);
                EditorRect Button;

                Button = EditorRectCutLeft(&Row, 26.0f);
                if (EditorUi_IconButton(Ui, Button, EDITOR_ICON_ARROWLEFT, "Up one folder"))
                {
                        EditorAssetsUp();
                }
                Button = EditorRectCutLeft(&Row, 26.0f);
                if (EditorUi_IconButton(Ui, Button, EDITOR_ICON_REFRESH, "Rescan folder"))
                {
                        EditorAssetsDropPreview();
                        EditorAssetsScan(State);
                }
                EditorUi_TextClippedTail(Ui, Row, GlobalAssets.Root, Ui->Fonts.BodySmall, Ui->Theme.TextFaint);
        }

        // the preview strip of the selected image, at the image's own aspect
        if (GlobalAssets.Preview != NULL)
        {
                U32 TextureWidth = 0;
                U32 TextureHeight = 0;

                Preview = EditorRectCutBottom(&Bounds, 150.0f);
                EditorUi_Rect(Ui, Preview, Ui->Theme.PanelRaised);
                EditorUi_HLine(Ui, Preview.X, Preview.Y, Preview.Width, Ui->Theme.Border);
                RendererTexture_GetSize(GlobalAssets.Preview, &TextureWidth, &TextureHeight);
                {
                        EditorRect Image = EditorRectShrink(Preview, 8.0f);
                        EditorRect Info;
                        F32 Aspect = TextureWidth > 0 && TextureHeight > 0 ? (F32)TextureWidth / (F32)TextureHeight : 1.0f;
                        F32 W = Image.Height * Aspect;
                        EditorRect Box;

                        if (W > Image.Width)
                        {
                                W = Image.Width;
                        }
                        Box.X = Image.X + (Image.Width - W) * 0.5f;
                        Box.Y = Image.Y;
                        Box.Width = W;
                        Box.Height = Image.Height;
                        EditorUi_Image(Ui, Box, GlobalAssets.Preview, EDITOR_COLOR(0xFFFFFF, 0xFF));
                        Info = Box;
                        Info.Y = Box.Y + Box.Height - 14.0f; // the caption strip under the image, not over it
                        Info.Height = 14.0f;
                        EditorUi_TextClippedTail(Ui, Info, GlobalAssets.PreviewPath, Ui->Fonts.BodySmall, Ui->Theme.TextFaint);
                }
        }

        // the file list
        List = Bounds;
        ContentHeight = (F32)GlobalAssets.EntryCount * EDITOR_UI_ROW_HEIGHT + 8.0f;
        Scroll = EditorUi_BeginScroll(Ui, List, &GlobalAssets.Scroll, ContentHeight);
        {
                U32 I;
                F32 Y = List.Y + 4.0f - Scroll;

                for (I = 0; I < GlobalAssets.EntryCount; ++I)
                {
                        EditorRect Row;

                        if (Y > List.Y + List.Height || Y + EDITOR_UI_ROW_HEIGHT < List.Y)
                        {
                                Y += EDITOR_UI_ROW_HEIGHT;
                                continue; // culled outside the scroll clip
                        }
                        Row.X = List.X + 2.0f;
                        Row.Y = Y;
                        Row.Width = List.Width - 4.0f - (ContentHeight > List.Height ? EDITOR_UI_SCROLL_WIDTH : 0.0f);
                        Row.Height = EDITOR_UI_ROW_HEIGHT;
                        if (!Rows[I].Directory)
                        {
                                C8 Size[32];

                                if (Rows[I].Size > 1024 * 1024)
                                {
                                        snprintf(Size, sizeof(Size), "%.1f MB", (F64)Rows[I].Size / (1024.0 * 1024.0));
                                }
                                else if (Rows[I].Size > 1024)
                                {
                                        snprintf(Size, sizeof(Size), "%.1f KB", (F64)Rows[I].Size / 1024.0);
                                }
                                else
                                {
                                        snprintf(Size, sizeof(Size), "%d B", (int)Rows[I].Size);
                                }
                                EditorUi_TextRight(Ui, Row, Size, Ui->Fonts.BodySmall, Ui->Theme.TextFaint);
                                Row.Width -= EditorUi_TextWidth(Ui, Size, Ui->Fonts.BodySmall) + 12.0f; // the name clips against the size column
                        }
                        EditorUi_PushId(Ui, I); // rows keep their identity while the list scrolls
                        if (EditorUi_Selectable(Ui, Row, Rows[I].Name, Rows[I].Icon, 0, GlobalAssets.Selected == I))
                        {
                                GlobalAssets.Selected = I;
                                EditorAssetsPath(GlobalAssets.SelectedPath, sizeof(GlobalAssets.SelectedPath), Rows[I].Name);
                        }
                        if (GlobalAssets.Selected == I && Ui->Input.MouseDouble[0] && EditorRectContains(Row, Ui->Input.MouseX, Ui->Input.MouseY))
                        {
                                EditorAssetsOpen(State, I); // folders descend, maps and gltf scenes open
                                Ui->Input.MouseDouble[0] = false;
                        }
                        EditorUi_PopId(Ui);
                        Y += EDITOR_UI_ROW_HEIGHT;
                }
                if (GlobalAssets.EntryCount == 0)
                {
                        EditorUi_Text(Ui, List.X + 10.0f, List.Y + 10.0f, "empty folder", Ui->Fonts.Body, Ui->Theme.TextFaint);
                }
        }
        EditorUi_EndScroll(Ui);

        // the selected image streams as the preview, requested once per pick
        if (GlobalAssets.SelectedPath[0] != '\0')
        {
                STR Extension = FileSystem_PathExtension(GlobalAssets.SelectedPath);

                if (Extension != NULL && (strcmp(Extension, "png") == 0 || strcmp(Extension, "jpg") == 0
                        || strcmp(Extension, "jpeg") == 0 || strcmp(Extension, "tga") == 0 || strcmp(Extension, "bmp") == 0))
                {
                        if (strcmp(GlobalAssets.PreviewPath, GlobalAssets.SelectedPath) != 0)
                        {
                                RendererTexture* Texture = RendererStreaming_RequestTexture(GlobalAssets.SelectedPath, true, false);

                                if (Texture != NULL && Texture != GlobalAssets.Preview)
                                {
                                        EditorAssetsDropPreview();
                                        GlobalAssets.Preview = Texture;
                                }
                                // recorded either way: a failed request must not retry every frame
                                snprintf(GlobalAssets.PreviewPath, sizeof(GlobalAssets.PreviewPath), "%s", GlobalAssets.SelectedPath);
                        }
                }
                else
                {
                        EditorAssetsDropPreview(); // a folder or a non-image selection shows no stale preview
                }
        }
        else
        {
                EditorAssetsDropPreview();
        }
}
