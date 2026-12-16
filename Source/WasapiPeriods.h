#pragma once

//==============================================================================
// WASAPI shared-mode engine periods (IAudioClient3).
//
// JUCE 8.0.8's Low Latency Mode calls GetSharedModeEnginePeriod and
// InitializeSharedAudioStream with the requested buffer size, but it
// passes the size raw: no rounding to a multiple of the fundamental
// period and no fallback, so an invalid size fails the device open
// outright. Plain WASAPI shared mode ignores the buffer size
// entirely (it always uses the default period, ~10 ms).
//
// This module queries the periods directly from the audio endpoint
// (min / default / fundamental / max, in frames) so Audinaut can:
//   - log them per device and show them in the UI status readout,
//   - round a requested buffer size to a valid period before
//     opening the device,
//   - fall back to the default period instead of failing the open.
//
// Note (verified 4 Dec 2026): the 2.1.0 readout's actualBufferSize is
// the endpoint buffer CAPACITY, not the engine period - it does not
// prove the period. These numbers come from the COM query, not from
// actualBufferSize.
//
// Windows only. On other platforms every query returns
// available == false.
//==============================================================================

#include <juce_core/juce_core.h>

struct WasapiEnginePeriods
{
    bool available = false;
    juce::String deviceName;
    juce::uint32 minFrames = 0;
    juce::uint32 defaultFrames = 0;
    juce::uint32 fundamentalFrames = 0;
    juce::uint32 maxFrames = 0;
    double sampleRate = 0.0; // mix-format sample rate, Hz (0 if unknown)
    juce::String error;

    // One-line summary for the status readout / log.
    juce::String toString() const;

    // Round a requested buffer size to a valid shared-mode period:
    // clamped to [min, max] and rounded to a multiple of the
    // fundamental period (rounding down if rounding up would
    // exceed max). If the periods are unavailable, returns the
    // requested size unchanged.
    static juce::uint32 roundToValid (juce::uint32 requested, const WasapiEnginePeriods& periods);

    // The buffer size Low Latency Mode should actually open with for
    // this device: the requested size rounded to a valid period, or
    // the default period if the request is invalid/unavailable.
    static juce::uint32 validOrDefault (juce::uint32 requested, const WasapiEnginePeriods& periods);
};

namespace WasapiPeriods
{
    // Query the shared-mode engine periods for one device, matched
    // by its friendly name (the name shown in Audinaut's device
    // dropdowns).
    WasapiEnginePeriods queryForDevice (const juce::String& deviceName, bool isInput);

    // Query every active endpoint (input or output).
    juce::Array<WasapiEnginePeriods> queryAll (bool isInput);
}
