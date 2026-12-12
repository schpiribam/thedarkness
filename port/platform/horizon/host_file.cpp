// newlib implementation of port/platform/host_file.h.
//
// The file imports resolve guest NT paths to absolute SD paths and then need
// the same primitives ntdll provides on Windows: create/open with a
// disposition, positioned read/write, truncate, flush, delete and directory
// enumeration. This file supplies them with newlib on top of the sdmc devoptab.
//
// Fixed pools, not new/delete: the NRO links with -nostdlib++, so operator new
// is unavailable. libc's own FILE/DIR allocations come from the newlib heap
// that heap_split.cpp reserves.

#include "../host_file.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace DarkRecomp::Platform {
namespace {

constexpr int kFileSlots = 128;
constexpr int kDirectorySlots = 24;
constexpr uint32_t kMaxPath = 512;

// NTSTATUS values host_file reports to the import layer.
constexpr uint32_t kStatusUnsuccessful = 0xC0000001u;
constexpr uint32_t kStatusInvalidParameter = 0xC000000Du;
constexpr uint32_t kStatusNoMemory = 0xC0000017u;
constexpr uint32_t kStatusEndOfFile = 0xC0000011u;
constexpr uint32_t kStatusObjectNameNotFound = 0xC0000034u;
constexpr uint32_t kStatusObjectNameCollision = 0xC0000035u;
constexpr uint32_t kStatusObjectPathNotFound = 0xC000003Au;
constexpr uint32_t kStatusNotADirectory = 0xC0000103u;
constexpr uint32_t kStatusFileIsADirectory = 0xC00000BAu;
constexpr uint32_t kStatusDiskFull = 0xC000007Fu;

// FILE_ATTRIBUTE_DIRECTORY / FILE_ATTRIBUTE_ARCHIVE.
constexpr uint32_t kAttributeDirectory = 0x10;
constexpr uint32_t kAttributeArchive = 0x20;

// FILETIME counts 100 ns intervals from 1601-01-01.
constexpr uint64_t kFileTimeEpochOffsetSeconds = 11644473600ull;
constexpr uint64_t kFileTimeTicksPerSecond = 10000000ull;

struct FileSlot {
    bool used = false;
    bool directory = false;
    FILE* fp = nullptr;
};

struct DirectorySlot {
    bool used = false;
    DIR* dir = nullptr;
    char path[kMaxPath] = {};
};

FileSlot gFileSlots[kFileSlots];
DirectorySlot gDirectorySlots[kDirectorySlots];
std::atomic_flag gPoolFlag = ATOMIC_FLAG_INIT;

void lockPool() {
    while (gPoolFlag.test_and_set(std::memory_order_acquire))
        asm volatile("yield" ::: "memory");
}

void unlockPool() {
    gPoolFlag.clear(std::memory_order_release);
}

uint64_t fileTimeFromUnix(int64_t seconds) {
    if (seconds <= 0)
        return 0;
    return (uint64_t(seconds) + kFileTimeEpochOffsetSeconds) * kFileTimeTicksPerSecond;
}

FileSlot* claimFileSlot() {
    lockPool();
    for (FileSlot& slot : gFileSlots) {
        if (slot.used)
            continue;
        slot.used = true;
        slot.directory = false;
        slot.fp = nullptr;
        unlockPool();
        return &slot;
    }
    unlockPool();
    return nullptr;
}

void releaseFileSlot(FileSlot* slot) {
    lockPool();
    slot->used = false;
    slot->fp = nullptr;
    slot->directory = false;
    unlockPool();
}

DirectorySlot* claimDirectorySlot() {
    lockPool();
    for (DirectorySlot& slot : gDirectorySlots) {
        if (slot.used)
            continue;
        slot.used = true;
        slot.dir = nullptr;
        slot.path[0] = 0;
        unlockPool();
        return &slot;
    }
    unlockPool();
    return nullptr;
}

void releaseDirectorySlot(DirectorySlot* slot) {
    lockPool();
    slot->used = false;
    slot->dir = nullptr;
    unlockPool();
}

bool parentDirectoryExists(const char* path) {
    char parent[kMaxPath];
    const size_t length = std::strlen(path);
    if (length >= sizeof(parent))
        return false;
    std::memcpy(parent, path, length + 1);
    char* slash = std::strrchr(parent, '/');
    if (!slash)
        return true; // a bare name is relative to the current directory
    if (slash == parent + 5 && parent[4] == ':')
        slash[1] = 0; // keep "sdmc:/"
    else
        *slash = 0;

    struct stat info {};
    if (stat(parent, &info) == 0)
        return S_ISDIR(info.st_mode);
    return false;
}

bool ensureOneDirectory(const char* path) {
    if (mkdir(path, 0777) == 0)
        return true;
    if (errno == EEXIST)
        return true;
    struct stat info {};
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

// One mkdir, no parents: NtCreateFile with FILE_DIRECTORY_FILE fails with
// STATUS_OBJECT_PATH_NOT_FOUND when the parent is missing, and the port keeps
// that so a guest that asks for a nested directory cannot silently succeed.
bool createSingleDirectory(const char* path) {
    if (mkdir(path, 0777) == 0)
        return true;
    struct stat info {};
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

} // namespace

bool hostFileParentExists(const char* path) {
    return path && path[0] && std::strlen(path) < kMaxPath && parentDirectoryExists(path);
}

bool hostFileCreateDirectory(const char* path) {
    if (!path || !path[0] || std::strlen(path) >= kMaxPath)
        return false;

    char buffer[kMaxPath];
    std::strcpy(buffer, path);
    const size_t length = std::strlen(buffer);
    if (length && buffer[length - 1] == '/')
        buffer[length - 1] = 0;

    // Create each component in order. "sdmc:" and similar device prefixes are
    // not creatable, and ensureOneDirectory treats an existing prefix as fine.
    for (char* cursor = buffer + 1; *cursor; ++cursor) {
        if (*cursor != '/')
            continue;
        *cursor = 0;
        ensureOneDirectory(buffer);
        *cursor = '/';
    }
    return ensureOneDirectory(buffer);
}

bool hostFileQuery(const char* path, HostFileInfo* info) {
    *info = HostFileInfo{};
    if (!path)
        return false;

    struct stat status {};
    if (stat(path, &status) != 0)
        return errno == ENOENT || errno == ENOTDIR || errno == ENODEV;

    info->exists = true;
    info->directory = S_ISDIR(status.st_mode);
    info->size = uint64_t(status.st_size);
    info->attributes = info->directory ? kAttributeDirectory : kAttributeArchive;
    const uint64_t stamp = fileTimeFromUnix(int64_t(status.st_mtime));
    info->creationTime = stamp;
    info->lastAccessTime = stamp;
    info->lastWriteTime = stamp;
    info->changeTime = stamp;
    return true;
}

HostFile* hostFileOpen(const char* path, uint32_t disposition, bool write,
                       bool requireDirectory, bool forbidDirectory, uint32_t* status,
                       uint32_t* information) {
    *status = 0;
    *information = 0;
    if (!path || disposition > 5) {
        *status = kStatusInvalidParameter;
        return nullptr;
    }

    HostFileInfo existing{};
    if (!hostFileQuery(path, &existing)) {
        *status = kStatusObjectPathNotFound;
        return nullptr;
    }

    if (existing.directory && forbidDirectory) {
        *status = kStatusFileIsADirectory;
        return nullptr;
    }
    // FILE_DIRECTORY_FILE on a path that exists as a file is a not-a-directory.
    // An absent path falls through to the directory block below, which returns
    // a not-found for FILE_OPEN and creates the directory for the create
    // dispositions, exactly like ntdll.
    if (!existing.directory && requireDirectory && existing.exists) {
        *status = kStatusNotADirectory;
        return nullptr;
    }

    // Directories never have a host stream of their own; the enumeration opens
    // one on demand. CREATE on an existing directory is a name collision, and
    // OPEN/OVERWRITE of a missing one is a name-not-found.
    if (existing.directory || requireDirectory) {
        const bool create = !existing.directory;
        if (!create && disposition == 2) {
            *status = kStatusObjectNameCollision;
            return nullptr;
        }
        if (create && disposition == 1) {
            *status = kStatusObjectNameNotFound;
            return nullptr;
        }
        if (create && disposition == 4) {
            *status = parentDirectoryExists(path) ? kStatusObjectNameNotFound
                                                  : kStatusObjectPathNotFound;
            return nullptr;
        }
        if (create && !createSingleDirectory(path)) {
            *status = parentDirectoryExists(path) ? kStatusUnsuccessful
                                                  : kStatusObjectPathNotFound;
            return nullptr;
        }
        FileSlot* slot = claimFileSlot();
        if (!slot) {
            *status = kStatusNoMemory;
            return nullptr;
        }
        slot->directory = true;
        *information = create ? 2u : disposition == 0 ? 0u : 1u;
        return reinterpret_cast<HostFile*>(slot);
    }

    if (disposition == 2 && existing.exists) {
        *status = kStatusObjectNameCollision;
        return nullptr;
    }
    if ((disposition == 1 || disposition == 4) && !existing.exists) {
        *status = parentDirectoryExists(path) ? kStatusObjectNameNotFound
                                              : kStatusObjectPathNotFound;
        return nullptr;
    }
    if (disposition == 2 || disposition == 3 || disposition == 5) {
        if (!existing.exists && !parentDirectoryExists(path)) {
            *status = kStatusObjectPathNotFound;
            return nullptr;
        }
    }

    const bool truncate = (!existing.exists) || disposition == 0 || disposition == 4 ||
                          disposition == 5;
    const char* mode = nullptr;
    if (truncate)
        mode = "w+b";
    else
        mode = write ? "r+b" : "rb";

    FILE* fp = std::fopen(path, mode);
    if (!fp) {
        *status = errno == EACCES || errno == EROFS ? 0xC00000A2u : kStatusUnsuccessful;
        return nullptr;
    }

    FileSlot* slot = claimFileSlot();
    if (!slot) {
        std::fclose(fp);
        *status = kStatusNoMemory;
        return nullptr;
    }
    slot->fp = fp;

    switch (disposition) {
        case 0: *information = existing.exists ? 0u : 2u; break;
        case 1: *information = 1u; break;
        case 2: *information = 2u; break;
        case 3: *information = existing.exists ? 1u : 2u; break;
        case 4: *information = 3u; break;
        default: *information = existing.exists ? 3u : 2u; break;
    }
    return reinterpret_cast<HostFile*>(slot);
}

uint32_t hostFileRead(HostFile* file, uint64_t offset, void* buffer, uint32_t bytes,
                      uint32_t* transferred) {
    auto* slot = reinterpret_cast<FileSlot*>(file);
    *transferred = 0;
    if (!slot || !slot->fp || slot->directory)
        return kStatusInvalidParameter;
    if (!bytes)
        return 0;

    if (offset > uint64_t(INT64_MAX) || std::fseek(slot->fp, long(offset), SEEK_SET) != 0)
        return kStatusInvalidParameter;

    const size_t read = std::fread(buffer, 1, bytes, slot->fp);
    *transferred = uint32_t(read);
    if (read == bytes)
        return 0;
    if (std::ferror(slot->fp)) {
        std::clearerr(slot->fp);
        return kStatusUnsuccessful;
    }
    // A short read is end of file. Starting at or beyond EOF yields no bytes at
    // all, which Windows reports as STATUS_END_OF_FILE.
    return read ? 0 : kStatusEndOfFile;
}

uint32_t hostFileWrite(HostFile* file, uint64_t offset, const void* buffer, uint32_t bytes,
                       uint32_t* transferred) {
    auto* slot = reinterpret_cast<FileSlot*>(file);
    *transferred = 0;
    if (!slot || !slot->fp || slot->directory)
        return kStatusInvalidParameter;
    if (!bytes)
        return 0;

    if (offset > uint64_t(INT64_MAX) || std::fseek(slot->fp, long(offset), SEEK_SET) != 0)
        return kStatusInvalidParameter;

    const size_t written = std::fwrite(buffer, 1, bytes, slot->fp);
    *transferred = uint32_t(written);
    // Windows makes a successful write visible to other handles without an
    // explicit flush; newlib buffers it, so flush here.
    std::fflush(slot->fp);
    if (written == bytes)
        return 0;
    if (errno == ENOSPC)
        return kStatusDiskFull;
    return kStatusUnsuccessful;
}

uint32_t hostFileSetEnd(HostFile* file, uint64_t size) {
    auto* slot = reinterpret_cast<FileSlot*>(file);
    if (!slot || !slot->fp || slot->directory)
        return kStatusInvalidParameter;
    if (size > uint64_t(INT64_MAX))
        return kStatusInvalidParameter;

    std::fflush(slot->fp);
    if (ftruncate(fileno(slot->fp), off_t(size)) != 0)
        return errno == ENOSPC ? kStatusDiskFull : kStatusUnsuccessful;
    return 0;
}

uint32_t hostFileFlush(HostFile* file) {
    auto* slot = reinterpret_cast<FileSlot*>(file);
    if (!slot || !slot->fp || slot->directory)
        return kStatusInvalidParameter;
    if (std::fflush(slot->fp) != 0)
        return kStatusUnsuccessful;
    fsync(fileno(slot->fp));
    return 0;
}

void hostFileClose(HostFile* file) {
    auto* slot = reinterpret_cast<FileSlot*>(file);
    if (!slot)
        return;
    if (slot->fp)
        std::fclose(slot->fp);
    releaseFileSlot(slot);
}

bool hostFileDelete(const char* path) {
    if (!path)
        return false;
    HostFileInfo info{};
    if (!hostFileQuery(path, &info))
        return false;
    if (!info.exists)
        return true;
    if (info.directory)
        return false;
    return std::remove(path) == 0;
}

HostDirectory* hostDirectoryOpen(const char* path, uint32_t* status) {
    *status = 0;
    HostFileInfo info{};
    if (!hostFileQuery(path, &info)) {
        *status = kStatusObjectPathNotFound;
        return nullptr;
    }
    if (!info.exists) {
        *status = kStatusObjectNameNotFound;
        return nullptr;
    }
    if (!info.directory) {
        *status = kStatusNotADirectory;
        return nullptr;
    }

    DIR* dir = opendir(path);
    if (!dir) {
        *status = errno == ENOENT ? kStatusObjectNameNotFound : kStatusUnsuccessful;
        return nullptr;
    }
    DirectorySlot* slot = claimDirectorySlot();
    if (!slot) {
        closedir(dir);
        *status = kStatusNoMemory;
        return nullptr;
    }
    slot->dir = dir;
    std::strncpy(slot->path, path, kMaxPath - 1);
    slot->path[kMaxPath - 1] = 0;
    return reinterpret_cast<HostDirectory*>(slot);
}

int hostDirectoryNext(HostDirectory* directory, HostFileInfo* info, char* name,
                      uint32_t capacity, uint32_t* nameBytes) {
    auto* slot = reinterpret_cast<DirectorySlot*>(directory);
    *nameBytes = 0;
    if (!slot || !slot->dir)
        return -1;

    for (;;) {
        errno = 0;
        struct dirent* entry = readdir(slot->dir);
        if (!entry)
            return errno ? -1 : 0;
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)
            continue;

        const size_t length = std::strlen(entry->d_name);
        if (length + 1 > capacity)
            return -1;

        char child[kMaxPath];
        const int used = std::snprintf(child, sizeof(child), "%s/%s", slot->path, entry->d_name);
        if (used < 0 || size_t(used) >= sizeof(child))
            return -1;

        HostFileInfo childInfo{};
        if (!hostFileQuery(child, &childInfo) || !childInfo.exists) {
            childInfo = HostFileInfo{};
            childInfo.exists = true;
            childInfo.directory = entry->d_type == DT_DIR;
            childInfo.attributes = childInfo.directory ? kAttributeDirectory : kAttributeArchive;
        }

        std::memcpy(name, entry->d_name, length);
        name[length] = 0;
        *nameBytes = uint32_t(length);
        *info = childInfo;
        return 1;
    }
}

void hostDirectoryClose(HostDirectory* directory) {
    auto* slot = reinterpret_cast<DirectorySlot*>(directory);
    if (!slot)
        return;
    if (slot->dir)
        closedir(slot->dir);
    releaseDirectorySlot(slot);
}

} // namespace DarkRecomp::Platform
