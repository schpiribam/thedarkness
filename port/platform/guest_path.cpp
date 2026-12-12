// Host mount table for guest paths.
//
// Mirrors the pieces of runtime/native/storage.cpp the file imports rely on:
// reserved aliases (game/dvd/d/cache), the Content mount table, and the
// writable cache directory beside the game data. Fixed size, no libstdc++.
//
// This file must stay free of libnx and of windows.h.

#include "guest_path.h"

#include "host_file.h"

#include <atomic>
#include <cstdio>
#include <cstring>

namespace DarkRecomp::Platform {
namespace {

constexpr int kMaxMounts = 16;
constexpr uint32_t kMaxPath = 448;
constexpr uint32_t kMaxAlias = 32;

struct MountEntry {
    bool used = false;
    char alias[kMaxAlias] = {};
    char path[kMaxPath] = {};
    bool writable = false;
};

MountEntry gMounts[kMaxMounts];
char gGameDirectory[kMaxPath] = {};
std::atomic_flag gPathFlag = ATOMIC_FLAG_INIT;

void lockPaths() {
    while (gPathFlag.test_and_set(std::memory_order_acquire))
        asm volatile("yield" ::: "memory");
}

void unlockPaths() {
    gPathFlag.clear(std::memory_order_release);
}

void copyPath(char* out, uint32_t capacity, const char* text) {
    if (!capacity)
        return;
    std::strncpy(out, text, capacity - 1);
    out[capacity - 1] = 0;
}

char lowerAscii(char c) {
    return c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : c;
}

bool aliasEquals(const char* left, const char* right) {
    while (*left && *right) {
        if (lowerAscii(*left) != lowerAscii(*right))
            return false;
        ++left;
        ++right;
    }
    return *left == 0 && *right == 0;
}

// Host paths are stored with '/' separators. Guest backslashes never reach
// here; this only fixes a caller that used the Windows form.
void normalizeHostPath(char* path) {
    for (char* cursor = path; *cursor; ++cursor) {
        if (*cursor == '\\')
            *cursor = '/';
    }
    size_t length = std::strlen(path);
    while (length > 1 && path[length - 1] == '/')
        path[--length] = 0;
}

MountEntry* findMountLocked(const char* alias) {
    for (MountEntry& entry : gMounts) {
        if (entry.used && aliasEquals(entry.alias, alias))
            return &entry;
    }
    return nullptr;
}

} // namespace

void setGuestGamePath(const char* xexPath) {
    if (!xexPath || !xexPath[0])
        return;

    char normalized[kMaxPath];
    copyPath(normalized, sizeof(normalized), xexPath);
    normalizeHostPath(normalized);

    char* slash = std::strrchr(normalized, '/');
    if (!slash) {
        copyPath(gGameDirectory, sizeof(gGameDirectory), ".");
        return;
    }
    // Keep "sdmc:/" intact when the dump sits in the card root.
    if (slash == normalized + 5 && normalized[4] == ':')
        slash[1] = 0;
    else
        *slash = 0;
    copyPath(gGameDirectory, sizeof(gGameDirectory), normalized);
}

bool guestGameDirectory(char* out, uint32_t capacity) {
    if (!capacity)
        return false;
    lockPaths();
    const bool present = gGameDirectory[0] != 0;
    if (present)
        copyPath(out, capacity, gGameDirectory);
    unlockPaths();
    return present;
}

bool guestRegisterMount(const char* alias, const char* hostPath, bool writable) {
    if (!alias || !alias[0] || std::strlen(alias) >= kMaxAlias || !hostPath || !hostPath[0])
        return false;

    char normalized[kMaxPath];
    copyPath(normalized, sizeof(normalized), hostPath);
    normalizeHostPath(normalized);

    bool registered = false;
    lockPaths();
    MountEntry* entry = findMountLocked(alias);
    if (!entry) {
        for (MountEntry& candidate : gMounts) {
            if (!candidate.used) {
                candidate.used = true;
                copyPath(candidate.alias, sizeof(candidate.alias), alias);
                entry = &candidate;
                break;
            }
        }
    }
    if (entry) {
        copyPath(entry->path, sizeof(entry->path), normalized);
        entry->writable = writable;
        registered = true;
    }
    unlockPaths();

    if (registered && writable)
        hostFileCreateDirectory(normalized);
    return registered;
}

bool guestUnregisterMount(const char* alias) {
    if (!alias)
        return false;
    bool removed = false;
    lockPaths();
    MountEntry* entry = findMountLocked(alias);
    if (entry) {
        *entry = MountEntry{};
        removed = true;
    }
    unlockPaths();
    return removed;
}

bool guestLookupMount(const char* alias, char* out, uint32_t capacity, bool* writable) {
    if (!alias || !capacity)
        return false;
    bool found = false;
    lockPaths();
    MountEntry* entry = findMountLocked(alias);
    if (entry) {
        copyPath(out, capacity, entry->path);
        if (writable)
            *writable = entry->writable;
        found = true;
    }
    unlockPaths();
    return found;
}

bool guestCacheDirectory(char* out, uint32_t capacity) {
    char game[kMaxPath];
    if (!guestGameDirectory(game, sizeof(game)))
        return false;
    const int written = std::snprintf(out, capacity, "%s/cache", game);
    if (written <= 0 || uint32_t(written) >= capacity)
        return false;
    hostFileCreateDirectory(out);
    return true;
}

bool guestUserDirectory(char* out, uint32_t capacity) {
    char game[kMaxPath];
    if (!guestGameDirectory(game, sizeof(game)))
        return false;
    const int written = std::snprintf(out, capacity, "%s/saves", game);
    if (written <= 0 || uint32_t(written) >= capacity)
        return false;
    hostFileCreateDirectory(out);
    return true;
}

} // namespace DarkRecomp::Platform
