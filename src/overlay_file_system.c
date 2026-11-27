#include "overlay_file_system.h"
#include "utils.h"
#include "stb_ds.h"
#include "log.h"

#include "stdio_compat.h"
#include <stdlib.h>
#include "string_compat.h"
#include <sys/stat.h>
#include <errno.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define overlayMkdir(path) _mkdir(path)
#define overlayRmdir(path) _rmdir(path)
#else
#include <unistd.h>
#include <dirent.h>
#define overlayMkdir(path) mkdir((path), 0777)
#define overlayRmdir(path) rmdir(path)
#endif

#if defined(_MSC_VER) && !defined(S_ISDIR)
#define S_ISDIR(mode) (((mode) & S_IFMT) == S_IFDIR)
#endif

// ===[ Helpers ]===

// Replaces all backslashes (\) with forward slashes (/) in a path string. (dealing with windows paths)
static inline char* normalizePath(const char* path) {
    if (path == nullptr) return nullptr;
    char* normalized = safeStrdup(path);
    for (int i = 0; normalized[i] != '\0'; i++) {
        if (normalized[i] == '\\') {
            normalized[i] = '/';
        }
    }
    return normalized;
}

static bool isAbsolute(const char* path) {
    return path != nullptr && path[0] == '/';
}

// Joins basePath (assumed to end with '/') with a relative path. Absolute inputs pass through as-is.
// Returns a heap-allocated string the caller must free.
static char* joinPath(const char* basePath, const char* normalizedPath) {
    if (isAbsolute(normalizedPath)) {
        // Absolute paths are passed through verbatim.
        return safeStrdup(normalizedPath);
    }
    size_t baseLen = strlen(basePath);
    size_t relLen = strlen(normalizedPath);
    char* full = (char *)safeMalloc(baseLen + relLen + 1);
    memcpy(full, basePath, baseLen);
    memcpy(full + baseLen, normalizedPath, relLen);
    full[baseLen + relLen] = '\0';
    return full;
}

static bool pathExists(const char* fullPath) {
    struct stat st;
    return stat(fullPath, &st) == 0;
}

// File name of a request, i.e. everything after the last slash of either
// flavor. Requests reach the runner both as relative paths ("lang/x.json")
// and as absolute ones built by the game, so both separators are honored.
static const char* pathFileName(const char* path) {
    if (path == nullptr) return nullptr;
    const char* forward = strrchr(path, '/');
    const char* backward = strrchr(path, '\\');
    const char* separator = forward > backward ? forward : backward;
    return separator != nullptr ? separator + 1 : path;
}

// Probes the external roots for one read miss. relPart is the request
// relative to the bundle (no leading slash, no drive), baseName its file
// name; displayPath is the original request for the log line. Each root is
// tried as "<root>/<relPart>" first (sibling-dir layout, e.g. a chapter
// dir holding its own "lang/" subdir) and then as "<root>/<baseName>"
// (flattened requests such as "../mus/x.ogg"). Returns the first existing
// candidate (owned) or NULL. Any existing path (file or directory) counts,
// so directory probes resolve too; a directory candidate handed to a file
// read simply fails its fopen exactly as the bundle miss did.
static char* tryExternalRoots(OverlayFileSystem* ofs, const char* displayPath, const char* relPart, const char* baseName) {
    if (arrlen(ofs->externalRoots) == 0) return nullptr;
    if ((relPart == nullptr || relPart[0] == '\0') && (baseName == nullptr || baseName[0] == '\0')) return nullptr;
    repeat(arrlen(ofs->externalRoots), i) {
        const char* root = ofs->externalRoots[i];
        if (root == nullptr || root[0] == '\0') continue;
        if (relPart != nullptr && relPart[0] != '\0' && strchr(relPart, ':') == nullptr) {
            char candidate[4096];
            snprintf(candidate, sizeof(candidate), "%s/%s", root, relPart);
            if (pathExists(candidate)) {
                logInfo("External root: '%s' is not in the bundle; serving '%s' from '%s'\n",
                    displayPath, candidate, root);
                return safeStrdup(candidate);
            }
        }
        if (baseName != nullptr && baseName[0] != '\0' && (relPart == nullptr || strcmp(baseName, relPart) != 0)) {
            char candidate[4096];
            snprintf(candidate, sizeof(candidate), "%s/%s", root, baseName);
            if (pathExists(candidate)) {
                logInfo("External root: '%s' is not in the bundle; serving '%s' from '%s'\n",
                    displayPath, candidate, root);
                return safeStrdup(candidate);
            }
        }
    }
    return nullptr;
}

// Returns a heap-allocated full path for reads. Absolute inputs pass through
// when they exist on disk, otherwise they fall back to the external roots by
// file name. For relative inputs, savePath wins if the file exists there,
// else bundlePath when it exists there, else the external roots (each tried
// as "<root>/<relative>" then "<root>/<file name>"). With no roots, or
// on a total miss, the bundle path is returned so the caller's existing
// failure fires exactly as before. When useRoots is false the external
// roots are never consulted (read-write opens, which must never resolve
// into a read-only external dir). *outExternal (when non-NULL) reports
// whether the returned path came from an external root.
static char* resolveForReadEx(OverlayFileSystem* ofs, const char* relativePath, bool useRoots, bool* outExternal) {
    if (outExternal != nullptr) *outExternal = false;
    char* normalized = normalizePath(relativePath);
    if (isAbsolute(normalized)) {
        if (pathExists(normalized)) return normalized;
        if (useRoots) {
            const char* stripped = normalized;
            while (*stripped == '/') stripped++;
            char* hit = tryExternalRoots(ofs, relativePath, *stripped != '\0' ? stripped : nullptr, pathFileName(normalized));
            if (hit != nullptr) {
                free(normalized);
                if (outExternal != nullptr) *outExternal = true;
                return hit;
            }
        }
        return normalized;
    }

    // Check if the path is already resolved (callers that pre-resolved via
    // resolvePath, e.g. hash/ffmpeg helpers). A hit is used as-is; a miss
    // still gets the external-root fallback (by the bundle-relative tail,
    // then by file name) so pre-resolved reads resolve like direct ones.
    size_t saveLen = strlen(ofs->savePath);
    size_t bundleLen = strlen(ofs->bundlePath);
    const char* alreadyRel = nullptr;
    if (strncmp(normalized, ofs->savePath, saveLen) == 0) alreadyRel = normalized + saveLen;
    else if (strncmp(normalized, ofs->bundlePath, bundleLen) == 0) alreadyRel = normalized + bundleLen;
    if (alreadyRel != nullptr) {
        if (pathExists(normalized)) return normalized;
        if (useRoots) {
            char* hit = tryExternalRoots(ofs, relativePath, alreadyRel, pathFileName(normalized));
            if (hit != nullptr) {
                free(normalized);
                if (outExternal != nullptr) *outExternal = true;
                return hit;
            }
        }
        return normalized;
    }

    char* saveFull = joinPath(ofs->savePath, normalized);
    if (pathExists(saveFull)) {
        free(normalized);
        return saveFull;
    }
    free(saveFull);
    char* bundleFull = joinPath(ofs->bundlePath, normalized);
    if (pathExists(bundleFull)) {
        free(normalized);
        return bundleFull;
    }
    if (useRoots) {
        char* hit = tryExternalRoots(ofs, relativePath, normalized, pathFileName(normalized));
        if (hit != nullptr) {
            free(normalized);
            free(bundleFull);
            if (outExternal != nullptr) *outExternal = true;
            return hit;
        }
    }
    free(normalized);
    return bundleFull;
}

static char* resolveForRead(OverlayFileSystem* ofs, const char* relativePath) {
    return resolveForReadEx(ofs, relativePath, true, nullptr);
}

// Returns a heap-allocated full path for writes. Absolute inputs pass through as-is.
// For relative inputs, it will always be the save path.
static char* resolveForWrite(OverlayFileSystem* ofs, const char* relativePath) {
    char* normalized = normalizePath(relativePath);
    if (isAbsolute(normalized)) return normalized;

    // Check if the path is already resolved
    if (strncmp(normalized, ofs->savePath, strlen(ofs->savePath)) == 0) return normalized;
    if (strncmp(normalized, ofs->bundlePath, strlen(ofs->bundlePath)) == 0) return normalized;

    char* full = joinPath(ofs->savePath, normalized);
    free(normalized);
    return full;
}

// mkdir -p for the parent directory of fullPath. Used so writes to nested save paths work without the caller having to pre-create the directory tree.
static void ensureParentDir(const char* fullPath) {
    char buf[1024];
    size_t len = strlen(fullPath);
    if (len >= sizeof(buf)) return;
    memcpy(buf, fullPath, len + 1);
    char* lastSlash = strrchr(buf, '/');
    if (lastSlash == nullptr || lastSlash == buf) return;
    *lastSlash = '\0';
    // Walk forward, creating each component.
    for (size_t i = 1; len > i; i++) {
        if (buf[i] == '/') {
            buf[i] = '\0';
            overlayMkdir(buf);
            buf[i] = '/';
        }
    }
    overlayMkdir(buf);
}

// ===[ Vtable Implementations ]===

// Resolves a path in the "working_directory" convention (That is, it uses the bundle folder when resolving)
static char* overlayResolvePath(FileSystem* fs, const char* relativePath) {
    OverlayFileSystem* ofs = (OverlayFileSystem*) fs;
    char* normalized = normalizePath(relativePath);
    if (isAbsolute(normalized)) return normalized;

    // Check if the path is already resolved
    if (strncmp(normalized, ofs->savePath, strlen(ofs->savePath)) == 0) return normalized;
    if (strncmp(normalized, ofs->bundlePath, strlen(ofs->bundlePath)) == 0) return normalized;

    char* full = joinPath(ofs->bundlePath, normalized);
    // Bundle miss: probe the external roots (same fallback as resolveForRead),
    // so video_open and other resolvePath callers can serve vendored files.
    // Total miss still returns the bundle path so the caller fails as before.
    if (!pathExists(full)) {
        char* hit = tryExternalRoots(ofs, relativePath, normalized, pathFileName(normalized));
        if (hit != nullptr) {
            free(full);
            free(normalized);
            return hit;
        }
    }
    free(normalized);
    return full;
}

static bool overlayFileExists(FileSystem* fs, const char* relativePath) {
    char* fullPath = resolveForRead((OverlayFileSystem*) fs, relativePath);
    bool exists = pathExists(fullPath);
    free(fullPath);
    return exists;
}

static char* overlayReadFileText(FileSystem* fs, const char* relativePath) {
    char* fullPath = resolveForRead((OverlayFileSystem*) fs, relativePath);
    FILE* f = fopen(fullPath, "rb");
    free(fullPath);
    if (f == nullptr) return nullptr;

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    char* content = (char *)safeMalloc((size_t) size + 1);
    size_t bytesRead = fread(content, 1, (size_t) size, f);
    content[bytesRead] = '\0';
    fclose(f);
    return content;
}

static bool overlayWriteFileText(FileSystem* fs, const char* relativePath, const char* contents) {
    char* fullPath = resolveForWrite((OverlayFileSystem*) fs, relativePath);
    ensureParentDir(fullPath);
    FILE* f = fopen(fullPath, "wb");
    free(fullPath);
    if (f == nullptr) return false;

    size_t len = strlen(contents);
    size_t written = fwrite(contents, 1, len, f);
    fclose(f);
    return written == len;
}

static bool overlayDeleteFile(FileSystem* fs, const char* relativePath) {
    char* fullPath = resolveForWrite((OverlayFileSystem*) fs, relativePath);
    int result = remove(fullPath);
    free(fullPath);
    return result == 0;
}

static bool overlayRenameFile(FileSystem* fs, const char* oldRelativePath, const char* newRelativePath) {
    char* oldFullPath = resolveForWrite((OverlayFileSystem*) fs, oldRelativePath);
    char* newFullPath = resolveForWrite((OverlayFileSystem*) fs, newRelativePath);
    int result = rename(oldFullPath, newFullPath);
    free(oldFullPath);
    free(newFullPath);
    return result == 0;
}

static bool overlayReadFileBinary(FileSystem* fs, const char* relativePath, uint8_t** outData, int32_t* outSize) {
    char* fullPath = resolveForRead((OverlayFileSystem*) fs, relativePath);
    FILE* f = fopen(fullPath, "rb");
    free(fullPath);
    if (f == nullptr) return false;

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    uint8_t* data = (uint8_t *)safeMalloc((size_t) size);
    size_t bytesRead = fread(data, 1, (size_t) size, f);
    fclose(f);

    *outData = data;
    *outSize = (int32_t) bytesRead;
    return true;
}

static bool overlayWriteFileBinary(FileSystem* fs, const char* relativePath, const uint8_t* data, int32_t size) {
    char* fullPath = resolveForWrite((OverlayFileSystem*) fs, relativePath);
    ensureParentDir(fullPath);
    FILE* f = fopen(fullPath, "wb");
    free(fullPath);
    if (f == nullptr) return false;

    size_t written = fwrite(data, 1, (size_t) size, f);
    fclose(f);
    return written == (size_t) size;
}

// ===[ Streaming Binary I/O ]===
// Handle wraps the FILE* plus the resolved on-disk path

typedef struct {
    FILE* fp;
    char* fullPath; // already-resolved absolute path used at open time
    bool readOnlyExternal; // true when fullPath was served from an external root: the handle stays read-only so game writes can never reach outside the save area
} OverlayBinaryHandle;

static OverlayBinaryHandle* overlayBinaryHandleNew(FILE* fp, char* fullPathTaken) {
    OverlayBinaryHandle* h = (OverlayBinaryHandle *)safeMalloc(sizeof(OverlayBinaryHandle));
    h->fp = fp;
    h->fullPath = fullPathTaken; // takes ownership
    h->readOnlyExternal = false;
    return h;
}

static void* overlayBinaryOpen(FileSystem* fs, const char* relativePath, int32_t mode) {
    OverlayFileSystem* ofs = (OverlayFileSystem*) fs;
    if (mode == GML_FILE_BIN_READ) {
        bool fromExternal = false;
        char* path = resolveForReadEx(ofs, relativePath, true, &fromExternal);
        FILE* f = fopen(path, "rb");
        if (f == nullptr) { free(path); return nullptr; }
        OverlayBinaryHandle* h = overlayBinaryHandleNew(f, path);
        h->readOnlyExternal = fromExternal;
        return h;
    }
    if (mode == GML_FILE_BIN_WRITE) {
        char* path = resolveForWrite(ofs, relativePath);
        ensureParentDir(path);
        FILE* f = fopen(path, "wb");
        if (f == nullptr) { free(path); return nullptr; }
        return overlayBinaryHandleNew(f, path);
    }
    // GML_FILE_BIN_READWRITE: preserve existing contents. External roots are
    // deliberately NOT consulted: a read-write open must resolve inside the
    // save area (creating the file there when missing) and must never hand
    // the game a writable handle into a read-only external directory.
    char* readPath = resolveForReadEx(ofs, relativePath, false, nullptr);
    FILE* f = fopen(readPath, "r+b");
    if (f != nullptr) return overlayBinaryHandleNew(f, readPath);
    free(readPath);
    char* writePath = resolveForWrite(ofs, relativePath);
    ensureParentDir(writePath);
    f = fopen(writePath, "w+b");
    if (f == nullptr) { free(writePath); return nullptr; }
    return overlayBinaryHandleNew(f, writePath);
}

static void overlayBinaryClose(MAYBE_UNUSED FileSystem* fs, void* handle) {
    if (handle == nullptr) return;
    OverlayBinaryHandle* h = (OverlayBinaryHandle*) handle;
    if (h->fp != nullptr) fclose(h->fp);
    free(h->fullPath);
    free(h);
}

static int32_t overlayBinaryRead(MAYBE_UNUSED FileSystem* fs, void* handle, void* dst, int32_t n) {
    if (handle == nullptr || 0 >= n) return 0;
    return (int32_t) fread(dst, 1, (size_t) n, ((OverlayBinaryHandle*) handle)->fp);
}

static int32_t overlayBinaryWrite(MAYBE_UNUSED FileSystem* fs, void* handle, const void* src, int32_t n) {
    if (handle == nullptr || 0 >= n) return 0;
    OverlayBinaryHandle* h = (OverlayBinaryHandle*) handle;
    // External-root reads are read-only: drop the write so game output can
    // never land outside the save area (the handle was opened "rb", so the
    // C library would refuse it anyway; this just makes the refusal clean).
    if (h->readOnlyExternal) return 0;
    return (int32_t) fwrite(src, 1, (size_t) n, h->fp);
}

static int32_t overlayBinaryTell(MAYBE_UNUSED FileSystem* fs, void* handle) {
    if (handle == nullptr) return 0;
    return (int32_t) ftell(((OverlayBinaryHandle*) handle)->fp);
}

static bool overlayBinarySeek(MAYBE_UNUSED FileSystem* fs, void* handle, int32_t pos) {
    if (handle == nullptr) return false;
    return fseek(((OverlayBinaryHandle*) handle)->fp, pos, SEEK_SET) == 0;
}

static int32_t overlayBinarySize(MAYBE_UNUSED FileSystem* fs, void* handle) {
    if (handle == nullptr) return 0;
    FILE* f = ((OverlayBinaryHandle*) handle)->fp;
    long saved = ftell(f);
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, saved, SEEK_SET);
    return (int32_t) size;
}

static void overlayBinaryRewrite(MAYBE_UNUSED FileSystem* fs, void* handle) {
    if (handle == nullptr) return;
    OverlayBinaryHandle* h = (OverlayBinaryHandle*) handle;
    // Never truncate an external-root file: rewind instead, keeping the
    // handle readable at position 0.
    if (h->readOnlyExternal) {
        if (h->fp != nullptr) fseek(h->fp, 0, SEEK_SET);
        return;
    }
    if (h->fp != nullptr) fclose(h->fp);
    // "wb+" truncates the existing file (or creates it if it vanished since open) and gives back read+write
    h->fp = fopen(h->fullPath, "wb+");
}

static bool overlayDirectoryExists(FileSystem* fs, const char* relativePath) {
    char* fullPath = resolveForRead((OverlayFileSystem*) fs, relativePath);
    struct stat st;
    bool exists = (stat(fullPath, &st) == 0 && S_ISDIR(st.st_mode));
    free(fullPath);
    return exists;
}

static bool overlayCreateDirectory(FileSystem* fs, const char* relativePath) {
    char* fullPath = resolveForWrite((OverlayFileSystem*) fs, relativePath);
    int result = overlayMkdir(fullPath);
    free(fullPath);
    return result == 0;
}

static bool overlayDeleteDirectory(FileSystem* fs, const char* relativePath) {
    char* fullPath = resolveForWrite((OverlayFileSystem*) fs, relativePath);
    int result = overlayRmdir(fullPath);
    free(fullPath);
    return result == 0;
}

// ===[ Directory Enumeration ]===

// Appends an entry, deduping by name.
static void dirListPush(FileSystemDirEntry** list, const char* name, bool isDirectory) {
    repeat(arrlen(*list), i) {
        if (strcmp((*list)[i].name, name) == 0) return;
    }
    FileSystemDirEntry entry = {0};
    entry.name = safeStrdup(name);
    entry.isDirectory = isDirectory;
    arrput(*list, entry);
}

// Enumerates a single on-disk directory, appending its entries to the list. Missing directories are silently skipped.
static void listSingleDir(FileSystemDirEntry** list, const char* fullDir) {
#ifdef _WIN32
    // FindFirstFileA wants a "<dir>/*" search pattern.
    size_t dirLen = strlen(fullDir);
    char* search = (char *)safeMalloc(dirLen + 3);
    memcpy(search, fullDir, dirLen);
    search[dirLen] = '/';
    search[dirLen + 1] = '*';
    search[dirLen + 2] = '\0';
    WIN32_FIND_DATAA findData;
    HANDLE h = FindFirstFileA(search, &findData);
    free(search);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const char* name = findData.cFileName;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        bool isDir = (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        dirListPush(list, name, isDir);
    } while (FindNextFileA(h, &findData));
    FindClose(h);
#else
    DIR* dir = opendir(fullDir);
    if (dir == nullptr) return;
    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        // d_type may be DT_UNKNOWN on some filesystems, so stat to be sure.
        bool isDir = false;
        size_t dirLen = strlen(fullDir);
        size_t nameLen = strlen(ent->d_name);
        char* full = (char *)safeMalloc(dirLen + nameLen + 2);
        memcpy(full, fullDir, dirLen);
        full[dirLen] = '/';
        memcpy(full + dirLen + 1, ent->d_name, nameLen + 1);
        struct stat st;
        if (stat(full, &st) == 0) isDir = S_ISDIR(st.st_mode);
        free(full);
        dirListPush(list, ent->d_name, isDir);
    }
    closedir(dir);
#endif
}

static FileSystemDirEntry* overlayListDirectory(FileSystem* fs, const char* relativeDirPath) {
    OverlayFileSystem* ofs = (OverlayFileSystem*) fs;
    char* normalized = normalizePath(relativeDirPath);
    FileSystemDirEntry* list = nullptr;
    if (isAbsolute(normalized)) {
        listSingleDir(&list, normalized);
    } else {
        // Save area first so it wins on dedupe, matching the read overlay (save shadows bundle).
        char* saveFull = joinPath(ofs->savePath, normalized);
        listSingleDir(&list, saveFull);
        free(saveFull);
        char* bundleFull = joinPath(ofs->bundlePath, normalized);
        listSingleDir(&list, bundleFull);
        free(bundleFull);
    }
    free(normalized);
    return list;
}

// ===[ Vtable ]===

static FileSystemVtable overlayFileSystemVtable;

// ===[ Lifecycle ]===

// Returns a heap-allocated copy of `path` guaranteed to end with '/'. Empty input becomes "./".
static char* withTrailingSlash(const char* path) {
    if (path == nullptr || path[0] == '\0') return safeStrdup("./");
    size_t len = strlen(path);
    char last = path[len - 1];
    if (last == '/' || last == '\\') {
        char* out = safeStrdup(path);
        if (last == '\\') out[len - 1] = '/';
        return out;
    }
    char* out = (char *)safeMalloc(len + 2);
    memcpy(out, path, len);
    out[len] = '/';
    out[len + 1] = '\0';
    return out;
}

OverlayFileSystem* OverlayFileSystem_create(const char* bundlePath, const char* savePath) {
    OverlayFileSystem* fs = (OverlayFileSystem *)safeCalloc(1, sizeof(OverlayFileSystem));
    fs->base.vtable = &overlayFileSystemVtable;
    overlayFileSystemVtable.resolvePath = overlayResolvePath;
    overlayFileSystemVtable.fileExists = overlayFileExists;
    overlayFileSystemVtable.readFileText = overlayReadFileText;
    overlayFileSystemVtable.writeFileText = overlayWriteFileText;
    overlayFileSystemVtable.deleteFile = overlayDeleteFile;
    overlayFileSystemVtable.renameFile = overlayRenameFile;
    overlayFileSystemVtable.readFileBinary = overlayReadFileBinary;
    overlayFileSystemVtable.writeFileBinary = overlayWriteFileBinary;
    overlayFileSystemVtable.binaryOpen = overlayBinaryOpen;
    overlayFileSystemVtable.binaryClose = overlayBinaryClose;
    overlayFileSystemVtable.binaryRead = overlayBinaryRead;
    overlayFileSystemVtable.binaryWrite = overlayBinaryWrite;
    overlayFileSystemVtable.binaryTell = overlayBinaryTell;
    overlayFileSystemVtable.binarySeek = overlayBinarySeek;
    overlayFileSystemVtable.binarySize = overlayBinarySize;
    overlayFileSystemVtable.binaryRewrite = overlayBinaryRewrite;
    overlayFileSystemVtable.directoryExists = overlayDirectoryExists;
    overlayFileSystemVtable.createDirectory = overlayCreateDirectory;
    overlayFileSystemVtable.deleteDirectory = overlayDeleteDirectory;
    overlayFileSystemVtable.listDirectory = overlayListDirectory;
    fs->bundlePath = withTrailingSlash(bundlePath);
    fs->savePath = withTrailingSlash(savePath);
    return fs;
}

void OverlayFileSystem_setExternalRoots(OverlayFileSystem* fs, char** paths) {
    if (fs == nullptr) return;
    repeat(arrlen(fs->externalRoots), i) {
        free(fs->externalRoots[i]);
    }
    arrfree(fs->externalRoots);
    fs->externalRoots = nullptr;
    repeat(arrlen(paths), i) {
        if (paths[i] == nullptr || paths[i][0] == '\0') continue;
        arrput(fs->externalRoots, safeStrdup(paths[i]));
    }
    if (arrlen(fs->externalRoots) > 0) {
        logInfo("External roots: %d external search dir(s):", (int) arrlen(fs->externalRoots));
        repeat(arrlen(fs->externalRoots), i) {
            logInfo(" '%s'", fs->externalRoots[i]);
        }
        logInfo("\n");
    }
}

void OverlayFileSystem_destroy(OverlayFileSystem* fs) {
    if (fs == nullptr) return;
    repeat(arrlen(fs->externalRoots), i) {
        free(fs->externalRoots[i]);
    }
    arrfree(fs->externalRoots);
    free(fs->bundlePath);
    free(fs->savePath);
    free(fs);
}
