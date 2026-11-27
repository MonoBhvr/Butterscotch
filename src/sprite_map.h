#ifndef _BS_SPRITE_MAP_H_
#define _BS_SPRITE_MAP_H_

#include "common.h"
#include "data_win.h"

// Generic sprite/texture asset resolver: maps game sprite or background names
// to mod-supplied image files (--sprite-map) that are used at texture-load
// time instead of the embedded texture pages.
//
// Deliberately generic: no sprite, background, file, or language names appear
// anywhere in this resolver. Maps are pure data supplied by the caller; every
// entry names an opaque asset and points at opaque image files. Entries are
// merged in load order, so later files win on name collision.
//
// Map file format: a JSON object. Each key is a game sprite or background
// name; each value takes one of three shapes:
//   "name": "<image.png>"          - replaces frame 0 (the whole asset when
//                                    it holds a single frame; a note is logged
//                                    when the sprite holds more frames).
//   "name": ["<f0.png>", ...]      - replaces frames 0..N in order; trailing
//                                    game frames keep their embedded images.
//   "name": {"0": "<f0.png>", ...} - replaces only the listed frames; keys
//                                    must be decimal frame indices, unlisted
//                                    frames keep their embedded images.
// Backgrounds hold a single image, so only frame 0 may be listed for them.
// Every listed path must be a non-empty string pointing at a readable image;
// anything else is fail-fast, mirroring the string-pack and font-map loaders.
typedef struct {
    char* key;      // game sprite/background name (owned)
    char* value;    // unused, always NULL (required by the string-hash macros)
    char** frames;  // stb_ds array of owned per-frame image paths; a NULL slot
                    // (object form only) keeps that frame's embedded image
} SpriteMapEntry;

// Loads one JSON object file into *table (an stb_ds string hash, NULL when
// empty). Later files override earlier ones on name collision (the whole
// entry is replaced). Returns true on success, false (after logging) when the
// file cannot be read, is not a JSON object, or holds a malformed entry.
bool SpriteMap_loadFile(SpriteMapEntry** table, const char* path);

// Applies a loaded map to an already-parsed DataWin, before any renderer is
// created: for every mapped name present in the game, each listed frame is
// repointed at a newly appended texture page holding the mod-supplied image,
// leaving the embedded pages (possibly shared with other assets) untouched.
// Names absent from the game are skipped with a warning. Returns true on
// success, false (after logging) when an image file cannot be read or decoded
// or a frame index is out of range.
bool SpriteMap_apply(DataWin* dataWin, SpriteMapEntry* map);

// Frees all map storage (names, paths, and the table itself).
void SpriteMap_free(SpriteMapEntry* map);

#endif /* _BS_SPRITE_MAP_H_ */
