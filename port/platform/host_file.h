#pragma once

#include <cstdint>

// Host file services for the Xbox file imports.
//
// The Windows runtime forwards NtCreateFile & co. to ntdll against a host path.
// Horizon has no NT object manager, so this interface is the equivalent layer:
// it opens, reads, writes and enumerates on the SD card through newlib and
// reports the same NTSTATUS values the guest expects. The pool is fixed-size
// because the NRO does not link libstdc++ (no operator new).
//
// Paths are always absolute host paths with '/' separators ("sdmc:/...").
// Implemented by port/platform/horizon/host_file.cpp; port/platform/*.cpp sees
// only these opaque handles.

namespace DarkRecomp::Platform {

struct HostFile;
struct HostDirectory;

struct HostFileInfo {
    bool exists = false;
    bool directory = false;
    uint64_t size = 0;
    uint32_t attributes = 0; // FILE_ATTRIBUTE_* as the guest sees them
    uint64_t creationTime = 0;
    uint64_t lastAccessTime = 0;
    uint64_t lastWriteTime = 0;
    uint64_t changeTime = 0;
};

// Creates a directory (parents are created when missing) and leaves an existing
// one alone. Returns true when the directory exists afterwards.
bool hostFileCreateDirectory(const char* path);

// Attributes, times and size of `path`. A missing path reports exists=false and
// a zeroed structure; the return value distinguishes "missing" (true) from a
// hard host failure (false).
bool hostFileQuery(const char* path, HostFileInfo* info);

// Whether the directory portion of `path` exists on the host. NT reports a
// missing final component as STATUS_OBJECT_NAME_NOT_FOUND when its parent is
// present and STATUS_OBJECT_PATH_NOT_FOUND when an intermediate component is
// missing; callers use this to pick the matching status.
bool hostFileParentExists(const char* path);

// NtCreateFile dispositions: 0 SUPERSEDE, 1 OPEN, 2 CREATE, 3 OPEN_IF,
// 4 OVERWRITE, 5 OVERWRITE_IF. `write` selects a writable host stream.
// `requireDirectory` is FILE_DIRECTORY_FILE, `forbidDirectory` is
// FILE_NON_DIRECTORY_FILE. On success `information` receives the
// FILE_*_INFORMATION value Windows reports for the disposition.
//
// Returns nullptr and a status on failure:
//   0xC0000034 object name not found      0xC0000035 object name collision
//   0xC000003A object path not found      0xC0000103 not a directory
//   0xC00000BA file is a directory        0xC00000A2 write protected
HostFile* hostFileOpen(const char* path, uint32_t disposition, bool write,
                       bool requireDirectory, bool forbidDirectory, uint32_t* status,
                       uint32_t* information);

// Offset-addressed I/O; the caller owns the current position. A read that
// starts at end of file returns 0xC0000011 with zero bytes transferred.
uint32_t hostFileRead(HostFile* file, uint64_t offset, void* buffer, uint32_t bytes,
                      uint32_t* transferred);
uint32_t hostFileWrite(HostFile* file, uint64_t offset, const void* buffer, uint32_t bytes,
                       uint32_t* transferred);
uint32_t hostFileSetEnd(HostFile* file, uint64_t size);
uint32_t hostFileFlush(HostFile* file);
void hostFileClose(HostFile* file);

// Deletes a file. A directory, a missing path or a host failure returns false.
bool hostFileDelete(const char* path);

// Directory enumeration. The cursor lives in the returned handle; the caller
// restarts by closing and reopening it. Host "." and ".." entries are skipped;
// the file imports synthesise those themselves, exactly like Windows.
HostDirectory* hostDirectoryOpen(const char* path, uint32_t* status);
// 1 = entry produced, 0 = end of directory, -1 = host read error.
int hostDirectoryNext(HostDirectory* directory, HostFileInfo* info, char* name,
                      uint32_t capacity, uint32_t* nameBytes);
void hostDirectoryClose(HostDirectory* directory);

} // namespace DarkRecomp::Platform
