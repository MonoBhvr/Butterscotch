#include "font_map.h"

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

bool FontMap_loadFile(FontMapEntry** table, const char* path) {
    if (table == nullptr || path == nullptr) return false;

    size_t len = 0;
    char* content = readWholeFile(path, &len);
    if (content == nullptr) {
        logError("Font map: cannot read file '%s'\n", path);
        return false;
    }

    // Tolerate a UTF-8 BOM so maps saved by any editor load identically.
    const char* text = content;
    if (len >= 3 && (unsigned char) text[0] == 0xEF && (unsigned char) text[1] == 0xBB && (unsigned char) text[2] == 0xBF) {
        text += 3;
    }

    JsonValue* json = JsonReader_parse(text);
    if (json == nullptr || !JsonReader_isObject(json)) {
        logError("Font map: file '%s' is not a JSON object\n", path);
        JsonReader_free(json);
        free(content);
        return false;
    }

    int count = JsonReader_objectLength(json);
    int applied = 0;
    bool ok = true;
    for (int i = 0; i < count; i++) {
        const char* key = JsonReader_getJsonKeyByIndex(json, i);
        JsonValue* valJson = JsonReader_getJsonValueByIndex(json, i);
        if (key == nullptr || valJson == nullptr) continue;
        if (!JsonReader_isString(valJson) || JsonReader_getString(valJson) == nullptr) {
            logError("Font map: entry '%s' in '%s' must map to an image file path string\n", key, path);
            ok = false;
            break;
        }
        const char* imagePath = JsonReader_getString(valJson);
        if (imagePath[0] == '\0') {
            logError("Font map: entry '%s' in '%s' has an empty image path\n", key, path);
            ok = false;
            break;
        }
        // Later files override earlier ones: replace the stored path in place.
        ptrdiff_t idx = shgeti(*table, key);
        if (idx >= 0) {
            free((*table)[idx].value);
            (*table)[idx].value = safeStrdup(imagePath);
        } else {
            shput(*table, safeStrdup(key), safeStrdup(imagePath));
        }
        applied++;
    }
    JsonReader_free(json);
    free(content);

    if (!ok) return false;
    logInfo("Font map: %d entries from '%s'\n", applied, path);
    return true;
}

// Finds a game font by name. Returns its index, or -1 when absent.
static int32_t findFontIndex(DataWin* dataWin, const char* name) {
    repeat(dataWin->font.count, i) {
        Font* font = &dataWin->font.fonts[i];
        if (!font->present || font->name == nullptr) continue;
        if (strcmp(font->name, name) == 0) return (int32_t) i;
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

static double jsonNumber(JsonValue* value, double fallback) {
    if (value == nullptr || !JsonReader_isNumber(value)) return fallback;
    return JsonReader_getDouble(value);
}

// Converts one metrics-document glyph object into a FontGlyph. Kerning is
// cosmetic: malformed pairs are dropped with a warning, never fatal.
static bool convertGlyph(JsonValue* entry, FontGlyph* out) {
    if (entry == nullptr || !JsonReader_isObject(entry) || out == nullptr) return false;
    double character = jsonNumber(JsonReader_getJsonValueByKey(entry, "character"), -1.0);
    double sourceX = jsonNumber(JsonReader_getJsonValueByKey(entry, "sourceX"), -1.0);
    double sourceY = jsonNumber(JsonReader_getJsonValueByKey(entry, "sourceY"), -1.0);
    double sourceWidth = jsonNumber(JsonReader_getJsonValueByKey(entry, "sourceWidth"), -1.0);
    double sourceHeight = jsonNumber(JsonReader_getJsonValueByKey(entry, "sourceHeight"), -1.0);
    double shift = jsonNumber(JsonReader_getJsonValueByKey(entry, "shift"), 0.0);
    double offset = jsonNumber(JsonReader_getJsonValueByKey(entry, "offset"), 0.0);
    if (character < 0.0 || character > 65535.0 || sourceX < 0.0 || sourceX > 65535.0 || sourceY < 0.0 || sourceY > 65535.0 ||
        sourceWidth < 0.0 || sourceWidth > 65535.0 || sourceHeight < 0.0 || sourceHeight > 65535.0 ||
        shift < -32768.0 || shift > 32767.0 || offset < -32768.0 || offset > 32767.0) {
        return false;
    }
    out->character = (uint16_t) character;
    out->sourceX = (uint16_t) sourceX;
    out->sourceY = (uint16_t) sourceY;
    out->sourceWidth = (uint16_t) sourceWidth;
    out->sourceHeight = (uint16_t) sourceHeight;
    out->shift = (int16_t) shift;
    out->offset = (int16_t) offset;
    out->kerningCount = 0;
    out->kerning = nullptr;
    JsonValue* kerning = JsonReader_getJsonValueByKey(entry, "kerning");
    if (kerning != nullptr && JsonReader_isArray(kerning) && JsonReader_arrayLength(kerning) > 0) {
        int pairs = JsonReader_arrayLength(kerning);
        KerningPair* list = (KerningPair*) safeMalloc((size_t) pairs * sizeof(KerningPair));
        int kept = 0;
        for (int k = 0; k < pairs; k++) {
            JsonValue* pair = JsonReader_getArrayElement(kerning, k);
            if (pair == nullptr || !JsonReader_isObject(pair)) continue;
            double other = jsonNumber(JsonReader_getJsonValueByKey(pair, "character"), -1.0);
            double modifier = jsonNumber(JsonReader_getJsonValueByKey(pair, "shiftModifier"), 0.0);
            if (other < -32768.0 || other > 32767.0 || modifier < -32768.0 || modifier > 32767.0) continue;
            list[kept].character = (int16_t) other;
            list[kept].shiftModifier = (int16_t) modifier;
            kept++;
        }
        if (kept == 0) {
            free(list);
        } else {
            out->kerningCount = (uint16_t) kept;
            out->kerning = list;
        }
    }
    return true;
}

// Optional header scalars from a metrics document. A metrics document is
// authored against one specific font record (one atlas laid out for one set
// of glyph advances), so the record's render scalars travel with the glyph
// table and are adopted together with it.
typedef struct FontMetricsHeader {
    bool hasScaleX;
    bool hasScaleY;
    bool hasEmSize;
    double scaleX;
    double scaleY;
    double emSize;
} FontMetricsHeader;

// Parses a sidecar metrics document into a fresh glyph table. Returns false
// (after logging) when the document is not usable; the caller then keeps the
// embedded glyph table.
static bool parseMetricsFile(const char* path, FontGlyph** outGlyphs, uint32_t* outCount, FontMetricsHeader* outHeader) {
    size_t len = 0;
    char* content = readWholeFile(path, &len);
    if (content == nullptr) return false;
    const char* text = content;
    if (len >= 3 && (unsigned char) text[0] == 0xEF && (unsigned char) text[1] == 0xBB && (unsigned char) text[2] == 0xBF) {
        text += 3;
    }
    JsonValue* json = JsonReader_parse(text);
    bool usable = json != nullptr && JsonReader_isObject(json);
    if (outHeader != nullptr) {
        memset(outHeader, 0, sizeof(*outHeader));
        JsonValue* sx = usable ? JsonReader_getJsonValueByKey(json, "scaleX") : nullptr;
        JsonValue* sy = usable ? JsonReader_getJsonValueByKey(json, "scaleY") : nullptr;
        JsonValue* em = usable ? JsonReader_getJsonValueByKey(json, "emSize") : nullptr;
        if (sx != nullptr && JsonReader_isNumber(sx)) {
            outHeader->hasScaleX = true;
            outHeader->scaleX = JsonReader_getDouble(sx);
        }
        if (sy != nullptr && JsonReader_isNumber(sy)) {
            outHeader->hasScaleY = true;
            outHeader->scaleY = JsonReader_getDouble(sy);
        }
        if (em != nullptr && JsonReader_isNumber(em)) {
            outHeader->hasEmSize = true;
            outHeader->emSize = JsonReader_getDouble(em);
        }
    }
    JsonValue* glyphs = usable ? JsonReader_getJsonValueByKey(json, "glyphs") : nullptr;
    if (glyphs == nullptr || !JsonReader_isArray(glyphs) || JsonReader_arrayLength(glyphs) == 0) usable = false;
    FontGlyph* table = nullptr;
    uint32_t count = 0;
    if (usable) {
        int n = JsonReader_arrayLength(glyphs);
        table = (FontGlyph*) safeMalloc((size_t) n * sizeof(FontGlyph));
        for (int i = 0; i < n; i++) {
            if (!convertGlyph(JsonReader_getArrayElement(glyphs, i), &table[count])) {
                logWarn("Font map: metrics '%s' entry %d is malformed, dropped\n", path, i);
                continue;
            }
            count++;
        }
        if (count == 0) {
            free(table);
            table = nullptr;
            usable = false;
        }
    }
    JsonReader_free(json);
    free(content);
    if (!usable) {
        if (table != nullptr) {
            repeat(count, i) free(table[i].kerning);
            free(table);
        }
        return false;
    }
    *outGlyphs = table;
    *outCount = count;
    return true;
}

// Copies the directory portion of path ("" when there is none) into dir of
// capacity dirCap.
static void splitDirectory(const char* path, char* dir, size_t dirCap) {
    const char* slash = strrchr(path, '/');
    const char* backslash = strrchr(path, '\\');
    const char* sep = slash > backslash ? slash : backslash;
    if (sep == nullptr) {
        dir[0] = '\0';
        return;
    }
    size_t n = (size_t)(sep - path);
    if (n >= dirCap) n = dirCap - 1;
    memcpy(dir, path, n);
    dir[n] = '\0';
}

// Builds a candidate sidecar path into out (outCap bytes). Returns false on truncation.
static bool joinCandidate(char* out, size_t outCap, const char* dir, const char* file) {
    int needed;
    if (dir[0] == '\0') {
        needed = snprintf(out, outCap, "%s", file);
    } else {
        needed = snprintf(out, outCap, "%s/%s", dir, file);
    }
    return needed > 0 && (size_t) needed < outCap;
}

// A metrics sidecar shares its atlas image's location under a derived name,
// so no per-font wiring is needed: the extension-swapped sibling, the
// "<image>.json" sibling, then "<fontname>.json" in the same directory.
static bool discoverMetrics(const char* atlasPath, const char* fontName, FontGlyph** outGlyphs, uint32_t* outCount, FontMetricsHeader* outHeader, char* usedPath, size_t usedCap) {
    char dir[2048];
    splitDirectory(atlasPath, dir, sizeof(dir));
    const char* base = atlasPath + (dir[0] == '\0' ? 0 : strlen(dir) + 1);

    // baseNoExt: image file name without its last extension.
    char baseNoExt[1024];
    const char* dot = strrchr(base, '.');
    size_t baseLen = dot != nullptr && dot != base ? (size_t)(dot - base) : strlen(base);
    if (baseLen >= sizeof(baseNoExt)) baseLen = sizeof(baseNoExt) - 1;
    memcpy(baseNoExt, base, baseLen);
    baseNoExt[baseLen] = '\0';
    // Also accept "<stem>.atlas.png" style pairs by trimming a trailing ".atlas" stem.
    char stem[1024];
    size_t stemLen = strlen(baseNoExt);
    const char* atlasSuffix = ".atlas";
    size_t suffixLen = strlen(atlasSuffix);
    if (stemLen > suffixLen && strcmp(baseNoExt + stemLen - suffixLen, atlasSuffix) == 0) {
        stemLen -= suffixLen;
    }
    memcpy(stem, baseNoExt, stemLen);
    stem[stemLen] = '\0';

    char candidate[4096];
    char file[1100];
    // 1: stem-swapped sibling ("<stem>.json").
    snprintf(file, sizeof(file), "%s.json", stem);
    if (joinCandidate(candidate, sizeof(candidate), dir, file) && parseMetricsFile(candidate, outGlyphs, outCount, outHeader)) {
        snprintf(usedPath, usedCap, "%s", candidate);
        return true;
    }
    // 2: full-stem sibling ("<baseNoExt>.json").
    if (strcmp(stem, baseNoExt) != 0) {
        snprintf(file, sizeof(file), "%s.json", baseNoExt);
        if (joinCandidate(candidate, sizeof(candidate), dir, file) && parseMetricsFile(candidate, outGlyphs, outCount, outHeader)) {
            snprintf(usedPath, usedCap, "%s", candidate);
            return true;
        }
    }
    // 3: raw "<image path>.json" sibling.
    snprintf(file, sizeof(file), "%s.json", base);
    if (joinCandidate(candidate, sizeof(candidate), dir, file) && parseMetricsFile(candidate, outGlyphs, outCount, outHeader)) {
        snprintf(usedPath, usedCap, "%s", candidate);
        return true;
    }
    // 4: "<fontname>.json" next to the image.
    snprintf(file, sizeof(file), "%s.json", fontName);
    if (joinCandidate(candidate, sizeof(candidate), dir, file) && parseMetricsFile(candidate, outGlyphs, outCount, outHeader)) {
        snprintf(usedPath, usedCap, "%s", candidate);
        return true;
    }
    return false;
}

bool FontMap_apply(DataWin* dataWin, FontMapEntry* map) {
    if (dataWin == nullptr || map == nullptr) return true;

    logInfo("Font map: applying %d entries to %u game fonts\n", (int) shlen(map), dataWin->font.count);
    repeat(dataWin->font.count, i) {
        Font* font = &dataWin->font.fonts[i];
        if (!font->present || font->name == nullptr) continue;
        logInfo("Font map: game font [%u] '%s' (%u glyphs)\n", (unsigned int) i, font->name, font->glyphCount);
    }

    int applied = 0;
    repeat(shlen(map), e) {
        const char* fontName = map[e].key;
        const char* atlasPath = map[e].value;
        int32_t fontIndex = findFontIndex(dataWin, fontName);
        if (fontIndex < 0) {
            logWarn("Font map: game has no font '%s', skipping\n", fontName);
            continue;
        }
        Font* font = &dataWin->font.fonts[fontIndex];

        size_t blobLen = 0;
        char* blob = readWholeFile(atlasPath, &blobLen);
        if (blob == nullptr) {
            logError("Font map: cannot read atlas image '%s' for font '%s'\n", atlasPath, fontName);
            return false;
        }
        uint32_t pageW = 0, pageH = 0;
        if (!parsePngSize((const uint8_t*) blob, blobLen, &pageW, &pageH)) {
            logError("Font map: atlas image '%s' for font '%s' is not a readable image\n", atlasPath, fontName);
            free(blob);
            return false;
        }
        if (dataWin->txtr.count >= 32760 || dataWin->tpag.count >= 0xFFFFFFFEu) {
            logError("Font map: asset tables are full, cannot redirect font '%s'\n", fontName);
            free(blob);
            return false;
        }

        FontGlyph* metrics = nullptr;
        uint32_t metricCount = 0;
        char metricsPath[4096] = {0};
        FontMetricsHeader header;
        memset(&header, 0, sizeof(header));
        bool hasMetrics = discoverMetrics(atlasPath, fontName, &metrics, &metricCount, &header, metricsPath, sizeof(metricsPath));

        // Append a texture page holding the mod-supplied image, leaving the
        // embedded page (possibly shared with other fonts) untouched.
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

        font->tpagIndex = (int32_t) newTpagIndex;

        if (hasMetrics) {
            repeat(font->glyphCount, g) free(font->glyphs[g].kerning);
            free(font->glyphs);
            font->glyphs = metrics;
            font->glyphCount = metricCount;
            uint32_t maxHeight = 0;
            repeat(metricCount, g) {
                if (font->glyphs[g].sourceHeight > maxHeight) maxHeight = font->glyphs[g].sourceHeight;
            }
            font->maxGlyphHeight = maxHeight;
            // The metrics document describes this exact atlas, so its header
            // render scalars are adopted with the glyph table. Present but
            // non-finite or absurd values keep the embedded scalars loudly.
            double ax = header.scaleX < 0.0 ? -header.scaleX : header.scaleX;
            double ay = header.scaleY < 0.0 ? -header.scaleY : header.scaleY;
            if (header.hasScaleX) {
                if (header.scaleX == header.scaleX && header.scaleX != 0.0 && ax >= 0.125 && ax <= 8.0) {
                    font->scaleX = (float) header.scaleX;
                } else {
                    logWarn("Font map: metrics '%s' has unusable scaleX, font '%s' keeps embedded %g\n",
                        metricsPath, fontName, (double) font->scaleX);
                }
            }
            if (header.hasScaleY) {
                if (header.scaleY == header.scaleY && header.scaleY != 0.0 && ay >= 0.125 && ay <= 8.0) {
                    font->scaleY = (float) header.scaleY;
                } else {
                    logWarn("Font map: metrics '%s' has unusable scaleY, font '%s' keeps embedded %g\n",
                        metricsPath, fontName, (double) font->scaleY);
                }
            }
            if (header.hasEmSize) {
                if (header.emSize == header.emSize && header.emSize > 0.0 && header.emSize < 4096.0) {
                    font->emSize = (float) header.emSize;
                } else {
                    logWarn("Font map: metrics '%s' has unusable emSize, font '%s' keeps embedded %g\n",
                        metricsPath, fontName, (double) font->emSize);
                }
            }
            Font_buildGlyphLUT(font);
            logInfo("Font map: font '%s' now uses '%s' (%ux%u) with %u glyphs from '%s' (scale %gx%g em %g)\n",
                fontName, atlasPath, pageW, pageH, metricCount, metricsPath,
                (double) font->scaleX, (double) font->scaleY, (double) font->emSize);
        } else {
            logWarn("Font map: no metrics found for '%s'; font '%s' keeps its embedded glyph table\n", atlasPath, fontName);
            logInfo("Font map: font '%s' now uses '%s' (%ux%u) with %u embedded glyphs\n",
                fontName, atlasPath, pageW, pageH, font->glyphCount);
        }
        applied++;
    }

    logInfo("Font map: redirected %d font(s)\n", applied);
    return true;
}

void FontMap_free(FontMapEntry* map) {
    if (map == nullptr) return;
    repeat(shlen(map), i) {
        free(map[i].key);
        free(map[i].value);
    }
    shfree(map);
}
