// Dual-ASIO engine implementation - see DualAsio.h for the design.
//
// Windows-only: the ASIO driver code (COM, registry, IASIO) lives
// under JUCE_WINDOWS && JUCE_ASIO. Everywhere else the engine is a
// stub that reports itself unsupported, so the rest of the app
// compiles and runs unchanged.
#include "DualAsio.h"

#if JUCE_WINDOWS && JUCE_ASIO
#include <windows.h>
#include <iasiodrv.h>
// JUCE_ASIOCALLBACK is only #defined inside JUCE's own
// juce_ASIO_windows.cpp:45 - the ASIO callback declarations in
// this TU need the same __cdecl calling convention, or they parse
// as data members.
#ifndef JUCE_ASIOCALLBACK
#define JUCE_ASIOCALLBACK __cdecl
#endif
#endif

namespace
{
// Ring capacity: 16384 stereo frames (~371 ms at 44.1 kHz). The
// capacity is NOT the latency - the operating fill level is the
// controller's target (about 1 block of slack when the minimal-FIFO
// toggle is on, about 4 blocks when it is off). The capacity only
// has to be big enough that a burst of drift never overruns it.
constexpr int kRingCapacityFrames = 16384;

// Target fill levels, in frames. The minimal target must cover one
// output block plus the resampler's 2-frame lookahead plus jitter
// margin, so it is (output block + 64); the safe target is
// (4 x output block + 64). At the default 128-sample block that is
// 192 / 576 frames - about 1.5 / 4.5 blocks of slack.
int minimalTargetFill (int outputBlockSize) noexcept { return outputBlockSize + 64; }
int safeTargetFill (int outputBlockSize) noexcept    { return outputBlockSize * 4 + 64; }
}

//==============================================================================
// Engine implementation (pimpl). The public DualAsioEngine methods
// below forward to this.
//==============================================================================
struct DualAsioEngine::Impl
{
    DualAsioAudioPath path;
    DualAsioSettings settings;
    juce::String inName, outName;
    int bufferSize = 512;
    double sampleRate = 44100.0;
    void* windowHandle = nullptr;

    std::atomic<bool> running { false };
    std::atomic<bool> singleDevice { false };
    juce::String lastError;

    StereoRingBuffer ring;
    VariableRatioResampler resampler;
    DriftController controller;

    // Current step (input frames per output frame) as computed by
    // the controller, and the step actually applied by the
    // resampler (identical, except when the virtual clock is off,
    // when the applied step is exactly 1.0 and the measured step is
    // only displayed). Both are atomic: the output callback writes
    // them, the input callback reads them.
    std::atomic<double> measuredStep { 1.0 };
    std::atomic<double> appliedStep { 1.0 };
    std::atomic<int> xruns { 0 };
    std::atomic<int> inputBlockSize { 0 };
    std::atomic<int> outputBlockSize { 0 };
    std::atomic<double> actualRate { 0.0 };
    std::atomic<int> inputLatencySamples { 0 };
    std::atomic<int> outputLatencySamples { 0 };
    std::atomic<int64_t> inputFrameCounter { 0 };
    std::atomic<int> callbackCount { 0 };
    // Callback counts per driver (fix 2.2.1): the start-up sanity
    // check needs them separately - a single shared counter passes
    // when only the output driver calls back. In single-device mode
    // the one callback counts for both.
    std::atomic<int> inputCallbackCount { 0 };
    std::atomic<int> outputCallbackCount { 0 };
    // In-flight driver callbacks (fix 2.2.1): incremented on entry
    // to onBufferSwitch and decremented on exit, so stop() can drain
    // them before the driver objects are destroyed instead of
    // guessing with a fixed sleep.
    std::atomic<int> inFlightCallbacks { 0 };
    // Sample formats reported by the drivers at open time, for the
    // status line / log (fix 2.2.1). Written in start() on the
    // message thread before the engine runs; read from the UI.
    juce::String inSampleTypeName, outSampleTypeName;
    std::atomic<bool> resetRequested { false };

    // Settings as atomics so the UI thread can flip them live and
    // the audio callbacks read them without locks. The master
    // selection is the exception: it moves the resampler to the
    // other callback, so it needs an engine restart (see
    // setSettings()).
    std::atomic<bool> virtualClockOn { true };
    std::atomic<bool> masterIsInput { false };
    std::atomic<bool> minimalFifo { true };
    std::atomic<bool> mmcssOn { true };

    MmcsThreadRegistration mmcsIn, mmcsOut;
    // Set on the first callback of each driver thread so the MMCSS
    // registration happens exactly once per engine start
    // (registerThread() reverts first - calling it every callback
    // would churn the registration). Reset in closeDrivers().
    bool mmcsInAttempted = false, mmcsOutAttempted = false;

    // Scratch buffers, sized at start() to the driver block sizes.
    // The input and output callbacks run on DIFFERENT driver threads,
    // so each side has its own scratch (no shared mutable state).
    std::vector<float> scratchIn, scratchOut;

#if JUCE_WINDOWS && JUCE_ASIO
    struct AsioDriver;
    std::unique_ptr<AsioDriver> inDriver, outDriver;
#endif

    int targetFillFor (int outputBlock) const noexcept
    {
        return minimalFifo.load (std::memory_order_relaxed)
                   ? minimalTargetFill (outputBlock)
                   : safeTargetFill (outputBlock);
    }

    // ASIO callback entry points (called from the static callbacks
    // via DualAsioEngine::asioBufferSwitch() etc.). These run on the
    // driver threads - no locks, no allocations.
    void onBufferSwitch (int slot, int index);
    long onAsioMessage (int slot, long selector, long value);
    void onSampleRateChanged (int slot);
    bool resetIsRequested() const noexcept { return resetRequested.load (std::memory_order_relaxed); }
};

//==============================================================================
// Public engine API (all platforms; stubs where unsupported)
//==============================================================================
DualAsioEngine::DualAsioEngine() : impl (std::make_unique<Impl>()) {}
// NOTE: the destructor is defined at the end of this file, after the
// nested AsioDriver type is complete (the Impl holds unique_ptrs to
// it, so destroying the engine before the type is complete would
// fail to compile).

bool DualAsioEngine::isSupported()
{
#if JUCE_WINDOWS && JUCE_ASIO
    return true;
#else
    return false;
#endif
}

juce::String DualAsioEngine::getLastError() const { return impl->lastError; }
bool DualAsioEngine::isRunning() const { return impl->running.load (std::memory_order_relaxed); }
bool DualAsioEngine::isDual() const { return isRunning() && ! impl->singleDevice.load (std::memory_order_relaxed); }

double DualAsioEngine::getDriftPpm() const
{
    return (impl->measuredStep.load (std::memory_order_relaxed) - 1.0) * 1.0e6;
}
int DualAsioEngine::getFillFrames() const { return impl->ring.getNumReadable(); }
int DualAsioEngine::getTargetFillFrames() const { return impl->controller.getTargetFill(); }
int DualAsioEngine::getXruns() const { return impl->xruns.load (std::memory_order_relaxed); }
int DualAsioEngine::getInputBlockSize() const { return impl->inputBlockSize.load (std::memory_order_relaxed); }
int DualAsioEngine::getOutputBlockSize() const { return impl->outputBlockSize.load (std::memory_order_relaxed); }
double DualAsioEngine::getActualSampleRate() const { return impl->actualRate.load (std::memory_order_relaxed); }

bool DualAsioEngine::resetWasRequested()
{
    return impl->resetRequested.exchange (false, std::memory_order_relaxed);
}

int DualAsioEngine::getInputLatencySamples() const
{
    return impl->inputLatencySamples.load (std::memory_order_relaxed);
}

int DualAsioEngine::getOutputLatencySamples() const
{
    return impl->outputLatencySamples.load (std::memory_order_relaxed);
}

juce::String DualAsioEngine::getInputSampleType() const { return impl->inSampleTypeName; }
juce::String DualAsioEngine::getOutputSampleType() const { return impl->outSampleTypeName; }

bool DualAsioEngine::setSettings (const DualAsioSettings& settings)
{
    // Virtual clock and FIFO mode apply live. MMCSS applies on the
    // next start (the callback threads are registered at start).
    // The master selection moves the resampler to the other
    // callback, so it needs a restart - report that to the caller.
    const bool masterChanged = settings.masterIsInput != impl->masterIsInput.load (std::memory_order_relaxed);
    impl->virtualClockOn.store (settings.virtualClockOn, std::memory_order_relaxed);
    impl->masterIsInput.store (settings.masterIsInput, std::memory_order_relaxed);
    impl->minimalFifo.store (settings.minimalFifo, std::memory_order_relaxed);
    impl->mmcssOn.store (settings.mmcssOn, std::memory_order_relaxed);
    if (! masterChanged)
    {
        impl->controller.setTargetFill (impl->targetFillFor (impl->outputBlockSize.load (std::memory_order_relaxed)));
        impl->settings = settings;
    }
    else
    {
        impl->settings = settings;
    }
    return masterChanged;
}

#if ! (JUCE_WINDOWS && JUCE_ASIO)
// --- Stub engine: no ASIO SDK / not Windows -----------------------
// The app still compiles and runs; dual-ASIO simply is not offered
// (MainComponent only shows the type when isSupported() is true).
juce::StringArray DualAsioEngine::getDriverNames() { return {}; }

bool DualAsioEngine::start (const juce::String&, const juce::String&, int, double,
                            const DualAsioAudioPath&, const DualAsioSettings&, void*)
{
    impl->lastError = "Dual ASIO is only available on Windows with the ASIO SDK.";
    return false;
}

void DualAsioEngine::stop()
{
    impl->running.store (false, std::memory_order_relaxed);
}

void DualAsioEngine::closeDrivers()
{
    // No drivers exist on this platform.
}

#else
//==============================================================================
// Windows + ASIO SDK implementation
//==============================================================================
namespace
{
DualAsioEngine* g_activeEngine = nullptr;

// Sample-format conversion (ASIO driver formats -> float -1..1).
// Returns false for formats this engine does not support (big-endian
// and DSD types are rejected with a clear error at open time).
bool asioSampleToFloat (const void* src, ASIOSampleType type, float& out) noexcept
{
    switch (type)
    {
        case ASIOSTInt16LSB:
        {
            const int16_t v = *static_cast<const int16_t*> (src);
            out = (float) v * (1.0f / 32768.0f);
            return true;
        }
        case ASIOSTInt32LSB:
        {
            const int32_t v = *static_cast<const int32_t*> (src);
            out = (float) ((double) v * (1.0 / 2147483648.0));
            return true;
        }
        case ASIOSTInt32LSB24:
        {
            const int32_t v = *static_cast<const int32_t*> (src);
            out = (float) ((double) (v >> 8) * (1.0 / 8388608.0));
            return true;
        }
        case ASIOSTInt24LSB:
        {
            const auto* b = static_cast<const uint8_t*> (src);
            int32_t v = (int32_t) (b[0] | (b[1] << 8) | (b[2] << 16));
            if ((v & 0x800000) != 0)
                v -= 0x1000000;
            out = (float) ((double) v * (1.0 / 8388608.0));
            return true;
        }
        case ASIOSTFloat32LSB:
            out = *static_cast<const float*> (src);
            return true;
        case ASIOSTFloat64LSB:
            out = (float) *static_cast<const double*> (src);
            return true;
        default:
            return false;
    }
}

void floatToAsioSample (float v, void* dst, ASIOSampleType type) noexcept
{
    const float clamped = juce::jlimit (-1.0f, 1.0f, v);
    switch (type)
    {
        case ASIOSTInt16LSB:
            *static_cast<int16_t*> (dst) = (int16_t) juce::jlimit (-32768.0f, 32767.0f, clamped * 32768.0f);
            break;
        case ASIOSTInt32LSB:
            *static_cast<int32_t*> (dst) = (int32_t) juce::jlimit (-2147483648.0, 2147483647.0, (double) clamped * 2147483648.0);
            break;
        case ASIOSTInt32LSB24:
            *static_cast<int32_t*> (dst) = (int32_t) juce::jlimit (-8388608.0, 8388607.0, (double) clamped * 8388608.0) << 8;
            break;
        case ASIOSTInt24LSB:
        {
            auto* b = static_cast<uint8_t*> (dst);
            int32_t iv = (int32_t) juce::jlimit (-8388608.0, 8388607.0, (double) clamped * 8388608.0);
            b[0] = (uint8_t) (iv & 0xFF);
            b[1] = (uint8_t) ((iv >> 8) & 0xFF);
            b[2] = (uint8_t) ((iv >> 16) & 0xFF);
            break;
        }
        case ASIOSTFloat32LSB:
            *static_cast<float*> (dst) = clamped;
            break;
        case ASIOSTFloat64LSB:
            *static_cast<double*> (dst) = (double) clamped;
            break;
        default:
            break;
    }
}

int asioSampleSize (ASIOSampleType type) noexcept
{
    switch (type)
    {
        case ASIOSTInt16LSB: case ASIOSTInt16MSB: return 2;
        case ASIOSTInt24LSB: case ASIOSTInt24MSB: return 3;
        case ASIOSTInt32LSB: case ASIOSTInt32MSB:
        case ASIOSTInt32LSB24: case ASIOSTInt32MSB24:
        case ASIOSTFloat32LSB: case ASIOSTFloat32MSB: return 4;
        case ASIOSTFloat64LSB: case ASIOSTFloat64MSB: return 8;
        default: return 0;
    }
}

juce::String asioTypeName (ASIOSampleType type)
{
    switch (type)
    {
        case ASIOSTInt16LSB: return "Int16LSB";
        case ASIOSTInt24LSB: return "Int24LSB";
        case ASIOSTInt32LSB: return "Int32LSB";
        case ASIOSTInt32LSB24: return "Int32LSB24";
        case ASIOSTFloat32LSB: return "Float32LSB";
        case ASIOSTFloat64LSB: return "Float64LSB";
        case ASIOSTInt16MSB: return "Int16MSB";
        case ASIOSTInt24MSB: return "Int24MSB";
        case ASIOSTInt32MSB: return "Int32MSB";
        case ASIOSTInt32MSB24: return "Int32MSB24";
        case ASIOSTFloat32MSB: return "Float32MSB";
        case ASIOSTFloat64MSB: return "Float64MSB";
        default: return "unknown (" + juce::String ((int) type) + ")";
    }
}

// True when the engine can convert this format in both directions
// (see dualAsioSampleFormatSupported in DualAsio.h).
bool asioSampleSupported (ASIOSampleType type) noexcept
{
    return dualAsioSampleFormatSupported ((int) type);
}

// SEH guards: __try cannot be used in a member function of a class
// whose members need destruction (MSVC C2712), so the guarded driver
// calls live in free functions that hold no C++ objects. A driver
// that faults inside one of these calls fails the call instead of
// taking the app down with it.
//
// Convention (v2.2.1): every guard returns false when the driver
// faulted inside the call (SEH caught); on true, the out-param
// holds the driver's ASIOError. The caller turns a fault into a
// clear error naming the driver and the call - a fault inside a
// vendor driver must never kill the app.
bool asioDisposeBuffersGuarded (IASIO* asio, ASIOError& result) noexcept
{
    __try { result = asio->disposeBuffers(); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool asioReleaseGuarded (IASIO* asio) noexcept
{
    __try { asio->Release(); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool asioStopGuarded (IASIO* asio) noexcept
{
    __try { asio->stop(); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool asioInitGuarded (IASIO* asio, void* windowHandle, ASIOError& result) noexcept
{
    // init() returns ASIOBool (0 = failed), not an ASIOError.
    __try { result = (asio->init (windowHandle) != 0) ? ASE_OK : ASE_HWMalfunction; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool asioGetErrorMessageGuarded (IASIO* asio, char* message) noexcept
{
    __try { asio->getErrorMessage (message); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool asioGetChannelsGuarded (IASIO* asio, long* numInputs, long* numOutputs, ASIOError& result) noexcept
{
    __try { result = asio->getChannels (numInputs, numOutputs); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool asioGetSampleRateGuarded (IASIO* asio, ASIOSampleRate* rate, ASIOError& result) noexcept
{
    __try { result = asio->getSampleRate (rate); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool asioSetSampleRateGuarded (IASIO* asio, ASIOSampleRate rate, ASIOError& result) noexcept
{
    __try { result = asio->setSampleRate (rate); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool asioGetBufferSizeGuarded (IASIO* asio, long* minSize, long* maxSize, long* preferredSize,
                               long* granularity, ASIOError& result) noexcept
{
    __try { result = asio->getBufferSize (minSize, maxSize, preferredSize, granularity); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool asioGetLatenciesGuarded (IASIO* asio, long* inputLatency, long* outputLatency, ASIOError& result) noexcept
{
    __try { result = asio->getLatencies (inputLatency, outputLatency); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool asioGetChannelInfoGuarded (IASIO* asio, ASIOChannelInfo* info, ASIOError& result) noexcept
{
    __try { result = asio->getChannelInfo (info); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool asioCreateBuffersGuarded (IASIO* asio, ASIOBufferInfo* infos, long numChannels,
                               long bufferSize, ASIOCallbacks* callbacks, ASIOError& result) noexcept
{
    __try { result = asio->createBuffers (infos, numChannels, bufferSize, callbacks); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool asioStartGuarded (IASIO* asio, ASIOError& result) noexcept
{
    __try { result = asio->start(); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// RAII in-flight counter for the driver callbacks (see the teardown
// drain in closeDrivers()).
struct InFlightGuard
{
    explicit InFlightGuard (std::atomic<int>& counter) noexcept : count (counter)
    { count.fetch_add (1, std::memory_order_acquire); }
    ~InFlightGuard() noexcept { count.fetch_sub (1, std::memory_order_release); }
    InFlightGuard (const InFlightGuard&) = delete;
    InFlightGuard& operator= (const InFlightGuard&) = delete;
    std::atomic<int>& count;
};

// 0 = driver created, 1 = CoCreateInstance failed (no crash),
// 2 = crashed inside CoCreateInstance / the driver.
int createAsioDriverGuarded (const CLSID& clsid, IASIO** asioOut) noexcept
{
    __try
    {
        if (CoCreateInstance (clsid, nullptr, CLSCTX_INPROC_SERVER, clsid,
                              reinterpret_cast<void**> (asioOut)) != S_OK
            || *asioOut == nullptr)
            return 1;
        return 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *asioOut = nullptr;
        return 2;
    }
}

// Registry: HKLM\SOFTWARE\ASIO, one subkey per driver. The subkey
// name is the driver name; its "CLSID" value is the COM class id.
// Mirrors JUCE's ASIOAudioIODeviceType::scanForDevices (which only
// reads the 64-bit hive - a 64-bit app sees it).
bool findDriverClsid (const juce::String& driverName, CLSID& clsid)
{
    HKEY hk = nullptr;
    if (RegOpenKeyExW (HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ, &hk) != ERROR_SUCCESS)
        return false;

    bool found = false;
    const auto wideName = driverName.toWideCharPointer();
    HKEY sub = nullptr;
    if (RegOpenKeyExW (hk, wideName, 0, KEY_READ, &sub) == ERROR_SUCCESS)
    {
        wchar_t clsidText[64] = {};
        DWORD size = sizeof (clsidText);
        if (RegQueryValueExW (sub, L"CLSID", nullptr, nullptr,
                              reinterpret_cast<LPBYTE> (clsidText), &size) == ERROR_SUCCESS)
        {
            if (CLSIDFromString (clsidText, &clsid) == S_OK)
            {
                // The class must have an InprocServer32 (a real
                // driver DLL) - same check JUCE does.
                HKEY clsKey = nullptr;
                if (RegOpenKeyExW (HKEY_CLASSES_ROOT, L"CLSID", 0, KEY_READ, &clsKey) == ERROR_SUCCESS)
                {
                    HKEY serverKey = nullptr;
                    if (RegOpenKeyExW (clsKey, clsidText, 0, KEY_READ, &serverKey) == ERROR_SUCCESS)
                    {
                        HKEY inproc = nullptr;
                        if (RegOpenKeyExW (serverKey, L"InprocServer32", 0, KEY_READ, &inproc) == ERROR_SUCCESS)
                        {
                            found = true;
                            RegCloseKey (inproc);
                        }
                        RegCloseKey (serverKey);
                    }
                    RegCloseKey (clsKey);
                }
            }
        }
        RegCloseKey (sub);
    }
    RegCloseKey (hk);
    return found;
}

} // namespace

//==============================================================================
// One ASIO driver instance (input side, output side, or both when the
// user picks the same driver for in and out).
//==============================================================================
struct DualAsioEngine::Impl::AsioDriver
{
    IASIO* asio = nullptr;
    CLSID clsid {};
    juce::String name;
    long numInputs = 0, numOutputs = 0;
    long minSize = 0, maxSize = 0, preferredSize = 0, granularity = 0;
    int blockSize = 0;
    double sampleRate = 0.0;
    ASIOBufferInfo infos[4] = {};
    ASIOSampleType inType[2]  = { ASIOSTInt16LSB, ASIOSTInt16LSB };
    ASIOSampleType outType[2] = { ASIOSTInt16LSB, ASIOSTInt16LSB };
    int numInUsed = 0, numOutUsed = 0;
    long inputLatency = 0, outputLatency = 0;
    bool buffersCreated = false;
    bool started = false;

    ~AsioDriver() { destroy(); }

    void destroy()
    {
        if (asio != nullptr)
        {
            if (buffersCreated)
            {
                ASIOError disposeResult = ASE_OK;
                asioDisposeBuffersGuarded (asio, disposeResult);
                buffersCreated = false;
            }
            asioReleaseGuarded (asio);
            asio = nullptr;
        }
    }

    bool open (const juce::String& driverName, const CLSID& id, void* windowHandle,
               double wantedRate, int wantedBlockSize, juce::String& error)
    {
        name = driverName;
        clsid = id;

        const int created = createAsioDriverGuarded (clsid, &asio);
        if (created == 2)
        {
            error = "ASIO driver '" + driverName + "' crashed while opening.";
            asio = nullptr;
            return false;
        }
        if (created != 0 || asio == nullptr)
        {
            error = "Could not create ASIO driver '" + driverName + "' (CoCreateInstance failed).";
            return false;
        }

        ASIOError initResult = ASE_OK;
        if (! asioInitGuarded (asio, windowHandle, initResult))
        {
            error = "ASIO driver '" + driverName + "' crashed while initialising.";
            destroy();
            return false;
        }
        if (initResult != ASE_OK)
        {
            char msg[512] = {};
            if (asioGetErrorMessageGuarded (asio, msg) && msg[0] != 0)
            {
                error = "ASIO driver '" + driverName + "' failed to initialise: " + juce::String (msg);
            }
            else
            {
                error = "ASIO driver '" + driverName + "' failed to initialise. "
                      "The driver may already be in use by another application, "
                      "or the device may not be connected.";
            }
            destroy();
            return false;
        }

        ASIOError channelsResult = ASE_OK;
        if (! asioGetChannelsGuarded (asio, &numInputs, &numOutputs, channelsResult))
        {
            error = "ASIO driver '" + driverName + "' crashed while reporting its channels.";
            destroy();
            return false;
        }
        if (channelsResult != ASE_OK)
        {
            error = "ASIO driver '" + driverName + "' did not report its channels.";
            destroy();
            return false;
        }

        // Sample rate: the two drivers must share the nominal rate.
        ASIOSampleRate rate = 0.0;
        ASIOError rateResult = ASE_OK;
        if (! asioGetSampleRateGuarded (asio, &rate, rateResult))
        {
            error = "ASIO driver '" + driverName + "' crashed while reporting its sample rate.";
            destroy();
            return false;
        }
        if (rateResult != ASE_OK)
        {
            error = "ASIO driver '" + driverName + "' did not report its sample rate.";
            destroy();
            return false;
        }
        sampleRate = rate;
        if (std::abs (sampleRate - wantedRate) > 0.5)
        {
            ASIOError setRateResult = ASE_OK;
            if (! asioSetSampleRateGuarded (asio, wantedRate, setRateResult))
            {
                error = "ASIO driver '" + driverName + "' crashed while setting its sample rate.";
                destroy();
                return false;
            }
            ASIOError reRateResult = ASE_OK;
            if (! asioGetSampleRateGuarded (asio, &rate, reRateResult))
            {
                error = "ASIO driver '" + driverName + "' crashed while reporting its sample rate.";
                destroy();
                return false;
            }
            if (setRateResult != ASE_OK || reRateResult != ASE_OK
                || std::abs ((double) rate - wantedRate) > 0.5)
            {
                error = "ASIO driver '" + driverName + "' cannot run at "
                      + juce::String ((int) wantedRate) + " Hz (it runs at "
                      + juce::String (sampleRate, 1) + " Hz). Both devices must share a sample rate.";
                destroy();
                return false;
            }
            sampleRate = rate;
        }

        ASIOError bufferSizeResult = ASE_OK;
        if (! asioGetBufferSizeGuarded (asio, &minSize, &maxSize, &preferredSize, &granularity, bufferSizeResult))
        {
            error = "ASIO driver '" + driverName + "' crashed while reporting its buffer sizes.";
            destroy();
            return false;
        }
        if (bufferSizeResult != ASE_OK)
        {
            error = "ASIO driver '" + driverName + "' did not report its buffer sizes.";
            destroy();
            return false;
        }

        blockSize = clampBlockSize (wantedBlockSize);
        ASIOError latenciesResult = ASE_OK;
        if (! asioGetLatenciesGuarded (asio, &inputLatency, &outputLatency, latenciesResult))
        {
            error = "ASIO driver '" + driverName + "' crashed while reporting its latencies.";
            destroy();
            return false;
        }
        return true;
    }

    // Clamp the requested block size to what this driver accepts
    // (mirrors JUCE's readBufferSizes / addBufferSizes logic).
    int clampBlockSize (int requested) const noexcept
    {
        if (requested < (int) minSize || requested > (int) maxSize)
            return (int) preferredSize;
        if (granularity >= 0)
        {
            const int g = juce::jmax (1, (int) granularity);
            return (requested / g) * g;
        }
        // granularity < 0: sizes must be powers of two.
        int s = 1;
        while ((s << 1) <= requested)
            s <<= 1;
        return juce::jmax ((int) minSize, s);
    }

    // Create buffers for the given channel counts (channels 0,1 -
    // stereo 1+2, as in the JUCE path). isInputDriver selects
    // whether the infos are input or output channels.
    bool createBuffers (int numIn, int numOut, ASIOCallbacks& callbacks, juce::String& error)
    {
        numInUsed = numIn;
        numOutUsed = numOut;
        const int total = numIn + numOut;
        int n = 0;
        for (int i = 0; i < numIn; ++i)
        {
            infos[n].isInput = ASIOTrue;
            infos[n].channelNum = i;
            infos[n].buffers[0] = infos[n].buffers[1] = nullptr;
            ++n;
        }
        for (int i = 0; i < numOut; ++i)
        {
            infos[n].isInput = ASIOFalse;
            infos[n].channelNum = i;
            infos[n].buffers[0] = infos[n].buffers[1] = nullptr;
            ++n;
        }
        // Only release buffers this driver actually created (a fresh
        // driver has none - disposing them anyway is unusual usage
        // and some drivers mishandle it). The return value is
        // checked, not ignored.
        if (buffersCreated)
        {
            ASIOError disposeResult = ASE_OK;
            if (! asioDisposeBuffersGuarded (asio, disposeResult))
            {
                error = "ASIO driver '" + name + "' crashed while releasing its buffers.";
                return false;
            }
            buffersCreated = false;
        }
        ASIOError createResult = ASE_OK;
        if (! asioCreateBuffersGuarded (asio, infos, total, blockSize, &callbacks, createResult))
        {
            error = "ASIO driver '" + name + "' crashed while creating buffers.";
            return false;
        }
        if (createResult != ASE_OK)
        {
            // Retry at the driver's preferred size (some drivers
            // reject anything else despite reporting a range).
            // Clear any partially-created buffers from the first
            // attempt before retrying.
            blockSize = (int) preferredSize;
            ASIOError retryDisposeResult = ASE_OK;
            if (! asioDisposeBuffersGuarded (asio, retryDisposeResult))
            {
                error = "ASIO driver '" + name + "' crashed while releasing buffers.";
                return false;
            }
            if (! asioCreateBuffersGuarded (asio, infos, total, blockSize, &callbacks, createResult)
                || createResult != ASE_OK)
            {
                error = "ASIO driver '" + name + "' could not create buffers at "
                      + juce::String (blockSize) + " samples. "
                      "The driver may already be in use by another application.";
                return false;
            }
        }
        buffersCreated = true;

        // Channel formats, for the sample conversion.
        for (int i = 0; i < numIn; ++i)
        {
            ASIOChannelInfo ci = {};
            ci.channel = i;
            ci.isInput = ASIOTrue;
            ASIOError infoResult = ASE_OK;
            if (! asioGetChannelInfoGuarded (asio, &ci, infoResult))
            {
                error = "ASIO driver '" + name + "' crashed while reporting its input channel info.";
                return false;
            }
            if (infoResult == ASE_OK)
                inType[i] = ci.type;
            // Reject any format the converter cannot handle (v2.2.1):
            // the old check only rejected zero-size formats, so an
            // MSB format passed the check and then converted to
            // silence - the engine ran with flat meters and no error.
            if (! asioSampleSupported (inType[i]))
            {
                error = "ASIO driver '" + name + "' input channel " + juce::String (i + 1)
                      + " uses sample format " + asioTypeName (inType[i])
                      + ", which this engine does not support.";
                return false;
            }
        }
        for (int i = 0; i < numOut; ++i)
        {
            ASIOChannelInfo ci = {};
            ci.channel = i;
            ci.isInput = ASIOFalse;
            ASIOError infoResult = ASE_OK;
            if (! asioGetChannelInfoGuarded (asio, &ci, infoResult))
            {
                error = "ASIO driver '" + name + "' crashed while reporting its output channel info.";
                return false;
            }
            if (infoResult == ASE_OK)
                outType[i] = ci.type;
            if (! asioSampleSupported (outType[i]))
            {
                error = "ASIO driver '" + name + "' output channel " + juce::String (i + 1)
                      + " uses sample format " + asioTypeName (outType[i])
                      + ", which this engine does not support.";
                return false;
            }
        }
        return true;
    }

    bool start (juce::String& error)
    {
        ASIOError startResult = ASE_OK;
        if (! asioStartGuarded (asio, startResult))
        {
            error = "ASIO driver '" + name + "' crashed while starting.";
            return false;
        }
        if (startResult != ASE_OK)
        {
            error = "ASIO driver '" + name + "' failed to start. "
                  "The driver may already be in use by another application.";
            return false;
        }
        started = true;
        return true;
    }

    void stop()
    {
        if (asio != nullptr && started)
        {
            asioStopGuarded (asio);
            started = false;
        }
    }
};

//==============================================================================
// Static ASIO callbacks. ASIO gives the callbacks no user data, so
// they dispatch through the one active engine (there is only ever
// one DualAsioEngine, owned by MainComponent). Slot 0 = input
// driver, slot 1 = output driver. Mirrors JUCE's per-slot template
// dispatch (ASIOCallbackFunctions<N>).
//==============================================================================
namespace
{
template <int Slot>
struct EngineAsioCallbacks
{
    static void JUCE_ASIOCALLBACK bufferSwitch (long index, ASIOBool)
    {
        DualAsioEngine::asioBufferSwitch (Slot, index);
    }
    static ASIOTime* JUCE_ASIOCALLBACK bufferSwitchTimeInfo (ASIOTime* t, long index, ASIOBool)
    {
        DualAsioEngine::asioBufferSwitch (Slot, index);
        return t;
    }
    static long JUCE_ASIOCALLBACK asioMessage (long selector, long value, void*, double*)
    {
        return DualAsioEngine::asioMessage (Slot, selector, value);
    }
    static void JUCE_ASIOCALLBACK sampleRateChanged (ASIOSampleRate)
    {
        DualAsioEngine::asioSampleRateChanged (Slot);
    }
    static void fill (ASIOCallbacks& cb) noexcept
    {
        cb.bufferSwitch = &bufferSwitch;
        cb.asioMessage = &asioMessage;
        cb.bufferSwitchTimeInfo = &bufferSwitchTimeInfo;
        cb.sampleRateDidChange = &sampleRateChanged;
    }
};

void fillCallbacksForSlot (ASIOCallbacks& cb, int slot)
{
    if (slot == 0) EngineAsioCallbacks<0>::fill (cb);
    else           EngineAsioCallbacks<1>::fill (cb);
}
} // namespace

//==============================================================================
// Static dispatch from the ASIO callbacks (public only because the
// static callbacks need to call them; not for general use)
//==============================================================================
void DualAsioEngine::asioBufferSwitch (int slot, long index)
{
    if (g_activeEngine != nullptr)
        g_activeEngine->impl->onBufferSwitch (slot, (int) index);
}

long DualAsioEngine::asioMessage (int slot, long selector, long value)
{
    if (g_activeEngine != nullptr)
        return g_activeEngine->impl->onAsioMessage (slot, selector, value);
    return 0;
}

void DualAsioEngine::asioSampleRateChanged (int slot)
{
    if (g_activeEngine != nullptr)
        g_activeEngine->impl->onSampleRateChanged (slot);
}

//==============================================================================
// Windows implementation: driver enumeration, start/stop, callbacks
// (inside the #else of the stub #if above)
//==============================================================================

juce::StringArray DualAsioEngine::getDriverNames()
{
    juce::StringArray names;
    HKEY hk = nullptr;
    if (RegOpenKeyExW (HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ, &hk) != ERROR_SUCCESS)
        return names;

    wchar_t keyName[256] = {};
    int index = 0;
    while (RegEnumKeyW (hk, index++, keyName, 256) == ERROR_SUCCESS)
    {
        const juce::String driverName (keyName);
        CLSID clsid;
        if (findDriverClsid (driverName, clsid))
            names.add (driverName);
    }
    RegCloseKey (hk);
    return names;
}

void DualAsioEngine::closeDrivers()
{
    if (impl->inDriver != nullptr)
        impl->inDriver->stop();
    if (impl->outDriver != nullptr)
        impl->outDriver->stop();
    // Drain: wait for any in-flight driver callback to finish before
    // the driver objects are destroyed. The old fixed 20 ms sleep
    // was a guess - a callback that entered just before stop() could
    // still be running after it and would dereference the freed
    // drivers. Bounded so a wedged driver cannot hang the UI.
    for (int i = 0; i < 500; ++i)
    {
        if (impl->inFlightCallbacks.load (std::memory_order_acquire) == 0)
            break;
        juce::Thread::sleep (1);
    }
    impl->inDriver.reset();
    impl->outDriver.reset();
    impl->mmcsIn.revert();
    impl->mmcsOut.revert();
    impl->mmcsInAttempted = false;
    impl->mmcsOutAttempted = false;
}

bool DualAsioEngine::start (const juce::String& inDriverName, const juce::String& outDriverName,
                            int bufferSize, double sampleRate,
                            const DualAsioAudioPath& path, const DualAsioSettings& settings,
                            void* windowHandle)
{
    if (isRunning())
        stop();

    impl->lastError.clear();
    if (inDriverName.isEmpty() || outDriverName.isEmpty())
    {
        impl->lastError = "No ASIO input/output device selected.";
        return false;
    }
    if (bufferSize < 8 || bufferSize > 32768)
    {
        impl->lastError = "Buffer size " + juce::String (bufferSize) + " is out of range (8-32768).";
        return false;
    }
    if (sampleRate <= 0.0)
    {
        impl->lastError = "Invalid sample rate.";
        return false;
    }

    impl->inName = inDriverName;
    impl->outName = outDriverName;
    impl->bufferSize = bufferSize;
    impl->sampleRate = sampleRate;
    impl->path = path;
    impl->settings = settings;
    impl->windowHandle = windowHandle;
    impl->virtualClockOn.store (settings.virtualClockOn, std::memory_order_relaxed);
    impl->masterIsInput.store (settings.masterIsInput, std::memory_order_relaxed);
    impl->minimalFifo.store (settings.minimalFifo, std::memory_order_relaxed);
    impl->mmcssOn.store (settings.mmcssOn, std::memory_order_relaxed);
    impl->ring.initialise (kRingCapacityFrames);
    impl->resampler.reset();
    impl->controller.reset (impl->targetFillFor (bufferSize));
    impl->xruns.store (0, std::memory_order_relaxed);
    impl->callbackCount.store (0, std::memory_order_relaxed);
    impl->inputCallbackCount.store (0, std::memory_order_relaxed);
    impl->outputCallbackCount.store (0, std::memory_order_relaxed);
    impl->inFlightCallbacks.store (0, std::memory_order_relaxed);
    impl->inSampleTypeName.clear();
    impl->outSampleTypeName.clear();
    impl->resetRequested.store (false, std::memory_order_relaxed);
    impl->inputFrameCounter.store (0, std::memory_order_relaxed);
    impl->measuredStep.store (1.0, std::memory_order_relaxed);
    impl->appliedStep.store (1.0, std::memory_order_relaxed);

    CLSID inClsid, outClsid;
    if (! findDriverClsid (inDriverName, inClsid))
    {
        impl->lastError = "ASIO driver \"" + inDriverName + "\" was not found in the registry.";
        return false;
    }
    if (! findDriverClsid (outDriverName, outClsid))
    {
        impl->lastError = "ASIO driver \"" + outDriverName + "\" was not found in the registry.";
        return false;
    }

    const bool single = (inDriverName == outDriverName);
    impl->singleDevice.store (single, std::memory_order_relaxed);
    juce::String error;

    if (single)
    {
        impl->inDriver = std::make_unique<Impl::AsioDriver>();
        if (! impl->inDriver->open (inDriverName, inClsid, windowHandle, sampleRate, bufferSize, error))
        {
            impl->lastError = error;
            impl->inDriver.reset();
            return false;
        }
        if (impl->inDriver->numInputs < 1 || impl->inDriver->numOutputs < 1)
        {
            impl->lastError = "ASIO driver \"" + inDriverName + "\" has no input or no output channels.";
            impl->inDriver.reset();
            return false;
        }
        ASIOCallbacks cb;
        EngineAsioCallbacks<0>::fill (cb);
        const int numIn = juce::jmin (2, (int) impl->inDriver->numInputs);
        const int numOut = juce::jmin (2, (int) impl->inDriver->numOutputs);
        if (! impl->inDriver->createBuffers (numIn, numOut, cb, error))
        {
            impl->lastError = error;
            impl->inDriver.reset();
            return false;
        }
        impl->inputBlockSize.store (impl->inDriver->blockSize, std::memory_order_relaxed);
        impl->outputBlockSize.store (impl->inDriver->blockSize, std::memory_order_relaxed);
        impl->actualRate.store (impl->inDriver->sampleRate, std::memory_order_relaxed);
        impl->inputLatencySamples.store (impl->inDriver->inputLatency, std::memory_order_relaxed);
        impl->outputLatencySamples.store (impl->inDriver->outputLatency, std::memory_order_relaxed);
    }
    else
    {
        impl->inDriver = std::make_unique<Impl::AsioDriver>();
        if (! impl->inDriver->open (inDriverName, inClsid, windowHandle, sampleRate, bufferSize, error))
        {
            impl->lastError = error;
            impl->inDriver.reset();
            return false;
        }
        if (impl->inDriver->numInputs < 1)
        {
            impl->lastError = "ASIO driver \"" + inDriverName + "\" has no input channels.";
            impl->inDriver.reset();
            return false;
        }
        impl->outDriver = std::make_unique<Impl::AsioDriver>();
        if (! impl->outDriver->open (outDriverName, outClsid, windowHandle, sampleRate, bufferSize, error))
        {
            impl->lastError = error;
            impl->inDriver.reset();
            impl->outDriver.reset();
            return false;
        }
        if (impl->outDriver->numOutputs < 1)
        {
            impl->lastError = "ASIO driver \"" + outDriverName + "\" has no output channels.";
            impl->inDriver.reset();
            impl->outDriver.reset();
            return false;
        }
        ASIOCallbacks inCb, outCb;
        EngineAsioCallbacks<0>::fill (inCb);
        EngineAsioCallbacks<1>::fill (outCb);
        const int numIn = juce::jmin (2, (int) impl->inDriver->numInputs);
        const int numOut = juce::jmin (2, (int) impl->outDriver->numOutputs);
        if (! impl->inDriver->createBuffers (numIn, 0, inCb, error)
            || ! impl->outDriver->createBuffers (0, numOut, outCb, error))
        {
            impl->lastError = error;
            impl->inDriver.reset();
            impl->outDriver.reset();
            return false;
        }
        impl->inputBlockSize.store (impl->inDriver->blockSize, std::memory_order_relaxed);
        impl->outputBlockSize.store (impl->outDriver->blockSize, std::memory_order_relaxed);
        impl->actualRate.store (impl->outDriver->sampleRate, std::memory_order_relaxed);
        impl->inputLatencySamples.store (impl->inDriver->inputLatency, std::memory_order_relaxed);
        impl->outputLatencySamples.store (impl->outDriver->outputLatency, std::memory_order_relaxed);
    }

    // Sample formats, for the status line and the log (v2.2.1) - so
    // a wrong format is visible instead of silent. In the dual path
    // the input driver only opened input channels and the output
    // driver only opened output channels; in the single path the one
    // driver opened both.
    impl->inSampleTypeName = asioTypeName (impl->inDriver->inType[0]);
    impl->outSampleTypeName = asioTypeName (single ? impl->inDriver->outType[0]
                                                   : impl->outDriver->outType[0]);
    juce::Logger::writeToLog ("Dual ASIO: input '" + impl->inName + "' sample format "
                              + impl->inSampleTypeName + ", output '" + impl->outName
                              + "' sample format " + impl->outSampleTypeName + ".");

    // Scratch buffers (one block each side, plus headroom).
    impl->scratchIn.assign ((size_t) (impl->inputBlockSize.load() * 2 + 16), 0.0f);
    impl->scratchOut.assign ((size_t) (impl->outputBlockSize.load() * 2 + 16), 0.0f);
    impl->controller.reset (impl->targetFillFor (impl->outputBlockSize.load()));
    impl->resampler.reset();

    // Register as the active engine BEFORE starting the drivers, so
    // the first callback has somewhere to go.
    g_activeEngine = this;
    impl->running.store (true, std::memory_order_relaxed);

    if (single)
    {
        if (! impl->inDriver->start (error))
        {
            impl->lastError = error;
            stop();
            return false;
        }
    }
    else
    {
        if (! impl->inDriver->start (error))
        {
            impl->lastError = error;
            stop();
            return false;
        }
        // Prime the ring to the controller's target fill before the
        // output driver starts, so the first output callback has a
        // full block to pull (avoids a startup underrun burst).
        const int target = impl->targetFillFor (impl->outputBlockSize.load());
        for (int i = 0; i < 50; ++i)
        {
            if (impl->ring.getNumReadable() >= target)
                break;
            juce::Thread::sleep (10);
        }
        if (! impl->outDriver->start (error))
        {
            impl->lastError = error;
            stop();
            return false;
        }
    }

    // Sanity check: BOTH drivers must actually call back. A driver
    // that starts "successfully" but never delivers a buffer would
    // otherwise leave the user with silence and no explanation.
    // (The input and output counts are separate - a single shared
    // counter would pass when only the output driver calls back.)
    const int startIn = impl->inputCallbackCount.load (std::memory_order_relaxed);
    const int startOut = impl->outputCallbackCount.load (std::memory_order_relaxed);
    for (int i = 0; i < 100; ++i)
    {
        if (dualAsioCallbacksHealthy (startIn, impl->inputCallbackCount.load (std::memory_order_relaxed),
                                      startOut, impl->outputCallbackCount.load (std::memory_order_relaxed)))
            break;
        juce::Thread::sleep (10);
    }
    const bool inOk = impl->inputCallbackCount.load (std::memory_order_relaxed) > startIn;
    const bool outOk = impl->outputCallbackCount.load (std::memory_order_relaxed) > startOut;
    if (! inOk || ! outOk)
    {
        if (! inOk && ! outOk)
            impl->lastError = "ASIO drivers started but never called back - the devices may be in use by another app.";
        else if (! inOk)
            impl->lastError = "ASIO input driver '" + impl->inName + "' started but never called back - the input device may be in use by another app.";
        else
            impl->lastError = "ASIO output driver '" + impl->outName + "' started but never called back - the output device may be in use by another app.";
        stop();
        return false;
    }
    return true;
}

void DualAsioEngine::stop()
{
    const bool wasRunning = impl->running.exchange (false, std::memory_order_relaxed);
    // Clear the static dispatch FIRST, so no new driver callback can
    // reach this engine while it is being torn down; callbacks
    // already in flight are drained in closeDrivers().
    if (g_activeEngine == this)
        g_activeEngine = nullptr;
    if (wasRunning)
        closeDrivers();
}

//==============================================================================
// The audio callbacks. All three entry points run on the driver
// threads: no locks, no allocations, no UI or file calls.
//==============================================================================
void DualAsioEngine::Impl::onBufferSwitch (int slot, int index)
{
    // Count this callback as in-flight until it returns, so stop()
    // can drain it before destroying the drivers.
    InFlightGuard inFlight (inFlightCallbacks);
    if (! running.load (std::memory_order_relaxed))
        return;
    // Per-driver callback counts (v2.2.1): the start-up check needs
    // to know that BOTH drivers called back. In single-device mode
    // the one callback counts for both directions.
    if (singleDevice.load (std::memory_order_relaxed))
    {
        inputCallbackCount.fetch_add (1, std::memory_order_relaxed);
        outputCallbackCount.fetch_add (1, std::memory_order_relaxed);
    }
    else if (slot == 0)
    {
        inputCallbackCount.fetch_add (1, std::memory_order_relaxed);
    }
    else
    {
        outputCallbackCount.fetch_add (1, std::memory_order_relaxed);
    }
    callbackCount.fetch_add (1, std::memory_order_relaxed);

    const bool routingOn = path.routingOn != nullptr && path.routingOn->load (std::memory_order_relaxed);
    const float inGainLin = path.inputGain != nullptr ? path.inputGain->load (std::memory_order_relaxed) : 1.0f;
    const float outGainLin = path.outputVolume != nullptr ? path.outputVolume->load (std::memory_order_relaxed) : 1.0f;
    const bool inMuted = path.inputMuted != nullptr && path.inputMuted->load (std::memory_order_relaxed);
    const bool outMuted = path.outputMuted != nullptr && path.outputMuted->load (std::memory_order_relaxed);

    if (singleDevice.load (std::memory_order_relaxed))
    {
        // One driver for both directions: straight passthrough on
        // its own thread, exactly like the JUCE single-device path.
        // MMCSS registration happens once per engine start.
        if (! mmcsInAttempted)
        {
            mmcsInAttempted = true;
            mmcsIn.registerThread (mmcssOn.load (std::memory_order_relaxed));
        }
        CallbackTimer timer (path.timingOut);

        AsioDriver& drv = *inDriver;
        const int n = drv.blockSize;
        const int numIn = drv.numInUsed;
        const int numOut = drv.numOutUsed;
        float peakIn = 0.0f, peakOut = 0.0f;

        for (int i = 0; i < n; ++i)
        {
            float s[2];
            for (int ch = 0; ch < 2; ++ch)
            {
                const int srcCh = (ch < numIn) ? ch : 0;
                float v = 0.0f;
                asioSampleToFloat ((const char*) drv.infos[srcCh].buffers[index] + i * asioSampleSize (drv.inType[srcCh]),
                                   drv.inType[srcCh], v);
                s[ch] = (routingOn && ! inMuted) ? v * inGainLin : 0.0f;
                peakIn = juce::jmax (peakIn, std::abs (s[ch]));
            }
            for (int ch = 0; ch < 2; ++ch)
            {
                const float o = (routingOn && ! outMuted) ? s[ch] * outGainLin : 0.0f;
                peakOut = juce::jmax (peakOut, std::abs (o));
                if (ch < numOut)
                    floatToAsioSample (o, (char*) drv.infos[numIn + ch].buffers[index] + i * asioSampleSize (drv.outType[ch]),
                                       drv.outType[ch]);
            }
        }
        if (path.inPeak != nullptr)
            path.inPeak->store (peakIn, std::memory_order_relaxed);
        if (path.outPeak != nullptr)
            path.outPeak->store (peakOut, std::memory_order_relaxed);
        return;
    }

    if (slot == 0)
    {
        // ---- Input driver thread --------------------------------
        // MMCSS registration happens once per engine start.
        if (! mmcsInAttempted)
        {
            mmcsInAttempted = true;
            mmcsIn.registerThread (mmcssOn.load (std::memory_order_relaxed));
        }
        CallbackTimer timer (path.timingIn);

        AsioDriver& drv = *inDriver;
        const int n = drv.blockSize;
        const int numIn = drv.numInUsed;
        float peakIn = 0.0f;

        for (int i = 0; i < n; ++i)
        {
            for (int ch = 0; ch < 2; ++ch)
            {
                const int srcCh = (ch < numIn) ? ch : 0;
                float v = 0.0f;
                asioSampleToFloat ((const char*) drv.infos[srcCh].buffers[index] + i * asioSampleSize (drv.inType[srcCh]),
                                   drv.inType[srcCh], v);
                const float g = (routingOn && ! inMuted) ? v * inGainLin : 0.0f;
                scratchIn[(size_t) (i * 2 + ch)] = g;
                peakIn = juce::jmax (peakIn, std::abs (g));
            }
        }
        if (path.inPeak != nullptr)
            path.inPeak->store (peakIn, std::memory_order_relaxed);

        // The input side pushes even before routingOn is set (the
        // engine starts a moment before MainComponent flips it), so
        // the ring is already primed when the output callback starts
        // pulling. The output side is what gates the audio.
        if (masterIsInput.load (std::memory_order_relaxed))
        {
            // Input is master: resample the input stream to the
            // output clock here and push the result into the ring.
            const double step = appliedStep.load (std::memory_order_relaxed);
            const int64_t blockStart = inputFrameCounter.fetch_add (n, std::memory_order_relaxed);
            bool overran = false;
            resampler.setRatio (step);
            resampler.push (scratchIn.data(), n, blockStart, ring, overran);
            if (overran)
                xruns.fetch_add (1, std::memory_order_relaxed);
        }
        else
        {
            // Output is master: the raw input stream goes into the
            // ring, and the output callback resamples it.
            if (ring.pushUpTo (scratchIn.data(), n) < n)
                xruns.fetch_add (1, std::memory_order_relaxed);
        }
        return;
    }

    // ---- Output driver thread -----------------------------------
    // MMCSS registration happens once per engine start.
    if (! mmcsOutAttempted)
    {
        mmcsOutAttempted = true;
        mmcsOut.registerThread (mmcssOn.load (std::memory_order_relaxed));
    }
    CallbackTimer timer (path.timingOut);

    AsioDriver& drv = *outDriver;
    const int n = drv.blockSize;
    const int numOut = drv.numOutUsed;
    float peakOut = 0.0f;

    // Drift measurement and control, every output callback.
    const int fillBefore = ring.getNumReadable();
    if (masterIsInput.load (std::memory_order_relaxed))
    {
        // The output reads the ring as-is; the controller's step is
        // applied by the INPUT callback's resampler instead.
        const double step = controller.update (fillBefore);
        measuredStep.store (step, std::memory_order_relaxed);
        appliedStep.store (virtualClockOn.load (std::memory_order_relaxed) ? step : 1.0,
                           std::memory_order_relaxed);
        const int got = routingOn ? ring.readUpTo (scratchOut.data(), n) : 0;
        for (int i = got; i < n; ++i)
        {
            scratchOut[(size_t) (i * 2)] = 0.0f;
            scratchOut[(size_t) (i * 2 + 1)] = 0.0f;
        }
        if (routingOn && got < n)
            xruns.fetch_add (1, std::memory_order_relaxed);
    }
    else
    {
        // Output is master: resample the input stream to this clock.
        const double step = controller.update (fillBefore);
        measuredStep.store (step, std::memory_order_relaxed);
        const double applied = virtualClockOn.load (std::memory_order_relaxed) ? step : 1.0;
        appliedStep.store (applied, std::memory_order_relaxed);
        int got = 0;
        bool underran = false;
        if (routingOn)
        {
            resampler.setRatio (applied);
            got = resampler.pull (ring, scratchOut.data(), n, underran);
        }
        for (int i = got; i < n; ++i)
        {
            scratchOut[(size_t) (i * 2)] = 0.0f;
            scratchOut[(size_t) (i * 2 + 1)] = 0.0f;
        }
        if (routingOn && got < n)
            xruns.fetch_add (1, std::memory_order_relaxed);
    }

    for (int i = 0; i < n; ++i)
    {
        for (int ch = 0; ch < 2; ++ch)
        {
            const float v = (routingOn && ! outMuted) ? scratchOut[(size_t) (i * 2 + ch)] * outGainLin : 0.0f;
            peakOut = juce::jmax (peakOut, std::abs (v));
            if (ch < numOut)
                floatToAsioSample (v, (char*) drv.infos[ch].buffers[index] + i * asioSampleSize (drv.outType[ch]),
                                   drv.outType[ch]);
        }
    }
    if (path.outPeak != nullptr)
        path.outPeak->store (peakOut, std::memory_order_relaxed);
}

long DualAsioEngine::Impl::onAsioMessage (int /*slot*/, long selector, long value)
{
    switch (selector)
    {
        case kAsioSelectorSupported:
            if (value == kAsioResetRequest || value == kAsioEngineVersion || value == kAsioResyncRequest
                || value == kAsioLatenciesChanged || value == kAsioSupportsInputMonitor || value == kAsioOverload)
                return 1;
            return 0;
        case kAsioEngineVersion:
            return 2;
        case kAsioBufferSizeChange:
        case kAsioResetRequest:
        case kAsioResyncRequest:
            // The driver changed something out from under us
            // (buffer size, sample rate, device reset). The UI
            // restarts routing when it sees this flag.
            resetRequested.store (true, std::memory_order_relaxed);
            return 1;
        case kAsioLatenciesChanged:
            return 1;
        case kAsioOverload:
            xruns.fetch_add (1, std::memory_order_relaxed);
            return 1;
        default:
            return 0;
    }
}

void DualAsioEngine::Impl::onSampleRateChanged (int /*slot*/)
{
    // The driver changed sample rate; restart routing to re-open
    // at the new rate.
    resetRequested.store (true, std::memory_order_relaxed);
}

#endif // ! (JUCE_WINDOWS && JUCE_ASIO) - end of the Windows section

//==============================================================================
// Destructor (defined here, after the nested AsioDriver type is
// complete - the Impl holds unique_ptrs to it)
//==============================================================================
DualAsioEngine::~DualAsioEngine()
{
    stop();
}
