#include "code_patch.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json_reader.h"
#include "log.h"
#include "stb_ds.h"
#include "utils.h"

// Reads an entire file into a heap buffer (NULL on failure). Binary-safe;
// *outLen receives the byte count (the buffer carries one extra NUL for the
// JSON parser, which never counts it).
static uint8_t* readWholeFileBytes(const char* path, size_t* outLen) {
    FILE* f = fopen(path, "rb");
    if (f == nullptr) return nullptr;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return nullptr;
    }
    long len = ftell(f);
    if (len < 0) {
        fclose(f);
        return nullptr;
    }
    rewind(f);
    uint8_t* buf = (uint8_t*) malloc((size_t) len + 1);
    if (buf == nullptr) {
        fclose(f);
        return nullptr;
    }
    size_t got = fread(buf, 1, (size_t) len, f);
    fclose(f);
    if (got != (size_t) len) {
        free(buf);
        return nullptr;
    }
    buf[len] = '\0';
    if (outLen != nullptr) *outLen = (size_t) len;
    return buf;
}

// Directory holding path (heap string, "" when none). Backslashes are kept;
// callers normalize when they need to.
static char* dirOf(const char* path) {
    const char* sep1 = strrchr(path, '/');
    const char* sep2 = strrchr(path, '\\');
    const char* sep = sep1 > sep2 ? sep1 : sep2;
    if (sep == nullptr) return safeStrdup("");
    size_t n = (size_t) (sep - path);
    char* dir = (char*) safeMalloc(n + 1);
    memcpy(dir, path, n);
    dir[n] = '\0';
    return dir;
}

static bool isAbsolutePatchPath(const char* path) {
    if (path == nullptr || path[0] == '\0') return false;
    if (path[0] == '/' || path[0] == '\\') return true;
    if (strlen(path) >= 3 && path[1] == ':' && (path[2] == '/' || path[2] == '\\')) return true;
    return false;
}

// Resolves a blob path the way the pack manifest resolves pack paths:
// absolute as-is, otherwise against the patch file's directory.
static char* resolveBlobPath(const char* dir, const char* raw) {
    char resolved[4096];
    if (isAbsolutePatchPath(raw)) {
        snprintf(resolved, sizeof(resolved), "%s", raw);
    } else if (dir[0] == '\0') {
        snprintf(resolved, sizeof(resolved), "%s", raw);
    } else {
        snprintf(resolved, sizeof(resolved), "%s/%s", dir, raw);
    }
    return safeStrdup(resolved);
}

static const char* jsonString(JsonValue* obj, const char* key) {
    JsonValue* v = JsonReader_getJsonValueByKey(obj, key);
    if (v == nullptr || !JsonReader_isString(v)) return nullptr;
    return JsonReader_getString(v);
}

static bool jsonUint(JsonValue* obj, const char* key, uint32_t* out) {
    JsonValue* v = JsonReader_getJsonValueByKey(obj, key);
    if (v == nullptr || !JsonReader_isNumber(v)) return false;
    int64_t n = JsonReader_getInt(v);
    if (n < 0 || n > (int64_t) UINT32_MAX) return false;
    *out = (uint32_t) n;
    return true;
}

static bool jsonInt(JsonValue* obj, const char* key, int32_t* out) {
    JsonValue* v = JsonReader_getJsonValueByKey(obj, key);
    if (v == nullptr || !JsonReader_isNumber(v)) return false;
    int64_t n = JsonReader_getInt(v);
    if (n < (int64_t) INT32_MIN || n > (int64_t) INT32_MAX) return false;
    *out = (int32_t) n;
    return true;
}

void CodePatch_free(CodePatch* patch) {
    if (patch == nullptr) return;
    free(patch->path);
    free(patch->dir);
    free(patch->blob);
    repeat(arrlen(patch->appendStrings), i) free(patch->appendStrings[i]);
    arrfree(patch->appendStrings);
    repeat(arrlen(patch->entries), i) free(patch->entries[i].name);
    arrfree(patch->entries);
    repeat(arrlen(patch->variables), i) free(patch->variables[i].name);
    arrfree(patch->variables);
    repeat(arrlen(patch->functions), i) free(patch->functions[i].name);
    arrfree(patch->functions);
    repeat(arrlen(patch->codeLocals), i) {
        repeat(arrlen(patch->codeLocals[i].locals), j) free(patch->codeLocals[i].locals[j].name);
        arrfree(patch->codeLocals[i].locals);
        free(patch->codeLocals[i].name);
    }
    arrfree(patch->codeLocals);
    repeat(arrlen(patch->scripts), i) free(patch->scripts[i].name);
    arrfree(patch->scripts);
    arrfree(patch->globIds);
    repeat(arrlen(patch->aliases), i) { free(patch->aliases[i].from); free(patch->aliases[i].to); }
    arrfree(patch->aliases);
    free(patch);
}

bool CodePatch_loadFile(CodePatch** patch, const char* path) {
    if (patch == nullptr) return false;
    size_t jsonLen = 0;
    uint8_t* jsonBytes = readWholeFileBytes(path, &jsonLen);
    if (jsonBytes == nullptr) {
        logError("Code patch: cannot read '%s'\n", path);
        return false;
    }
    JsonValue* root = JsonReader_parse((const char*) jsonBytes);
    free(jsonBytes);
    if (root == nullptr || !JsonReader_isObject(root)) {
        logError("Code patch: '%s' is not a JSON object\n", path);
        if (root != nullptr) JsonReader_free(root);
        return false;
    }

    CodePatch* p = (CodePatch*) safeCalloc(1, sizeof(CodePatch));
    p->path = safeStrdup(path);
    p->dir = dirOf(path);
    bool ok = true;

    if (!jsonUint(root, "runtimeBlobBase", &p->runtimeBlobBase)) {
        logError("Code patch: '%s' has no numeric 'runtimeBlobBase'\n", path);
        ok = false;
    }

    JsonValue* blobObj = JsonReader_getJsonValueByKey(root, "codeBlob");
    const char* blobFile = blobObj != nullptr ? jsonString(blobObj, "file") : nullptr;
    uint32_t blobSize = 0;
    if (blobObj == nullptr || blobFile == nullptr || blobFile[0] == '\0' ||
        !jsonUint(blobObj, "size", &blobSize)) {
        logError("Code patch: '%s' has no usable 'codeBlob' {file, size}\n", path);
        ok = false;
    } else {
        char* blobPath = resolveBlobPath(p->dir, blobFile);
        size_t gotLen = 0;
        uint8_t* blobBytes = readWholeFileBytes(blobPath, &gotLen);
        if (blobBytes == nullptr) {
            logError("Code patch: cannot read blob '%s' for '%s'\n", blobPath, path);
            ok = false;
        } else if (gotLen != blobSize) {
            logError("Code patch: blob '%s' is %zu bytes, expected %u\n", blobPath, gotLen, blobSize);
            free(blobBytes);
            ok = false;
        } else {
            p->blob = blobBytes;
            p->blobSize = gotLen;
        }
        free(blobPath);
    }

    JsonValue* strArr = JsonReader_getJsonValueByKey(root, "stringAppend");
    if (strArr == nullptr || !JsonReader_isArray(strArr)) {
        logError("Code patch: '%s' has no 'stringAppend' array\n", path);
        ok = false;
    } else {
        repeat(JsonReader_arrayLength(strArr), i) {
            JsonValue* item = JsonReader_getArrayElement(strArr, i);
            if (item == nullptr || !JsonReader_isString(item) || JsonReader_getString(item) == nullptr) {
                logError("Code patch: '%s' 'stringAppend'[%d] must be a string\n", path, i);
                ok = false;
                break;
            }
            arrput(p->appendStrings, safeStrdup(JsonReader_getString(item)));
        }
    }

    JsonValue* entArr = JsonReader_getJsonValueByKey(root, "entries");
    if (entArr == nullptr || !JsonReader_isArray(entArr)) {
        logError("Code patch: '%s' has no 'entries' array\n", path);
        ok = false;
    } else {
        repeat(JsonReader_arrayLength(entArr), i) {
            CodePatchEntry e;
            memset(&e, 0, sizeof(e));
            JsonValue* item = JsonReader_getArrayElement(entArr, i);
            if (item != nullptr && !JsonReader_isNull(item)) {
                const char* name = jsonString(item, "function");
                if (name == nullptr) {
                    logError("Code patch: '%s' 'entries'[%d] has no function name\n", path, i);
                    ok = false;
                    break;
                }
                e.present = true;
                e.name = safeStrdup(name);
                if (!jsonUint(item, "length", &e.length) ||
                    !jsonUint(item, "offset", &e.offset) ||
                    !jsonUint(item, "blobOff", &e.blobOff)) {
                    logError("Code patch: '%s' 'entries'[%d] ('%s') needs length/offset/blobOff numbers\n", path, i, name);
                    ok = false;
                    break;
                }
                uint32_t locals = 0, args = 0;
                if (!jsonUint(item, "locals", &locals) || locals > 0xFFFFu ||
                    !jsonUint(item, "args", &args) || args > 0xFFFFu) {
                    logError("Code patch: '%s' 'entries'[%d] ('%s') needs locals/args numbers\n", path, i, name);
                    ok = false;
                    break;
                }
                e.locals = (uint16_t) locals;
                e.args = (uint16_t) args;
            }
            arrput(p->entries, e);
        }
    }

    JsonValue* varArr = JsonReader_getJsonValueByKey(root, "variables");
    if (varArr == nullptr || !JsonReader_isArray(varArr)) {
        logError("Code patch: '%s' has no 'variables' array\n", path);
        ok = false;
    } else {
        repeat(JsonReader_arrayLength(varArr), i) {
            JsonValue* item = JsonReader_getArrayElement(varArr, i);
            const char* name = item != nullptr ? jsonString(item, "name") : nullptr;
            CodePatchVar v;
            memset(&v, 0, sizeof(v));
            if (name == nullptr || !jsonInt(item, "instanceType", &v.instanceType) ||
                !jsonInt(item, "varID", &v.varID) ||
                !jsonUint(item, "occurrences", &v.occurrences) || !jsonUint(item, "firstAddress", &v.firstAddress)) {
                logError("Code patch: '%s' 'variables'[%d] must hold name/instanceType/varID/occurrences/firstAddress\n", path, i);
                ok = false;
                break;
            }
            v.name = safeStrdup(name);
            arrput(p->variables, v);
        }
    }

    JsonValue* funcArr = JsonReader_getJsonValueByKey(root, "functions");
    if (funcArr == nullptr || !JsonReader_isArray(funcArr)) {
        logError("Code patch: '%s' has no 'functions' array\n", path);
        ok = false;
    } else {
        repeat(JsonReader_arrayLength(funcArr), i) {
            JsonValue* item = JsonReader_getArrayElement(funcArr, i);
            const char* name = item != nullptr ? jsonString(item, "name") : nullptr;
            CodePatchFunc f;
            memset(&f, 0, sizeof(f));
            if (name == nullptr ||
                !jsonUint(item, "occurrences", &f.occurrences) || !jsonUint(item, "firstAddress", &f.firstAddress)) {
                logError("Code patch: '%s' 'functions'[%d] must hold name/occurrences/firstAddress\n", path, i);
                ok = false;
                break;
            }
            f.name = safeStrdup(name);
            arrput(p->functions, f);
        }
    }

    JsonValue* clVal = JsonReader_getJsonValueByKey(root, "codeLocals");
    if (clVal == nullptr) {
        logError("Code patch: '%s' has no 'codeLocals'\n", path);
        ok = false;
    } else if (!JsonReader_isNull(clVal)) {
        if (!JsonReader_isArray(clVal)) {
            logError("Code patch: '%s' 'codeLocals' must be an array or null\n", path);
            ok = false;
        } else {
            p->hasCodeLocals = true;
            repeat(JsonReader_arrayLength(clVal), i) {
                JsonValue* item = JsonReader_getArrayElement(clVal, i);
                const char* name = item != nullptr ? jsonString(item, "name") : nullptr;
                JsonValue* localsArr = item != nullptr ? JsonReader_getJsonValueByKey(item, "locals") : nullptr;
                if (name == nullptr || localsArr == nullptr || !JsonReader_isArray(localsArr)) {
                    logError("Code patch: '%s' 'codeLocals'[%d] must hold name/locals\n", path, i);
                    ok = false;
                    break;
                }
                CodePatchLocals cl;
                memset(&cl, 0, sizeof(cl));
                cl.name = safeStrdup(name);
                repeat(JsonReader_arrayLength(localsArr), j) {
                    JsonValue* lv = JsonReader_getArrayElement(localsArr, j);
                    const char* lname = lv != nullptr ? jsonString(lv, "name") : nullptr;
                    CodePatchLocalVar var;
                    memset(&var, 0, sizeof(var));
                    if (lname == nullptr || !jsonUint(lv, "varID", &var.varID)) {
                        logError("Code patch: '%s' 'codeLocals'[%d].locals[%d] must hold varID/name\n", path, i, j);
                        free(cl.name);
                        ok = false;
                        break;
                    }
                    var.name = safeStrdup(lname);
                    arrput(cl.locals, var);
                }
                if (!ok) break;
                arrput(p->codeLocals, cl);
            }
        }
    }

    JsonValue* scptArr = JsonReader_getJsonValueByKey(root, "scripts");
    if (scptArr == nullptr || !JsonReader_isArray(scptArr)) {
        logError("Code patch: '%s' has no 'scripts' array\n", path);
        ok = false;
    } else {
        repeat(JsonReader_arrayLength(scptArr), i) {
            CodePatchScript s;
            memset(&s, 0, sizeof(s));
            JsonValue* item = JsonReader_getArrayElement(scptArr, i);
            if (item != nullptr && !JsonReader_isNull(item)) {
                const char* name = jsonString(item, "name");
                if (name == nullptr || !jsonInt(item, "codeId", &s.codeId)) {
                    logError("Code patch: '%s' 'scripts'[%d] must hold name/codeId\n", path, i);
                    ok = false;
                    break;
                }
                s.present = true;
                s.name = safeStrdup(name);
            }
            arrput(p->scripts, s);
        }
    }

    JsonValue* globArr = JsonReader_getJsonValueByKey(root, "glob");
    if (globArr == nullptr || !JsonReader_isArray(globArr)) {
        logError("Code patch: '%s' has no 'glob' array\n", path);
        ok = false;
    } else {
        repeat(JsonReader_arrayLength(globArr), i) {
            JsonValue* item = JsonReader_getArrayElement(globArr, i);
            if (item == nullptr || !JsonReader_isNumber(item)) {
                logError("Code patch: '%s' 'glob'[%d] must be a number\n", path, i);
                ok = false;
                break;
            }
            int64_t n = JsonReader_getInt(item);
            if (n < (int64_t) INT32_MIN || n > (int64_t) INT32_MAX) {
                logError("Code patch: '%s' 'glob'[%d] is out of range\n", path, i);
                ok = false;
                break;
            }
            arrput(p->globIds, (int32_t) n);
        }
    }

    JsonValue* aliasArr = JsonReader_getJsonValueByKey(root, "codeAliases");
    if (aliasArr != nullptr) {
        if (!JsonReader_isArray(aliasArr)) {
            logError("Code patch: '%s' 'codeAliases' must be an array\n", path);
            ok = false;
        } else {
            repeat(JsonReader_arrayLength(aliasArr), i) {
                JsonValue* item = JsonReader_getArrayElement(aliasArr, i);
                const char* from = item != nullptr ? jsonString(item, "from") : nullptr;
                JsonValue* toVal = item != nullptr ? JsonReader_getJsonValueByKey(item, "to") : nullptr;
                const char* to = toVal != nullptr ? jsonString(item, "to") : nullptr;
                if (from == nullptr || (to == nullptr && (toVal == nullptr || !JsonReader_isNull(toVal)))) {
                    logError("Code patch: '%s' 'codeAliases'[%d] must hold a from string and a to string-or-null\n", path, i);
                    ok = false;
                    break;
                }
                CodePatchAlias al;
                memset(&al, 0, sizeof(al));
                al.from = safeStrdup(from);
                al.to = to != nullptr ? safeStrdup(to) : nullptr;
                al.toNone = to == nullptr;
                arrput(p->aliases, al);
            }
        }
    }

    // Entry bytecode must lie inside the blob; anything else is a corrupt patch.
    if (ok) {
        repeat(arrlen(p->entries), i) {
            CodePatchEntry* e = &p->entries[i];
            if (!e->present) continue;
            if ((size_t) e->blobOff + (size_t) e->length > p->blobSize) {
                logError("Code patch: '%s' entry '%s' (blobOff %u + length %u) exceeds blob size %zu\n",
                    path, e->name, e->blobOff, e->length, p->blobSize);
                ok = false;
                break;
            }
        }
    }

    JsonReader_free(root);
    if (!ok) {
        CodePatch_free(p);
        return false;
    }
    if (*patch != nullptr) CodePatch_free(*patch);
    *patch = p;
    return true;
}

// Indexed lookup: base STRG content -> slot index (for reusing the game's
// own string pointers instead of copying every name).
typedef struct {
    char* key;
    char* value;  // unused, always NULL (required by the string-hash macros)
    int index;
    int count;    // occurrences indexed under this name (remap refuses ambiguous names)
} NameIndexEntry;

static void indexFree(NameIndexEntry* table) {
    repeat(shlen(table), i) free(table[i].key);
    shfree(table);
}

// Resolves a patch-owned name to a DataWin-owned pointer: the base game's
// own STRG slot when the content matches, otherwise a copy in the owned
// string block (blockPtr advances past the copy). A name found in neither
// (only possible for genuinely new names when the block is exhausted)
// fails the load.
static const char* resolveName(const char* name, NameIndexEntry* baseIndex, DataWin* dw,
    char** blockPtr, char* blockEnd, const char* patchPath) {
    if (name == nullptr) return nullptr;
    ptrdiff_t slot = shgeti(baseIndex, name);
    if (slot >= 0) return dw->strg.strings[baseIndex[slot].index];
    size_t need = strlen(name) + 1;
    if (*blockPtr + need > blockEnd) {
        logError("Code patch: '%s': string block exhausted for '%s'\n", patchPath, name);
        return nullptr;
    }
    char* dst = *blockPtr;
    memcpy(dst, name, need);
    *blockPtr += need;
    return dst;
}

// Remaps one raw code index through old-index -> name -> new-index. A
// negative id (no code) passes through; an unresolvable id fails.
static bool remapCodeId(int32_t oldId, const char** baseNames, uint32_t baseCount,
    NameIndexEntry* newIndex, CodePatchAlias* aliases, int32_t* out, const char* where, const char* patchPath) {
    if (oldId < 0) {
        *out = oldId;
        return true;
    }
    if ((uint32_t) oldId >= baseCount || baseNames[oldId] == nullptr) {
        logError("Code patch: '%s': %s references out-of-range code id %d\n", patchPath, where, oldId);
        return false;
    }
    ptrdiff_t slot = shgeti(newIndex, baseNames[oldId]);
    if (slot >= 0 && newIndex[slot].count == 1) {
        *out = newIndex[slot].index;
        return true;
    }
    // Renamed entries (GameMaker re-compiles): follow at most one converter-authored alias.
    // A null target marks a proven deletion: the mod has no such handler, so the
    // reference becomes -1 (no code), which the VM executes as a silent no-op.
    int aliasHit = -1;
    repeat(arrlen(aliases), i) {
        if (strcmp(aliases[i].from, baseNames[oldId]) == 0) { aliasHit = i; break; }
    }
    if (aliasHit >= 0) {
        if (aliases[aliasHit].toNone) {
            *out = -1;
            return true;
        }
        const char* aliasTo = aliases[aliasHit].to;
        ptrdiff_t tslot = shgeti(newIndex, aliasTo);
        if (tslot >= 0 && newIndex[tslot].count == 1) {
            *out = newIndex[tslot].index;
            return true;
        }
        logError("Code patch: '%s': %s references '%s', whose alias target '%s' the patched table %s\n",
            patchPath, where, baseNames[oldId], aliasTo,
            tslot < 0 ? "no longer names" : "names ambiguously");
        return false;
    }
    if (slot < 0) {
        logError("Code patch: '%s': %s references '%s', which the patched table no longer names\n",
            patchPath, where, baseNames[oldId]);
        return false;
    }
    logError("Code patch: '%s': %s references '%s', which names %d patched entries; refusing to guess\n",
        patchPath, where, baseNames[oldId], newIndex[slot].count);
    return false;
}

bool CodePatch_apply(DataWin* dataWin, CodePatch* patch) {
    if (dataWin == nullptr || patch == nullptr) return true;

    uint32_t baseCount = dataWin->code.count;
    uint32_t entryCount = (uint32_t) arrlen(patch->entries);
    if (entryCount == 0) {
        logError("Code patch: '%s' holds no entries\n", patch->path);
        return false;
    }
    // Counts may differ: the mod may append entries past the base table's
    // end (or drop some). Index-based references always resolve through the
    // old-index -> name -> new-index map below, which fail-stops on any
    // reference the patched table cannot name, so no count combination can
    // silently misbind.
    if (entryCount != baseCount) {
        logInfo("Code patch: '%s' holds %u entries for a %u-entry game (appended/dropped entries)\n",
            patch->path, entryCount, baseCount);
    }
    if (patch->blob == nullptr || patch->blobSize == 0) {
        logError("Code patch: '%s' carries no bytecode blob\n", patch->path);
        return false;
    }

    // Snapshot the base CODE order's names before overwriting anything; the
    // remap pass translates base indices through these names.
    const char** baseNames = (const char**) safeCalloc(baseCount > 0 ? baseCount : 1, sizeof(const char*));
    repeat(baseCount, i) {
        baseNames[i] = dataWin->code.entries[i].present ? dataWin->code.entries[i].name : nullptr;
    }

    // Index base STRG content and the patched CODE order by name.
    NameIndexEntry* baseIndex = nullptr;
    repeat(dataWin->strg.count, s) {
        const char* str = dataWin->strg.strings[s];
        if (str == nullptr) continue;
        if (shgeti(baseIndex, str) < 0) {
            shput(baseIndex, safeStrdup(str), nullptr);
            baseIndex[shgeti(baseIndex, str)].index = (int) s;
        }
    }
    NameIndexEntry* newIndex = nullptr;
    repeat(entryCount, i) {
        CodePatchEntry* e = &patch->entries[i];
        if (!e->present) continue;
        ptrdiff_t slot = shgeti(newIndex, e->name);
        if (slot < 0) {
            shput(newIndex, safeStrdup(e->name), nullptr);
            slot = shgeti(newIndex, e->name);
            newIndex[slot].index = (int) i;
            newIndex[slot].count = 1;
        } else {
            newIndex[slot].count++;
        }
    }

    // Owned string block: appended STRG strings plus every patch name the
    // base game does not already spell (inserted entry/variable/function/
    // script names). Sized generously; resolveName fail-stops on exhaustion.
    size_t blockNeed = 0;
    repeat(arrlen(patch->appendStrings), i) blockNeed += strlen(patch->appendStrings[i]) + 1;
    repeat(entryCount, i) {
        if (patch->entries[i].present && shgeti(baseIndex, patch->entries[i].name) < 0)
            blockNeed += strlen(patch->entries[i].name) + 1;
    }
    repeat(arrlen(patch->variables), i) {
        if (shgeti(baseIndex, patch->variables[i].name) < 0)
            blockNeed += strlen(patch->variables[i].name) + 1;
    }
    repeat(arrlen(patch->functions), i) {
        if (shgeti(baseIndex, patch->functions[i].name) < 0)
            blockNeed += strlen(patch->functions[i].name) + 1;
    }
    if (patch->hasCodeLocals) {
        repeat(arrlen(patch->codeLocals), i) {
            if (shgeti(baseIndex, patch->codeLocals[i].name) < 0)
                blockNeed += strlen(patch->codeLocals[i].name) + 1;
            repeat(arrlen(patch->codeLocals[i].locals), j) {
                if (shgeti(baseIndex, patch->codeLocals[i].locals[j].name) < 0)
                    blockNeed += strlen(patch->codeLocals[i].locals[j].name) + 1;
            }
        }
    }
    repeat(arrlen(patch->scripts), i) {
        if (patch->scripts[i].present && shgeti(baseIndex, patch->scripts[i].name) < 0)
            blockNeed += strlen(patch->scripts[i].name) + 1;
    }
    char* block = (char*) safeMalloc(blockNeed > 0 ? blockNeed : 1);
    char* blockPtr = block;
    char* blockEnd = block + (blockNeed > 0 ? blockNeed : 1);
    bool ok = true;

    // STRG: extend the slot array, keeping every base pointer, appending the
    // patch strings from the owned block.
    uint32_t baseStrgCount = dataWin->strg.count;
    uint32_t appendCount = (uint32_t) arrlen(patch->appendStrings);
    const char** newStrings = (const char**) safeCalloc(baseStrgCount + appendCount, sizeof(const char*));
    repeat(baseStrgCount, s) newStrings[s] = dataWin->strg.strings[s];
    repeat(appendCount, i) {
        const char* dst = resolveName(patch->appendStrings[i], baseIndex, dataWin, &blockPtr, blockEnd, patch->path);
        if (dst == nullptr) {
            ok = false;
            break;
        }
        newStrings[baseStrgCount + i] = dst;
    }

    // CODE: install the modded table and blob wholesale. Entry names reuse
    // base STRG slots by content (inserted names come from the block).
    CodeEntry* newEntries = nullptr;
    uint8_t* newBlob = nullptr;
    if (ok) {
        newEntries = (CodeEntry*) safeCalloc(entryCount, sizeof(CodeEntry));
        repeat(entryCount, i) {
            CodePatchEntry* src = &patch->entries[i];
            CodeEntry* dst = &newEntries[i];
            if (!src->present) continue;
            const char* name = resolveName(src->name, baseIndex, dataWin, &blockPtr, blockEnd, patch->path);
            if (name == nullptr) {
                ok = false;
                break;
            }
            dst->present = true;
            dst->name = name;
            dst->length = src->length;
            dst->localsCount = src->locals;
            dst->argumentsCount = src->args;
            dst->bytecodeAbsoluteOffset = patch->runtimeBlobBase + src->blobOff;
            dst->offset = src->offset;
        }
    }
    if (ok) {
        newBlob = (uint8_t*) safeMalloc(patch->blobSize);
        memcpy(newBlob, patch->blob, patch->blobSize);
    }

    // VARI/FUNC wholesale (builtinVarId is re-synthesized by VM init from
    // name, but varID is file data on WAD15+ and installs verbatim).
    Variable* newVars = nullptr;
    uint32_t varCount = (uint32_t) arrlen(patch->variables);
    if (ok && varCount > 0) {
        newVars = (Variable*) safeCalloc(varCount, sizeof(Variable));
        repeat(varCount, i) {
            const char* name = resolveName(patch->variables[i].name, baseIndex, dataWin, &blockPtr, blockEnd, patch->path);
            if (name == nullptr) {
                ok = false;
                break;
            }
            newVars[i].name = name;
            newVars[i].instanceType = patch->variables[i].instanceType;
            newVars[i].varID = patch->variables[i].varID;
            newVars[i].occurrences = patch->variables[i].occurrences;
            newVars[i].firstAddress = patch->variables[i].firstAddress;
            newVars[i].builtinVarId = -1;
        }
    }
    Function* newFuncs = nullptr;
    uint32_t funcCount = (uint32_t) arrlen(patch->functions);
    if (ok && funcCount > 0) {
        newFuncs = (Function*) safeCalloc(funcCount, sizeof(Function));
        repeat(funcCount, i) {
            const char* name = resolveName(patch->functions[i].name, baseIndex, dataWin, &blockPtr, blockEnd, patch->path);
            if (name == nullptr) {
                ok = false;
                break;
            }
            newFuncs[i].name = name;
            newFuncs[i].occurrences = patch->functions[i].occurrences;
            newFuncs[i].firstAddress = patch->functions[i].firstAddress;
        }
    }
    CodeLocals* newLocals = nullptr;
    uint32_t localsCount = patch->hasCodeLocals ? (uint32_t) arrlen(patch->codeLocals) : 0;
    if (ok && patch->hasCodeLocals && localsCount > 0) {
        newLocals = (CodeLocals*) safeCalloc(localsCount, sizeof(CodeLocals));
        repeat(localsCount, i) {
            const char* name = resolveName(patch->codeLocals[i].name, baseIndex, dataWin, &blockPtr, blockEnd, patch->path);
            if (name == nullptr) {
                ok = false;
                break;
            }
            newLocals[i].name = name;
            uint32_t lvCount = (uint32_t) arrlen(patch->codeLocals[i].locals);
            newLocals[i].localVarCount = lvCount;
            if (lvCount > 0) {
                newLocals[i].locals = (LocalVar*) safeCalloc(lvCount, sizeof(LocalVar));
                repeat(lvCount, j) {
                    const char* lname = resolveName(patch->codeLocals[i].locals[j].name, baseIndex, dataWin,
                        &blockPtr, blockEnd, patch->path);
                    if (lname == nullptr) {
                        ok = false;
                        break;
                    }
                    newLocals[i].locals[j].varID = patch->codeLocals[i].locals[j].varID;
                    newLocals[i].locals[j].name = lname;
                }
                if (!ok) break;
            }
        }
    }

    // SCPT wholesale (modded codeIds already index the modded CODE order).
    Script* newScripts = nullptr;
    uint32_t scriptCount = (uint32_t) arrlen(patch->scripts);
    if (ok && scriptCount > 0) {
        newScripts = (Script*) safeCalloc(scriptCount, sizeof(Script));
        repeat(scriptCount, i) {
            if (!patch->scripts[i].present) continue;
            const char* name = resolveName(patch->scripts[i].name, baseIndex, dataWin, &blockPtr, blockEnd, patch->path);
            if (name == nullptr) {
                ok = false;
                break;
            }
            newScripts[i].present = true;
            newScripts[i].name = name;
            newScripts[i].codeId = patch->scripts[i].codeId;
        }
    }

    // GLOB wholesale (modded ids already index the modded CODE order).
    int32_t* newGlob = nullptr;
    uint32_t globCount = (uint32_t) arrlen(patch->globIds);
    if (ok && globCount > 0) {
        newGlob = (int32_t*) safeMalloc(globCount * sizeof(int32_t));
        memcpy(newGlob, patch->globIds, globCount * sizeof(int32_t));
    }

    // Remap every index-based code reference the base order names: object
    // and timeline event actions plus room creation codes.
    if (ok) {
        repeat(dataWin->objt.count, o) {
            GameObject* obj = &dataWin->objt.objects[o];
            repeat(OBJT_EVENT_TYPE_COUNT, t) {
                ObjectEventList* list = &obj->eventLists[t];
                repeat(list->eventCount, e) {
                    ObjectEvent* ev = &list->events[e];
                    repeat(ev->actionCount, a) {
                        int32_t mapped = -1;
                        if (!remapCodeId(ev->actions[a].codeId, baseNames, baseCount, newIndex, patch->aliases,
                            &mapped, "object event action", patch->path)) {
                            ok = false;
                            break;
                        }
                        ev->actions[a].codeId = mapped;
                    }
                    if (!ok) break;
                }
                if (!ok) break;
            }
            if (!ok) break;
        }
    }
    if (ok) {
        repeat(dataWin->tmln.count, t) {
            Timeline* tl = &dataWin->tmln.timelines[t];
            repeat(tl->momentCount, m) {
                TimelineMoment* mom = &tl->moments[m];
                repeat(mom->actionCount, a) {
                    int32_t mapped = -1;
                    if (!remapCodeId(mom->actions[a].codeId, baseNames, baseCount, newIndex, patch->aliases,
                        &mapped, "timeline action", patch->path)) {
                        ok = false;
                        break;
                    }
                    mom->actions[a].codeId = mapped;
                }
                if (!ok) break;
            }
            if (!ok) break;
        }
    }
    if (ok) {
        repeat(dataWin->room.count, r) {
            Room* room = &dataWin->room.rooms[r];
            int32_t mapped = -1;
            if (!remapCodeId(room->creationCodeId, baseNames, baseCount, newIndex, patch->aliases,
                &mapped, "room creation code", patch->path)) {
                ok = false;
                break;
            }
            room->creationCodeId = mapped;
            if (room->payloadLoaded) {
                repeat(room->gameObjectCount, g) {
                    RoomGameObject* inst = &room->gameObjects[g];
                    if (!remapCodeId(inst->creationCode, baseNames, baseCount, newIndex, patch->aliases,
                        &mapped, "instance creation code", patch->path)) {
                        ok = false;
                        break;
                    }
                    inst->creationCode = mapped;
                    if (!remapCodeId(inst->preCreateCode, baseNames, baseCount, newIndex, patch->aliases,
                        &mapped, "instance pre-create code", patch->path)) {
                        ok = false;
                        break;
                    }
                    inst->preCreateCode = mapped;
                }
                if (!ok) break;
            }
        }
    }

    indexFree(baseIndex);
    indexFree(newIndex);
    free(baseNames);

    if (!ok) {
        free(block);
        free(newStrings);
        free(newEntries);
        free(newBlob);
        free(newVars);
        free(newFuncs);
        if (newLocals != nullptr) {
            repeat(localsCount, i) free(newLocals[i].locals);
            free(newLocals);
        }
        free(newScripts);
        free(newGlob);
        return false;
    }

    // Commit: the DataWin owns every replacement (and the string block).
    free(dataWin->strg.strings);
    dataWin->strg.strings = newStrings;
    dataWin->strg.count = baseStrgCount + appendCount;
    free(dataWin->code.entries);
    dataWin->code.entries = newEntries;
    dataWin->code.count = entryCount;
    free(dataWin->bytecodeBuffer);
    dataWin->bytecodeBuffer = newBlob;
    dataWin->bytecodeBufferBase = patch->runtimeBlobBase;
    if (varCount > 0) {
        free(dataWin->vari.variables);
        dataWin->vari.variables = newVars;
        dataWin->vari.variableCount = varCount;
    } else {
        free(newVars);
    }
    if (funcCount > 0) {
        free(dataWin->func.functions);
        dataWin->func.functions = newFuncs;
        dataWin->func.functionCount = funcCount;
    } else {
        free(newFuncs);
    }
    if (patch->hasCodeLocals) {
        if (dataWin->func.codeLocals != nullptr) {
            repeat(dataWin->func.codeLocalsCount, i) free(dataWin->func.codeLocals[i].locals);
            free(dataWin->func.codeLocals);
        }
        dataWin->func.codeLocals = newLocals;
        dataWin->func.codeLocalsCount = localsCount;
    } else {
        free(newLocals);
    }
    if (scriptCount > 0) {
        free(dataWin->scpt.scripts);
        dataWin->scpt.scripts = newScripts;
        dataWin->scpt.count = scriptCount;
    } else {
        free(newScripts);
    }
    if (globCount > 0) {
        free(dataWin->glob.codeIds);
        dataWin->glob.codeIds = newGlob;
        dataWin->glob.count = globCount;
    } else {
        free(newGlob);
    }
    free(dataWin->codePatchStrings);
    dataWin->codePatchStrings = block;

    logInfo("Code patch: '%s' applied (%u code entries, %u+%u strings, %u vars, %u funcs, %u scripts%s)\n",
        patch->path, entryCount, baseStrgCount, appendCount, varCount, funcCount, scriptCount,
        arrlen(patch->aliases) > 0 ? ", aliases followed" : "");
    return true;
}
