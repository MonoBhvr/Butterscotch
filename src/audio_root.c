#include "audio_root.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "log.h"
#include "stb_ds.h"
#include "utils.h"

bool AudioRoot_fileExists(const char* path) {
    if (path == nullptr || path[0] == '\0') return false;
    struct stat st;
    return stat(path, &st) == 0;
}

// Directory probe (MSVC spells the mode test _S_IFDIR, POSIX S_ISDIR).
static bool pathIsDirectory(const char* path) {
    struct stat st;
    if (path == nullptr || path[0] == '\0' || stat(path, &st) != 0) return false;
#if defined(S_ISDIR)
    return S_ISDIR(st.st_mode) != 0;
#else
    return (st.st_mode & _S_IFDIR) != 0;
#endif
}

// File name of a request, i.e. everything after the last slash of either
// flavor. Requests reach the runner both as relative paths ("../mus/x.ogg")
// and as absolute ones built by the game, so both separators must be honored.
static const char* pathFileName(const char* path) {
    if (path == nullptr) return nullptr;
    const char* forward = strrchr(path, '/');
    const char* backward = strrchr(path, '\\');
    const char* separator = forward > backward ? forward : backward;
    return separator != nullptr ? separator + 1 : path;
}

char** AudioRoot_dupPaths(char** paths) {
    char** result = nullptr;
    repeat(arrlen(paths), i) {
        if (paths[i] == nullptr || paths[i][0] == '\0') continue;
        arrput(result, safeStrdup(paths[i]));
    }
    return result;
}

void AudioRoot_freePaths(char** paths) {
    repeat(arrlen(paths), i) {
        free(paths[i]);
    }
    arrfree(paths);
}

char* AudioRoot_resolveFile(char** roots, const char* requested, char* resolved) {
    // No roots configured: keep the file system's answer (and its failure).
    if (arrlen(roots) == 0) return resolved;

    // The game's own resolution always wins when the file is really there.
    if (AudioRoot_fileExists(resolved)) return resolved;

    const char* fileName = pathFileName(requested != nullptr && requested[0] != '\0' ? requested : resolved);
    if (fileName != nullptr && fileName[0] != '\0') {
        repeat(arrlen(roots), i) {
            char candidate[4096];
            snprintf(candidate, sizeof(candidate), "%s/%s", roots[i], fileName);
            if (!AudioRoot_fileExists(candidate)) continue;

            logInfo("Audio root: '%s' is not in the bundle; serving '%s' from '%s'\n",
                requested != nullptr ? requested : fileName, candidate, roots[i]);
            free(resolved);
            return safeStrdup(candidate);
        }
    }

    // Nothing provides the file: hand the primary path back unchanged so the
    // caller reports the miss exactly as it did before roots existed.
    if (resolved != nullptr) return resolved;
    return requested != nullptr ? safeStrdup(requested) : nullptr;
}

void AudioSystem_setExternalRoots(AudioSystem* audio, char** paths) {
    if (audio == nullptr) return;

    AudioRoot_freePaths(audio->externalRoots);
    audio->externalRoots = AudioRoot_dupPaths(paths);

    if (arrlen(audio->externalRoots) > 0) {
        logInfo("Audio roots: %d external search dir(s):", (int) arrlen(audio->externalRoots));
        repeat(arrlen(audio->externalRoots), i) {
            logInfo(" '%s'", audio->externalRoots[i]);
            if (!pathIsDirectory(audio->externalRoots[i])) {
                logWarn("Audio root: '%s' is not an existing directory\n", audio->externalRoots[i]);
            }
        }
        logInfo("\n");
    }
}
