#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <vector>

#include "huitzil_packet_source.h"

// A scripted packet source: hands out its tracks and then the queued steps, and counts every reference and token.

struct FakeToken
{
    uint8_t* data = nullptr;
    size_t size = 0;
};

// Tokens outlive their source, so they are counted here.
struct FakeTokens
{
    std::mutex mutex;
    std::set<void*> live;
    int made = 0;
    int freed = 0;
    int wrongFrees = 0; // unknown or already freed

    FakeToken* Make(size_t size)
    {
        auto token = new FakeToken;
        token->size = size;
        token->data = static_cast<uint8_t*>(::operator new(size + 64, std::align_val_t(64)));
        for (size_t i = 0; i < size; i++) token->data[i] = static_cast<uint8_t>(i + 1);
        memset(token->data + size, 0, 64);
        std::lock_guard lock(mutex);
        live.insert(token);
        made++;
        return token;
    }

    void Free(void* pointer)
    {
        std::lock_guard lock(mutex);
        if (live.erase(pointer) == 0)
        {
            wrongFrees++;
            return;
        }
        freed++;
        auto token = static_cast<FakeToken*>(pointer);
        ::operator delete(token->data, std::align_val_t(64));
        delete token;
    }

    bool Balanced()
    {
        std::lock_guard lock(mutex);
        return live.empty() && made == freed && wrongFrees == 0;
    }

    size_t Live()
    {
        std::lock_guard lock(mutex);
        return live.size();
    }
};

inline FakeTokens fakeTokens;

struct FakeStep
{
    int32_t result = HUITZIL_PKS_OK;
    huitzil_pks_packet packet{};
    std::vector<uint8_t> newExtradata;
};

struct huitzil_pks_source
{
    std::atomic<int> references{ 1 }; // the app's
    huitzil_pks_info info{};
    int32_t openResult = HUITZIL_PKS_OK;
    int32_t trackResult = HUITZIL_PKS_OK;
    std::vector<huitzil_pks_track> tracks;

    std::mutex mutex;
    std::condition_variable changed;
    std::deque<FakeStep> steps; // a read waits while this is empty
    std::vector<uint8_t> borrowed; // the last packet's new extradata, gone at the next call
    bool interrupted = false;
    bool cancelled = false;
    int waiting = 0;

    int32_t seekResult = HUITZIL_PKS_OK;
    int64_t seekTarget = 0;
    uint64_t seekTolerance = 1;
    int seekCalls = 0;

    void Push(FakeStep step)
    {
        std::lock_guard lock(mutex);
        steps.push_back(std::move(step));
        changed.notify_all();
    }

    void PushResult(int32_t result)
    {
        FakeStep step;
        step.result = result;
        Push(std::move(step));
    }

    // A packet with a payload of `size` bytes (1, 2, 3, ...).
    FakeStep Packet(uint32_t track, size_t size, int64_t pts)
    {
        FakeStep step;
        auto token = fakeTokens.Make(size);
        step.packet = { sizeof(huitzil_pks_packet), track, HUITZIL_PKS_KEY, pts, pts - 1, 10, token->data, size, token, nullptr, 0, 0, 0, {} };
        return step;
    }

    void WaitForReader()
    {
        std::unique_lock lock(mutex);
        changed.wait(lock, [this] { return waiting > 0; });
    }
};

namespace fake
{
    inline int32_t WaitOpen(huitzil_pks_source* source, huitzil_pks_info* info)
    {
        if (source->openResult != HUITZIL_PKS_OK) return source->openResult;
        source->info.track_count = source->info.track_count ? source->info.track_count : static_cast<uint32_t>(source->tracks.size());
        *info = source->info;
        return HUITZIL_PKS_OK;
    }

    inline int32_t Track(huitzil_pks_source* source, uint32_t index, huitzil_pks_track* track)
    {
        if (source->trackResult != HUITZIL_PKS_OK) return source->trackResult;
        if (index >= source->tracks.size() || track->struct_size != sizeof(huitzil_pks_track)) return HUITZIL_PKS_E_ARG;
        *track = source->tracks[index];
        return HUITZIL_PKS_OK;
    }

    inline int32_t Read(huitzil_pks_source* source, huitzil_pks_packet* packet)
    {
        std::unique_lock lock(source->mutex);
        if (packet->struct_size != sizeof(huitzil_pks_packet)) return HUITZIL_PKS_E_ARG;
        source->waiting++;
        source->changed.notify_all();
        source->changed.wait(lock, [source] { return source->cancelled || source->interrupted || !source->steps.empty(); });
        source->waiting--;
        if (source->cancelled) return HUITZIL_PKS_E_CANCELLED;
        if (source->interrupted) return HUITZIL_PKS_E_INTERRUPTED;
        FakeStep step = std::move(source->steps.front());
        source->steps.pop_front();
        if (step.result != HUITZIL_PKS_OK) return step.result;
        source->borrowed = step.newExtradata;
        *packet = step.packet;
        if (!source->borrowed.empty())
        {
            packet->new_extradata = source->borrowed.data();
            packet->new_extradata_size = source->borrowed.size();
        }
        return HUITZIL_PKS_OK;
    }

    inline int32_t Seek(huitzil_pks_source* source, int64_t target, uint64_t tolerance, int64_t* landed)
    {
        std::lock_guard lock(source->mutex);
        source->seekCalls++;
        source->seekTarget = target;
        source->seekTolerance = tolerance;
        if (source->cancelled) return HUITZIL_PKS_E_CANCELLED;
        if (source->seekResult == HUITZIL_PKS_OK) *landed = target;
        return source->seekResult;
    }

    inline void InterruptRead(huitzil_pks_source* source, int32_t on)
    {
        std::lock_guard lock(source->mutex);
        source->interrupted = on != 0;
        source->changed.notify_all();
    }

    inline void Cancel(huitzil_pks_source* source)
    {
        std::lock_guard lock(source->mutex);
        source->cancelled = true;
        source->changed.notify_all();
    }

    inline void Retain(huitzil_pks_source* source) { source->references++; }
    inline void Release(huitzil_pks_source* source) { source->references--; }
    inline void FreePacket(void* token) { fakeTokens.Free(token); }

    inline huitzil_pks_api Api()
    {
        huitzil_pks_api api{};
        api.struct_size = sizeof(huitzil_pks_api);
        api.version = 2;
        api.wait_open = WaitOpen;
        api.track = Track;
        api.read = Read;
        api.seek = Seek;
        api.interrupt_read = InterruptRead;
        api.cancel = Cancel;
        api.retain = Retain;
        api.release = Release;
        api.free_packet = FreePacket;
        return api;
    }
}
