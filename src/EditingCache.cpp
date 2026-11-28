// Copyright (c) 2026 KawaiiEngine (Sashimiso)
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "EditingCache.h"
#include "VideoDecoder.h"
#include "WebMiereLimits.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <cuda.h>
#include <windows.h>
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_cuda.h>
}

namespace {
constexpr size_t MiB = 1024 * 1024;
constexpr size_t hostLimit = 96 * MiB;
std::atomic<size_t> reservedHost{};
constexpr size_t hostProcessLimit = 512 * MiB;
constexpr size_t maxDeviceCache = size_t(6144) * MiB;

size_t deviceCacheLimit() {
    wchar_t text[24]{};
    DWORD n = GetEnvironmentVariableW(L"WEBMIERE_NV12_CACHE_MIB", text, 24);
    if (!n || n >= 24 || text[0] < L'0' || text[0] > L'9') return maxDeviceCache;
    wchar_t* end = nullptr;
    unsigned long mb = wcstoul(text, &end, 10);
    return *end ? maxDeviceCache : std::min<size_t>(6144, mb) * MiB;
}
// FFmpeg's CUDA pool can retain freed entries until codec close. Charge the
// high-water mark for the lifetime of the decoder, including after eviction.
std::atomic<size_t> reservedGpu{};
std::atomic<unsigned> workers{};
constexpr unsigned maxWorkers = 2;

OutputPlanes packed(const OutputKey& key, uint8_t* data) {
    if (!key.planar) return {{data}, {4 * key.width}};
    const size_t luma = size_t(key.width) * key.height;
    return {{data, data + luma, data + luma + luma / 4}, {key.width, key.width / 2, key.width / 2}};
}

bool copyOutput(const OutputKey& key, const OutputPlanes& dst, const OutputPlanes& src) {
    for (int p = 0; p < (key.planar ? 3 : 1); ++p) {
        const int width = key.planar ? (p ? key.width / 2 : key.width) : key.width * 4;
        const int rows = p ? key.height / 2 : key.height;
        if (!dst.data[p] || !src.data[p] || std::abs(int64_t(dst.pitch[p])) < width ||
            std::abs(int64_t(src.pitch[p])) < width) return false;
        if (dst.pitch[p] == width && src.pitch[p] == width) {
            std::memcpy(dst.data[p], src.data[p], size_t(width) * rows);
        } else {
            for (int y = 0; y < rows; ++y)
                std::memcpy(dst.data[p] + ptrdiff_t(y) * dst.pitch[p],
                            src.data[p] + ptrdiff_t(y) * src.pitch[p], width);
        }
    }
    return true;
}
}

size_t OutputKey::bytes() const noexcept {
    if (!(planar ? WebMiereIsValidYuv420Size(width, height) : WebMiereIsValidVideoSize(width, height)))
        return 0;
    return planar ? size_t(width) * height * 3 / 2 : size_t(width) * height * 4;
}

void FrameDeleter::operator()(AVFrame* frame) const noexcept { av_frame_free(&frame); }

struct EditingCache::WorkerCursor {
    Nv12History trail{8};
    VideoDecoder decoder;
    HostMemoryTracker hostMemory{};
    size_t openHostBytes{};
    ~WorkerCursor() {
        decoder.Close();
        hostMemory.sub(openHostBytes);
    }
};

EditingCache::EditingCache(const std::string& path, bool hardware, AVBufferRef* device, HostMemoryTracker hostMemory)
    : path_(path), hardware_(hardware), device_(device ? av_buffer_ref(device) : nullptr), hostMemory_(hostMemory) {}

EditingCache::~EditingCache() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
        ++epoch_;
    }
    wake_.notify_one();
    if (thread_.joinable()) thread_.join();
    av_buffer_unref(&device_);
}

Nv12History::Nv12History(size_t slots) : configuredLimit_(deviceCacheLimit()), slots_(slots) {}

Nv12History::~Nv12History() {
    surfaces_.clear();
    reservedGpu.fetch_sub(gpuReserved_);
}

const CachedSurface* Nv12History::find(int64_t frame) const {
    auto it = std::find_if(surfaces_.rbegin(), surfaces_.rend(),
                           [frame](const CachedSurface& s) { return s.frame == frame; });
    return it == surfaces_.rend() ? nullptr : &*it;
}

void Nv12History::save(int64_t index, AVFrame* color, AVFrame* mask, AVCUDADeviceContext* device, bool coldGop) {
    // NVDEC in the bundled FFmpeg 8.1.2 copies normal output to a refcounted
    // allocation. Never retain a mapped CUVID surface (buf[1] unmaps it).
    if (!configuredLimit_ || !color->buf[0] || color->buf[1] || (mask && (!mask->buf[0] || mask->buf[1]))) return;
    if (find(index)) return;
    const size_t bytes = color->buf[0]->size + (mask ? mask->buf[0]->size : 0);
    if (!bytes) return;
    if (!probeCountdown_) {
        probeCountdown_ = 15;
        size_t free = 0, total = 0;
        if (cuCtxPushCurrent(device->cuda_ctx) != CUDA_SUCCESS) return;
        const CUresult result = cuMemGetInfo(&free, &total);
        CUcontext popped;
        if (cuCtxPopCurrent(&popped) != CUDA_SUCCESS || result != CUDA_SUCCESS) return;
        const size_t reserve = std::max(1024 * MiB, total / 8);
        const size_t headroom = free > reserve ? (free - reserve) / 2 : 0;
        gpuLimit_ = std::min({configuredLimit_, total / 3, gpuReserved_ + headroom});
    } else {
        --probeCountdown_;
    }
    if (bytes > gpuLimit_) return;
    size_t goal = std::min(gpuBytes_ + bytes, gpuLimit_);
    // On first touch in a distant GOP, bound new reservations to a small working
    // set (at most 32 slots / 512 MiB); revisits can use the full VRAM budget.
    // Retain hot allocations already paid for by earlier local edits.
    if (coldGop) {
        const size_t coldLimit = std::min(32 * bytes, 512 * MiB);
        goal = std::min(goal, std::max(gpuReserved_, coldLimit));
    }
    goal = std::min(goal, slots_ * bytes);
    if (goal > gpuReserved_) {
        const size_t add = goal - gpuReserved_;
        size_t used = reservedGpu.load();
        while (used + add <= gpuLimit_ && !reservedGpu.compare_exchange_weak(used, used + add)) {}
        if (used + add <= gpuLimit_) gpuReserved_ = goal;
    }
    if (bytes > gpuReserved_) return;
    while (!surfaces_.empty() && (gpuBytes_ + bytes > gpuReserved_ || surfaces_.size() >= slots_)) {
        gpuBytes_ -= surfaces_.front().bytes;
        surfaces_.pop_front();
    }
    CachedSurface entry{index, FrameRef(av_frame_clone(color)), FrameRef(mask ? av_frame_clone(mask) : nullptr), bytes};
    if (!entry.color || (mask && !entry.mask)) return;
    surfaces_.push_back(std::move(entry));
    gpuBytes_ += bytes;
}

bool EditingCache::rememberDemand(const OutputKey& key) {
    if (std::find(recentDemand_.begin(), recentDemand_.end(), key) != recentDemand_.end()) return true;
    recentDemand_[demandSlot_] = key;
    demandSlot_ = (demandSlot_ + 1) % recentDemand_.size();
    return false;
}

bool EditingCache::getOutput(const OutputKey& key, const OutputPlanes& destination) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (requested_.frame >= 0) {
        const int64_t delta = key.frame - requested_.frame;
        const bool changed = key.width != requested_.width || key.height != requested_.height ||
                             key.planar != requested_.planar || std::abs(delta) > 120;
        // Invalidate obsolete work before a potentially long foreground miss.
        // Otherwise the old window keeps decoding throughout the new seek.
        if (changed || (pending_ && window_[0].direction * delta < 0)) pending_ = 0;
        if (active_.frame >= 0 && (changed || activeDirection_ * delta < 0 ||
            (activeDirection_ > 0 ? active_.frame <= key.frame : active_.frame >= key.frame))) ++epoch_;
    }
    requested_ = key;
    auto it = std::find_if(outputs_.begin(), outputs_.end(), [&](const Output& o) { return o.key == key; });
    if (it == outputs_.end() || !copyOutput(key, destination, packed(key, it->pixels.get()))) return false;
#if WEBMIERE_ENABLE_DIAGNOSTICS
    ++stats_.hostHits;
    if (it->prefetched) { ++stats_.prefetchHits; it->prefetched = false; }
#endif
    outputs_.splice(outputs_.begin(), outputs_, it);
    return true;
}

void EditingCache::FreePixels::operator()(uint8_t* p) const noexcept {
    av_free(p);
    reservedHost.fetch_sub(capacity);
    hostMemory.sub(capacity);
}

EditingCache::Output EditingCache::allocateOutput(const OutputKey& key, bool prefetched) {
    // Leave tail padding for SIMD software converters. Never copy padding to PPix.
    const size_t bytes = key.bytes() + 64;
#if WEBMIERE_ENABLE_DIAGNOSTICS
    Output result{key, prefetched, {nullptr, FreePixels{bytes, hostMemory_}}};
#else
    (void)prefetched;
    Output result{key, {nullptr, FreePixels{bytes, hostMemory_}}};
#endif
    if (bytes > hostLimit) return result;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!outputs_.empty() && (hostBytes_ + bytes > hostLimit || outputs_.size() >= 8) &&
            outputs_.back().pixels.get_deleter().capacity == bytes) {
            result.pixels = std::move(outputs_.back().pixels);
            outputs_.pop_back();
            hostBytes_ -= bytes;
            return result;
        }
    }
    size_t used = reservedHost.load();
    do {
        if (used + bytes > hostProcessLimit) return result;
    } while (!reservedHost.compare_exchange_weak(used, used + bytes));
    result.pixels.reset(static_cast<uint8_t*>(av_malloc(bytes)));
    if (!result.pixels) {
        reservedHost.fetch_sub(bytes);
    } else {
        hostMemory_.add(bytes);
    }
    return result;
}

// Called with mutex_ held.
void EditingCache::publish(Output&& output) {
    for (const auto& item : outputs_) if (item.key == output.key) return;
    const size_t bytes = output.pixels.get_deleter().capacity;
    while (!outputs_.empty() && (hostBytes_ + bytes > hostLimit || outputs_.size() >= 8)) {
        hostBytes_ -= outputs_.back().pixels.get_deleter().capacity;
        outputs_.pop_back();
    }
    outputs_.push_front(std::move(output));
    hostBytes_ += bytes;
}

void EditingCache::saveOutput(const OutputKey& key, const OutputPlanes& source) {
    const size_t bytes = key.bytes();
    if (!bytes || bytes > hostLimit) return;
    Output output = allocateOutput(key, false);
    if (!output.pixels) return;
    if (!copyOutput(key, packed(key, output.pixels.get()), source)) return;
    std::lock_guard<std::mutex> lock(mutex_);
    publish(std::move(output));
}

void EditingCache::predict(VideoDecoder& owner, const OutputKey& key, const PrefetchPlan& plan) {
    const auto& offsets = plan.offsets;
    std::lock_guard<std::mutex> lock(mutex_);
    if (disabled_) return;
    window_ = {};
    pending_ = 0;
    bool keepActive = false;
    if (offsets[0] && owner.mHasFrame && ((owner.mFrame->format == AV_PIX_FMT_CUDA) == hardware_) && key.bytes() && key.bytes() <= hostLimit && (!hardware_ || device_)) {
        for (int offset : offsets) {
            if (!offset) break;
            OutputKey next = key;
            if (offset > 0 && key.frame > INT64_MAX - offset) break;
            next.frame += offset;
            if (next.frame < 0 || next.frame >= owner.mFrameCount) break;
            if (active_ == next) { keepActive = true; continue; }
            if (std::any_of(outputs_.begin(), outputs_.end(), [&](const Output& o) { return o.key == next; })) continue;
            Job job{next, offset > 0 ? 1 : -1};
            job.alternatives = plan.alternatives;
            // At 4K, starting a second color+mask decode for a nearby frame can
            // cost more than three forward steps and leave holes on reversal.
            // Let the foreground retain that short run. Use idle time to convert
            // predicted pairs that are already resident in the foreground pool.
            const bool nearAlpha = hardware_ && owner.HasAlpha() && std::abs(offsets[0]) <= 4 &&
                                   int64_t(owner.Width()) * owner.Height() >= 3840LL * 2160 &&
                                   surfaces.bytes() > 0;
            if (const CachedSurface* surface = surfaces.find(next.frame)) {
                if (!nearAlpha && offset > 0) continue;
                job.color.reset(av_frame_clone(surface->color.get()));
                if (surface->mask) job.mask.reset(av_frame_clone(surface->mask.get()));
                if (!job.color || (surface->mask && !job.mask)) continue;
            } else {
                if (nearAlpha) continue;
                job.previousKey = owner.previousKey(next.frame);
            }
            window_[pending_++] = std::move(job);
        }
    }
    if (active_.frame >= 0 && !keepActive) ++epoch_;
    if (!pending_) return;
    if (finished_.load()) {
        thread_.join();
        finished_.store(false);
    }
    if (!thread_.joinable()) {
        if (workers.fetch_add(1) >= maxWorkers) { --workers; pending_ = 0; return; }
        try { thread_ = std::thread(&EditingCache::work, this); }
        catch (...) { --workers; disabled_ = true; return; }
    }
    wake_.notify_one();
}

void EditingCache::work() noexcept {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    try { decodeJobs(); }
    catch (...) { std::lock_guard<std::mutex> lock(mutex_); disabled_ = true; }
    {
        std::lock_guard<std::timed_mutex> lease(cursorMutex_);
        cursorFrame_.store(-1);
        worker_.reset();
#if WEBMIERE_ENABLE_DIAGNOSTICS
        workerSurfaceBytes_.store(0);
#endif
    }
    --workers;
    finished_.store(true);
}

bool EditingCache::tryResync(VideoDecoder& main, const OutputKey& key, const OutputPlanes& dst,
                             bool alternatives, bool& fromSurface)
{
    const int64_t pos = cursorFrame_.load();
    if (pos < 0 || !main.mHasFrame || main.mDistantRequest || main.mIrregularTimeline ||
        (main.mFrame->format == AV_PIX_FMT_CUDA) != hardware_) return false;
    const int64_t gap = key.frame - pos;
    if (gap < -8 || gap > 64 || main.mCurrentFrame == key.frame) return false;
    int64_t foregroundCost = key.frame >= main.mCurrentFrame ? key.frame-main.mCurrentFrame : INT64_MAX;
    if (foregroundCost < (alternatives ? 12 : 64)) return false;
    const int64_t prev = main.previousKey(key.frame);
    if (prev >= 0) foregroundCost = std::min(foregroundCost, key.frame-prev+12);
    if (foregroundCost < std::max<int64_t>(0,gap) + 8) return false;

    // Bound contention on an expensive miss when the worker is releasing its cursor.
    std::unique_lock<std::timed_mutex> lease(cursorMutex_, std::defer_lock);
    if (foregroundCost >= 24) {
        if (!lease.try_lock_for(std::chrono::milliseconds(2))) return false;
    } else if (!lease.try_lock()) return false;
    if (!worker_) return false;
    VideoDecoder& decoder = worker_->decoder;
    if (!decoder.mHasFrame || decoder.mIrregularTimeline ||
        decoder.mWidth != main.mWidth || decoder.mHeight != main.mHeight ||
        decoder.HasAlpha() != main.HasAlpha() || decoder.mVideoStartTime != main.mVideoStartTime ||
        (decoder.mFrame->format == AV_PIX_FMT_CUDA) != hardware_) return false;
    bool ok;
    if (const auto* frame = worker_->trail.find(key.frame)) {
        ok = decoder.convertCached(key, dst, frame->color.get(), frame->mask.get());
        if (ok) {
            fromSurface = true;
#if WEBMIERE_ENABLE_DIAGNOSTICS
            ++main.mStats.gpuHits;
#endif
        }
    } else {
        const int64_t ahead = key.frame-decoder.mCurrentFrame;
        if (ahead < 0 || ahead > 64 || ahead+8 > foregroundCost) return false;
        decoder.mJobEpoch = epoch_.load();
        decoder.mWorkerTrail = alternatives && hardware_ ? &worker_->trail : nullptr;
#if WEBMIERE_ENABLE_DIAGNOSTICS
        const auto before = decoder.mStats.decoded;
#endif
        ok = decoder.renderPhysical(key, dst) && !decoder.mIrregularTimeline &&
             decoder.mCurrentFrame == key.frame && ((decoder.mFrame->format == AV_PIX_FMT_CUDA) == hardware_) &&
             decoder.mFrame->best_effort_timestamp != AV_NOPTS_VALUE;
#if WEBMIERE_ENABLE_DIAGNOSTICS
        main.mStats.resyncDecoded += decoder.mStats.decoded - before;
#endif
        cursorFrame_.store(decoder.mHasFrame ? decoder.mCurrentFrame : -1);
#if WEBMIERE_ENABLE_DIAGNOSTICS
        workerSurfaceBytes_.store(worker_->trail.bytes());
#endif
    }
#if WEBMIERE_ENABLE_DIAGNOSTICS
    if (ok) ++main.mStats.resyncs;
#endif
    return ok;
}

void EditingCache::decodeJobs() {
    auto session = std::make_unique<WorkerCursor>();
    VideoDecoder& decoder = session->decoder;
    Nv12History& trail = session->trail;
    decoder.SetHostMemoryTracker(hostMemory_);
    decoder.mPathUtf8 = path_;
    if (!decoder.OpenInternal(hardware_, device_) || decoder.mUseHw != hardware_) {
        std::lock_guard<std::mutex> lock(mutex_);
        disabled_ = true;
        return;
    }
    session->hostMemory = hostMemory_;
    session->openHostBytes = decoder.EstimateOpenHostMemoryBytes();
    hostMemory_.add(session->openHostBytes);
    decoder.mCancelEpoch = &epoch_;
    {
        std::lock_guard<std::timed_mutex> lease(cursorMutex_);
        worker_ = std::move(session);
    }
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_) {
        if (!wake_.wait_for(lock, std::chrono::seconds(2), [&] { return stop_ || pending_; })) return;
        if (stop_) break;
        Job job = std::move(window_[0]);
        const OutputKey key = job.key;
        std::move(window_.begin() + 1, window_.begin() + pending_, window_.begin());
        --pending_;
        if (job.direction > 0 ? key.frame <= requested_.frame : key.frame >= requested_.frame) continue;
        active_ = key;
        activeDirection_ = job.direction;
        const auto generation = epoch_.load();
        lock.unlock();

        bool ok = false, budgetDrop = false;
#if WEBMIERE_ENABLE_DIAGNOSTICS
        bool trailHit = false;
        Output output{key, true, {nullptr, FreePixels{}}};
#else
        Output output{key, {nullptr, FreePixels{}}};
#endif
        {
            std::lock_guard<std::timed_mutex> lease(cursorMutex_);
            decoder.mJobEpoch = generation;
            const CachedSurface* recent = job.alternatives && !decoder.mIrregularTimeline ? trail.find(key.frame) : nullptr;
            if (!job.color && !recent) {
                const int64_t ahead = key.frame - decoder.mCurrentFrame;
                if (!decoder.mHasFrame || ahead < 0 || ahead > 128) {
                    const int64_t prev = std::max(job.previousKey, decoder.previousKey(key.frame));
                    const bool costlyReverse = decoder.mHasFrame && ahead < 0 &&
                        (job.direction > 0 || ahead < -512 || prev < 0 || key.frame-prev > 16);
                    budgetDrop = costlyReverse || (prev >= 0 ? key.frame-prev > 128 : std::abs(ahead) > 96);
                }
            }
            decoder.mWorkerTrail = job.alternatives && hardware_ ? &trail : nullptr;
            if (!budgetDrop && !decoder.cancelled()) output = allocateOutput(key, true);
            if (output.pixels && !decoder.cancelled()) {
                OutputPlanes dst = packed(key, output.pixels.get());
                if (job.color) {
                    ok = decoder.convertCached(key, dst, job.color.get(), job.mask.get());
                } else if (recent) {
                    ok = decoder.convertCached(key, dst, recent->color.get(), recent->mask.get());
#if WEBMIERE_ENABLE_DIAGNOSTICS
                    trailHit = ok;
#endif
                } else {
                    ok = decoder.renderPhysical(key, dst) && !decoder.mIrregularTimeline &&
                         decoder.mCurrentFrame == key.frame && decoder.mFrame &&
                         ((decoder.mFrame->format == AV_PIX_FMT_CUDA) == hardware_) &&
                         decoder.mFrame->best_effort_timestamp != AV_NOPTS_VALUE;
                }
            }
            cursorFrame_.store(decoder.mHasFrame ? decoder.mCurrentFrame : -1);
#if WEBMIERE_ENABLE_DIAGNOSTICS
            workerSurfaceBytes_.store(trail.bytes());
#endif
        }
        lock.lock();
#if WEBMIERE_ENABLE_DIAGNOSTICS
        if (budgetDrop) ++stats_.budgetDrops;
        else ++stats_.predicted;
#endif
        if (ok && generation == epoch_.load()) {
            publish(std::move(output));
#if WEBMIERE_ENABLE_DIAGNOSTICS
            ++stats_.completed;
            if (trailHit) ++stats_.trailHits;
#endif
        }
        active_.frame = -1;
    }
}

#if WEBMIERE_ENABLE_DIAGNOSTICS
void EditingCache::snapshot(CacheStats& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    out.hostHits += stats_.hostHits;
    out.prefetchHits += stats_.prefetchHits;
    out.predicted += stats_.predicted;
    out.completed += stats_.completed;
    out.trailHits += stats_.trailHits;
    out.budgetDrops += stats_.budgetDrops;
    out.hostBytes = hostBytes_;
    out.gpuBytes = surfaces.bytes() + workerSurfaceBytes_.load();
    out.gpuLimit = surfaces.limit();
}
#endif
