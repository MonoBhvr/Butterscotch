#ifndef _BS_PACK_MANIFEST_H_
#define _BS_PACK_MANIFEST_H_

#include "common.h"

// Generic per-game pack resolution: selects which string/font/sprite/code/
// code-patch/audio pack files apply to the currently loaded data.win, re-resolved on
// every loop iteration (initial boot AND each game_change), so a handoff to
// a different game automatically picks up that game's pack set instead of
// inheriting the previous game's files.
//
// Deliberately generic: no game, platform, chapter, asset, or language names
// appear anywhere in this provider. Manifests are pure data supplied by the
// caller; identities and paths are opaque strings matched verbatim.
//
// Manifest file format: a JSON object. Each key is a data.win identity; each
// value is an object naming any subset of the eight pack classes (same names
// as the command-line flags, without the leading dashes):
//   "string-pack", "string-literals", "font-map", "sprite-map",
//   "code-map", "code-patch", "audio-map", "audio-root"
// Each class value is an array of pack-file path strings (possibly empty);
// "audio-root" lists external-audio search directories rather than files, and
// is consumed by the audio backends when a requested audio file is absent
// from the loaded bundle (see audio_root.h). Every class except "audio-root"
// fully replaces the matching command-line list for a matched entry;
// "audio-root" only replaces it when the entry actually lists directories,
// so an explicit --audio-root is never silently dropped.
// Pack paths are absolute as-is, or resolved against the directory holding
// the manifest file when relative. Unknown class names are skipped with a
// warning; malformed values are fail-fast.
//
// Identity matching: for the loaded data.win the provider tries, in order,
//   1. the normalized game_change requested subpath for this iteration
//      (e.g. "chapter5_windows/data.win"; direct boots have none),
//   2. "<parent-dir-name>/<file-name>" (e.g. "base/ch5_data.win"),
//   3. the bare file name (e.g. "ch5_data.win").
// The first manifest key equal to any candidate wins. No match means the
// command-line pack flags apply unchanged (existing behavior).
//
// Selection semantics: a matched entry FULLY defines the iteration's pack
// set — classes the entry omits (or lists empty) get no pack files, even
// when the command line names some. Classes never consult both sources, so
// a previous game's packs can neither leak in nor be overridden piecemeal.
typedef struct {
    char* identity;        // manifest key (owned)
    char** stringPack;     // resolved paths (stb array of owned strings)
    char** stringLiterals; // resolved paths (stb array of owned strings)
    char** fontMap;        // resolved paths (stb array of owned strings)
    char** spriteMap;      // resolved paths (stb array of owned strings)
    char** codeMap;        // resolved paths (stb array of owned strings)
    char** codePatch;      // resolved paths (stb array of owned strings)
    char** audioMap;       // resolved paths (stb array of owned strings)
    char** audioRoot;      // resolved external-audio search dirs (stb array of owned strings)
} PackManifestEntry;

// Loads and merges every manifest file (later files win on identity
// collision). manifestPaths is a borrowed stb array of paths (may be NULL).
// Returns the merged table (NULL when no files were given or all were
// empty); on any unreadable/unparsable/malformed file logs an error,
// frees everything, sets *failed, and returns NULL.
PackManifestEntry* PackManifest_load(char** manifestPaths, bool* failed);

// Resolves the loaded data.win to one manifest entry (or NULL when nothing
// matches, in which case the command-line packs apply). requestSubpath is
// the normalized game_change requested subpath for this iteration, or NULL
// on a direct boot; dataWinPath is the loaded file's path. Logs which
// identity matched (or the candidates tried).
PackManifestEntry* PackManifest_resolve(PackManifestEntry* manifest, const char* requestSubpath, const char* dataWinPath);

// Frees all manifest storage (identities, path arrays, and the table).
void PackManifest_free(PackManifestEntry* manifest);

#endif /* _BS_PACK_MANIFEST_H_ */
