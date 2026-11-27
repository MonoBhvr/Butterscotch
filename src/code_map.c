#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "code_map.h"
#include "data_win.h"
#include "gml_array.h"
#include "json_reader.h"
#include "log.h"
#include "rvalue.h"
#include "stb_ds.h"
#include "text_utils.h"
#include "utils.h"
#include "vm.h"

// code_map: generic script-function registry (see code_map.h).
//
// Dispatch note: GML CALL instructions resolve through a per-FUNC cache
// built once in VM_create, so CodeMap_apply both extends the native map and
// repoints cached targets. Live lookups that resolve by name at call time
// (method() binding, call-by-value, script execution) consult
// CodeMap_nativeForName so an override wins over script code there too.
//
// A native entry point carries no per-entry payload, so every bound entry
// gets its own tiny thunk out of a static slot pool. The pool resets on
// each apply; a table larger than the pool fails the load instead of
// silently dropping entries.

#define CODEMAP_MAX_SLOTS 128
#define CODEMAP_SYLLABLE_LO 44032u
#define CODEMAP_SYLLABLE_HI 55203u
#define CODEMAP_JAMO_LO 0x3131u
#define CODEMAP_JAMO_HI 0x3163u
#define CODEMAP_VOWEL_LO 0x314Fu
#define CODEMAP_VOWEL_COUNT 21

// Compatibility-jamo codepoints in canonical order. The C file holds these
// as numbers (never as literals) so build encodings cannot skew them.
static const uint16_t codeMapLeadCp[19] = {
    0x3131, 0x3132, 0x3134, 0x3137, 0x3138, 0x3139, 0x3141, 0x3142, 0x3143,
    0x3145, 0x3146, 0x3147, 0x3148, 0x3149, 0x314A, 0x314B, 0x314C, 0x314D, 0x314E
};
static const uint16_t codeMapTailCp[28] = {
    0x0000, 0x3131, 0x3132, 0x3133, 0x3134, 0x3135, 0x3136, 0x3137, 0x3139,
    0x313A, 0x313B, 0x313C, 0x313D, 0x313E, 0x313F, 0x3140, 0x3141, 0x3142,
    0x3144, 0x3145, 0x3146, 0x3147, 0x3148, 0x314A, 0x314B, 0x314C, 0x314D, 0x314E
};

static CodeMapEntry* codeMapSlots[CODEMAP_MAX_SLOTS];
static int32_t codeMapSlotCount = 0;
// Set once CodeMap_apply finishes (after probes): later slot invocations
// come from game code, and the first one per entry is logged as the
// liveness evidence.
static bool codeMapLive = false;
static bool codeMapSlotLiveHit[CODEMAP_MAX_SLOTS];
// Set per apply: whether the entry matched a FUNC name exactly. Live
// lookups bridge longer spellings only for entries without an exact hit.
static bool codeMapSlotHasExact[CODEMAP_MAX_SLOTS];

static void probeValueFree(ProbeValue* v) {
    if (v == nullptr) return;
    if (v->type == PROBE_STRING) free(v->string);
    if (v->type == PROBE_ARRAY) {
        repeat(arrlen(v->items), i) probeValueFree(&v->items[i]);
        arrfree(v->items);
    }
    memset(v, 0, sizeof(*v));
}

// Decodes the last Unicode scalar of a UTF-8 string. Returns false for the
// empty string (out is left untouched).
static bool codeMapLastScalar(const char* s, uint32_t* out) {
    if (s == nullptr || s[0] == '\0') return false;
    int32_t len = (int32_t) strlen(s);
    int32_t pos = 0;
    uint32_t last = 0;
    bool any = false;
    while (pos < len) {
        int32_t step = pos;
        uint16_t cp = TextUtils_decodeUtf8(s, len, &step);
        if (step <= pos) break;
        last = cp;
        pos = step;
        any = true;
    }
    if (!any) return false;
    *out = last;
    return true;
}

static void codeMapEncodeCp(uint32_t cp, char out[5]) {
    int32_t n = TextUtils_utf8EncodeCodepoint(cp, out);
    if (n <= 0 || n > 4) {
        out[0] = '\0';
        return;
    }
    out[n] = '\0';
}

// Decomposes a precomposed syllable scalar into table indices. Returns
// false when the scalar is outside the syllable range.
static bool codeMapSplitScalar(uint32_t scalar, int32_t* lead, int32_t* vowel, int32_t* tail) {
    if (scalar < CODEMAP_SYLLABLE_LO || scalar > CODEMAP_SYLLABLE_HI) return false;
    uint32_t v = scalar - CODEMAP_SYLLABLE_LO;
    *tail = (int32_t) (v % 28u);
    *vowel = (int32_t) ((v / 28u) % 21u);
    *lead = (int32_t) (v / (28u * 21u));
    return true;
}

static int32_t codeMapFindCp(const uint16_t* table, int32_t count, uint32_t cp) {
    repeat(count, i) {
        if (table[i] == cp) return i;
    }
    return -1;
}

// Reads the first scalar of s (converts a jamo argument to a codepoint).
static bool codeMapFirstScalar(const char* s, uint32_t* out) {
    if (s == nullptr || s[0] == '\0') return false;
    int32_t pos = 0;
    uint16_t cp = TextUtils_decodeUtf8(s, (int32_t) strlen(s), &pos);
    if (pos <= 0) return false;
    *out = cp;
    return true;
}

static RValue codeMapOpConstString(VMContext* ctx, CodeMapEntry* e, RValue* args, int32_t argCount) {
    (void) ctx; (void) args; (void) argCount;
    return RValue_makeOwnedString(safeStrdup(e->constString != nullptr ? e->constString : ""));
}

static RValue codeMapOpConstReal(VMContext* ctx, CodeMapEntry* e, RValue* args, int32_t argCount) {
    (void) ctx; (void) args; (void) argCount;
    return RValue_makeReal((GMLReal) e->constReal);
}

static RValue codeMapOpLastInRanges(VMContext* ctx, CodeMapEntry* e, RValue* args, int32_t argCount) {
    if (argCount < 1 || args == nullptr) return RValue_makeBool(false);
    char* s = RValue_toString(args[0], ctx->dataWin);
    uint32_t last = 0;
    bool has = codeMapLastScalar(s, &last);
    free(s);
    if (!has) return RValue_makeBool(false);
    repeat(arrlen(e->ranges) / 2, i) {
        if ((int32_t) last >= e->ranges[i * 2] && (int32_t) last <= e->ranges[i * 2 + 1])
            return RValue_makeBool(true);
    }
    return RValue_makeBool(false);
}

static RValue codeMapOpSplitSyllable(VMContext* ctx, CodeMapEntry* e, RValue* args, int32_t argCount) {
    (void) e;
    int32_t lead = -1, vowel = -1, tail = 0;
    if (argCount >= 1 && args != nullptr) {
        char* s = RValue_toString(args[0], ctx->dataWin);
        uint32_t last = 0;
        if (codeMapLastScalar(s, &last))
            codeMapSplitScalar(last, &lead, &vowel, &tail);
        free(s);
    }
    char leadBuf[5] = { 0 }, vowelBuf[5] = { 0 }, tailBuf[5] = { 0 };
    if (lead >= 0) {
        codeMapEncodeCp(codeMapLeadCp[lead], leadBuf);
        codeMapEncodeCp(CODEMAP_VOWEL_LO + (uint32_t) vowel, vowelBuf);
        if (tail != 0) codeMapEncodeCp(codeMapTailCp[tail], tailBuf);
    }
    RValue arr = RValue_makeArray(GMLArray_create(ctx->dataWin, 3));
    *GMLArray_slot(arr.array, 0) = RValue_makeOwnedString(safeStrdup(leadBuf));
    *GMLArray_slot(arr.array, 1) = RValue_makeOwnedString(safeStrdup(vowelBuf));
    *GMLArray_slot(arr.array, 2) = RValue_makeOwnedString(safeStrdup(tailBuf));
    return arr;
}

static RValue codeMapOpJoinJamo(VMContext* ctx, CodeMapEntry* e, RValue* args, int32_t argCount) {
    (void) e;
    if (argCount < 1 || args == nullptr || args[0].type != RVALUE_ARRAY || args[0].array == nullptr)
        return RValue_makeOwnedString(safeStrdup(""));
    GMLArray* g = args[0].array;
    if (GMLArray_length1D(g) < 2)
        return RValue_makeOwnedString(safeStrdup(""));
    char* leadS = RValue_toString(GMLArray_get(g, 0), ctx->dataWin);
    char* vowelS = RValue_toString(GMLArray_get(g, 1), ctx->dataWin);
    bool wantTail = GMLArray_length1D(g) > 2;
    char* tailS = wantTail ? RValue_toString(GMLArray_get(g, 2), ctx->dataWin) : nullptr;
    bool tailEmpty = tailS != nullptr && tailS[0] == '\0';
    uint32_t leadCp = 0, vowelCp = 0, tailCp = 0;
    bool okLead = codeMapFirstScalar(leadS, &leadCp);
    bool okVowel = codeMapFirstScalar(vowelS, &vowelCp);
    bool okTail = tailEmpty || tailS == nullptr || codeMapFirstScalar(tailS, &tailCp);
    free(leadS);
    free(vowelS);
    free(tailS);
    tailS = nullptr;
    int32_t lead = okLead ? codeMapFindCp(codeMapLeadCp, 19, leadCp) : -1;
    int32_t vowel = -1;
    if (okVowel && vowelCp >= CODEMAP_VOWEL_LO && vowelCp < CODEMAP_VOWEL_LO + CODEMAP_VOWEL_COUNT)
        vowel = (int32_t) (vowelCp - CODEMAP_VOWEL_LO);
    int32_t tail = 0;
    if (wantTail && !tailEmpty) {
        // An explicitly empty tail part composes the open syllable, matching
        // an index lookup that lands on the empty table head.
        if (!okTail) tail = -1;
        else {
            int32_t f = codeMapFindCp(codeMapTailCp + 1, 27, tailCp);
            tail = (f < 0) ? -1 : f + 1;
        }
    }
    if (lead < 0 || vowel < 0 || tail < 0)
        return RValue_makeOwnedString(safeStrdup(""));
    char buf[5];
    codeMapEncodeCp(CODEMAP_SYLLABLE_LO + (uint32_t) lead * 588u + (uint32_t) vowel * 28u + (uint32_t) tail, buf);
    return RValue_makeOwnedString(safeStrdup(buf));
}

static RValue codeMapOpFinalPick(VMContext* ctx, CodeMapEntry* e, RValue* args, int32_t argCount) {
    if (argCount < 2 || args == nullptr || arrlen(e->pairs) == 0)
        return RValue_makeOwnedString(safeStrdup(""));
    char* word = RValue_toString(args[0], ctx->dataWin);
    int32_t index = RValue_toInt32(args[1]);
    uint32_t last = 0;
    bool has = codeMapLastScalar(word, &last);
    free(word);
    int32_t side = 0; // 0 = open form, 1 = closed form
    bool native = has &&
        ((last >= CODEMAP_SYLLABLE_LO && last <= CODEMAP_SYLLABLE_HI) ||
         (last >= CODEMAP_JAMO_LO && last <= CODEMAP_JAMO_HI));
    if (!native) {
        // Words outside the syllable and jamo ranges fall back to a
        // Latin-capital rule on the last character (upper-cased):
        // capitals L..N take the closed form, anything else the open form.
        uint32_t upper = last;
        if (has && upper >= (uint32_t) 'a' && upper <= (uint32_t) 'z')
            upper -= 32u;
        side = (has && upper >= (uint32_t) 'L' && upper <= (uint32_t) 'N') ? 1 : 0;
    } else if (last >= CODEMAP_SYLLABLE_LO && last <= CODEMAP_SYLLABLE_HI) {
        int32_t lead = 0, vowel = 0, tail = 0;
        codeMapSplitScalar(last, &lead, &vowel, &tail);
        side = (tail == 0) ? 0 : 1;
    } else {
        side = 0; // lone jamo: no tail part exists
    }
    if (index < 0 || index * 2 + 1 >= arrlen(e->pairs))
        return RValue_makeOwnedString(safeStrdup(""));
    const char* pick = e->pairs[index * 2 + side];
    return RValue_makeOwnedString(safeStrdup(pick != nullptr ? pick : ""));
}

static RValue CodeMap_callSlot(VMContext* ctx, int32_t slot, RValue* args, int32_t argCount) {
    CodeMapEntry* e = (slot >= 0 && slot < CODEMAP_MAX_SLOTS) ? codeMapSlots[slot] : nullptr;
    if (e == nullptr || e->op == nullptr) return RValue_makeUndefined();
    if (codeMapLive && slot >= 0 && !codeMapSlotLiveHit[slot]) {
        codeMapSlotLiveHit[slot] = true;
        logInfo("Code map: entry '%s' invoked from game code\n", e->key);
    }
    if (strcmp(e->op, "const_string") == 0) return codeMapOpConstString(ctx, e, args, argCount);
    if (strcmp(e->op, "const_real") == 0) return codeMapOpConstReal(ctx, e, args, argCount);
    if (strcmp(e->op, "last_in_ranges") == 0) return codeMapOpLastInRanges(ctx, e, args, argCount);
    if (strcmp(e->op, "split_syllable") == 0) return codeMapOpSplitSyllable(ctx, e, args, argCount);
    if (strcmp(e->op, "join_jamo") == 0) return codeMapOpJoinJamo(ctx, e, args, argCount);
    if (strcmp(e->op, "final_pick") == 0) return codeMapOpFinalPick(ctx, e, args, argCount);
    return RValue_makeUndefined();
}

#define CODEMAP_SLOT(n) \
    static RValue CodeMap_slot_##n(VMContext* ctx, RValue* args, int32_t argCount) { \
        return CodeMap_callSlot(ctx, n, args, argCount); \
    }

CODEMAP_SLOT(0) CODEMAP_SLOT(1) CODEMAP_SLOT(2) CODEMAP_SLOT(3)
CODEMAP_SLOT(4) CODEMAP_SLOT(5) CODEMAP_SLOT(6) CODEMAP_SLOT(7)
CODEMAP_SLOT(8) CODEMAP_SLOT(9) CODEMAP_SLOT(10) CODEMAP_SLOT(11)
CODEMAP_SLOT(12) CODEMAP_SLOT(13) CODEMAP_SLOT(14) CODEMAP_SLOT(15)
CODEMAP_SLOT(16) CODEMAP_SLOT(17) CODEMAP_SLOT(18) CODEMAP_SLOT(19)
CODEMAP_SLOT(20) CODEMAP_SLOT(21) CODEMAP_SLOT(22) CODEMAP_SLOT(23)
CODEMAP_SLOT(24) CODEMAP_SLOT(25) CODEMAP_SLOT(26) CODEMAP_SLOT(27)
CODEMAP_SLOT(28) CODEMAP_SLOT(29) CODEMAP_SLOT(30) CODEMAP_SLOT(31)
CODEMAP_SLOT(32) CODEMAP_SLOT(33) CODEMAP_SLOT(34) CODEMAP_SLOT(35)
CODEMAP_SLOT(36) CODEMAP_SLOT(37) CODEMAP_SLOT(38) CODEMAP_SLOT(39)
CODEMAP_SLOT(40) CODEMAP_SLOT(41) CODEMAP_SLOT(42) CODEMAP_SLOT(43)
CODEMAP_SLOT(44) CODEMAP_SLOT(45) CODEMAP_SLOT(46) CODEMAP_SLOT(47)
CODEMAP_SLOT(48) CODEMAP_SLOT(49) CODEMAP_SLOT(50) CODEMAP_SLOT(51)
CODEMAP_SLOT(52) CODEMAP_SLOT(53) CODEMAP_SLOT(54) CODEMAP_SLOT(55)
CODEMAP_SLOT(56) CODEMAP_SLOT(57) CODEMAP_SLOT(58) CODEMAP_SLOT(59)
CODEMAP_SLOT(60) CODEMAP_SLOT(61) CODEMAP_SLOT(62) CODEMAP_SLOT(63)
CODEMAP_SLOT(64) CODEMAP_SLOT(65) CODEMAP_SLOT(66) CODEMAP_SLOT(67)
CODEMAP_SLOT(68) CODEMAP_SLOT(69) CODEMAP_SLOT(70) CODEMAP_SLOT(71)
CODEMAP_SLOT(72) CODEMAP_SLOT(73) CODEMAP_SLOT(74) CODEMAP_SLOT(75)
CODEMAP_SLOT(76) CODEMAP_SLOT(77) CODEMAP_SLOT(78) CODEMAP_SLOT(79)
CODEMAP_SLOT(80) CODEMAP_SLOT(81) CODEMAP_SLOT(82) CODEMAP_SLOT(83)
CODEMAP_SLOT(84) CODEMAP_SLOT(85) CODEMAP_SLOT(86) CODEMAP_SLOT(87)
CODEMAP_SLOT(88) CODEMAP_SLOT(89) CODEMAP_SLOT(90) CODEMAP_SLOT(91)
CODEMAP_SLOT(92) CODEMAP_SLOT(93) CODEMAP_SLOT(94) CODEMAP_SLOT(95)
CODEMAP_SLOT(96) CODEMAP_SLOT(97) CODEMAP_SLOT(98) CODEMAP_SLOT(99)
CODEMAP_SLOT(100) CODEMAP_SLOT(101) CODEMAP_SLOT(102) CODEMAP_SLOT(103)
CODEMAP_SLOT(104) CODEMAP_SLOT(105) CODEMAP_SLOT(106) CODEMAP_SLOT(107)
CODEMAP_SLOT(108) CODEMAP_SLOT(109) CODEMAP_SLOT(110) CODEMAP_SLOT(111)
CODEMAP_SLOT(112) CODEMAP_SLOT(113) CODEMAP_SLOT(114) CODEMAP_SLOT(115)
CODEMAP_SLOT(116) CODEMAP_SLOT(117) CODEMAP_SLOT(118) CODEMAP_SLOT(119)
CODEMAP_SLOT(120) CODEMAP_SLOT(121) CODEMAP_SLOT(122) CODEMAP_SLOT(123)
CODEMAP_SLOT(124) CODEMAP_SLOT(125) CODEMAP_SLOT(126) CODEMAP_SLOT(127)

static BuiltinFunc codeMapSlotFunc(int32_t slot) {
    switch (slot) {
#define CODEMAP_CASE(n) case n: return CodeMap_slot_##n;
        CODEMAP_CASE(0) CODEMAP_CASE(1) CODEMAP_CASE(2) CODEMAP_CASE(3)
        CODEMAP_CASE(4) CODEMAP_CASE(5) CODEMAP_CASE(6) CODEMAP_CASE(7)
        CODEMAP_CASE(8) CODEMAP_CASE(9) CODEMAP_CASE(10) CODEMAP_CASE(11)
        CODEMAP_CASE(12) CODEMAP_CASE(13) CODEMAP_CASE(14) CODEMAP_CASE(15)
        CODEMAP_CASE(16) CODEMAP_CASE(17) CODEMAP_CASE(18) CODEMAP_CASE(19)
        CODEMAP_CASE(20) CODEMAP_CASE(21) CODEMAP_CASE(22) CODEMAP_CASE(23)
        CODEMAP_CASE(24) CODEMAP_CASE(25) CODEMAP_CASE(26) CODEMAP_CASE(27)
        CODEMAP_CASE(28) CODEMAP_CASE(29) CODEMAP_CASE(30) CODEMAP_CASE(31)
        CODEMAP_CASE(32) CODEMAP_CASE(33) CODEMAP_CASE(34) CODEMAP_CASE(35)
        CODEMAP_CASE(36) CODEMAP_CASE(37) CODEMAP_CASE(38) CODEMAP_CASE(39)
        CODEMAP_CASE(40) CODEMAP_CASE(41) CODEMAP_CASE(42) CODEMAP_CASE(43)
        CODEMAP_CASE(44) CODEMAP_CASE(45) CODEMAP_CASE(46) CODEMAP_CASE(47)
        CODEMAP_CASE(48) CODEMAP_CASE(49) CODEMAP_CASE(50) CODEMAP_CASE(51)
        CODEMAP_CASE(52) CODEMAP_CASE(53) CODEMAP_CASE(54) CODEMAP_CASE(55)
        CODEMAP_CASE(56) CODEMAP_CASE(57) CODEMAP_CASE(58) CODEMAP_CASE(59)
        CODEMAP_CASE(60) CODEMAP_CASE(61) CODEMAP_CASE(62) CODEMAP_CASE(63)
        CODEMAP_CASE(64) CODEMAP_CASE(65) CODEMAP_CASE(66) CODEMAP_CASE(67)
        CODEMAP_CASE(68) CODEMAP_CASE(69) CODEMAP_CASE(70) CODEMAP_CASE(71)
        CODEMAP_CASE(72) CODEMAP_CASE(73) CODEMAP_CASE(74) CODEMAP_CASE(75)
        CODEMAP_CASE(76) CODEMAP_CASE(77) CODEMAP_CASE(78) CODEMAP_CASE(79)
        CODEMAP_CASE(80) CODEMAP_CASE(81) CODEMAP_CASE(82) CODEMAP_CASE(83)
        CODEMAP_CASE(84) CODEMAP_CASE(85) CODEMAP_CASE(86) CODEMAP_CASE(87)
        CODEMAP_CASE(88) CODEMAP_CASE(89) CODEMAP_CASE(90) CODEMAP_CASE(91)
        CODEMAP_CASE(92) CODEMAP_CASE(93) CODEMAP_CASE(94) CODEMAP_CASE(95)
        CODEMAP_CASE(96) CODEMAP_CASE(97) CODEMAP_CASE(98) CODEMAP_CASE(99)
        CODEMAP_CASE(100) CODEMAP_CASE(101) CODEMAP_CASE(102) CODEMAP_CASE(103)
        CODEMAP_CASE(104) CODEMAP_CASE(105) CODEMAP_CASE(106) CODEMAP_CASE(107)
        CODEMAP_CASE(108) CODEMAP_CASE(109) CODEMAP_CASE(110) CODEMAP_CASE(111)
        CODEMAP_CASE(112) CODEMAP_CASE(113) CODEMAP_CASE(114) CODEMAP_CASE(115)
        CODEMAP_CASE(116) CODEMAP_CASE(117) CODEMAP_CASE(118) CODEMAP_CASE(119)
        CODEMAP_CASE(120) CODEMAP_CASE(121) CODEMAP_CASE(122) CODEMAP_CASE(123)
        CODEMAP_CASE(124) CODEMAP_CASE(125) CODEMAP_CASE(126) CODEMAP_CASE(127)
#undef CODEMAP_CASE
        default: return nullptr;
    }
}

// --- Loading -------------------------------------------------------------

static bool codeMapIsOp(const char* op) {
    return op != nullptr && (strcmp(op, "const_string") == 0 || strcmp(op, "const_real") == 0 ||
        strcmp(op, "last_in_ranges") == 0 || strcmp(op, "split_syllable") == 0 ||
        strcmp(op, "join_jamo") == 0 || strcmp(op, "final_pick") == 0);
}

static void codeMapEntryFreeContents(CodeMapEntry* e) {
    if (e == nullptr) return;
    free(e->key);
    free(e->op);
    free(e->constString);
    arrfree(e->ranges);
    repeat(arrlen(e->pairs), i) free(e->pairs[i]);
    arrfree(e->pairs);
    probeValueFree(&e->probeArgs);
    probeValueFree(&e->probeExpect);
    memset(e, 0, sizeof(*e));
}

static bool probeFromJson(JsonValue* v, ProbeValue* out) {
    memset(out, 0, sizeof(*out));
    if (v == nullptr || JsonReader_isNull(v)) {
        out->type = PROBE_NULL;
        return true;
    }
    if (JsonReader_isBool(v)) {
        out->type = PROBE_BOOL;
        out->boolean = JsonReader_getBool(v);
        return true;
    }
    if (JsonReader_isNumber(v)) {
        out->type = PROBE_NUMBER;
        out->number = JsonReader_getDouble(v);
        return true;
    }
    if (JsonReader_isString(v)) {
        out->type = PROBE_STRING;
        const char* s = JsonReader_getString(v);
        out->string = safeStrdup(s != nullptr ? s : "");
        return true;
    }
    if (JsonReader_isArray(v)) {
        out->type = PROBE_ARRAY;
        out->items = nullptr;
        repeat(JsonReader_arrayLength(v), i) {
            ProbeValue item;
            if (!probeFromJson(JsonReader_getArrayElement(v, i), &item)) {
                probeValueFree(out);
                return false;
            }
            arrput(out->items, item);
        }
        return true;
    }
    return false;
}

// Validates one entry object into a blank CodeMapEntry. The name is only
// used for diagnostics.
static bool codeMapParseEntry(const char* name, JsonValue* spec, CodeMapEntry* e, const char* path) {
    memset(e, 0, sizeof(*e));
    JsonValue* opV = JsonReader_getJsonValueByKey(spec, "op");
    if (!JsonReader_isString(opV) || !codeMapIsOp(JsonReader_getString(opV))) {
        logError("Code map: entry '%s' in '%s' needs a known \"op\"\n", name, path);
        return false;
    }
    e->op = safeStrdup(JsonReader_getString(opV));
    if (strcmp(e->op, "const_string") == 0) {
        JsonValue* v = JsonReader_getJsonValueByKey(spec, "value");
        if (!JsonReader_isString(v)) {
            logError("Code map: entry '%s' in '%s' needs a string \"value\"\n", name, path);
            return false;
        }
        const char* s = JsonReader_getString(v);
        e->constString = safeStrdup(s != nullptr ? s : "");
    } else if (strcmp(e->op, "const_real") == 0) {
        JsonValue* v = JsonReader_getJsonValueByKey(spec, "value");
        if (!JsonReader_isNumber(v)) {
            logError("Code map: entry '%s' in '%s' needs a numeric \"value\"\n", name, path);
            return false;
        }
        e->constReal = JsonReader_getDouble(v);
    } else if (strcmp(e->op, "last_in_ranges") == 0) {
        JsonValue* r = JsonReader_getJsonValueByKey(spec, "ranges");
        if (!JsonReader_isArray(r) || JsonReader_arrayLength(r) == 0) {
            logError("Code map: entry '%s' in '%s' needs a non-empty \"ranges\" array\n", name, path);
            return false;
        }
        repeat(JsonReader_arrayLength(r), i) {
            JsonValue* pair = JsonReader_getArrayElement(r, i);
            if (!JsonReader_isArray(pair) || JsonReader_arrayLength(pair) != 2 ||
                !JsonReader_isNumber(JsonReader_getArrayElement(pair, 0)) ||
                !JsonReader_isNumber(JsonReader_getArrayElement(pair, 1))) {
                logError("Code map: entry '%s' in '%s' \"ranges\"[%d] must be [lo, hi] numbers\n", name, path, i);
                return false;
            }
            arrput(e->ranges, (int32_t) JsonReader_getDouble(JsonReader_getArrayElement(pair, 0)));
            arrput(e->ranges, (int32_t) JsonReader_getDouble(JsonReader_getArrayElement(pair, 1)));
        }
    } else if (strcmp(e->op, "final_pick") == 0) {
        JsonValue* p = JsonReader_getJsonValueByKey(spec, "pairs");
        if (!JsonReader_isArray(p) || JsonReader_arrayLength(p) == 0) {
            logError("Code map: entry '%s' in '%s' needs a non-empty \"pairs\" array\n", name, path);
            return false;
        }
        repeat(JsonReader_arrayLength(p), i) {
            JsonValue* pair = JsonReader_getArrayElement(p, i);
            if (!JsonReader_isArray(pair) || JsonReader_arrayLength(pair) != 2 ||
                !JsonReader_isString(JsonReader_getArrayElement(pair, 0)) ||
                !JsonReader_isString(JsonReader_getArrayElement(pair, 1))) {
                logError("Code map: entry '%s' in '%s' \"pairs\"[%d] must be [open, closed] strings\n", name, path, i);
                return false;
            }
            const char* a = JsonReader_getString(JsonReader_getArrayElement(pair, 0));
            const char* b = JsonReader_getString(JsonReader_getArrayElement(pair, 1));
            arrput(e->pairs, safeStrdup(a != nullptr ? a : ""));
            arrput(e->pairs, safeStrdup(b != nullptr ? b : ""));
        }
    }
    JsonValue* probe = JsonReader_getJsonValueByKey(spec, "probe");
    if (probe != nullptr) {
        if (!JsonReader_isObject(probe)) {
            logError("Code map: entry '%s' in '%s' \"probe\" must be an object\n", name, path);
            return false;
        }
        e->hasProbe = true;
        JsonValue* pargs = JsonReader_getJsonValueByKey(probe, "args");
        if (pargs != nullptr) {
            if (!JsonReader_isArray(pargs) || !probeFromJson(pargs, &e->probeArgs) ||
                e->probeArgs.type != PROBE_ARRAY) {
                logError("Code map: entry '%s' in '%s' \"probe.args\" must be an array\n", name, path);
                return false;
            }
        } else {
            e->probeArgs.type = PROBE_ARRAY;
            e->probeArgs.items = nullptr;
        }
        JsonValue* expect = JsonReader_getJsonValueByKey(probe, "expect");
        if (expect != nullptr) {
            if (!probeFromJson(expect, &e->probeExpect)) {
                logError("Code map: entry '%s' in '%s' has an unsupported \"probe.expect\"\n", name, path);
                return false;
            }
            e->hasProbeExpect = true;
        }
        if (pargs == nullptr && expect == nullptr) {
            logError("Code map: entry '%s' in '%s' \"probe\" needs \"args\" and/or \"expect\"\n", name, path);
            return false;
        }
    }
    return true;
}

bool CodeMap_loadFile(CodeMapEntry** table, const char* path) {
    require(table != nullptr && path != nullptr);
    FILE* fp = fopen(path, "rb");
    if (fp == nullptr) {
        logError("Code map: cannot open file '%s'\n", path);
        return false;
    }
    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (size < 0 || size > (16 << 20)) {
        logError("Code map: bad file size for '%s'\n", path);
        fclose(fp);
        return false;
    }
    char* text = (char*) safeCalloc((size_t) size + 1, 1);
    size_t got = size > 0 ? fread(text, 1, (size_t) size, fp) : 0;
    fclose(fp);
    text[got] = '\0';
    JsonValue* root = JsonReader_parse(text);
    free(text);
    if (!JsonReader_isObject(root)) {
        logError("Code map: file '%s' is not a JSON object of name -> spec\n", path);
        JsonReader_free(root);
        return false;
    }
    bool ok = true;
    repeat(JsonReader_objectLength(root), i) {
        const char* name = JsonReader_getJsonKeyByIndex(root, i);
        JsonValue* spec = JsonReader_getJsonValueByIndex(root, i);
        if (name == nullptr || name[0] == '\0' || !JsonReader_isObject(spec)) {
            logError("Code map: entry %d in '%s' must be a non-empty name with an object spec\n", i, path);
            ok = false;
            break;
        }
        CodeMapEntry parsed;
        if (!codeMapParseEntry(name, spec, &parsed, path)) {
            codeMapEntryFreeContents(&parsed);
            ok = false;
            break;
        }
        parsed.key = safeStrdup(name);
        int existing = (int) shgeti(*table, name);
        if (existing >= 0) {
            codeMapEntryFreeContents(&(*table)[existing]);
            (*table)[existing] = parsed;
        } else {
            shputs(*table, parsed);
            // The whole-struct put may keep an internally held key instead
            // of the passed pointer; drop ours in that case so neither a
            // leak nor a double free can follow.
            int stored = (int) shgeti(*table, name);
            if (stored >= 0 && (*table)[stored].key != parsed.key) free(parsed.key);
        }
    }
    JsonReader_free(root);
    return ok;
}

// --- Probes --------------------------------------------------------------

static RValue probeToRValue(VMContext* ctx, const ProbeValue* v) {
    switch (v->type) {
        case PROBE_BOOL: return RValue_makeBool(v->boolean);
        case PROBE_NUMBER: return RValue_makeReal((GMLReal) v->number);
        case PROBE_STRING:
            return RValue_makeOwnedString(safeStrdup(v->string != nullptr ? v->string : ""));
        case PROBE_ARRAY: {
            int32_t n = (int32_t) arrlen(v->items);
            RValue arr = RValue_makeArray(GMLArray_create(ctx->dataWin, n));
            repeat(n, i) *GMLArray_slot(arr.array, i) = probeToRValue(ctx, &v->items[i]);
            return arr;
        }
        default: break;
    }
    return RValue_makeUndefined();
}

static bool probeMatches(const ProbeValue* expect, RValue actual, DataWin* dataWin) {
    switch (expect->type) {
        case PROBE_NULL: return actual.type == RVALUE_UNDEFINED;
        case PROBE_BOOL:
            return actual.type == RVALUE_BOOL && RValue_toBool(actual) == expect->boolean;
        case PROBE_NUMBER:
            if (actual.type == RVALUE_REAL) return actual.real == (GMLReal) expect->number;
            if (actual.type == RVALUE_INT32) return (double) actual.int32 == expect->number;
            return false;
        case PROBE_STRING: {
            if (actual.type != RVALUE_STRING) return false;
            char* s = RValue_toString(actual, dataWin);
            bool eq = strcmp(s != nullptr ? s : "", expect->string != nullptr ? expect->string : "") == 0;
            free(s);
            return eq;
        }
        case PROBE_ARRAY: {
            if (actual.type != RVALUE_ARRAY || actual.array == nullptr) return false;
            int32_t n = (int32_t) arrlen(expect->items);
            if (GMLArray_length1D(actual.array) != n) return false;
            repeat(n, i) {
                if (!probeMatches(&expect->items[i], GMLArray_get(actual.array, i), dataWin)) return false;
            }
            return true;
        }
        default: return false;
    }
}

BuiltinFunc CodeMap_nativeForName(const char* funcName) {
    if (funcName == nullptr || codeMapSlotCount <= 0) return nullptr;
    repeat(codeMapSlotCount, s) {
        CodeMapEntry* e = codeMapSlots[s];
        if (e != nullptr && strcmp(e->key, funcName) == 0) return codeMapSlotFunc(s);
    }
    // Walk the trailing segments: "a_b_c" also tries "b_c" then "c",
    // so a bare entry name matches the longer code-chunk spellings the
    // game's own tables hold. Any '_' boundary counts; nothing about the
    // spelling itself is assumed here. Bridging applies only to entries
    // with no exact FUNC hit: a directly-known name overrides exactly
    // itself and never hijacks longer names that merely end with it.
    for (const char* u = funcName; *u != '\0'; u++) {
        if (*u == '_' && u[1] != '\0') {
            repeat(codeMapSlotCount, s) {
                CodeMapEntry* e = codeMapSlots[s];
                if (e != nullptr && !codeMapSlotHasExact[s] && strcmp(e->key, u + 1) == 0) return codeMapSlotFunc(s);
            }
        }
    }
    return nullptr;
}

bool CodeMap_apply(VMContext* vm, CodeMapEntry* map) {
    require(vm != nullptr);
    repeat(CODEMAP_MAX_SLOTS, i) codeMapSlots[i] = nullptr;
    codeMapSlotCount = 0;
    repeat(CODEMAP_MAX_SLOTS, i) codeMapSlotLiveHit[i] = false;
    repeat(CODEMAP_MAX_SLOTS, i) codeMapSlotHasExact[i] = false;
    codeMapLive = false;
    int32_t count = (int32_t) shlen(map);
    if (count > CODEMAP_MAX_SLOTS) {
        logError("Code map: %d entries exceed the %d-entry binding pool\n", count, CODEMAP_MAX_SLOTS);
        return false;
    }
    repeat(count, mi) {
        CodeMapEntry* e = &map[mi];
        int32_t slot = codeMapSlotCount++;
        codeMapSlots[slot] = e;
        BuiltinFunc thunk = codeMapSlotFunc(slot);
        // Count FUNC-table references so the log says whether game code
        // already knows this name (override) or not (addition). An exact
        // FUNC name hit overrides exactly that function. Only when the
        // name is NOT directly known does the suffix bridge apply: FUNC
        // entries holding a longer code-chunk spelling that ends at a '_'
        // boundary right before the entry name (the game's own table
        // supplies the longer spelling, so no naming convention is baked
        // in here). This keeps a short entry from hijacking longer names
        // that merely end with it: to override one of those, name it in
        // full (which then matches exactly).
        int32_t funcRefs = 0;
        size_t keyLen = strlen(e->key);
        repeat(vm->dataWin->func.functionCount, fi) {
            const char* fn = vm->dataWin->func.functions[fi].name;
            if (fn == nullptr) continue;
            if (strcmp(fn, e->key) == 0) {
                vm->funcCallCache[fi].builtin = (void*) thunk;
                vm->funcCallCache[fi].scriptCodeIndex = -1;
                codeMapSlotHasExact[slot] = true;
                funcRefs++;
            }
        }
        if (!codeMapSlotHasExact[slot] && keyLen > 0) {
            repeat(vm->dataWin->func.functionCount, fi) {
                const char* fn = vm->dataWin->func.functions[fi].name;
                if (fn == nullptr) continue;
                size_t fnLen = strlen(fn);
                if (fnLen > keyLen && strcmp(fn + fnLen - keyLen, e->key) == 0 &&
                    fn[fnLen - keyLen - 1] == '_') {
                    vm->funcCallCache[fi].builtin = (void*) thunk;
                    vm->funcCallCache[fi].scriptCodeIndex = -1;
                    funcRefs++;
                }
            }
        }
        bool overNative = shgeti(vm->builtinMap, e->key) >= 0;
        if (overNative) {
            vm->builtinMap[shgeti(vm->builtinMap, e->key)].value = thunk;
        } else {
            shput(vm->builtinMap, e->key, thunk);
        }
        if (funcRefs > 0) {
            logInfo("Code map: entry '%s' overrides script code (%d call site%s repointed)\n",
                e->key, funcRefs, funcRefs == 1 ? "" : "s");
        }
        logInfo("Code map: entry '%s' -> op '%s' (%s, %d FUNC reference%s)\n",
            e->key, e->op,
            overNative ? "native override" : (funcRefs > 0 ? "script override" : "addition"),
            funcRefs, funcRefs == 1 ? "" : "s");
        // Probes invoke the exact entry point game calls dispatch to.
        if (e->hasProbe) {
            int32_t n = e->probeArgs.type == PROBE_ARRAY ? (int32_t) arrlen(e->probeArgs.items) : 0;
            RValue* pargs = nullptr;
            if (n > 0) {
                pargs = (RValue*) safeCalloc((size_t) n, sizeof(RValue));
                repeat(n, i) pargs[i] = probeToRValue(vm, &e->probeArgs.items[i]);
            }
            RValue result = thunk(vm, pargs, n);
            char* resultText = RValue_toStringFancy(result, vm->dataWin);
            logInfo("Code map: probe '%s' => %s\n", e->key, resultText != nullptr ? resultText : "?");
            free(resultText);
            bool pass = true;
            if (e->hasProbeExpect) pass = probeMatches(&e->probeExpect, result, vm->dataWin);
            repeat(n, i) RValue_free(&pargs[i]);
            free(pargs);
            RValue_free(&result);
            if (!pass) {
                logError("Code map: probe '%s' result did not match \"expect\"\n", e->key);
                return false;
            }
        }
    }
    if (count > 0) logInfo("Code map: %d entr%s active\n", count, count == 1 ? "y" : "ies");
    codeMapLive = true;
    return true;
}

void CodeMap_free(CodeMapEntry* map) {
    repeat(shlen(map), i) codeMapEntryFreeContents(&map[i]);
    shfree(map);
}
