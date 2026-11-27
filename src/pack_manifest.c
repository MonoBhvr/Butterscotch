#include "pack_manifest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json_reader.h"
#include "log.h"
#include "stb_ds.h"
#include "utils.h"

// Reads an entire file into a NUL-terminated heap buffer (NULL on failure).
static char* readWholeFile(const char* path) {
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
    return buf;
}

// True for absolute paths: drive-letter ("C:..."), leading slash/backslash,
// or UNC ("\\..."). Anything else resolves against the manifest directory.
static bool isAbsolutePackPath(const char* path) {
    if (path == nullptr || path[0] == '\0') return false;
    if (path[0] == '/' || path[0] == '\\') return true;
    return strlen(path) >= 2 && path[1] == ':';
}

// Copies the directory portion of path (everything before the last slash or
// backslash) into dir (size dirSize). Empty string when path has no dir.
static void parentDirOf(const char* path, char* dir, size_t dirSize) {
    const char* fwd = strrchr(path, '/');
    const char* bwd = strrchr(path, '\\');
    const char* sep = fwd > bwd ? fwd : bwd;
    if (sep == nullptr) {
        if (dirSize > 0) dir[0] = '\0';
        return;
    }
    size_t n = (size_t) (sep - path);
    if (n >= dirSize) n = dirSize - 1;
    memcpy(dir, path, n);
    dir[n] = '\0';
}

// Frees one entry's path arrays (not the entry itself).
static void freeEntryArrays(PackManifestEntry* entry) {
    char*** slots[8] = { &entry->stringPack, &entry->stringLiterals, &entry->fontMap, &entry->spriteMap, &entry->codeMap, &entry->codePatch, &entry->audioMap, &entry->audioRoot };
    repeat(8, s) {
        char** paths = *slots[s];
        repeat(arrlen(paths), i) free(paths[i]);
        arrfree(paths);
        *slots[s] = nullptr;
    }
}

// Parses one class array (classKey) of one identity object into *outPaths,
// resolving relative paths against manifestDir. Returns false (after logging)
// when the value is present but is not an array of non-empty strings.
// A missing class key is fine: no packs for that class, not an error.
static bool parseClassArray(JsonValue* identityObj, const char* identity, const char* classKey, const char* manifestPath, const char* manifestDir, char*** outPaths) {
    JsonValue* arr = JsonReader_getJsonValueByKey(identityObj, classKey);
    if (arr == nullptr) return true;
    if (!JsonReader_isArray(arr)) {
        logError("Pack manifest: '%s': entry '%s': '%s' must be an array of pack paths\n", manifestPath, identity, classKey);
        return false;
    }
    repeat(JsonReader_arrayLength(arr), i) {
        JsonValue* item = JsonReader_getArrayElement(arr, i);
        if (item == nullptr || !JsonReader_isString(item) || JsonReader_getString(item) == nullptr || JsonReader_getString(item)[0] == '\0') {
            logError("Pack manifest: '%s': entry '%s': '%s'[%d] must be a non-empty path string\n", manifestPath, identity, classKey, i);
            return false;
        }
        const char* raw = JsonReader_getString(item);
        char resolved[4096];
        if (isAbsolutePackPath(raw)) {
            snprintf(resolved, sizeof(resolved), "%s", raw);
        } else if (manifestDir[0] == '\0') {
            snprintf(resolved, sizeof(resolved), "%s", raw);
        } else {
            snprintf(resolved, sizeof(resolved), "%s/%s", manifestDir, raw);
        }
        // Normalize backslashes so logs and downstream opens read uniformly.
        repeat(strlen(resolved), c) {
            if (resolved[c] == '\\') resolved[c] = '/';
        }
        arrput(*outPaths, safeStrdup(resolved));
    }
    return true;
}

// Parses one identity object into entry (arrays start empty). Unknown class
// keys warn and skip; malformed values fail.
static bool parseIdentityEntry(JsonValue* identityObj, const char* identity, const char* manifestPath, const char* manifestDir, PackManifestEntry* entry) {
    static const char* classKeys[8] = { "string-pack", "string-literals", "font-map", "sprite-map", "code-map", "code-patch", "audio-map", "audio-root" };
    repeat(8, c) {
        char*** slots[8] = { &entry->stringPack, &entry->stringLiterals, &entry->fontMap, &entry->spriteMap, &entry->codeMap, &entry->codePatch, &entry->audioMap, &entry->audioRoot };
        if (!parseClassArray(identityObj, identity, classKeys[c], manifestPath, manifestDir, slots[c])) return false;
    }
    repeat(JsonReader_objectLength(identityObj), k) {
        const char* key = JsonReader_getJsonKeyByIndex(identityObj, k);
        bool known = false;
        repeat(8, c) {
            if (key != nullptr && strcmp(key, classKeys[c]) == 0) {
                known = true;
                break;
            }
        }
        if (!known) logWarn("Pack manifest: '%s': entry '%s': unknown pack class '%s', skipping\n", manifestPath, identity, key != nullptr ? key : "?");
    }
    return true;
}

PackManifestEntry* PackManifest_load(char** manifestPaths, bool* failed) {
    if (failed != nullptr) *failed = false;
    if (arrlen(manifestPaths) == 0) return nullptr;
    PackManifestEntry* table = nullptr;
    repeat(arrlen(manifestPaths), m) {
        const char* manifestPath = manifestPaths[m];
        char* text = readWholeFile(manifestPath);
        if (text == nullptr) {
            logError("Pack manifest: cannot read '%s'\n", manifestPath);
            PackManifest_free(table);
            if (failed != nullptr) *failed = true;
            return nullptr;
        }
        JsonValue* root = JsonReader_parse(text);
        free(text);
        if (root == nullptr || !JsonReader_isObject(root)) {
            logError("Pack manifest: '%s' is not a JSON object\n", manifestPath);
            if (root != nullptr) JsonReader_free(root);
            PackManifest_free(table);
            if (failed != nullptr) *failed = true;
            return nullptr;
        }
        char manifestDir[4096];
        parentDirOf(manifestPath, manifestDir, sizeof(manifestDir));
        repeat(JsonReader_objectLength(root), k) {
            const char* identity = JsonReader_getJsonKeyByIndex(root, k);
            JsonValue* identityObj = JsonReader_getJsonValueByIndex(root, k);
            if (identity == nullptr || !JsonReader_isObject(identityObj)) {
                logError("Pack manifest: '%s': entry '%s' must be an object of pack-class arrays\n", manifestPath, identity != nullptr ? identity : "?");
                JsonReader_free(root);
                PackManifest_free(table);
                if (failed != nullptr) *failed = true;
                return nullptr;
            }
            // Later files win on identity collision: clear and reparse.
            PackManifestEntry* entry = nullptr;
            repeat(arrlen(table), e) {
                if (strcmp(table[e].identity, identity) == 0) {
                    entry = &table[e];
                    break;
                }
            }
            if (entry == nullptr) {
                PackManifestEntry fresh;
                memset(&fresh, 0, sizeof(fresh));
                fresh.identity = safeStrdup(identity);
                arrput(table, fresh);
                entry = &table[arrlen(table) - 1];
            } else {
                freeEntryArrays(entry);
            }
            if (!parseIdentityEntry(identityObj, identity, manifestPath, manifestDir, entry)) {
                JsonReader_free(root);
                PackManifest_free(table);
                if (failed != nullptr) *failed = true;
                return nullptr;
            }
            logInfo("Pack manifest: '%s': entry '%s' (packs=%d literals=%d fonts=%d sprites=%d code=%d codepatch=%d audio=%d roots=%d)\n", manifestPath, identity, (int) arrlen(entry->stringPack), (int) arrlen(entry->stringLiterals), (int) arrlen(entry->fontMap), (int) arrlen(entry->spriteMap), (int) arrlen(entry->codeMap), (int) arrlen(entry->codePatch), (int) arrlen(entry->audioMap), (int) arrlen(entry->audioRoot));
        }
        JsonReader_free(root);
    }
    return table;
}

// Normalizes a game_change requested subpath (backslashes to slashes,
// leading slashes stripped) into out.
static void normalizeRequestSubpath(const char* in, char* out, size_t outSize) {
    size_t w = 0;
    bool leading = true;
    repeat(strlen(in), i) {
        char c = in[i] == '\\' ? '/' : in[i];
        if (leading && c == '/') continue;
        leading = false;
        if (w + 1 >= outSize) break;
        out[w++] = c;
    }
    out[w] = '\0';
}

PackManifestEntry* PackManifest_resolve(PackManifestEntry* manifest, const char* requestSubpath, const char* dataWinPath) {
    if (arrlen(manifest) == 0) return nullptr;
    char normReq[4096] = "";
    if (requestSubpath != nullptr && requestSubpath[0] != '\0') normalizeRequestSubpath(requestSubpath, normReq, sizeof(normReq));
    const char* full = dataWinPath != nullptr ? dataWinPath : "";
    const char* fwd = strrchr(full, '/');
    const char* bwd = strrchr(full, '\\');
    const char* sep = fwd > bwd ? fwd : bwd;
    const char* base = sep != nullptr ? sep + 1 : full;
    char parbase[4096] = "";
    if (sep != nullptr) {
        const char* dirStart = full;
        const char* dirEnd = sep;
        const char* p = dirEnd;
        while (p > dirStart && *(p - 1) != '/' && *(p - 1) != '\\') p--;
        size_t parentLen = (size_t) (dirEnd - p);
        size_t baseLen = strlen(base);
        if (parentLen > 0 && parentLen + 1 + baseLen < sizeof(parbase)) {
            memcpy(parbase, p, parentLen);
            parbase[parentLen] = '\0';
            strcat(parbase, "/");
            strcat(parbase, base);
        }
    }
    const char* candidates[3] = { normReq[0] != '\0' ? normReq : nullptr, parbase[0] != '\0' ? parbase : nullptr, base[0] != '\0' ? base : nullptr };
    repeat(3, c) {
        if (candidates[c] == nullptr) continue;
        repeat(arrlen(manifest), e) {
            if (strcmp(manifest[e].identity, candidates[c]) == 0) {
                logInfo("Pack manifest: '%s' matched entry '%s' (packs=%d literals=%d fonts=%d sprites=%d code=%d codepatch=%d audio=%d roots=%d)\n", full, manifest[e].identity, (int) arrlen(manifest[e].stringPack), (int) arrlen(manifest[e].stringLiterals), (int) arrlen(manifest[e].fontMap), (int) arrlen(manifest[e].spriteMap), (int) arrlen(manifest[e].codeMap), (int) arrlen(manifest[e].codePatch), (int) arrlen(manifest[e].audioMap), (int) arrlen(manifest[e].audioRoot));
                return &manifest[e];
            }
        }
    }
    if (normReq[0] != '\0' && parbase[0] != '\0') {
        logInfo("Pack manifest: no entry for '%s' / '%s' / '%s' - using command-line packs\n", normReq, parbase, base);
    } else if (parbase[0] != '\0') {
        logInfo("Pack manifest: no entry for '%s' / '%s' - using command-line packs\n", parbase, base);
    } else {
        logInfo("Pack manifest: no entry for '%s' - using command-line packs\n", base);
    }
    return nullptr;
}

void PackManifest_free(PackManifestEntry* manifest) {
    repeat(arrlen(manifest), e) {
        free(manifest[e].identity);
        freeEntryArrays(&manifest[e]);
    }
    arrfree(manifest);
}
