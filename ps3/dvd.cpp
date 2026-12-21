#include "gamecube_disc.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <aurora/dvd.h>
#include <dolphin/dvd.h>

#include "reference_gx.h"

#include <sys/thread.h>

extern "C" volatile int ps3_opt_longframe; // game_profile.cpp

namespace {
struct OpenFile {
    GameCubeDisc::File range;
    bool busy = false;
    bool inCallback = false;
    bool closing = false;
};

struct ReadRequest {
    DVDFileInfo* info;
    std::shared_ptr<OpenFile> file;
    void* buffer;
    s32 length;
    s32 offset;
    DVDCallback callback;
    s32 priority;
};

constexpr int BackgroundPriority = 1500;
std::mutex discMutex;
std::mutex ioMutex;
std::condition_variable changed;
GameCubeDisc disc;
DVDDiskID discId{};
std::unordered_map<const DVDFileInfo*, std::shared_ptr<OpenFile>> files;
std::deque<ReadRequest> queued;
bool closingDisc = false;
std::jthread worker;

BOOL openEntry(std::uint32_t entry, DVDFileInfo* info) {
    const auto file = disc.fileAt(entry);
    if (closingDisc || !info || !file || files.contains(info)) {
        return FALSE;
    }
    files.emplace(info, std::make_shared<OpenFile>(OpenFile{*file}));
    *info = {};
    info->startAddr = file->offset;
    info->length = file->size;
    return TRUE;
}

bool validRead(const OpenFile& file, void* buffer, s32 length, s32 offset) {
    return buffer && length >= 0 && offset >= 0 && static_cast<u32>(offset) <= file.range.size;
}

s32 transfer(const ReadRequest& request) {
    const auto& range = request.file->range;
    const auto count = std::min<u32>(request.length, range.size - request.offset);
    std::lock_guard lock(ioMutex);
    // Unpacking takes tens of milliseconds and music comes in every 1.6 s: in the time the game leaves over. (Whoever
    // waits for the data leaves its hardware thread.) 1001: the game's threads; higher numbers come later.
    sys_ppu_thread_t self;
    s32 usual = 0;
    sysThreadGetId(&self);
    const bool lowered = sysThreadGetPriority(self, &usual) == 0 && usual < BackgroundPriority &&
                         sysThreadSetPriority(self, BackgroundPriority) == 0;
    static bool told = false;
    if (!told) {
        told = true;
        std::printf("Dusklight PS3: disc reads: thread priority %d -> %d%s\n", static_cast<int>(usual),
                    BackgroundPriority, lowered ? "" : " (not set)");
    }
    const auto began = ps3_perf_now();
    const bool ok = disc.read(range, request.offset, {static_cast<u8*>(request.buffer), count});
    if (lowered) {
        sysThreadSetPriority(self, usual);
    }
    if (ps3_opt_longframe < 100) {
        std::printf("lab: disc read: %u bytes at %u: %.1f ms\n", count, static_cast<unsigned>(request.offset),
                    (ps3_perf_now() - began) / 79800.0);
    }
    // New data at an old address (a scene change reloads models where others were): the GP's texture and display
    // list caches see the write and convert again.
    ps3_gx_mark_written(request.buffer, count);
    return ok ? static_cast<s32>(count) : DVD_RESULT_FATAL_ERROR;
}

void complete(const ReadRequest& request, s32 result) {
    request.info->cb.transferredSize = result >= 0 ? result : 0;
    request.info->cb.state = result >= 0 ? DVD_STATE_END : DVD_STATE_FATAL_ERROR;
    request.file->busy = false;
}

void workerMain(std::stop_token stop) {
    const std::stop_callback wakeOnStop(stop, [] {
        std::lock_guard lock(discMutex);
        changed.notify_all();
    });
    std::unique_lock lock(discMutex);
    while (true) {
        changed.wait(lock, [&] { return stop.stop_requested() || !queued.empty(); });
        if (queued.empty()) {
            return;
        }
        auto request = std::move(queued.front());
        queued.pop_front();
        request.info->cb.state = DVD_STATE_BUSY;
        lock.unlock();
        const auto result = transfer(request);
        lock.lock();
        complete(request, result);

        if (request.callback) {
            request.file->inCallback = true;
            lock.unlock();
            request.callback(result, request.info);
            lock.lock();
            request.file->inCallback = false;
        }
        changed.notify_all();
    }
}
}

bool aurora_dvd_open(const char* path) {
    if (!path) {
        return false;
    }
    GameCubeDisc candidate;
    if (!candidate.open(path)) {
        return false;
    }

    std::scoped_lock lock(discMutex, ioMutex);
    if (closingDisc || !files.empty()) {
        return false;
    }
    static_assert(sizeof(discId) == 32);
    std::memcpy(&discId, candidate.discId().data(), sizeof(discId));
    disc = std::move(candidate);
    return true;
}

void aurora_dvd_close() {
    std::unique_lock lock(discMutex);
    if (closingDisc) {
        return;
    }
    closingDisc = true;
    const bool fromCallback = std::this_thread::get_id() == worker.get_id();
    // A DVD callback can close the disc. In that case its request is already
    // complete and the worker must be free to return from the callback.
    if (fromCallback) {
        for (auto& request : queued) {
            complete(request, DVD_RESULT_FATAL_ERROR);
        }
        queued.clear();
    }
    changed.wait(lock, [&] {
        return std::ranges::none_of(files, [&](const auto& entry) {
            return entry.second->busy || (entry.second->inCallback && !fromCallback);
        });
    });
    std::lock_guard ioLock(ioMutex);
    files.clear();
    disc = {};
    discId = {};
    closingDisc = false;
}

s32 aurora_dvd_base_entry_count() {
    std::lock_guard lock(discMutex);
    return static_cast<s32>(disc.entryCount());
}

void DVDInit() {}

BOOL DVDCheckDisk() {
    std::lock_guard lock(discMutex);
    return disc.entryCount() != 0;
}

DVDDiskID* DVDGetCurrentDiskID() {
    return &discId;
}

BOOL DVDLowReadDiskID(DVDDiskID* id, DVDLowCallback callback) {
    {
        std::lock_guard lock(discMutex);
        if (disc.entryCount() == 0) {
            return FALSE;
        }
        if (id) {
            *id = discId;
        }
    }
    if (callback) {
        callback(0);
    }
    return TRUE;
}

s32 DVDConvertPathToEntrynum(const char* path) {
    std::lock_guard lock(discMutex);
    const auto entry = path ? disc.findEntry(path) : std::nullopt;
    return entry ? static_cast<s32>(*entry) : -1;
}

BOOL DVDConvertEntrynumToPath(s32 entry, char* path, u32 maxLength) {
    if (!path || maxLength == 0) {
        return FALSE;
    }
    std::lock_guard lock(discMutex);
    const auto name = entry >= 0 ? disc.pathAt(entry) : std::nullopt;
    path[0] = '\0';
    if (!name) {
        return FALSE;
    }
    const auto count = std::min<std::size_t>(name->size(), maxLength - 1);
    std::memcpy(path, name->data(), count);
    path[count] = '\0';
    return count == name->size();
}

BOOL DVDFastOpenDir(s32 entry, DVDDir* dir) {
    std::lock_guard lock(discMutex);
    const auto end = entry >= 0 ? disc.directoryEnd(entry) : std::nullopt;
    if (!dir || !end) {
        return FALSE;
    }
    *dir = {static_cast<u32>(entry), static_cast<u32>(entry) + 1, *end};
    return TRUE;
}

int DVDOpenDir(const char* path, DVDDir* dir) {
    return DVDFastOpenDir(DVDConvertPathToEntrynum(path), dir);
}

int DVDReadDir(DVDDir* dir, DVDDirEntry* result) {
    std::lock_guard lock(discMutex);
    if (!dir || !result || dir->location >= dir->next) {
        return FALSE;
    }
    const auto index = dir->location;
    const auto* name = disc.nameAt(index);
    if (!name) {
        return FALSE;
    }
    const auto end = disc.directoryEnd(index);
    *result = {index, end.has_value(), const_cast<char*>(name)};
    dir->location = end.value_or(index + 1);
    return TRUE;
}

int DVDCloseDir(DVDDir* dir) {
    if (!dir) {
        return FALSE;
    }
    *dir = {};
    return TRUE;
}

BOOL DVDFastOpen(s32 entry, DVDFileInfo* info) {
    std::lock_guard lock(discMutex);
    return entry >= 0 && openEntry(entry, info);
}

BOOL DVDOpen(const char* path, DVDFileInfo* info) {
    std::lock_guard lock(discMutex);
    const auto entry = path ? disc.findEntry(path) : std::nullopt;
    return entry && openEntry(*entry, info);
}

BOOL DVDClose(DVDFileInfo* info) {
    std::unique_lock lock(discMutex);
    if (!info) {
        return FALSE;
    }
    if (const auto it = files.find(info); it != files.end()) {
        const auto file = it->second;
        const bool fromCallback = std::this_thread::get_id() == worker.get_id();
        if (file->closing || (fromCallback && file->busy)) {
            // A callback cannot block waiting for a queued request on its own worker.
            return FALSE;
        }
        file->closing = true;
        changed.wait(lock, [&] { return !file->busy && (!file->inCallback || fromCallback); });
    }
    files.erase(info);
    info->cb.state = DVD_STATE_END;
    return TRUE;
}

BOOL DVDReadAsyncPrio(DVDFileInfo* info, void* buffer, s32 length, s32 offset, DVDCallback callback, s32 priority) {
    std::lock_guard lock(discMutex);
    const auto file = files.find(info);
    if (closingDisc || file == files.end() || file->second->busy || file->second->closing ||
        !validRead(*file->second, buffer, length, offset)) {
        return FALSE;
    }
    if (!worker.joinable()) {
        worker = std::jthread(workerMain);
    }
    const auto position = std::ranges::find_if(queued, [priority](const auto& request) {
        return request.priority > priority;
    });
    queued.insert(position, ReadRequest{info, file->second, buffer, length, offset, callback, priority});
    file->second->busy = true;
    info->cb.transferredSize = 0;
    info->cb.state = DVD_STATE_WAITING;
    changed.notify_all();
    return TRUE;
}

s32 DVDReadPrio(DVDFileInfo* info, void* buffer, s32 length, s32 offset, s32 priority) {
    std::unique_lock lock(discMutex);
    const auto file = files.find(info);
    if (closingDisc || file == files.end() || file->second->busy || file->second->closing ||
        !validRead(*file->second, buffer, length, offset)) {
        return DVD_RESULT_FATAL_ERROR;
    }
    const ReadRequest request{info, file->second, buffer, length, offset, nullptr, priority};
    request.file->busy = true;
    info->cb.transferredSize = 0;
    info->cb.state = DVD_STATE_BUSY;
    lock.unlock();
    const auto result = transfer(request);
    lock.lock();
    complete(request, result);
    changed.notify_all();
    return result;
}

s32 DVDGetFileInfoStatus(const DVDFileInfo* info) {
    return DVDGetCommandBlockStatus(info ? &info->cb : nullptr);
}

s32 DVDGetCommandBlockStatus(const DVDCommandBlock* block) {
    std::lock_guard lock(discMutex);
    return block ? block->state : DVD_STATE_END;
}

s32 DVDGetTransferredSize(DVDFileInfo* info) {
    std::lock_guard lock(discMutex);
    return info ? static_cast<s32>(info->cb.transferredSize) : 0;
}
