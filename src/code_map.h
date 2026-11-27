#ifndef _BS_CODE_MAP_H_
#define _BS_CODE_MAP_H_

#include "common.h"
#include "gml_method.h"  // BuiltinFunc (guarded; no project includes)

// Generic script-function registry: maps game function names to natively
// implemented behaviours (--code-map) that become GML-callable at load time.
//
// Deliberately generic: no function names or codes appear anywhere in this
// registry. Maps are pure data supplied by the caller; every entry names an
// opaque function and selects an opaque behaviour. Entries merge in load
// order, so later files win on name collision.
//
// Supported behaviours ("op"):
//   "const_string"   {"value": string}            -> returns the string
//   "const_real"     {"value": number}            -> returns the number
//   "last_in_ranges" {"ranges": [[lo,hi], ...]}   -> true when the last
//        Unicode scalar of argument 0 falls in any inclusive range
//   "split_syllable" {}                           -> decomposes the last
//        character of argument 0 into a 3-element array of
//        compatibility-jamo strings [lead, vowel, tail] ("" when absent;
//        ["","",""] when the character is not a precomposed syllable)
//   "join_jamo"      {}                           -> composes argument 0
//        ([lead, vowel] or [lead, vowel, tail] jamo strings) into one
//        precomposed syllable ("" when any part is unknown or missing)
//   "final_pick"     {"pairs": [[open, closed], ...]} -> picks one entry
//        from the table by argument 1: for words whose last character is
//        outside the precomposed-syllable and jamo ranges, Latin capitals
//        L..N select the closed form, anything else the open form;
//        otherwise the tail part of the decomposition selects the open
//        form (absent tail) or the closed form (present tail).
//
// Entries may carry an optional "probe" ({"args": [...], "expect": ...}):
// after registration the entry is invoked once with the given arguments,
// the call is logged, and a present "expect" that does not match fails the
// load. Probes exercise the exact native entry points that GML calls
// dispatch to, so the boot log itself is the callability evidence.

typedef struct VMContext VMContext;

typedef enum {
    PROBE_NULL,
    PROBE_BOOL,
    PROBE_NUMBER,
    PROBE_STRING,
    PROBE_ARRAY,
} ProbeValueType;

typedef struct ProbeValue {
    ProbeValueType type;
    bool boolean;
    double number;
    char* string;              // owned when type == PROBE_STRING
    struct ProbeValue* items;  // stb_ds array when type == PROBE_ARRAY
} ProbeValue;

typedef struct {
    char* key;
    char* op;
    // Behaviour parameters (owned; only the fields the op needs are set).
    char* constString;   // const_string value
    double constReal;    // const_real value
    int32_t* ranges;     // last_in_ranges: flat [lo, hi] cells (stb_ds array)
    char** pairs;        // final_pick: flat [open, closed] cells (stb_ds array)
    // Optional probe (owned). hasProbe marks a present "probe" object.
    bool hasProbe;
    ProbeValue probeArgs;  // PROBE_ARRAY of converted "args" when present
    bool hasProbeExpect;
    ProbeValue probeExpect;  // converted "expect" when present
} CodeMapEntry;

// Loads one JSON object file into *table (an stb_ds string hash, NULL when
// empty). Every top-level entry must be an object with a known "op" and
// valid parameters; later files replace earlier ones wholesale on name
// collision. Returns true on success, false (after logging) when the file
// cannot be read, is not a JSON object, or holds a malformed entry.
bool CodeMap_loadFile(CodeMapEntry** table, const char* path);

// Registers every entry as a GML-callable native: names already known to
// the VM (built-ins or FUNC-table references) are overridden in place and
// their cached call targets repointed, new names are added. Runs each
// entry's probe when present (probe mismatch fails the apply). Returns true
// on success, false (after logging) on probe mismatch or when the table
// holds more entries than the runner can bind.
bool CodeMap_apply(VMContext* vm, CodeMapEntry* map);

// Returns the native entry point that must win for call-name `funcName`,
// or nullptr when no code-map entry claims it. Exact match first, then the
// trailing segments after each '_' boundary, so a bare script name also
// matches the longer code-chunk spellings the game's own tables hold.
// Only names registered through a code map ever match: every other builtin
// and script resolves exactly as before. Live call paths (method binding,
// call-by-value, script execution) consult this to prefer an override over
// script code the same way cached CALL targets do.
BuiltinFunc CodeMap_nativeForName(const char* funcName);

// Frees all map storage (names, parameters, probes, and the table itself).
void CodeMap_free(CodeMapEntry* map);

#endif /* _BS_CODE_MAP_H_ */
