#ifndef _BS_AUDIO_ROOT_H_
#define _BS_AUDIO_ROOT_H_

#include "audio_system.h"
#include "common.h"

// Generic external-audio search roots: directories (--audio-root flag, pack
// manifest class "audio-root") that hold audio files the running game expects
// beside its data.win but that the currently loaded bundle copy does not
// provide - most commonly the shared music directory a chapter reaches
// through a relative path, the per-chapter external sound files, and the
// chapter's own audio group data files.
//
// Deliberately generic: no game, platform, chapter, track, directory, or file
// names appear anywhere in this provider. Roots are pure data supplied by the
// caller; every root is an opaque directory and every request is matched by
// its own file name only.
//
// Resolution semantics: a request is first resolved exactly as before (the
// game's own relative resolution through the runner's file system); when that
// resolved file really exists on disk it is used unchanged, so nothing about
// a complete bundle changes. Only when it does not exist are the roots tried
// in order, each as "<root>/<file name of the request>", and the first hit is
// served (logged). No root, no hit, or no roots configured at all leaves the
// original path - and therefore the original failure - untouched.

// Returns an owned copy of paths (NULL entries and empty strings skipped) as a
// stb array, or NULL when nothing usable was passed.
char** AudioRoot_dupPaths(char** paths);

// Frees a roots array returned by AudioRoot_dupPaths (and the strings in it).
void AudioRoot_freePaths(char** paths);

// True when path names an existing file on disk. Used both for the primary
// resolution check and by callers that must probe a group data file.
bool AudioRoot_fileExists(const char* path);

// Resolves one external audio file request to the path to open. Takes
// ownership of resolved (the caller's file-system resolution, may be NULL) and
// returns an owned path: resolved unchanged when it exists, a "<root>/<name>"
// candidate when a root provides the file, otherwise resolved (or an owned
// copy of requested when resolved was NULL) so the caller's existing failure
// log fires exactly as before.
char* AudioRoot_resolveFile(char** roots, const char* requested, char* resolved);

// Installs the roots an audio system resolves external files against (owned by
// the audio system; any previous roots are freed). paths may be NULL/empty to
// clear them, which restores the pre-flag behavior.
void AudioSystem_setExternalRoots(AudioSystem* audio, char** paths);

#endif /* _BS_AUDIO_ROOT_H_ */
