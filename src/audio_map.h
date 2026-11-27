#ifndef _BS_AUDIO_MAP_H_
#define _BS_AUDIO_MAP_H_

#include "common.h"
#include "data_win.h"

// Generic sound-asset resolver: maps game sound names to mod-supplied sound
// files (--audio-map) that are served at audio-load time instead of the
// embedded or external bytes the game shipped with.
//
// Deliberately generic: no sound names, file names, or language codes appear
// anywhere in this resolver. Maps are pure data supplied by the caller; every
// entry names an opaque sound and points at an opaque sound file. Entries are
// merged in load order, so later files win on name collision.
//
// Map file format: a JSON object. Each key is a game sound (SOND) name; each
// value is the path of a mod-supplied sound file holding encoded audio bytes
// the runner's audio backends can decode from memory (WAV or Ogg Vorbis).
// Every value must be a non-empty string pointing at a readable sound file;
// anything else is fail-fast, mirroring the font-map loader.
typedef struct {
    char* key;    // game sound name (owned)
    char* value;  // mod-supplied sound file path (owned)
} AudioMapEntry;

// Loads one JSON object file into *table (an stb_ds string hash, NULL when
// empty). Later files override earlier ones on name collision. Returns true
// on success, false (after logging) when the file cannot be read, is not a
// JSON object, or holds a non-string value.
bool AudioMap_loadFile(AudioMapEntry** table, const char* path);

// Applies a loaded map to an already-parsed DataWin, before any audio system
// is created: for every mapped name present in the game, the mod-supplied
// file's bytes are appended as a new audio entry and the named sound is
// repointed at it (default group, embedded-memory path), leaving the game's
// own entries (possibly shared with other sounds) untouched. Names absent
// from the game are appended as new SOND slots (owned name, default group,
// embedded-memory path at a freshly staged entry) in map-file order, so a
// map listing added sounds in modded-data.win order reproduces the modded
// sound indices on a vanilla boot. Returns true on success, false
// (after logging) when a sound file cannot be read or decoded.
bool AudioMap_apply(DataWin* dataWin, AudioMapEntry* map);

// Frees all map storage (names, paths, and the table itself).
void AudioMap_free(AudioMapEntry* map);

#endif /* _BS_AUDIO_MAP_H_ */
