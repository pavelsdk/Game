/*
        EditorAssets.c - the asset browser panel: a directory tree of the
        working folder, a file list with type icons, texture previews
        through the streaming system and the open / import actions.
*/

#include "Editor.h"
#include "EditorIcons.h"

#include <windows.h> // GetCurrentDirectoryA of the browser root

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
        C8 Root[EDITOR_MAX_PATH]; // the browsed directory
        C8* Entries; // EditorAssetEntry table, malloc'ed
        U32 EntryCount;
        U32 EntryCapacity;
        F32 Scroll;
        U32 Selected; // index into Entries, EDITOR_NO_SELECTION when none
        C8 SelectedPath[EDITOR_MAX_PATH];
        RendererTexture* Preview; // streamed preview of the selected image
        C8 PreviewPath[EDITOR_MAX_PATH];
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

/* Scan Root into the entry table (directories first, then files). */

static void EditorAssetsScan(EditorState* State)
{
        FileSystemIter* Iter;
        FileSystemEntry Entry;
        U32 I;
        U32 J;

        (void)State;
        GlobalAssets.EntryCount = 0;
        Iter = FileSystem_Begin(GlobalAssets.Root);
        if (Iter == NULL)
        {
                return;
        }
        while (FileSystem_Next(Iter, &Entry))
        {
                if (GlobalAssets.EntryCount >= GlobalAssets.EntryCapacity)
                {
                        U32 NewCapacity = GlobalAssets.EntryCapacity ? GlobalAssets.EntryCapacity * 2 : 128;
                        EditorAssetEntry* NewEntries = (EditorAssetEntry*)realloc(GlobalAssets.Entries,
                                (USize)NewCapacity * sizeof(EditorAssetEntry));

                        if (NewEntries == NULL)
                        {
                                break;
                        }
                        GlobalAssets.Entries = (C8*)NewEntries;
                        GlobalAssets.EntryCapacity = NewCapacity;
                }
                if (Entry.Name[0] == '.')
                {
                        continue;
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
        // directories first, both groups by name (insertion sort, lists are small)
        for (I = 1; I < GlobalAssets.EntryCount; ++I)
        {
                EditorAssetEntry Key;
                EditorAssetEntry* Rows = (EditorAssetEntry*)GlobalAssets.Entries;

                Key = Rows[I];
                J = I;
                while (J > 0 && ((Rows[J - 1].Directory == Key.Directory && strcmp(Rows[J - 1].Name, Key.Name) > 0)
                        || (!Rows[J - 1].Directory && Key.Directory)))
                {
                        Rows[J] = Rows[J - 1];
                        --J;
                }
                Rows[J] = Key;
        }
        GlobalAssets.Selected = EDITOR_NO_SELECTION;
        GlobalAssets.SelectedPath[0] = '\0';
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
                GlobalAssets.PreviewPath[0] = '\0';
        }
}

void EditorAssets_Initialize(EditorState* State)
{
        memset(&GlobalAssets, 0, sizeof(GlobalAssets));
        GetCurrentDirectoryA(sizeof(GlobalAssets.Root), GlobalAssets.Root);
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

        // the header: up button, refresh, the current directory
        Header = EditorRectCutTop(&Bounds, EDITOR_UI_TOOLBAR_HEIGHT - 4.0f);
        {
                EditorRect Row = EditorRectShrink(Header, 5.0f);
                EditorRect Button;

                Button = EditorRectCutLeft(&Row, 26.0f);
                if (EditorUi_IconButton(Ui, Button, EDITOR_ICON_ARROWLEFT, "Up one folder"))
                {
                        STR Name = FileSystem_PathFileName(GlobalAssets.Root);

                        if (Name != NULL && Name != GlobalAssets.Root)
                        {
                                C8 Parent[EDITOR_MAX_PATH];
                                U32 Length = (U32)(UPointer)(USize)(Name - GlobalAssets.Root);

                                if (Length > 1 && GlobalAssets.Root[Length - 1] == '\\')
                                {
                                        --Length; // drop the trailing separator
                                }
                                if (Length > 0)
                                {
                                        memcpy(Parent, GlobalAssets.Root, Length);
                                        Parent[Length] = '\0';
                                        snprintf(GlobalAssets.Root, sizeof(GlobalAssets.Root), "%s", Parent);
                                        EditorAssetsDropPreview();
                                        EditorAssetsScan(State);
                                }
                        }
                }
                Button = EditorRectCutLeft(&Row, 26.0f);
                if (EditorUi_IconButton(Ui, Button, EDITOR_ICON_REFRESH, "Rescan folder"))
                {
                        EditorAssetsDropPreview();
                        EditorAssetsScan(State);
                }
                EditorUi_TextClipped(Ui, Row, GlobalAssets.Root, Ui->Fonts.BodySmall, Ui->Theme.TextFaint);
        }

        // the preview strip of the selected image
        if (GlobalAssets.Preview != NULL)
        {
            Preview = EditorRectCutBottom(&Bounds, 150.0f);
            EditorUi_Rect(Ui, Preview, Ui->Theme.PanelRaised);
            EditorUi_HLine(Ui, Preview.X, Preview.Y, Preview.Width, Ui->Theme.Border);
            {
                EditorRect Image = EditorRectShrink(Preview, 8.0f);
                EditorRect Info;
                F32 Aspect = (F32)1.0f; // the streamed texture refines its own aspect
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
                EditorUi_TextClipped(Ui, Info, GlobalAssets.PreviewPath, Ui->Fonts.BodySmall, Ui->Theme.TextFaint);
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
                if (EditorUi_Selectable(Ui, Row, Rows[I].Name, Rows[I].Icon, 0, GlobalAssets.Selected == I))
                {
                        GlobalAssets.Selected = I;
                        EditorAssetsPath(GlobalAssets.SelectedPath, sizeof(GlobalAssets.SelectedPath), Rows[I].Name);
                }
                if (GlobalAssets.Selected == I && Ui->Input.MouseDouble[0] && EditorRectContains(Row, Ui->Input.MouseX, Ui->Input.MouseY))
                {
                        EditorAssetsOpen(State, I);
                        Ui->Input.MouseDouble[0] = false;
                }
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
                }
                Y += EDITOR_UI_ROW_HEIGHT;
            }
            if (GlobalAssets.EntryCount == 0)
            {
                EditorUi_Text(Ui, List.X + 10.0f, List.Y + 10.0f, "empty folder", Ui->Fonts.Body, Ui->Theme.TextFaint);
            }
        }
        EditorUi_EndScroll(Ui);

        // the selected image streams as the preview (requested once per pick)
        if (GlobalAssets.SelectedPath[0] != '\0')
        {
                STR Extension = FileSystem_PathExtension(GlobalAssets.SelectedPath);

                if (Extension != NULL && (strcmp(Extension, "png") == 0 || strcmp(Extension, "jpg") == 0
                        || strcmp(Extension, "jpeg") == 0 || strcmp(Extension, "tga") == 0 || strcmp(Extension, "bmp") == 0)
                        && strcmp(GlobalAssets.PreviewPath, GlobalAssets.SelectedPath) != 0)
                {
                        RendererTexture* Texture = RendererStreaming_RequestTexture(GlobalAssets.SelectedPath, true, false);

                        if (Texture != NULL)
                        {
                                if (Texture != GlobalAssets.Preview)
                                {
                                        EditorAssetsDropPreview();
                                        GlobalAssets.Preview = Texture;
                                }
                                snprintf(GlobalAssets.PreviewPath, sizeof(GlobalAssets.PreviewPath), "%s", GlobalAssets.SelectedPath);
                        }
                }
        }
}
