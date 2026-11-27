#ifndef _BS_CODE_PATCH_H_
#define _BS_CODE_PATCH_H_

#include "common.h"
#include "data_win.h"

// Generic bytecode patch pack (--code-patch): swaps a game's compiled CODE
// entries (plus their VARI/FUNC/SCPT/GLOB/STRG references) for mod-supplied
// versions, e.g. a border mod's extended background scripts. Applied to an
// already-parsed DataWin before any renderer or VM state is built, so every
// later consumer (code-index tables, event dispatch, sprite maps) sees the
// patched world.
//
// Deliberately generic: no function, variable, string, or chapter names
// appear anywhere in this loader. Patches are pure data supplied by the
// caller; every name is an opaque string matched verbatim.
//
// Patch file format: a JSON object (see the converter that authors it):
//   "runtimeBlobBase"  number: absolute base the modded bytecode blob is
//                      rebased to (the base game's own blob minimum, so the
//                      runtime resolves entries exactly as it would the
//                      base file's own blob).
//   "codeBlob"         {"file": "code-blob.bin", "size": N}: the modded
//                      CODE bytecode blob; "file" is absolute as-is or
//                      resolved against the patch file's directory.
//   "stringAppend"     [string, ...]: strings appended to STRG (the mod only
//                      ever appends; the base prefix is verified untouched by
//                      the converter, not re-checked here).
//   "entries"          [{ "function", "length", "locals", "args", "offset",
//                      "blobOff" } | null, ...]: the full modded CODE table
//                      in order (null marks an empty slot), one entry per
//                      base slot; a count mismatch fails the load.
//   "variables"        [{ "name", "instanceType", "occurrences",
//                      "firstAddress" }]: the full modded VARI table.
//   "functions"        [{ "name", "occurrences", "firstAddress" }]: the full
//                      modded FUNC table.
//   "codeLocals"       [{ "name", "locals": [{ "varID", "name" }] }] | null.
//   "scripts"          [{ "name", "codeId" } | null]: the full modded SCPT.
//   "glob"             [codeId, ...]: the full modded GLOB id list.
//   "codeAliases"      [{"from", "to"}, ...] (optional, may be absent):
//                      rename links for GameMaker re-compiles that rename
//                      entries (e.g. numeric collision-event suffixes
//                      becoming stable-id suffixes). When a base reference
//                      names an entry the patched table no longer carries,
//                      the loader follows at most one alias from -> to and
//                      repoints through the target; a missing or ambiguous
//                      target fails the load instead of silently misbinding.
//                      A null "to" marks a proven deletion (the mod has
//                      no such handler): the reference remaps to -1, which
//                      the VM runs as a silent no-op. The converter authors
//                      these mechanically (never by hand) and refuses to emit
//                      an ambiguous link.
// firstAddress values arrive already rebased to runtimeBlobBase (the
// converter applies the single modded-base-to-runtime-base delta); the
// loader installs them verbatim. Inserted CODE entries (present in the mod
// but absent from the base order) shift raw indices, so after installing
// the modded order the loader repoints every index-based code reference it
// can reach (OBJT/TMLN actions, SCPT/ROOM creation codes, GLOB is installed
// wholesale) through an old-index -> name -> new-index map; references the
// base order cannot name fail the load instead of silently misbinding.

typedef struct {
    char* path;            // patch JSON path (owned, for log messages)
    char* dir;             // patch file's directory (owned, blob resolution)
    uint32_t runtimeBlobBase;
    uint8_t* blob;         // owned modded bytecode blob
    size_t blobSize;
    char** appendStrings;  // stb_ds array of owned appended strings
    // CODE entries in modded order (stb_ds array; present=false = null slot).
    struct CodePatchEntry* entries;
    // VARI/FUNC/SCPT/GLOB payloads (stb_ds arrays; CodePatchLocals for locals).
    struct CodePatchVar* variables;
    struct CodePatchFunc* functions;
    struct CodePatchLocals* codeLocals;  // NULL when the JSON holds null
    bool hasCodeLocals;
    struct CodePatchScript* scripts;
    int32_t* globIds;  // stb_ds array of modded GLOB code ids
    struct CodePatchAlias* aliases;  // stb_ds array; empty when the JSON holds no 'codeAliases'
} CodePatch;

typedef struct CodePatchAlias {
    char* from;    // base-side name (owned)
    char* to;      // patched-table name (owned, nullptr when toNone)
    bool toNone;   // true when the entry was deleted: references remap to -1 (no code)
} CodePatchAlias;

typedef struct CodePatchEntry {
    bool present;
    char* name;        // owned
    uint32_t length;
    uint16_t locals;
    uint16_t args;
    uint32_t offset;
    uint32_t blobOff;  // offset of this entry's bytecode inside blob
} CodePatchEntry;

typedef struct CodePatchVar {
    char* name;  // owned
    int32_t instanceType;
    int32_t varID;  // file-carried id (WAD15+: -6 builtin, -7 self, argument/global slots); installed verbatim
    uint32_t occurrences;
    uint32_t firstAddress;
} CodePatchVar;

typedef struct CodePatchFunc {
    char* name;  // owned
    uint32_t occurrences;
    uint32_t firstAddress;
} CodePatchFunc;

typedef struct CodePatchLocalVar {
    uint32_t varID;
    char* name;  // owned
} CodePatchLocalVar;

typedef struct CodePatchLocals {
    char* name;  // owned
    CodePatchLocalVar* locals;  // stb_ds array (owned entries)
} CodePatchLocals;

typedef struct CodePatchScript {
    bool present;
    char* name;  // owned (NULL when !present)
    int32_t codeId;
} CodePatchScript;

// Loads one patch JSON file into *patch (a heap object, NULL when empty).
// Later files replace earlier ones wholesale. Returns true on success,
// false (after logging) when the file cannot be read, is not a patch
// object, or holds a malformed entry.
bool CodePatch_loadFile(CodePatch** patch, const char* path);

// Applies a loaded patch to an already-parsed DataWin; the DataWin owns the
// result (replaced tables and buffers are freed with it). Names absent from
// the game that the patch needs (appended strings, inserted entry names)
// live in a DataWin-owned string block. Returns true on success, false
// (after logging) when the patch does not fit the loaded game.
bool CodePatch_apply(DataWin* dataWin, CodePatch* patch);

// Frees all patch storage. Must be called after apply (the DataWin holds its
// own copies of everything it needs).
void CodePatch_free(CodePatch* patch);

#endif /* _BS_CODE_PATCH_H_ */
