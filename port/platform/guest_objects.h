#pragma once

#include <cstdint>

#include "host_file.h"

// Kernel object and handle tables shared by the thread and file import batches.
//
// The Windows runtime keeps one std::unordered_map of handles to shared
// KernelObject instances (runtime/native/kernel.cpp). The NRO links without
// libstdc++, so the port uses fixed pools instead. The guest-visible contract is
// unchanged: handles are allocated from the same monotonic space, a duplicated
// handle aliases the same object, Ob* calls address thread objects through their
// guest memory, and the last NtClose destroys the object.
//
// The tables are protected by one lock. Batch C's KernelGuard calls it, and the
// file imports take it only to publish or look up an object; host file I/O is
// serialised by the object's own mutex, never by this lock.

namespace DarkRecomp::Platform {

struct HostMutex;
struct HostCondVar;

enum class ObjectType : uint32_t { None, Event, Semaphore, Thread, File };

// Same pseudo-handle as Windows: the calling thread, never in the table.
constexpr uint32_t kCurrentThreadHandle = 0xFFFFFFFEu;

struct KernelObject {
    bool used = false;
    ObjectType type = ObjectType::None;
    uint32_t guestAddress = 0; // thread object address; 0 for the other types
    uint32_t references = 0;
    bool referenced = false;
    bool manualReset = true;
    uint32_t state = 0; // event signal / semaphore count / thread exited
    uint32_t limit = 0;
    bool listener = false; // XamNotifyCreateListener: an event that queues notifications
    void* thread = nullptr; // GuestThread*, owned by the thread batch
    HostMutex* mutex = nullptr;
    HostCondVar* condition = nullptr;

    // File objects (ObjectType::File). `mutex` serialises host I/O and protects
    // every field below it.
    HostFile* file = nullptr;
    HostDirectory* directory = nullptr; // live enumeration, NULL before the first query
    uint32_t fileAttributes = 0;
    uint32_t fileOpenOptions = 0;
    uint32_t grantedAccess = 0;
    uint64_t filePosition = 0; // shared by duplicated handles, like Windows
    uint64_t fileIndex = 0;    // FileInternalInformation
    bool writable = false;
    bool unbuffered = false;
    bool isDirectory = false;
    bool deleteOnClose = false;
    bool deleteAllowed = false;
    bool dirStreamOpen = false;
    uint32_t directoryIndex = 0; // entries delivered since the last restart
    // True once the current search has delivered or matched an entry. Windows
    // reports a fresh search that matched nothing as STATUS_NO_SUCH_FILE, and
    // only switches to STATUS_NO_MORE_FILES afterwards.
    bool directoryMatched = false;
    // The pattern captured on the first query of a search. Later queries must
    // continue that search, not switch to the pattern they pass.
    bool searchPatternSet = false;
    char searchPattern[256] = {};
    char path[512] = {};

    // A directory entry that did not fit in the guest buffer. The 64-byte
    // header is kept in guest byte order so the retry is a plain memcpy.
    bool pendingDirectoryEntry = false;
    uint32_t pendingNameBytes = 0;
    uint8_t pendingHeader[64] = {};
    char pendingName[256] = {};
};

// Host resources detached from a closed file object, so fclose/remove happen
// after the shared tables are unlocked.
struct DetachedFileObject {
    HostFile* file = nullptr;
    HostDirectory* directory = nullptr;
    bool deleteFile = false;
    bool directoryEntry = false;
    char path[512] = {};
};

void lockGuestObjects();
void unlockGuestObjects();

// All allocate/publish/release calls expect the caller to hold the lock.
KernelObject* allocateGuestObject(ObjectType type);
void releaseGuestObject(KernelObject* object);
uint32_t publishGuestHandle(KernelObject* object);
bool releaseGuestHandle(uint32_t handle);
bool guestHandleStillReferenced(const KernelObject* object);

// Plain handle lookup. guestObjectForHandle (thread batch) adds the
// kCurrentThreadHandle pseudo-handle on top of this.
KernelObject* findGuestHandleObject(uint32_t handle);
KernelObject* guestObjectForHandle(uint32_t handle);
// Writes a one-line description of the object a handle names (`none` if the
// handle is unknown). Used by the stall diagnostics to name the object a
// blocked thread is parked on, since a signal that never arrives usually means
// the object was never created or has the wrong type. Returns the number of
// characters written (excluding the terminator).
uint32_t guestDescribeHandle(uint32_t handle, char* buffer, uint32_t size);
KernelObject* guestFindObjectByGuestAddress(uint32_t address);
void guestAddObjectReference(KernelObject* object);

// File close path: detaches the host resources and frees the slot under the
// lock, then the caller runs closeDetachedFileObject outside of it.
bool detachGuestFileObject(KernelObject* object, DetachedFileObject* detached);
void closeDetachedFileObject(const DetachedFileObject& detached);

// Event signalling used by the overlapped-completion helper. Both look the
// handle up in the shared table; guestHandleIsEvent is true only for
// ObjectType::Event objects (semaphores, files, threads and listeners are not
// events). signalGuestEvent sets the event signalled and wakes the waiters,
// exactly like NtSetEvent, and returns false when the handle is not an event.
bool guestHandleIsEvent(uint32_t handle);
bool signalGuestEvent(uint32_t handle);

} // namespace DarkRecomp::Platform
