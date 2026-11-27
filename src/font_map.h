#ifndef _BS_FONT_MAP_H_
#define _BS_FONT_MAP_H_

#include "common.h"
#include "data_win.h"

// Generic font-asset resolver: maps game font names to mod-supplied atlas
// image files (--font-map) that are used at font-load time instead of the
// embedded texture pages.
//
// Deliberately generic: no font names, file names, or language codes appear
// anywhere in this resolver. Maps are pure data supplied by the caller; every
// entry names an opaque font and points at an opaque image file. Entries are
// merged in load order, so later files win on name collision.
typedef struct {
    char* key;
    char* value;
} FontMapEntry;

// Loads one JSON object file into *table (an stb_ds string hash, NULL when
// empty). Every top-level entry must map a name to an atlas image path;
// later files override earlier ones on name collision. Returns true on
// success, false (after logging) when the file cannot be read, is not a
// JSON object, or holds a non-string value.
bool FontMap_loadFile(FontMapEntry** table, const char* path);

// Applies a loaded map to an already-parsed DataWin, before any renderer is
// created: for every mapped name present in the game, the named font is
// repointed at a newly appended texture page holding the mod-supplied image,
// and (when a sidecar metrics document is found next to the image) its glyph
// table is replaced with the sidecar's. Names absent from the game are
// skipped with a warning. Returns true on success, false (after logging)
// when an atlas file cannot be read or decoded.
bool FontMap_apply(DataWin* dataWin, FontMapEntry* map);

// Frees all map storage (names, paths, and the table itself).
void FontMap_free(FontMapEntry* map);

#endif /* _BS_FONT_MAP_H_ */
