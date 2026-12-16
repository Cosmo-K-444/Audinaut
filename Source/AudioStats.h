#pragma once

// Audinaut v2.2.0 - audio-thread timing statistics and MMCSS helpers.
//
// CallbackTimingStats: lock-free timing statistics for an audio
// callback. The callback records each invocation's duration; the
// message thread reads p99 / max / call count. All state is atomic
// (or written by one thread and read by another through atomics),
// so recording from a real-time thread never locks or allocates.
// Durations are kept as integer microseconds in a small histogram
// (20 buckets of 250 us, 0-5 ms, plus an overflow bucket) so p99 is
// a real percentile of observed durations, not a guess.
//
// MmcsThreadRegistration: registers the calling thread with the
// Windows Multimedia Class Scheduler Service ("Pro Audio", critical
// priority) while it is alive, and reverts on destruction. On
// non-Windows platforms it is a no-op. Registration must happen on
// the thread that runs the callback - for the JUCE path that is
// audioDeviceAboutToStart(), for the dual-ASIO engine it is the
// first bufferSwitch on each driver thread.
#include <juce_core/juce_core.h>
#include <atomic>
#include <cstdint>

#if JUCE_WINDOWS
#include <windows.h>
// Dec 2026: rpcndr.h (pulled in by windows.h) defines
// `#define small char` (plus `hyper`, `near`, `far`), which breaks
// JUCE headers parsed afterwards - juce_PushNotifications.h
// declares `enum BadgeIconType { none, small, large }`, and `small`
// expands to `char` (98 MSVC errors, 4 Dec 2026). JUCE's own
// `#undef small` in juce_core.h runs at the first JUCE include
// above, before windows.h re-defines it, so undef them here.
#undef small
#undef hyper
#undef near
#undef far
#include <avrt.h>
#endif

class CallbackTimingStats
{
public:
    static constexpr int kNumBuckets = 20;          // 20 x 250 us = 0..5 ms
    static constexpr int64_t kBucketWidthUs = 250;  // microseconds per bucket

    void reset()
    {
        count.store (0, std::memory_order_relaxed);
        maxUs.store (0, std::memory_order_relaxed);
        for (int i = 0; i <= kNumBuckets; ++i)
            buckets[i].store (0, std::memory_order_relaxed);
    }

    // Record one callback duration (microseconds). Lock-free.
    void record (int64_t durationUs)
    {
        if (durationUs < 0)
            durationUs = 0;
        count.fetch_add (1, std::memory_order_relaxed);

        int64_t prev = maxUs.load (std::memory_order_relaxed);
        while (durationUs > prev
               && ! maxUs.compare_exchange_weak (prev, durationUs,
                                                 std::memory_order_relaxed))
        {
        }

        const int bucket = (int) juce::jmin<int64_t> (durationUs / kBucketWidthUs, kNumBuckets);
        buckets[bucket].fetch_add (1, std::memory_order_relaxed);
    }

    int64_t getCount() const noexcept { return count.load (std::memory_order_relaxed); }
    int64_t getMaxUs() const noexcept { return maxUs.load (std::memory_order_relaxed); }

    // Approximate p99 in microseconds, from the histogram. Returns 0
    // when no samples have been recorded.
    int64_t getP99Us() const
    {
        const int64_t total = count.load (std::memory_order_relaxed);
        if (total <= 0)
            return 0;
        const int64_t threshold = (total * 99 + 99) / 100; // ceil(99%)
        int64_t seen = 0;
        for (int i = 0; i <= kNumBuckets; ++i)
        {
            seen += buckets[i].load (std::memory_order_relaxed);
            if (seen >= threshold)
                return (int64_t) (i + 1) * kBucketWidthUs;
        }
        return (int64_t) (kNumBuckets + 1) * kBucketWidthUs;
    }

    double getMaxMs() const noexcept { return (double) getMaxUs() / 1000.0; }
    double getP99Ms() const noexcept { return (double) getP99Us() / 1000.0; }

private:
    std::atomic<int64_t> count { 0 };
    std::atomic<int64_t> maxUs { 0 };
    std::atomic<int> buckets[kNumBuckets + 1];
};

// RAII stopwatch for one callback invocation: construct at the top
// of the callback, let it record the elapsed time on destruction.
// Uses JUCE's high-resolution tick counter (cross-platform).
// A null stats pointer is a no-op, so call sites can pass an
// optional stats object without branching.
class CallbackTimer
{
public:
    explicit CallbackTimer (CallbackTimingStats* stats_) : stats (stats_)
    {
        if (stats != nullptr)
            startTicks = juce::Time::getHighResolutionTicks();
    }
    ~CallbackTimer()
    {
        if (stats != nullptr)
        {
            const int64_t endTicks = juce::Time::getHighResolutionTicks();
            const double ticksPerSecond = (double) juce::Time::getHighResolutionTicksPerSecond();
            if (ticksPerSecond > 0.0)
                stats->record ((int64_t) ((endTicks - startTicks) * 1000000.0 / ticksPerSecond));
        }
    }

private:
    CallbackTimingStats* stats;
    int64_t startTicks = 0;
};

class MmcsThreadRegistration
{
public:
    MmcsThreadRegistration() = default;
    ~MmcsThreadRegistration() { revert(); }

    MmcsThreadRegistration (const MmcsThreadRegistration&) = delete;
    MmcsThreadRegistration& operator= (const MmcsThreadRegistration&) = delete;

    // Register the calling thread with MMCSS "Pro Audio". Returns
    // true when the thread is registered (or when registration is
    // disabled / not applicable on this platform). Safe to call
    // repeatedly; re-registering first reverts the old registration.
    bool registerThread (bool enable)
    {
        revert();
        enabled = enable;
#if JUCE_WINDOWS
        if (enabled)
        {
            DWORD taskIndex = 0;
            handle = AvSetMmThreadCharacteristicsW (L"Pro Audio", &taskIndex);
            return handle != nullptr;
        }
#endif
        return true;
    }

    void revert()
    {
#if JUCE_WINDOWS
        if (handle != nullptr)
        {
            AvRevertMmThreadCharacteristics (handle);
            handle = nullptr;
        }
#endif
    }

    bool isRegistered() const noexcept
    {
#if JUCE_WINDOWS
        return handle != nullptr;
#else
        return false;
#endif
    }

private:
    bool enabled = false;
#if JUCE_WINDOWS
    HANDLE handle = nullptr;
#endif
};
