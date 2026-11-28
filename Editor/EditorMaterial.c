/*
        EditorMaterial.c - the material editor of the open world: the
        editable copy of the map material table, live parameter edits
        through RendererMesh_SetMaterialParams and the persistent save
        through Map_WriteMaterials plus a reload.
*/

#include "Editor.h"
#include "EditorIcons.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// One editable material (the map table plus room for new entries).
typedef struct EditorMaterialEntry
{
        C8 Name[64];
        F32 BaseColor[3];
        F32 Roughness;
        F32 Metallic;
        F32 Alpha;
        C8 Diffuse[EDITOR_MAX_PATH];
        C8 Normal[EDITOR_MAX_PATH];
        C8 RoughnessMetallic[EDITOR_MAX_PATH];
} EditorMaterialEntry;

typedef struct EditorMaterials
{
        EditorMaterialEntry* Entries;
        U32 Count;
        U32 Capacity;
        U32 Selected;
        Bool Dirty;
        F32 ListScroll;
        F32 EditorScroll;
        const Map* LoadedFrom; // the world the table was imported from
        C8 LoadedPath[EDITOR_MAX_PATH];
        RendererTexture* Preview[3]; // diffuse, normal, packed roughness/metallic
        C8 PreviewPath[3][EDITOR_MAX_PATH];
} EditorMaterials;

static EditorMaterials GlobalMaterials;

/* Release the streamed thumbnails of the selected material. */

static void EditorMaterialDropPreviews(void)
{
        U32 I;

        for (I = 0; I < 3; ++I)
        {
                if (GlobalMaterials.Preview[I] != NULL)
                {
                        RendererStreaming_ReleaseTexture(GlobalMaterials.Preview[I]);
                        GlobalMaterials.Preview[I] = NULL;
                }
                GlobalMaterials.PreviewPath[I][0] = '\0';
        }
}

/* Import the material table of the open world (after every load / reload).
 * KeepSelection preserves the edited row across the reload an Apply causes. */

static void EditorMaterialImport(EditorState* State, Bool KeepSelection)
{
        U32 Keep = GlobalMaterials.Selected;
        U32 I;

        GlobalMaterials.Count = 0;
        GlobalMaterials.Selected = EDITOR_NO_SELECTION;
        GlobalMaterials.Dirty = false;
        GlobalMaterials.LoadedFrom = State->World.MapData;
        snprintf(GlobalMaterials.LoadedPath, sizeof(GlobalMaterials.LoadedPath), "%s", State->World.SourcePath);
        EditorMaterialDropPreviews();
        if (State->World.MapData == NULL)
        {
                return;
        }
        if (Map_GetMaterialCount(State->World.MapData) > GlobalMaterials.Capacity)
        {
                U32 NewCapacity = Map_GetMaterialCount(State->World.MapData) + 16;
                EditorMaterialEntry* NewEntries = (EditorMaterialEntry*)realloc(GlobalMaterials.Entries, (USize)NewCapacity * sizeof(EditorMaterialEntry));

                if (NewEntries == NULL)
                {
                        return;
                }
                GlobalMaterials.Entries = NewEntries;
                GlobalMaterials.Capacity = NewCapacity;
        }
        for (I = 0; I < Map_GetMaterialCount(State->World.MapData); ++I)
        {
                MapMaterialInfo Info;
                EditorMaterialEntry* Entry = &GlobalMaterials.Entries[I];

                if (!Map_GetMaterial(State->World.MapData, I, &Info))
                {
                        break;
                }
                memset(Entry, 0, sizeof(*Entry));
                snprintf(Entry->Name, sizeof(Entry->Name), "%s", Info.Name ? Info.Name : "");
                memcpy(Entry->BaseColor, Info.BaseColor, sizeof(Entry->BaseColor));
                Entry->Roughness = Info.Roughness;
                Entry->Metallic = Info.Metallic;
                Entry->Alpha = Info.Alpha;
                snprintf(Entry->Diffuse, sizeof(Entry->Diffuse), "%s", Info.Diffuse ? Info.Diffuse : "");
                snprintf(Entry->Normal, sizeof(Entry->Normal), "%s", Info.Normal ? Info.Normal : "");
                snprintf(Entry->RoughnessMetallic, sizeof(Entry->RoughnessMetallic), "%s", Info.RoughnessMetallic ? Info.RoughnessMetallic : "");
                ++GlobalMaterials.Count;
        }
        if (KeepSelection && Keep < GlobalMaterials.Count)
        {
                GlobalMaterials.Selected = Keep;
        }
}

/* Live-apply the entry to every mesh of that material index in the world. */

static void EditorMaterialLive(EditorState* State, U32 Index)
{
        U32 Mesh;

        if (State->World.MapData == NULL || Index >= GlobalMaterials.Count)
        {
                return;
        }
        for (Mesh = 0; Mesh < Map_GetMeshCount(State->World.MapData); ++Mesh)
        {
                U32 Material;
                RendererMesh* Handle;

                if (!Map_GetMeshMaterial(State->World.MapData, Mesh, &Material) || Material != Index)
                {
                        continue;
                }
                Handle = Map_GetMeshHandle(State->World.MapData, Mesh);
                if (Handle != NULL)
                {
                        EditorMaterialEntry* Entry = &GlobalMaterials.Entries[Index];

                        RendererMesh_SetMaterialParams(Handle, Entry->BaseColor, Entry->Roughness, Entry->Metallic, Entry->Alpha);
                }
        }
}

/* Write the table into the engine map behind the world and reload it. */

static void EditorMaterialApply(EditorState* State)
{
        MapMaterialDefinition* Definitions;
        U32 I;
        Bool Ok;

        if (State->World.MapData == NULL || GlobalMaterials.Count == 0 || State->World.EnginePath[0] == '\0')
        {
                return;
        }
        Definitions = (MapMaterialDefinition*)malloc((USize)GlobalMaterials.Count * sizeof(MapMaterialDefinition));
        if (Definitions == NULL)
        {
                snprintf(State->Status, sizeof(State->Status), "material save: out of memory");
                return;
        }
        memset(Definitions, 0, (USize)GlobalMaterials.Count * sizeof(MapMaterialDefinition));
        for (I = 0; I < GlobalMaterials.Count; ++I)
        {
                EditorMaterialEntry* Entry = &GlobalMaterials.Entries[I];

                Definitions[I].Name = Entry->Name;
                Definitions[I].BaseColor[0] = Entry->BaseColor[0];
                Definitions[I].BaseColor[1] = Entry->BaseColor[1];
                Definitions[I].BaseColor[2] = Entry->BaseColor[2];
                Definitions[I].Roughness = Entry->Roughness;
                Definitions[I].Metallic = Entry->Metallic;
                Definitions[I].Alpha = Entry->Alpha;
                Definitions[I].Diffuse = Entry->Diffuse[0] != '\0' ? Entry->Diffuse : NULL;
                Definitions[I].Normal = Entry->Normal[0] != '\0' ? Entry->Normal : NULL;
                Definitions[I].RoughnessMetallic = Entry->RoughnessMetallic[0] != '\0' ? Entry->RoughnessMetallic : NULL;
        }
        Ok = Map_WriteMaterials(State->World.EnginePath, State->World.EnginePath, Definitions, GlobalMaterials.Count);
        free(Definitions);
        if (!Ok)
        {
                snprintf(State->Status, sizeof(State->Status), "material save failed: %s", Map_GetLastError());
                return;
        }
        GlobalMaterials.Dirty = false;
        EditorWorld_Reload(State); // reloads from the patched engine path, the import keeps the selection
}

// One labeled slider row; returns true when the value changed.

static Bool EditorMaterialSlider(EditorUi* Ui, EditorRect Rect, STR Label, F32* Value)
{
        EditorRect Row = Rect;

        Row.Height = EDITOR_UI_COMPACT_ROW + 2.0f;
        return EditorUi_Slider(Ui, Row, Label, Value, 0.0f, 1.0f);
}

/* Store the browser-selected file relative to the working directory when it
 * lives under it (the convention the glTF importer writes and the map loader
 * reads), so the map never carries a machine-local absolute path; anything
 * else is kept as it is. */

static void EditorMaterialRelativePath(C8* Out, U32 Cap, STR Selected, STR Base)
{
        ISize Length = 0;

        while (Base[Length] != '\0')
        {
                ++Length;
        }
        if (Length > 0 && (Base[Length - 1] == '\\' || Base[Length - 1] == '/'))
        {
                --Length; // the separator is matched separately below
        }
        if (Length > 0 && strncmp(Base, Selected, (size_t)Length) == 0
                && (Selected[Length] == '\\' || Selected[Length] == '/'))
        {
                snprintf(Out, Cap, "%s", &Selected[Length + 1]);
                return;
        }
        snprintf(Out, Cap, "%s", Selected);
}

/* A texture slot row: the path field, a browse button (copies the file
 * selected in the asset browser, stored relative to the world), a clear
 * button and the thumbnail. */

static void EditorMaterialTexture(EditorState* State, EditorRect* Rect, STR Label, C8* Path, U32 PreviewIndex)
{
        EditorUi* Ui = &State->Ui;
        EditorRect Row;
        EditorRect LabelRect;
        EditorRect Field;
        EditorRect Buttons;

        Row = EditorRectCutTop(Rect, EDITOR_UI_ROW_HEIGHT + 2.0f);
        LabelRect = EditorRectCutLeft(&Row, 92.0f);
        EditorUi_Text(Ui, LabelRect.X + 2.0f, EditorUi_TextY(LabelRect, Ui->Fonts.BodySmall), Label, Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
        Buttons = EditorRectCutRight(&Row, 56.0f);
        if (GlobalMaterials.Preview[PreviewIndex] != NULL)
        {
                EditorRect Thumb = EditorRectCutRight(&Row, 20.0f);

                Thumb = EditorRectShrink(Thumb, 2.0f);
                EditorUi_Image(Ui, Thumb, GlobalMaterials.Preview[PreviewIndex], EDITOR_COLOR(0xFFFFFF, 0xFF));
        }
        Field = Row;
        if (EditorUi_TextInput(Ui, Field, Path, EDITOR_MAX_PATH))
        {
                GlobalMaterials.Dirty = true;
        }
        {
                EditorRect Clear = EditorRectCutRight(&Buttons, 26.0f);
                EditorRect Browse = Buttons;

                if (EditorUi_IconButton(Ui, Clear, EDITOR_ICON_CLOSE, "Clear texture"))
                {
                        Path[0] = '\0';
                        GlobalMaterials.Dirty = true;
                }
                if (EditorUi_IconButton(Ui, Browse, EDITOR_ICON_FOLDEROPEN, "Use the file selected in the asset browser"))
                {
                        STR Selected = EditorAssets_SelectedPath();

                        if (Selected != NULL && Selected[0] != '\0')
                        {
                                EditorMaterialRelativePath(Path, EDITOR_MAX_PATH, Selected, EditorAssets_BasePath());
                                GlobalMaterials.Dirty = true;
                        }
                }
        }
        // stream the thumbnail once per path change, drop it when the slot empties
        if (Path[0] != '\0' && strcmp(GlobalMaterials.PreviewPath[PreviewIndex], Path) != 0)
        {
                RendererTexture* Texture = RendererStreaming_RequestTexture(Path, PreviewIndex == 0, false);

                if (Texture != NULL && Texture != GlobalMaterials.Preview[PreviewIndex])
                {
                        if (GlobalMaterials.Preview[PreviewIndex] != NULL)
                        {
                                RendererStreaming_ReleaseTexture(GlobalMaterials.Preview[PreviewIndex]);
                        }
                        GlobalMaterials.Preview[PreviewIndex] = Texture;
                }
                snprintf(GlobalMaterials.PreviewPath[PreviewIndex], sizeof(GlobalMaterials.PreviewPath[PreviewIndex]), "%s", Path);
        }
        else if (Path[0] == '\0' && GlobalMaterials.Preview[PreviewIndex] != NULL)
        {
                RendererStreaming_ReleaseTexture(GlobalMaterials.Preview[PreviewIndex]);
                GlobalMaterials.Preview[PreviewIndex] = NULL;
                GlobalMaterials.PreviewPath[PreviewIndex][0] = '\0';
        }
}

// The panel

void EditorMaterial_Panel(EditorState* State, EditorRect Bounds)
{
        EditorUi* Ui = &State->Ui;

        EditorUi_Rect(Ui, Bounds, Ui->Theme.Panel);

        // the world changed: reimport the table (a reload of the same world,
        // what Apply causes, keeps the selection)
        if (GlobalMaterials.LoadedFrom != State->World.MapData
                || strcmp(GlobalMaterials.LoadedPath, State->World.SourcePath) != 0)
        {
                EditorMaterialImport(State, strcmp(GlobalMaterials.LoadedPath, State->World.SourcePath) == 0);
        }
        if (State->World.MapData == NULL)
        {
                EditorUi_Icon(Ui, Bounds.X + 18.0f, Bounds.Y + 16.0f, 20.0f, EDITOR_ICON_PALETTE, Ui->Theme.TextFaint);
                EditorUi_Text(Ui, Bounds.X + 46.0f, Bounds.Y + 22.0f, "open a world to edit its materials", Ui->Fonts.Body, Ui->Theme.TextMuted);
                EditorUi_Text(Ui, Bounds.X + 46.0f, Bounds.Y + 42.0f, "double-click a map in the asset browser", Ui->Fonts.BodySmall, Ui->Theme.TextFaint);
                return;
        }

        // the action bar
        {
                EditorRect Bar = EditorRectCutTop(&Bounds, 32.0f);
                EditorRect Row = EditorRectShrink(Bar, 5.0f);
                EditorRect Button;

                Button = EditorRectCutRight(&Row, 74.0f);
                if (EditorUi_ButtonEx(Ui, Button, "Apply", EDITOR_ICON_SAVE, GlobalMaterials.Dirty ? Ui->Theme.Primary : Ui->Theme.Button,
                        GlobalMaterials.Dirty ? EDITOR_COLOR(0xFFFFFF, 0xFF) : Ui->Theme.TextMuted))
                {
                        EditorMaterialApply(State);
                }
                Button = EditorRectCutRight(&Row, 30.0f);
                if (EditorUi_IconButton(Ui, Button, EDITOR_ICON_PLUS, "New material (appends, Apply writes it)"))
                {
                        if (GlobalMaterials.Count >= GlobalMaterials.Capacity)
                        {
                                U32 NewCapacity = GlobalMaterials.Capacity ? GlobalMaterials.Capacity * 2 : 16;
                                EditorMaterialEntry* NewEntries = (EditorMaterialEntry*)realloc(GlobalMaterials.Entries, (USize)NewCapacity * sizeof(EditorMaterialEntry));

                                if (NewEntries == NULL)
                                {
                                        return; // out of memory: keep the table as it was
                                }
                                GlobalMaterials.Entries = NewEntries;
                                GlobalMaterials.Capacity = NewCapacity;
                        }
                        {
                                EditorMaterialEntry* Entry = &GlobalMaterials.Entries[GlobalMaterials.Count];

                                memset(Entry, 0, sizeof(*Entry));
                                snprintf(Entry->Name, sizeof(Entry->Name), "material_%u", GlobalMaterials.Count);
                                Entry->BaseColor[0] = 0.8f;
                                Entry->BaseColor[1] = 0.8f;
                                Entry->BaseColor[2] = 0.8f;
                                Entry->Roughness = 0.5f;
                                Entry->Alpha = 0.5f;
                                ++GlobalMaterials.Count;
                                GlobalMaterials.Selected = GlobalMaterials.Count - 1;
                                GlobalMaterials.Dirty = true;
                        }
                }
                if (GlobalMaterials.Dirty)
                {
                        EditorUi_Icon(Ui, Row.X + 4.0f, Row.Y + (Row.Height - 15.0f) * 0.5f, 15.0f, EDITOR_ICON_WARNING, Ui->Theme.Warning);
                        EditorUi_Text(Ui, Row.X + 24.0f, EditorUi_TextY(Row, Ui->Fonts.BodySmall), "unsaved edits - Apply writes the .pmap and reloads", Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                }
                else
                {
                        EditorUi_Text(Ui, Row.X + 4.0f, EditorUi_TextY(Row, Ui->Fonts.BodySmall), "parameters apply live", Ui->Fonts.BodySmall, Ui->Theme.TextFaint);
                }
        }

        // the list (its area is clamped against the panel, the scroll covers
        // the full table)
        if (GlobalMaterials.Entries == NULL && GlobalMaterials.Count > 0)
        {
                GlobalMaterials.Count = 0; // a failed import must not leave a count without a table
        }
        {
                F32 FullHeight = (F32)GlobalMaterials.Count * EDITOR_UI_ROW_HEIGHT + 4.0f;
                F32 ListHeight = FullHeight;
                EditorRect List;
                U32 I;

                if (ListHeight > Bounds.Height * 0.45f)
                {
                        ListHeight = Bounds.Height * 0.45f;
                }
                List = EditorRectCutTop(&Bounds, ListHeight);
                {
                        F32 Scroll = EditorUi_BeginScroll(Ui, List, &GlobalMaterials.ListScroll, FullHeight > ListHeight ? FullHeight : ListHeight);
                        F32 Y = List.Y + 2.0f - Scroll;

                        for (I = 0; I < GlobalMaterials.Count; ++I)
                        {
                                EditorRect Row;
                                EditorColor Swatch;

                                if (Y > List.Y + List.Height || Y + EDITOR_UI_ROW_HEIGHT < List.Y)
                                {
                                        Y += EDITOR_UI_ROW_HEIGHT;
                                        continue;
                                }
                                Row.X = List.X + 2.0f;
                                Row.Y = Y;
                                Row.Width = List.Width - 4.0f - (FullHeight > List.Height ? EDITOR_UI_SCROLL_WIDTH : 0.0f);
                                Row.Height = EDITOR_UI_ROW_HEIGHT;
                                Swatch = EditorUi_SwatchColor(GlobalMaterials.Entries[I].BaseColor);
                                EditorUi_PushId(Ui, I); // rows keep their identity while the list scrolls
                                if (EditorUi_Selectable(Ui, Row, GlobalMaterials.Entries[I].Name, EDITOR_ICON_TEXTURE, Swatch, GlobalMaterials.Selected == I))
                                {
                                        GlobalMaterials.Selected = I;
                                }
                                EditorUi_PopId(Ui);
                                Y += EDITOR_UI_ROW_HEIGHT;
                        }
                        EditorUi_EndScroll(Ui);
                }
        }

        // the selected material editor
        if (GlobalMaterials.Selected != EDITOR_NO_SELECTION && GlobalMaterials.Selected >= GlobalMaterials.Count)
        {
                GlobalMaterials.Selected = GlobalMaterials.Count ? GlobalMaterials.Count - 1 : EDITOR_NO_SELECTION; // a reimport shrank the table
        }
        if (GlobalMaterials.Selected < GlobalMaterials.Count)
        {
                EditorMaterialEntry* Entry = &GlobalMaterials.Entries[GlobalMaterials.Selected];
                EditorRect Editor = Bounds;
                F32 ContentHeight = 30.0f + 68.0f + 22.0f + 22.0f + 26.0f + 3.0f * (EDITOR_UI_ROW_HEIGHT + 2.0f) + 8.0f;
                F32 Scroll;

                Scroll = EditorUi_BeginScroll(Ui, Editor, &GlobalMaterials.EditorScroll, ContentHeight);
                {
                        EditorRect Row;
                        F32 Y = Editor.Y - Scroll;

                        // name
                        Row.X = Editor.X + 6.0f;
                        Row.Y = Y + 4.0f;
                        Row.Width = Editor.Width - 12.0f;
                        Row.Height = EDITOR_UI_ROW_HEIGHT;
                        if (EditorUi_TextInput(Ui, Row, Entry->Name, sizeof(Entry->Name)))
                        {
                                GlobalMaterials.Dirty = true;
                        }
                        Y += 30.0f;

                        // base color
                        Row.X = Editor.X + 6.0f;
                        Row.Y = Y;
                        Row.Width = Editor.Width - 12.0f;
                        Row.Height = 62.0f;
                        if (EditorUi_ColorEdit(Ui, Row, "Base color", Entry->BaseColor))
                        {
                                GlobalMaterials.Dirty = true;
                                EditorMaterialLive(State, GlobalMaterials.Selected);
                        }
                        Y += 68.0f;

                        // scalar sliders
                        Row.X = Editor.X + 6.0f;
                        Row.Width = Editor.Width - 12.0f;
                        Row.Y = Y;
                        if (EditorMaterialSlider(Ui, Row, "Roughness", &Entry->Roughness))
                        {
                                GlobalMaterials.Dirty = true;
                                EditorMaterialLive(State, GlobalMaterials.Selected);
                        }
                        Y += 22.0f;
                        Row.Y = Y;
                        if (EditorMaterialSlider(Ui, Row, "Metallic", &Entry->Metallic))
                        {
                                GlobalMaterials.Dirty = true;
                                EditorMaterialLive(State, GlobalMaterials.Selected);
                        }
                        Y += 22.0f;
                        Row.Y = Y;
                        if (EditorMaterialSlider(Ui, Row, "Alpha cutoff", &Entry->Alpha))
                        {
                                GlobalMaterials.Dirty = true;
                                EditorMaterialLive(State, GlobalMaterials.Selected);
                        }
                        Y += 26.0f;

                        // texture slots
                        Row.X = Editor.X + 6.0f;
                        Row.Width = Editor.Width - 12.0f;
                        Row.Y = Y;
                        Row.Height = 200.0f;
                        EditorMaterialTexture(State, &Row, "Diffuse", Entry->Diffuse, 0);
                        EditorMaterialTexture(State, &Row, "Normal", Entry->Normal, 1);
                        EditorMaterialTexture(State, &Row, "Rough / Metal", Entry->RoughnessMetallic, 2);
                }
                EditorUi_EndScroll(Ui);
        }
}

void EditorMaterial_Shutdown(void)
{
        EditorMaterialDropPreviews();
        if (GlobalMaterials.Entries != NULL)
        {
                free(GlobalMaterials.Entries);
                GlobalMaterials.Entries = NULL;
        }
        GlobalMaterials.Count = 0;
        GlobalMaterials.Capacity = 0;
        GlobalMaterials.LoadedFrom = NULL;
        GlobalMaterials.LoadedPath[0] = '\0';
}
