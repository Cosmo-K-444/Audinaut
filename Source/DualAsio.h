#pragma once

// Audinaut v2.2.1 - dual-ASIO engine with virtual clock.
//
// Opens TWO native ASIO drivers at once (any input driver + any
// output driver the user picks - not fixed to MPC/Scarlett) using
// the Steinberg ASIO SDK directly, outside JUCE's AudioDeviceManager
// (JUCE's ASIO support is single-device: input and output must be
// the same driver, and it asserts if they differ). The two drivers
// run on their own clocks, so the engine bridges them with a
// lock-free ring buffer and a variable-ratio resampler:
//
//   * The MASTER device sets the pace (output by default, input if
//     the user flips the master toggle). The other stream is
//     resampled to the master's clock.
//   * Drift is measured from the ring-buffer fill level. A slow
//     controller nudges the resample ratio within +-0.2% so the
//     pitch shift stays inaudible; the correction is slow on
//     purpose (seconds), so it never wobbles the pitch.
//   * Virtual clock OFF = raw bridge: the resampler runs at exactly
//     1.0, no correction. Drift then accumulates until the ring
//     under/overruns and clicks - that is the specified OFF
//     behaviour, useful for comparison.
//   * Both devices run at the same nominal sample rate (44.1 kHz
//     by default, whatever the user picks); the resampler only
//     corrects clock drift, it never converts sample rates.
//
// Windows-only: on macOS/Linux (or a Windows build without the ASIO
// SDK) the engine reports isSupported() == false and start() fails
// with a clear error - the rest of the app is unaffected.
//
// Threading: the input driver's bufferSwitch runs on the input
// driver's thread and only writes the ring; the output driver's
// bufferSwitch runs on the output driver's thread and only reads
// it. The resampler state belongs to whichever callback does the
// resampling. Gain/volume/mute/routing are read through atomics
// owned by MainComponent. No locks, no allocations in either
// callback. The single-device case (same driver for in and out)
// opens the driver once and runs a direct passthrough callback -
// no ring, no resampler, no bridge.
#include <juce_audio_devices/juce_audio_devices.h>
#include <juce_core/juce_core.h>
#include <atomic>
#include <cmath>
#include <memory>
#include <vector>
#include "AudioStats.h"

//==============================================================================
// Platform-independent helpers (also exercised by the Linux smoke
// test, where the Windows-only engine below compiles to a stub).
//
// Sample formats: the ASIO sample-type codes below are the
// ASIOSampleType values from the Steinberg ASIO SDK 2.3 (asio.h):
//   Int16LSB=16, Int24LSB=17, Int32LSB=18, Float32LSB=19,
//   Float64LSB=20, Int32LSB24=27.
// The engine can only convert those six (little-endian PCM). Every
// other format - all MSB (big-endian) types, the 16/18/20-bit
// aligned 32-bit types, DSD - is rejected at open time with a clear
// error instead of converting to silence.
//==============================================================================
// True when the engine can convert this ASIO sample format in both
// directions (ASIO driver format -> float -> ASIO driver format).
inline bool dualAsioSampleFormatSupported (int asioSampleTypeCode) noexcept
{
    switch (asioSampleTypeCode)
    {
        case 16: case 17: case 18: case 19: case 20: case 27: return true;
        default: return false;
    }
}

// Start-up sanity check for the driver callbacks: both drivers must
// have called back (in single-device mode the one driver covers
// both directions, and the engine counts its callbacks for both).
// A single shared counter would pass when only the output driver
// calls back, leaving the user with silence and no explanation.
inline bool dualAsioCallbacksHealthy (int inBefore, int inAfter,
                                      int outBefore, int outAfter) noexcept
{
    return inAfter > inBefore && outAfter > outBefore;
}

//==============================================================================
// Lock-free single-producer / single-consumer ring buffer of stereo
// float frames (interleaved L,R). Capacity is a power of two.
// Frame indices are monotonic int64 counters, so the buffer never
// wraps its accounting - only the storage slots wrap.
//==============================================================================
class StereoRingBuffer
{
public:
    void initialise (int capacityFrames)
    {
        int cap = 64;
        while (cap < capacityFrames)
            cap <<= 1;
        capacity = cap;
        mask = cap - 1;
        storage.assign ((size_t) capacity * 2, 0.0f);
        writePos.store (0, std::memory_order_relaxed);
        readPos.store (0, std::memory_order_relaxed);
    }

    int getCapacity() const noexcept { return capacity; }

    int getNumReadable() const noexcept
    {
        const int64_t n = writePos.load (std::memory_order_acquire)
                        - readPos.load (std::memory_order_acquire);
        return (int) juce::jlimit<int64_t> (0, capacity, n);
    }

    int getNumWritable() const noexcept { return capacity - getNumReadable(); }

    // Push up to numFrames interleaved stereo frames. Returns the
    // number actually pushed (less than requested when the ring is
    // full - the caller counts the rest as dropped).
    int pushUpTo (const float* interleaved, int numFrames)
    {
        const int writable = getNumWritable();
        const int n = juce::jmin (numFrames, writable);
        for (int i = 0; i < n; ++i)
        {
            const int64_t slot = (writePos.load (std::memory_order_relaxed) + i) & mask;
            storage[(size_t) slot * 2]     = interleaved[i * 2];
            storage[(size_t) slot * 2 + 1] = interleaved[i * 2 + 1];
        }
        if (n > 0)
            writePos.fetch_add (n, std::memory_order_release);
        return n;
    }

    // Read up to numFrames interleaved stereo frames into dest.
    // Returns the number actually read (less than requested when
    // the ring holds fewer frames - the caller zero-fills the rest
    // and counts the shortfall as an underrun).
    int readUpTo (float* interleaved, int numFrames)
    {
        const int readable = getNumReadable();
        const int n = juce::jmin (numFrames, readable);
        for (int i = 0; i < n; ++i)
        {
            const int64_t slot = (readPos.load (std::memory_order_relaxed) + i) & mask;
            interleaved[i * 2]     = storage[(size_t) slot * 2];
            interleaved[i * 2 + 1] = storage[(size_t) slot * 2 + 1];
        }
        if (n > 0)
            readPos.fetch_add (n, std::memory_order_release);
        return n;
    }

    // Read one stereo frame at an absolute frame index (must be in
    // [readPos, writePos)). No bounds check - the caller guarantees it.
    void peekFrame (int64_t absoluteIndex, float& left, float& right) const noexcept
    {
        const int64_t slot = absoluteIndex & mask;
        left  = storage[(size_t) slot * 2];
        right = storage[(size_t) slot * 2 + 1];
    }

    void advanceRead (int numFrames) noexcept
    {
        if (numFrames > 0)
            readPos.fetch_add (numFrames, std::memory_order_release);
    }

    int64_t getWritePos() const noexcept { return writePos.load (std::memory_order_acquire); }
    int64_t getReadPos()  const noexcept { return readPos.load (std::memory_order_acquire); }

    void reset() noexcept
    {
        writePos.store (0, std::memory_order_relaxed);
        readPos.store (0, std::memory_order_relaxed);
    }

private:
    std::vector<float> storage;
    int capacity = 0;
    int64_t mask = 0;
    std::atomic<int64_t> writePos { 0 };
    std::atomic<int64_t> readPos  { 0 };
};

//==============================================================================
// Variable-ratio resampler (Catmull-Rom 4-point interpolation).
//
// ratio = input frames consumed per output frame. ratio == 1.0 is a
// bit-exact passthrough (Catmull-Rom at an integer position returns
// the sample itself). Small ratio errors (drift correction is
// < 0.2%) are inaudible; Catmull-Rom keeps the high end intact
// where plain linear interpolation would dull it.
//
// Two directions, one class:
//   * pull(): output side reads from the ring (output is master).
//     The resampler's position is an absolute frame index into the
//     ring; the ring's read pointer trails one frame behind it so
//     the frame at floor(pos)-1 stays available.
//   * push(): input side writes into the ring (input is master).
//     The resampler converts a contiguous input block into output
//     frames; the last two frames of each block are kept as history
//     so interpolation at the block boundary works.
//==============================================================================
class VariableRatioResampler
{
public:
    void reset()
    {
        pos = 0.0;
        ratio = 1.0;
        blockStart = 0;
        history[0][0] = history[0][1] = 0.0f;
        history[1][0] = history[1][1] = 0.0f;
    }

    void setRatio (double r) noexcept { ratio = r; }
    double getRatio() const noexcept { return ratio; }
    double getPosition() const noexcept { return pos; }

    // Pull numOutputFrames from the ring into dest (interleaved
    // stereo). Returns the number of frames actually produced; the
    // rest of dest is filled with silence and underran is set when
    // the ring did not hold enough input. On underrun the position
    // jumps to the newest available data so the stream stays live
    // instead of falling further behind.
    int pull (StereoRingBuffer& ring, float* dest, int numOutputFrames, bool& underran)
    {
        underran = false;
        int produced = 0;
        for (int i = 0; i < numOutputFrames; ++i)
        {
            const double p = pos + (double) i * ratio;
            const int64_t base = (int64_t) std::floor (p);
            if (base + 2 >= ring.getWritePos())
            {
                underran = true;
                break;
            }
            const double t = p - (double) base;
            float s[4][2];
            for (int k = -1; k <= 2; ++k)
                ring.peekFrame (base + k, s[k + 1][0], s[k + 1][1]);
            for (int ch = 0; ch < 2; ++ch)
                dest[i * 2 + ch] = (float) catmullRom (s[0][ch], s[1][ch], s[2][ch], s[3][ch], t);
            ++produced;
        }
        if (underran)
        {
            // Skip to the newest data: the next frame uses the last
            // fully available position. The skipped input is gone -
            // that is the click of an underrun, and it is better
            // than letting the delay grow without bound.
            const int64_t newest = ring.getWritePos() - 2;
            pos = juce::jmax (pos, (double) newest);
            for (int i = produced; i < numOutputFrames; ++i)
            {
                dest[i * 2] = 0.0f;
                dest[i * 2 + 1] = 0.0f;
            }
        }
        else
        {
            pos += (double) numOutputFrames * ratio;
        }
        // Keep one frame of history in the ring for the next call.
        const int64_t keepFrom = (int64_t) std::floor (pos) - 1;
        const int64_t unread = ring.getReadPos();
        if (keepFrom > unread)
            ring.advanceRead ((int) (keepFrom - unread));
        return produced;
    }

    // Convert numInputFrames (contiguous, interleaved stereo) into
    // output frames and push them into the ring. Returns the number
    // of frames pushed; overran is set when the ring could not take
    // them all. blockStart is the absolute frame index of in[0].
    int push (const float* in, int numInputFrames, int64_t absoluteBlockStart,
              StereoRingBuffer& ring, bool& overran)
    {
        overran = false;
        blockStart = absoluteBlockStart;
        int totalPushed = 0;
        // Produce in chunks of 1024 frames (8 KB on the stack - safe
        // on a driver thread) and push each chunk into the ring.
        float out[2048];
        for (;;)
        {
            int produced = 0;
            while (produced < 1024)
            {
                const double p = pos + (double) produced * ratio;
                const int64_t base = (int64_t) std::floor (p);
                if (base + 2 >= absoluteBlockStart + numInputFrames)
                    break;
                const double t = p - (double) base;
                float s[4][2];
                for (int k = -1; k <= 2; ++k)
                {
                    const int64_t idx = base + k;
                    if (idx < absoluteBlockStart)
                    {
                        // History: frames blockStart-2 and blockStart-1.
                        const int h = (int) (idx - (absoluteBlockStart - 2));
                        s[k + 1][0] = history[juce::jlimit (0, 1, h)][0];
                        s[k + 1][1] = history[juce::jlimit (0, 1, h)][1];
                    }
                    else
                    {
                        const int64_t off = idx - absoluteBlockStart;
                        s[k + 1][0] = in[off * 2];
                        s[k + 1][1] = in[off * 2 + 1];
                    }
                }
                for (int ch = 0; ch < 2; ++ch)
                    out[produced * 2 + ch] = (float) catmullRom (s[0][ch], s[1][ch], s[2][ch], s[3][ch], t);
                ++produced;
            }
            if (produced == 0)
                break;
            pos += (double) produced * ratio;
            const int pushed = ring.pushUpTo (out, produced);
            totalPushed += pushed;
            if (pushed < produced)
            {
                overran = true;
                break;
            }
            if (produced < 1024)
                break; // input block exhausted
        }
        // Remember the tail of this block as history for the next.
        if (numInputFrames >= 2)
        {
            history[0][0] = in[(numInputFrames - 2) * 2];
            history[0][1] = in[(numInputFrames - 2) * 2 + 1];
            history[1][0] = in[(numInputFrames - 1) * 2];
            history[1][1] = in[(numInputFrames - 1) * 2 + 1];
        }
        else if (numInputFrames == 1)
        {
            history[0][0] = history[1][0];
            history[0][1] = history[1][1];
            history[1][0] = in[0];
            history[1][1] = in[1];
        }
        return totalPushed;
    }

private:
    static double catmullRom (double s0, double s1, double s2, double s3, double t) noexcept
    {
        const double t2 = t * t;
        const double t3 = t2 * t;
        return 0.5 * ((2.0 * s1)
                      + (-s0 + s2) * t
                      + (2.0 * s0 - 5.0 * s1 + 4.0 * s2 - s3) * t2
                      + (-s0 + 3.0 * s1 - 3.0 * s2 + s3) * t3);
    }

    double pos = 0.0;    // absolute input-frame position of the next output frame
    double ratio = 1.0;  // input frames consumed per output frame
    int64_t blockStart = 0;
    float history[2][2] = {}; // frames at blockStart-2, blockStart-1 (push mode)
};

//==============================================================================
// Drift controller: turns the ring-buffer fill level into a resample
// ratio. Slow on purpose - the error is smoothed with a ~1.5 s time
// constant, so the ratio never chases callback jitter and the pitch
// never wobbles. The ratio is clamped to +-0.2% (+-2000 ppm), far
// above real crystal drift (< 200 ppm) and small enough to be
// inaudible as a pitch shift (~3.5 cents at the clamp).
//
// step = input frames per output frame. Fill above target means the
// input clock is fast relative to the output, so the step grows and
// the resampler consumes input faster.
//==============================================================================
class DriftController
{
public:
    void reset (int targetFillFrames) noexcept
    {
        targetFill = targetFillFrames;
        smoothedError = 0.0;
        step = 1.0;
    }

    void setTargetFill (int targetFillFrames) noexcept { targetFill = targetFillFrames; }

    // Call once per callback with the current fill. Returns the
    // step (input frames per output frame) to use.
    double update (int fillFrames) noexcept
    {
        const double error = (double) (fillFrames - targetFill);
        smoothedError += (error - smoothedError) * 0.002;
        step = 1.0 + juce::jlimit (-0.002, 0.002, smoothedError * 3.0e-6);
        return step;
    }

    double getStep() const noexcept { return step; }
    double getDriftPpm() const noexcept { return (step - 1.0) * 1.0e6; }
    int getTargetFill() const noexcept { return targetFill; }

private:
    double smoothedError = 0.0;
    double step = 1.0;
    int targetFill = 128;
};

//==============================================================================
// Audio path: atomics owned by MainComponent, shared with the engine
// so the ASIO callbacks can apply gain/volume and report peaks
// without any locking.
//==============================================================================
struct DualAsioAudioPath
{
    const std::atomic<float>* inputGain = nullptr;    // linear
    const std::atomic<float>* outputVolume = nullptr; // linear
    const std::atomic<bool>* inputMuted = nullptr;
    const std::atomic<bool>* outputMuted = nullptr;
    const std::atomic<bool>* routingOn = nullptr;
    std::atomic<float>* inPeak = nullptr;
    std::atomic<float>* outPeak = nullptr;
    CallbackTimingStats* timingIn = nullptr;  // optional, may be null
    CallbackTimingStats* timingOut = nullptr; // optional, may be null
};

struct DualAsioSettings
{
    bool virtualClockOn = true; // resample + drift correction
    bool masterIsInput = false; // false = output device is master
    bool minimalFifo = true;    // true = ~1 block slack, false = ~4 blocks
    bool mmcssOn = true;        // MMCSS "Pro Audio" on the callback threads
};

//==============================================================================
// Dual-ASIO engine. See the file header for the design.
//==============================================================================
class DualAsioEngine
{
public:
    DualAsioEngine();
    ~DualAsioEngine();

    static bool isSupported(); // Windows + ASIO SDK at build time
    static juce::StringArray getDriverNames(); // ASIO driver names; empty if unsupported

    bool start (const juce::String& inDriver, const juce::String& outDriver,
                int bufferSize, double sampleRate,
                const DualAsioAudioPath& path, const DualAsioSettings& settings,
                void* windowHandle = nullptr);
    void stop();
    bool isRunning() const;
    bool isDual() const; // true when two different drivers are bridged
    juce::String getLastError() const;

    // Live settings: virtual clock and FIFO mode apply immediately;
    // the master selection needs a restart of the engine (the
    // resampler moves to the other callback) - setSettings() reports
    // whether a restart is needed, and the caller performs it.
    // Returns true when the new settings need an engine restart.
    bool setSettings (const DualAsioSettings& settings);

    // Stats (safe from any thread):
    double getDriftPpm() const;       // measured clock difference, ppm
    int getFillFrames() const;        // current ring fill, frames
    int getTargetFillFrames() const;
    int getXruns() const;
    int getInputBlockSize() const;
    int getOutputBlockSize() const;
    double getActualSampleRate() const;
    int getInputLatencySamples() const;
    int getOutputLatencySamples() const;
    // Sample formats reported by the drivers at open time ("Int32LSB"
    // etc.) - empty when the engine is not running. Shown in the
    // status line at Start so a wrong format is visible instead of
    // silent.
    juce::String getInputSampleType() const;
    juce::String getOutputSampleType() const;
    // True when a driver asked for a reset (buffer-size change,
    // resync, sample-rate change). MainComponent polls this on its
    // timer and restarts routing when it is set. Reading it clears it.
    bool resetWasRequested();

    // Internal: called by the static ASIO callbacks only (ASIO gives
    // the callbacks no user data, so they dispatch through the one
    // active engine). Not for general use.
    static void asioBufferSwitch (int slot, long index);
    static long asioMessage (int slot, long selector, long value);
    static void asioSampleRateChanged (int slot);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;

    // Windows only: stop both drivers and destroy them (defined in
    // the Windows section of DualAsio.cpp; a no-op stub elsewhere).
    void closeDrivers();

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (DualAsioEngine)
};
