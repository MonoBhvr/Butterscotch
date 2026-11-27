#include "sprite_map.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json_reader.h"
#include "log.h"
#include "stb_ds.h"
#include "utils.h"

// Reads an entire file into a NUL-terminated heap buffer (NULL on failure).
// Bytes pass through untouched so any content survives verbatim.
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

// Frees one entry's per-frame path array (NULL slots are holes, not errors).
static void freeFrames(char** frames) {
    if (frames == nullptr) return;
    repeat(arrlen(frames), i) free(frames[i]);
    arrfree(frames);
}

// Stores frames (ownership taken, NULL on empty) under key, replacing any
// earlier entry from a previously loaded file. The string-hash macro only
// assigns the value slot, so the frames slot is set explicitly right after.
static void storeEntry(SpriteMapEntry** table, const char* key, char** frames) {
    ptrdiff_t idx = shgeti(*table, key);
    if (idx >= 0) {
        freeFrames((*table)[idx].frames);
        (*table)[idx].frames = frames;
        return;
    }
    shput(*table, safeStrdup(key), nullptr);
    idx = shgeti(*table, key);
    (*table)[idx].frames = frames;
}

// Validates one image path value. Returns an owned copy, or NULL (after
// logging) when it is not a usable path.
static char* checkImagePath(JsonValue* valJson, const char* key, const char* path) {
    if (!JsonReader_isString(valJson) || JsonReader_getString(valJson) == nullptr) {
        logError("Sprite map: entry '%s' in '%s' must map to an image file path string\n", key, path);
        return nullptr;
    }
    const char* imagePath = JsonReader_getString(valJson);
    if (imagePath[0] == '\0') {
        logError("Sprite map: entry '%s' in '%s' has an empty image path\n", key, path);
        return nullptr;
    }
    return safeStrdup(imagePath);
}

bool SpriteMap_loadFile(SpriteMapEntry** table, const char* path) {
    if (table == nullptr || path == nullptr) return false;

    size_t len = 0;
    char* content = readWholeFile(path, &len);
    if (content == nullptr) {
        logError("Sprite map: cannot read file '%s'\n", path);
        return false;
    }

    // Tolerate a UTF-8 BOM so maps saved by any editor load identically.
    const char* text = content;
    if (len >= 3 && (unsigned char) text[0] == 0xEF && (unsigned char) text[1] == 0xBB && (unsigned char) text[2] == 0xBF) {
        text += 3;
    }

    JsonValue* json = JsonReader_parse(text);
    if (json == nullptr || !JsonReader_isObject(json)) {
        logError("Sprite map: file '%s' is not a JSON object\n", path);
        JsonReader_free(json);
        free(content);
        return false;
    }

    int count = JsonReader_objectLength(json);
    int applied = 0;
    bool ok = true;
    for (int i = 0; i < count && ok; i++) {
        const char* key = JsonReader_getJsonKeyByIndex(json, i);
        JsonValue* valJson = JsonReader_getJsonValueByIndex(json, i);
        if (key == nullptr || valJson == nullptr) continue;
        char** frames = nullptr;
        if (JsonReader_isString(valJson)) {
            char* single = checkImagePath(valJson, key, path);
            if (single == nullptr) {
                ok = false;
                break;
            }
            arrput(frames, single);
        } else if (JsonReader_isArray(valJson)) {
            int n = JsonReader_arrayLength(valJson);
            if (n == 0) {
                logError("Sprite map: entry '%s' in '%s' lists no images\n", key, path);
                ok = false;
                break;
            }
            for (int f = 0; f < n; f++) {
                char* single = checkImagePath(JsonReader_getArrayElement(valJson, f), key, path);
                if (single == nullptr) {
                    ok = false;
                    break;
                }
                arrput(frames, single);
            }
            if (!ok) {
                freeFrames(frames);
                break;
            }
        } else if (JsonReader_isObject(valJson)) {
            int n = JsonReader_objectLength(valJson);
            if (n == 0) {
                logError("Sprite map: entry '%s' in '%s' lists no frames\n", key, path);
                ok = false;
                break;
            }
            int widest = -1;
            for (int f = 0; f < n; f++) {
                const char* frameKey = JsonReader_getJsonKeyByIndex(valJson, f);
                if (frameKey == nullptr || frameKey[0] == '\0') {
                    logError("Sprite map: entry '%s' in '%s' has a malformed frame index\n", key, path);
                    ok = false;
                    break;
                }
                char* end = nullptr;
                long frameIndex = strtol(frameKey, &end, 10);
                if (end == frameKey || *end != '\0' || frameIndex < 0 || frameIndex > 1000000) {
                    logError("Sprite map: entry '%s' in '%s' has a malformed frame index '%s'\n", key, path, frameKey);
                    ok = false;
                    break;
                }
                if ((int) frameIndex > widest) widest = (int) frameIndex;
            }
            if (!ok) break;
            arrsetlen(frames, widest + 1);
            repeat(widest + 1, f) frames[f] = nullptr;
            for (int f = 0; f < n; f++) {
                const char* frameKey = JsonReader_getJsonKeyByIndex(valJson, f);
                int frameIndex = (int) strtol(frameKey, nullptr, 10);
                char* single = checkImagePath(JsonReader_getJsonValueByIndex(valJson, f), key, path);
                if (single == nullptr) {
                    ok = false;
                    break;
                }
                free(frames[frameIndex]);
                frames[frameIndex] = single;
            }
            if (!ok) {
                freeFrames(frames);
                break;
            }
        } else {
            logError("Sprite map: entry '%s' in '%s' must map to an image path, an array of paths, or a frame-index object\n", key, path);
            ok = false;
            break;
        }
        // Later files override earlier ones: the whole entry is replaced.
        storeEntry(table, key, frames);
        applied++;
    }
    JsonReader_free(json);
    free(content);

    if (!ok) return false;
    logInfo("Sprite map: %d entries from '%s'\n", applied, path);
    return true;
}

// Finds a game sprite by name. Returns its index, or -1 when absent.
static int32_t findSpriteIndex(DataWin* dataWin, const char* name) {
    repeat(dataWin->sprt.count, i) {
        Sprite* sprite = &dataWin->sprt.sprites[i];
        if (!sprite->present || sprite->name == nullptr) continue;
        if (strcmp(sprite->name, name) == 0) return (int32_t) i;
    }
    return -1;
}

// Finds a game background by name. Returns its index, or -1 when absent.
static int32_t findBackgroundIndex(DataWin* dataWin, const char* name) {
    repeat(dataWin->bgnd.count, i) {
        Background* background = &dataWin->bgnd.backgrounds[i];
        if (!background->present || background->name == nullptr) continue;
        if (strcmp(background->name, name) == 0) return (int32_t) i;
    }
    return -1;
}

// Reads image dimensions straight from a PNG IHDR header (big-endian width
// and height), without a full decode. Returns false when the bytes are not
// a plausible PNG.
static bool parsePngSize(const uint8_t* blob, size_t blobLen, uint32_t* outW, uint32_t* outH) {
    static const uint8_t signature[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (blob == nullptr || blobLen < 33 || outW == nullptr || outH == nullptr) return false;
    if (memcmp(blob, signature, sizeof(signature)) != 0) return false;
    // First chunk must be IHDR with a 13-byte payload.
    uint32_t chunkLen = ((uint32_t) blob[8] << 24) | ((uint32_t) blob[9] << 16) | ((uint32_t) blob[10] << 8) | blob[11];
    if (chunkLen != 13 || memcmp(blob + 12, "IHDR", 4) != 0) return false;
    uint32_t w = ((uint32_t) blob[16] << 24) | ((uint32_t) blob[17] << 16) | ((uint32_t) blob[18] << 8) | blob[19];
    uint32_t h = ((uint32_t) blob[20] << 24) | ((uint32_t) blob[21] << 16) | ((uint32_t) blob[22] << 8) | blob[23];
    if (w == 0 || h == 0 || w > 65535 || h > 65535) return false;
    *outW = w;
    *outH = h;
    return true;
}

// Appends a texture page holding imagePath's bytes plus a full-page TPAG item
// for it, and repoints *slotIndex at the new item. Returns false (after
// logging) when the image cannot be read or decoded.
static bool redirectSlot(DataWin* dataWin, const char* assetName, int frame, const char* imagePath, int32_t* slotIndex, const char* kind) {
    size_t blobLen = 0;
    char* blob = readWholeFile(imagePath, &blobLen);
    if (blob == nullptr) {
        logError("Sprite map: cannot read image '%s' for %s '%s'\n", imagePath, kind, assetName);
        return false;
    }
    uint32_t pageW = 0, pageH = 0;
    if (!parsePngSize((const uint8_t*) blob, blobLen, &pageW, &pageH)) {
        logError("Sprite map: image '%s' for %s '%s' is not a readable image\n", imagePath, kind, assetName);
        free(blob);
        return false;
    }
    if (dataWin->txtr.count >= 32760 || dataWin->tpag.count >= 0xFFFFFFFEu) {
        logError("Sprite map: asset tables are full, cannot redirect %s '%s'\n", kind, assetName);
        free(blob);
        return false;
    }

    // Append a texture page holding the mod-supplied image, leaving the
    // embedded page (possibly shared with other assets) untouched.
    uint32_t newTextureId = dataWin->txtr.count;
    dataWin->txtr.count++;
    dataWin->txtr.textures = (Texture*) safeRealloc(dataWin->txtr.textures, (size_t) dataWin->txtr.count * sizeof(Texture));
    Texture* texture = &dataWin->txtr.textures[newTextureId];
    memset(texture, 0, sizeof(Texture));
    texture->present = true;
    texture->mapped = false;
    texture->textureWidth = (int32_t) pageW;
    texture->textureHeight = (int32_t) pageH;
    texture->blobOffset = 0; // in-memory page: no file offset backing it
    texture->blobSize = (uint32_t) blobLen;
    texture->blobData = (uint8_t*) blob;
    texture->externalPath = nullptr;

    uint32_t newTpagIndex = dataWin->tpag.count;
    dataWin->tpag.count++;
    dataWin->tpag.items = (TexturePageItem*) safeRealloc(dataWin->tpag.items, (size_t) dataWin->tpag.count * sizeof(TexturePageItem));
    TexturePageItem* tpag = &dataWin->tpag.items[newTpagIndex];
    memset(tpag, 0, sizeof(TexturePageItem));
    tpag->present = true;
    tpag->sourceX = 0;
    tpag->sourceY = 0;
    tpag->sourceWidth = (uint16_t) pageW;
    tpag->sourceHeight = (uint16_t) pageH;
    tpag->targetX = 0;
    tpag->targetY = 0;
    tpag->targetWidth = (uint16_t) pageW;
    tpag->targetHeight = (uint16_t) pageH;
    tpag->boundingWidth = (uint16_t) pageW;
    tpag->boundingHeight = (uint16_t) pageH;
    tpag->texturePageId = (int16_t) newTextureId;

    *slotIndex = (int32_t) newTpagIndex;
    logInfo("Sprite map: %s '%s' frame %d now uses '%s' (%ux%u)\n", kind, assetName, frame, imagePath, pageW, pageH);
    return true;
}

bool SpriteMap_apply(DataWin* dataWin, SpriteMapEntry* map) {
    if (dataWin == nullptr || map == nullptr) return true;

    logInfo("Sprite map: applying %d entries to %u game sprites and %u game backgrounds\n",
        (int) shlen(map), dataWin->sprt.count, dataWin->bgnd.count);

    int assets = 0;
    int frames = 0;
    repeat(shlen(map), e) {
        const char* assetName = map[e].key;
        char** paths = map[e].frames;
        int32_t spriteIndex = findSpriteIndex(dataWin, assetName);
        int32_t backgroundIndex = findBackgroundIndex(dataWin, assetName);
        if (spriteIndex < 0 && backgroundIndex < 0) {
            logWarn("Sprite map: game has no sprite '%s', skipping\n", assetName);
            continue;
        }
        int listed = (int) arrlen(paths);
        if (spriteIndex >= 0) {
            Sprite* sprite = &dataWin->sprt.sprites[spriteIndex];
            if (sprite->textureCount == 0 || sprite->tpagIndices == nullptr) {
                logWarn("Sprite map: sprite '%s' holds no frames, skipping\n", assetName);
            } else if ((uint32_t) listed > sprite->textureCount) {
                logError("Sprite map: entry for sprite '%s' maps %d images but it holds only %u frames\n",
                    assetName, listed, sprite->textureCount);
                return false;
            } else {
                if (listed == 1 && sprite->textureCount > 1) {
                    logInfo("Sprite map: single image for sprite '%s' applies to frame 0 of %u\n", assetName, sprite->textureCount);
                }
                bool touched = false;
                for (int f = 0; f < listed; f++) {
                    if (paths[f] == nullptr) continue;
                    if (!redirectSlot(dataWin, assetName, f, paths[f], &sprite->tpagIndices[f], "sprite")) return false;
                    touched = true;
                    frames++;
                }
                if (touched) assets++;
            }
        }
        if (backgroundIndex >= 0) {
            Background* background = &dataWin->bgnd.backgrounds[backgroundIndex];
            bool touched = false;
            for (int f = 0; f < listed; f++) {
                if (paths[f] == nullptr) continue;
                if (f != 0) {
                    logError("Sprite map: entry for background '%s' maps frame %d but it holds a single image\n", assetName, f);
                    return false;
                }
                if (!redirectSlot(dataWin, assetName, f, paths[f], &background->tpagIndex, "background")) return false;
                touched = true;
                frames++;
            }
            if (touched) assets++;
        }
    }

    logInfo("Sprite map: redirected %d frame(s) across %d asset(s)\n", frames, assets);
    return true;
}

void SpriteMap_free(SpriteMapEntry* map) {
    if (map == nullptr) return;
    repeat(shlen(map), i) {
        free(map[i].key);
        free(map[i].value);
        freeFrames(map[i].frames);
    }
    shfree(map);
}
