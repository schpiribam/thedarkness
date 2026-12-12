// Fixed kernel object/handle tables shared by the import batches.
//
// Mirrors the object table in runtime/native/kernel.cpp (std::unordered_map of
// handle -> shared KernelObject) without libstdc++. The semantics the guest can
// observe are the same:
//
//   * handle values start at 0x40000000 and only increase;
//   * NtDuplicateObject publishes another handle to the same object;
//   * the object survives until the last handle is closed;
//   * thread objects stay observable through their guest memory after close.
//
// This file must stay free of libnx and of windows.h.

#include "guest_objects.h"

#include "host_runtime.h"

#include <atomic>
#include <cstring>

namespace DarkRecomp::Platform {
namespace {

// The title keeps far fewer objects alive than this; a fixed pool is what keeps
// the NRO free of operator new. Event/semaphore/thread objects create a host
// mutex and condition variable (512 of each exist).
constexpr int kMaxObjects = 256;
constexpr int kMaxHandles = 512;

KernelObject gObjects[kMaxObjects];
struct HandleEntry {
    bool used = false;
    uint32_t value = 0;
    KernelObject* object = nullptr;
};
HandleEntry gHandles[kMaxHandles];
uint32_t gNextHandle = 0x40000000;

std::atomic_flag gObjectFlag = ATOMIC_FLAG_INIT;

// A recycled slot keeps its host mutex and condition variable: the pools behind
// hostMutexCreate/hostCondVarCreate are fixed-size, so creating a new pair for
// every NtCreateFile would run out after a few hundred opens. The pair stays
// valid for the lifetime of the slot, which also means a thread that raced with
// a close never touches a destroyed primitive.
void resetObjectFields(KernelObject& object) {
    HostMutex* mutex = object.mutex;
    HostCondVar* condition = object.condition;
    object = KernelObject{};
    object.mutex = mutex;
    object.condition = condition;
}

} // namespace

void lockGuestObjects() {
    while (gObjectFlag.test_and_set(std::memory_order_acquire))
        asm volatile("yield" ::: "memory");
}

void unlockGuestObjects() {
    gObjectFlag.clear(std::memory_order_release);
}

KernelObject* allocateGuestObject(ObjectType type) {
    for (KernelObject& object : gObjects) {
        if (object.used)
            continue;
        resetObjectFields(object);
        if (!object.mutex)
            object.mutex = hostMutexCreate();
        if (!object.condition)
            object.condition = hostCondVarCreate();
        if (!object.mutex || !object.condition)
            return nullptr;
        object.used = true;
        object.type = type;
        return &object;
    }
    return nullptr;
}

void releaseGuestObject(KernelObject* object) {
    if (!object || object->type == ObjectType::Thread)
        return; // a thread object stays observable through its guest memory
    if (object->file)
        hostFileClose(object->file);
    if (object->directory)
        hostDirectoryClose(object->directory);
    resetObjectFields(*object);
}

uint32_t publishGuestHandle(KernelObject* object) {
    for (HandleEntry& entry : gHandles) {
        if (entry.used)
            continue;
        entry.used = true;
        entry.value = gNextHandle++;
        entry.object = object;
        return entry.value;
    }
    return 0;
}

bool releaseGuestHandle(uint32_t handle) {
    for (HandleEntry& entry : gHandles) {
        if (!entry.used || entry.value != handle)
            continue;
        entry.used = false;
        entry.object = nullptr;
        return true;
    }
    return false;
}

bool guestHandleStillReferenced(const KernelObject* object) {
    for (const HandleEntry& entry : gHandles) {
        if (entry.used && entry.object == object)
            return true;
    }
    return false;
}

KernelObject* findGuestHandleObject(uint32_t handle) {
    for (const HandleEntry& entry : gHandles) {
        if (entry.used && entry.value == handle)
            return entry.object;
    }
    return nullptr;
}

KernelObject* guestFindObjectByGuestAddress(uint32_t address) {
    if (!address)
        return nullptr;
    for (KernelObject& object : gObjects) {
        if (object.used && object.referenced && object.guestAddress == address)
            return &object;
    }
    return nullptr;
}

void guestAddObjectReference(KernelObject* object) {
    object->referenced = true;
    ++object->references;
}

bool detachGuestFileObject(KernelObject* object, DetachedFileObject* detached) {
    if (!object || object->type != ObjectType::File)
        return false;
    detached->file = object->file;
    detached->directory = object->directory;
    detached->deleteFile = object->deleteOnClose && !object->isDirectory;
    detached->directoryEntry = object->isDirectory;
    std::memcpy(detached->path, object->path, sizeof(detached->path));
    object->file = nullptr;
    object->directory = nullptr;
    object->deleteOnClose = false;
    const bool hadResources = detached->file || detached->directory || detached->deleteFile;
    resetObjectFields(*object);
    return hadResources;
}

void closeDetachedFileObject(const DetachedFileObject& detached) {
    if (detached.directory)
        hostDirectoryClose(detached.directory);
    if (detached.file)
        hostFileClose(detached.file);
    // Windows deletes on close only after the handle's last reference is gone;
    // the caller reaches here exactly then.
    if (detached.deleteFile)
        hostFileDelete(detached.path);
}

} // namespace DarkRecomp::Platform
