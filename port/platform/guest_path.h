#pragma once

#include <cstdint>

// Guest path mounts for the file imports.
//
// The Windows runtime resolves guest paths against memory->gameDirectory(),
// memory->userDataPaths() and the Storage mount table
// (runtime/native/storage.cpp), which XamContentCreateEx fills in. The port has
// no Content subsystem yet, so this module owns the same three pieces:
//
//   game, dvd, d, \device\cdrom0   the directory that contains default.xex
//   cache, cache0                  <game>/cache, writable
//   other aliases                  registered by the Content imports, writable
//
// All paths handed out are absolute SD paths with '/' separators.

namespace DarkRecomp::Platform {

// Records the directory that contains the extracted default.xex. `xexPath` is
// the full path used to read the dump.
void setGuestGamePath(const char* xexPath);

// Copies the game directory (no trailing slash). False when it is not set.
bool guestGameDirectory(char* out, uint32_t capacity);

// Alias table shared with the Content batch. `hostPath` must be absolute and
// use '/' separators; the directory is created when it is writable.
bool guestRegisterMount(const char* alias, const char* hostPath, bool writable);
bool guestUnregisterMount(const char* alias);
bool guestLookupMount(const char* alias, char* out, uint32_t capacity, bool* writable);

// Writable per-title storage under the game directory.
bool guestCacheDirectory(char* out, uint32_t capacity);
bool guestUserDirectory(char* out, uint32_t capacity);

} // namespace DarkRecomp::Platform
