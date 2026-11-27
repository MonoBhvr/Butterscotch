#ifndef _BS_STRING_PACK_H_
#define _BS_STRING_PACK_H_

#include "common.h"
#include "data_win.h"

// Generic string-pack provider: key/value tables loaded from external JSON
// files (--string-pack) that override game string lookups at runtime.
//
// A second table shape reuses the same loader for load-time literal
// rewriting (--string-literals): entries whose key matches an inline string
// constant in the game's compiled code have that constant repointed at the
// entry value before the game runs. Literal tables are kept separate from
// lookup packs because their keys live in different namespaces: pack keys
// name lookup slots (and also occur as code literals that must keep
// resolving through the lookup), while literal keys ARE the text to
// replace. Mixing both shapes in one file would corrupt the lookups.
//
// Deliberately generic: no language codes, file names, font/sprite names, or
// script names appear anywhere in this provider. Packs are pure data supplied
// by the caller; every entry is an opaque key mapping to an opaque value.
typedef struct {
    char* key;
    char* value;
} StringPackEntry;

// Loads one JSON object file into *table (an stb_ds string hash, NULL when
// empty). Every top-level entry becomes a key/value override; later files win
// over earlier ones on key collision. Returns true on success, false (after
// logging) when the file cannot be read or is not a JSON object.
bool StringPack_loadFile(StringPackEntry** table, const char* path);

// Returns the pack value for key, or NULL when the pack has no such key.
const char* StringPack_lookup(StringPackEntry* table, const char* key);

// Rewrites inline string constants at load: every STRG slot whose content
// exactly matches a table key is repointed at that entry's value. Slots
// borrow the entry values (the table must outlive the DataWin; the runner
// owns it and always frees the DataWin first). Every matching slot is
// repointed, so all code sites that pushed the same literal observe the same
// replacement. Returns the number of slots repointed (0 when either side is
// NULL). Logs each replaced key once plus a total.
int StringPack_applyLiterals(DataWin* dataWin, StringPackEntry* table);

// Frees all pack storage (keys, values, and the table itself).
void StringPack_free(StringPackEntry* table);

#endif /* _BS_STRING_PACK_H_ */
