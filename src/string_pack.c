#include "string_pack.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json_reader.h"
#include "log.h"
#include "stb_ds.h"
#include "utils.h"

// Reads an entire file into a NUL-terminated heap buffer (NULL on failure).
// Bytes pass through untouched so any text encoding survives verbatim.
static char* readWholeFile(const char* path, size_t* outLen) {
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
    char* buf = (char*) malloc((size_t) len + 1);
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

// Renders a scalar JSON value as a plain string. Returns nullptr for values
// with no meaningful string form (null, arrays, objects); the caller skips
// those entries with a warning.
static char* packValueToString(JsonValue* value) {
    if (JsonReader_isString(value)) {
        const char* s = JsonReader_getString(value);
        return safeStrdup(s != nullptr ? s : "");
    }
    if (JsonReader_isNumber(value)) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%.17g", JsonReader_getDouble(value));
        return safeStrdup(buf);
    }
    if (JsonReader_isBool(value)) {
        return safeStrdup(JsonReader_getBool(value) ? "true" : "false");
    }
    return nullptr;
}

bool StringPack_loadFile(StringPackEntry** table, const char* path) {
    if (table == nullptr || path == nullptr) return false;

    size_t len = 0;
    char* content = readWholeFile(path, &len);
    if (content == nullptr) {
        logError("String pack: cannot read file '%s'\n", path);
        return false;
    }

    // Tolerate a UTF-8 BOM so packs saved by any editor load identically.
    const char* text = content;
    if (len >= 3 && (unsigned char) text[0] == 0xEF && (unsigned char) text[1] == 0xBB && (unsigned char) text[2] == 0xBF) {
        text += 3;
    }

    JsonValue* json = JsonReader_parse(text);
    if (json == nullptr || !JsonReader_isObject(json)) {
        logError("String pack: file '%s' is not a JSON object\n", path);
        JsonReader_free(json);
        free(content);
        return false;
    }

    int count = JsonReader_objectLength(json);
    int applied = 0;
    for (int i = 0; i < count; i++) {
        const char* key = JsonReader_getJsonKeyByIndex(json, i);
        JsonValue* valJson = JsonReader_getJsonValueByIndex(json, i);
        if (key == nullptr || valJson == nullptr) continue;
        char* value = packValueToString(valJson);
        if (value == nullptr) {
            logWarn("String pack: skipping entry '%s' in '%s' (only scalar values are supported)\n", key, path);
            continue;
        }
        // Later files override earlier ones: replace the stored value in place.
        ptrdiff_t idx = shgeti(*table, key);
        if (idx >= 0) {
            free((*table)[idx].value);
            (*table)[idx].value = value;
        } else {
            shput(*table, safeStrdup(key), value);
        }
        applied++;
    }
    JsonReader_free(json);
    free(content);

    logInfo("String pack: %d entries from '%s'\n", applied, path);
    return true;
}

const char* StringPack_lookup(StringPackEntry* table, const char* key) {
    if (table == nullptr || key == nullptr) return nullptr;
    ptrdiff_t idx = shgeti(table, key);
    if (idx < 0) return nullptr;
    return table[idx].value;
}

int StringPack_applyLiterals(DataWin* dataWin, StringPackEntry* table) {
    if (dataWin == nullptr || table == nullptr) return 0;
    int repointed = 0;
    repeat((int) dataWin->strg.count, slot) {
        const char* content = dataWin->strg.strings[slot];
        if (content == nullptr) continue;
        ptrdiff_t idx = shgeti(table, content);
        if (idx < 0) continue;
        dataWin->strg.strings[slot] = table[idx].value;
        logInfo("String literals: repointed STRG slot %d ('%s')\n", slot, content);
        repointed++;
    }
    logInfo("String literals: %d slot(s) repointed (%d table entries)\n", repointed, (int) shlen(table));
    return repointed;
}

void StringPack_free(StringPackEntry* table) {
    if (table == nullptr) return;
    repeat(shlen(table), i) {
        free(table[i].key);
        free(table[i].value);
    }
    shfree(table);
}
