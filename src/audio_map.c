#include "audio_map.h"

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

bool AudioMap_loadFile(AudioMapEntry** table, const char* path) {
    if (table == nullptr || path == nullptr) return false;

    size_t len = 0;
    char* content = readWholeFile(path, &len);
    if (content == nullptr) {
        logError("Audio map: cannot read file '%s'\n", path);
        return false;
    }

    // Tolerate a UTF-8 BOM so maps saved by any editor load identically.
    const char* text = content;
    if (len >= 3 && (unsigned char) text[0] == 0xEF && (unsigned char) text[1] == 0xBB && (unsigned char) text[2] == 0xBF) {
        text += 3;
    }

    JsonValue* json = JsonReader_parse(text);
    if (json == nullptr || !JsonReader_isObject(json)) {
        logError("Audio map: file '%s' is not a JSON object\n", path);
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
            logError("Audio map: entry '%s' in '%s' must map to a sound file path string\n", key, path);
            ok = false;
            break;
        }
        const char* soundPath = JsonReader_getString(valJson);
        if (soundPath[0] == '\0') {
            logError("Audio map: entry '%s' in '%s' has an empty sound path\n", key, path);
            ok = false;
            break;
        }
        // Later files override earlier ones: replace the stored path in place.
        ptrdiff_t idx = shgeti(*table, key);
        if (idx >= 0) {
            free((*table)[idx].value);
            (*table)[idx].value = safeStrdup(soundPath);
        } else {
            shput(*table, safeStrdup(key), safeStrdup(soundPath));
        }
        applied++;
    }
    JsonReader_free(json);
    free(content);

    if (!ok) return false;
    logInfo("Audio map: %d entries from '%s'\n", applied, path);
    return true;
}

// Finds a game sound by name. Returns its index, or -1 when absent.
static int32_t findSoundIndex(DataWin* dataWin, const char* name) {
    repeat(dataWin->sond.count, i) {
        Sound* sound = &dataWin->sond.sounds[i];
        if (!sound->present || sound->name == nullptr) continue;
        if (strcmp(sound->name, name) == 0) return (int32_t) i;
    }
    return -1;
}

static uint16_t readU16LE(const uint8_t* p) {
    return (uint16_t) ((uint16_t) p[0] | ((uint16_t) p[1] << 8));
}

static uint32_t readU32LE(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

// Describes staged sound bytes into desc (descCap bytes): accepts a WAV
// (RIFF..WAVE with a parseable fmt chunk) or an Ogg Vorbis stream (OggS
// magic), the two memory-decodable containers the audio backends own.
// Returns false when the bytes are neither.
static bool describeSoundBytes(const uint8_t* blob, size_t blobLen, char* desc, size_t descCap) {
    if (blob == nullptr || blobLen < 12 || desc == nullptr || descCap == 0) return false;
    if (memcmp(blob, "RIFF", 4) == 0 && memcmp(blob + 8, "WAVE", 4) == 0) {
        // Scan top-level chunks for "fmt " ( PCM format tag, channels,
        // sample rate, bits per sample).
        size_t pos = 12;
        while (pos + 8 <= blobLen) {
            uint32_t chunkLen = readU32LE(blob + pos + 4);
            if (memcmp(blob + pos, "fmt ", 4) == 0) {
                if (chunkLen < 16 || pos + 8 + chunkLen > blobLen) return false;
                uint16_t channels = readU16LE(blob + pos + 8 + 2);
                uint32_t rate = readU32LE(blob + pos + 8 + 4);
                uint16_t bits = readU16LE(blob + pos + 8 + 14);
                if (channels == 0 || rate == 0 || (bits != 8 && bits != 16 && bits != 24 && bits != 32)) return false;
                snprintf(desc, descCap, "WAV %uch %uHz %ubit", channels, rate, bits);
                return true;
            }
            // Chunk payloads are word-aligned; a trailing pad byte follows
            // odd lengths. Guard against a corrupt length looping forever.
            size_t step = (size_t) 8 + (size_t) chunkLen + (chunkLen & 1u);
            if (step == 0 || pos + step <= pos || pos + step > blobLen) {
                // The fmt chunk may sit past a corrupt sibling; only the
                // tail past pos is suspect, so stop rather than accept blind.
                return false;
            }
            pos += step;
        }
        return false;
    }
    if (memcmp(blob, "OggS", 4) == 0) {
        snprintf(desc, descCap, "Ogg Vorbis");
        return true;
    }
    return false;
}

// Stages one mod-supplied sound file as a new in-memory audio entry and
// returns its index in *entryIndexOut (with a short format description in
// descOut). Returns false (after logging) when the file cannot be read,
// holds no decodable sound, or the audio table is full.
static bool stageSoundBytes(DataWin* dataWin, const char* soundName, const char* soundPath,
    uint32_t* entryIndexOut, char* descOut, size_t descCap) {
    size_t blobLen = 0;
    char* blob = readWholeFile(soundPath, &blobLen);
    if (blob == nullptr) {
        logError("Audio map: cannot read sound file '%s' for sound '%s'\n", soundPath, soundName);
        return false;
    }
    char desc[64] = {0};
    if (blobLen == 0 || !describeSoundBytes((const uint8_t*) blob, blobLen, desc, sizeof(desc))) {
        logError("Audio map: sound file '%s' for sound '%s' is not a readable sound\n", soundPath, soundName);
        free(blob);
        return false;
    }
    if (dataWin->audo.count >= 0xFFFFFFFEu) {
        logError("Audio map: audio table is full, cannot stage sound '%s'\n", soundName);
        free(blob);
        return false;
    }

    // Append an audio entry holding the mod-supplied bytes, leaving the
    // game's own entries (possibly shared with other sounds) untouched.
    // The lazy loader returns early for entries that already hold data,
    // so what is staged here is exactly what every backend decodes.
    uint32_t newEntryIndex = dataWin->audo.count;
    dataWin->audo.count++;
    dataWin->audo.entries = (AudioEntry*) safeRealloc(dataWin->audo.entries,
        (size_t) dataWin->audo.count * sizeof(AudioEntry));
    AudioEntry* entry = &dataWin->audo.entries[newEntryIndex];
    memset(entry, 0, sizeof(AudioEntry));
    entry->present = true;
    entry->dataOffset = 0; // in-memory entry: no file offset backing it
    entry->dataSize = (uint32_t) blobLen;
    entry->data = (uint8_t*) blob;

    if (entryIndexOut != nullptr) *entryIndexOut = newEntryIndex;
    if (descOut != nullptr && descCap > 0) snprintf(descOut, descCap, "%s", desc);
    return true;
}

bool AudioMap_apply(DataWin* dataWin, AudioMapEntry* map) {
    if (dataWin == nullptr || map == nullptr) return true;

    logInfo("Audio map: applying %d entries to %u game sounds\n",
        (int) shlen(map), dataWin->sond.count);

    int redirected = 0;
    int added = 0;
    repeat(shlen(map), e) {
        const char* soundName = map[e].key;
        const char* soundPath = map[e].value;
        int32_t soundIndex = findSoundIndex(dataWin, soundName);
        if (soundIndex >= 0) {
            Sound* sound = &dataWin->sond.sounds[soundIndex];

            uint32_t newEntryIndex = 0;
            char desc[64] = {0};
            if (!stageSoundBytes(dataWin, soundName, soundPath, &newEntryIndex, desc, sizeof(desc))) return false;

            // Repoint the sound at the staged entry through the default group on
            // the embedded-memory path, which every audio backend already owns.
            // The game's type/file strings are left alone; they only feed the
            // external-file path this flag now bypasses.
            sound->audioGroup = 0;
            sound->audioFile = (int32_t) newEntryIndex;
            sound->flags |= AUDIO_ENTRY_FLAG_IS_EMBEDDED;

            logInfo("Audio map: sound '%s' now uses '%s' (%u bytes, %s, entry %u)\n",
                soundName, soundPath, dataWin->audo.entries[newEntryIndex].dataSize, desc, newEntryIndex);
            redirected++;
            continue;
        }

        // The booted game has no such sound: append a new SOND slot so the
        // name resolves (by index and by asset name) exactly as if the game
        // had shipped it. This is sound: every SOND consumer indexes
        // dataWin->sond.sounds dynamically against sond.count (audio
        // backends, asset lookup, debug print), and slots at or above
        // parsedCount own their name (freed by DataWin_free, mirroring
        // runtime SPRT slots). Map-file order decides the new indices, so a
        // map listing added sounds in modded-data.win order reproduces the
        // modded indices on a vanilla boot.
        if (dataWin->sond.count >= 0xFFFFFFFEu) {
            logError("Audio map: sound table is full, cannot add sound '%s'\n", soundName);
            return false;
        }
        uint32_t newEntryIndex = 0;
        char desc[64] = {0};
        if (!stageSoundBytes(dataWin, soundName, soundPath, &newEntryIndex, desc, sizeof(desc))) return false;

        uint32_t newSoundIndex = dataWin->sond.count;
        dataWin->sond.count++;
        dataWin->sond.sounds = (Sound*) safeRealloc(dataWin->sond.sounds,
            (size_t) dataWin->sond.count * sizeof(Sound));
        Sound* sound = &dataWin->sond.sounds[newSoundIndex];
        memset(sound, 0, sizeof(Sound));
        sound->present = true;
        sound->name = safeStrdup(soundName);
        // Mirrors the flags real embedded game sounds carry
        // (REGULAR|EMBEDDED): the embedded-memory path serves the bytes
        // while type/file stay empty (they only feed the external-file path
        // this flag combination bypasses; resolveExternalPath null-checks).
        sound->flags = (uint32_t) AUDIO_ENTRY_FLAG_REGULAR | (uint32_t) AUDIO_ENTRY_FLAG_IS_EMBEDDED;
        sound->volume = 1.0f;
        sound->pitch = 1.0f;
        sound->pan = 0.0f;
        sound->audioGroup = 0;
        sound->audioFile = (int32_t) newEntryIndex;

        logInfo("Audio map: added sound '%s' as index %u using '%s' (%u bytes, %s, entry %u)\n",
            soundName, newSoundIndex, soundPath,
            dataWin->audo.entries[newEntryIndex].dataSize, desc, newEntryIndex);
        added++;
    }

    logInfo("Audio map: redirected %d sound(s), added %d sound(s)\n", redirected, added);
    return true;
}

void AudioMap_free(AudioMapEntry* map) {
    if (map == nullptr) return;
    repeat(shlen(map), i) {
        free(map[i].key);
        free(map[i].value);
    }
    shfree(map);
}
