// Copyright (c) 2026 KawaiiEngine (Sashimiso)
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#ifndef WEBMIERE_ENABLE_DIAGNOSTICS
#define WEBMIERE_ENABLE_DIAGNOSTICS 0
#endif

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <cstdint>
#include <cstddef>

struct AVBufferRef;
struct AVFrame;
struct AVCUDADeviceContext;
class VideoDecoder;

struct OutputKey {
    int64_t frame;
    int width, height;
    bool planar;
    bool operator==(const OutputKey& rhs) const noexcept {
        return frame == rhs.frame && width == rhs.width && height == rhs.height && planar == rhs.planar;
    }
    size_t bytes() const noexcept;
};

struct PrefetchPlan {
    std::array<int, 3> offsets{}; // signed distances, zero terminates the window
    bool alternatives{}; // different guesses for the next request, rather than one stride projected forward
};

struct OutputPlanes {
    uint8_t* data[3]{};
    int pitch[3]{};
};

struct HostMemoryTracker {
    void (*adjust)(void* ctx, int64_t deltaBytes) noexcept = nullptr;
    void* ctx = nullptr;

    void add(size_t bytes) const noexcept {
        if (adjust && bytes) adjust(ctx, static_cast<int64_t>(bytes));
    }
    void sub(size_t bytes) const noexcept {
        if (adjust && bytes) adjust(ctx, -static_cast<int64_t>(bytes));
    }
    void delta(int64_t bytes) const noexcept {
        if (adjust && bytes) adjust(ctx, bytes);
    }
};

#if WEBMIERE_ENABLE_DIAGNOSTICS
struct CacheStats {
    uint64_t requests{}, hostHits{}, prefetchHits{}, gpuHits{}, physicalHits{};
    uint64_t seeks{}, decoded{}, predicted{}, completed{}, hostBytes{}, gpuBytes{}, gpuLimit{};
    uint64_t topK{}, corridor{}, trailHits{}, budgetDrops{}, coldRuns{}, resyncs{}, resyncDecoded{};
};

constexpr size_t kCacheStatsV1Size = offsetof(CacheStats, topK);
#endif

struct FrameDeleter { void operator()(AVFrame* f) const noexcept; };
using FrameRef = std::unique_ptr<AVFrame, FrameDeleter>;

struct CachedSurface {
    int64_t frame;
    FrameRef color, mask;
    size_t bytes;
};

// Each decoder owns its own FFmpeg frame references. Both histories charge the
// same process-wide device budget; no frame outlives its decoder generation.
class Nv12History {
public:
    explicit Nv12History(size_t slots = 2048);
    ~Nv12History();
    Nv12History(const Nv12History&) = delete;
    Nv12History& operator=(const Nv12History&) = delete;
    const CachedSurface* find(int64_t index) const;
    void save(int64_t index, AVFrame* color, AVFrame* mask, AVCUDADeviceContext* device, bool coldGop);
    size_t bytes() const { return gpuBytes_; }
#if WEBMIERE_ENABLE_DIAGNOSTICS
    size_t limit() const { return gpuLimit_; }
#endif
private:
    std::deque<CachedSurface> surfaces_;
    size_t gpuBytes_{}, gpuLimit_{}, gpuReserved_{};
    const size_t configuredLimit_, slots_;
    unsigned probeCountdown_{};
};

// One instance per open foreground decoder generation. The queue and outputs
// share mutex_; only the cursor lease permits access to the worker decoder.
class EditingCache {
public:
    EditingCache(const std::string& path, bool hardware, AVBufferRef* device, HostMemoryTracker hostMemory = {});
    ~EditingCache();
    Nv12History surfaces;
    bool tryResync(VideoDecoder& main, const OutputKey& key, const OutputPlanes& dst,
                   bool alternatives, bool& fromSurface);
    bool rememberDemand(const OutputKey& key);
    bool getOutput(const OutputKey& key, const OutputPlanes& destination);
    void saveOutput(const OutputKey& key, const OutputPlanes& source);
    void predict(VideoDecoder& owner, const OutputKey& key, const PrefetchPlan& plan);
#if WEBMIERE_ENABLE_DIAGNOSTICS
    void snapshot(CacheStats& out);
#endif
private:
    struct FreePixels {
        size_t capacity{};
        HostMemoryTracker hostMemory{};
        void operator()(uint8_t* p) const noexcept;
    };
    struct Output {
        OutputKey key;
#if WEBMIERE_ENABLE_DIAGNOSTICS
        bool prefetched{};
#endif
        std::unique_ptr<uint8_t, FreePixels> pixels;
    };
    Output allocateOutput(const OutputKey& key, bool prefetched);
    void publish(Output&& output);
    void work() noexcept;
    void decodeJobs();
    std::string path_;
    bool hardware_;
    AVBufferRef* device_;
    HostMemoryTracker hostMemory_{};
    struct WorkerCursor;
    std::unique_ptr<WorkerCursor> worker_;
    std::timed_mutex cursorMutex_;
    std::atomic<int64_t> cursorFrame_{-1};
#if WEBMIERE_ENABLE_DIAGNOSTICS
    std::atomic<size_t> workerSurfaceBytes_{};
#endif
    std::array<OutputKey, 8> recentDemand_{};
    unsigned demandSlot_{};
    std::mutex mutex_;
    std::condition_variable wake_;
    std::list<Output> outputs_;
    size_t hostBytes_{};
    struct Job {
        OutputKey key{};
        int direction{};
        int64_t previousKey{-1};
        bool alternatives{};
        FrameRef color, mask;
    };
    std::array<Job, 3> window_{};
    size_t pending_{};
    OutputKey active_{-1}, requested_{-1};
    int activeDirection_{};
    std::thread thread_;
    std::atomic<uint64_t> epoch_{0};
    bool stop_{}, disabled_{};
    std::atomic<bool> finished_{};
#if WEBMIERE_ENABLE_DIAGNOSTICS
    CacheStats stats_{};
#endif
};
