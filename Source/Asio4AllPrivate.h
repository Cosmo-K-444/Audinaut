#pragma once

// ASIO4ALL Private API v2.0 integration (Audinaut v2.2.4, constants
// corrected in v2.2.5 - see below).
//
// Lets a preset capture and restore ASIO4ALL's own panel settings
// (which WDM devices are powered on, per-device buffer size, latency
// compensation, resample flag) so switching presets flips the
// ASIO4ALL panel too - no manual panel setup.
//
// Sources (read 11 Dec 2026, asio4all.org):
//   * "Private API v2.0" - https://asio4all.org/about/developer-resources/private-api-v2-0/
//     Interface IA4APRIVATE, CLSID {A26078C5-2840-4726-B427-E60FC8FEE403},
//     CoCreateInstance(IID_IASIO, 0, 1, IID_IA4APRIVATE, ...), methods
//     iA4APrivateGetVersion / Enumerate / EnumSetCallback /
//     Get|SetDeviceProperty / Get|SetInterfaceProperty /
//     Get|SetPinProperty, properties only inside the enumeration
//     callback, Enumerate only while the driver is idle, errors
//     A4A_PRIVATE_NOERROR / ERR_ENUM_REENTRY / ERR_DRIVER_NOT_IDLE /
//     ERR_NO_SUCH_OBJECT / ERR_ILLEGAL_ARGUMENT, and the device /
//     interface / pin property lists (dwFlags, lpszName, ...).
//   * "Version 2.22" - Private API covers all 2.x versions from 2.9;
//     no private COM interface for native ARM64.
//
// THE HEADER PROBLEM, AND THE REA FIX (v2.2.5):
// The official header COMMON\iaa4aprv.h is NOT in the Steinberg
// ASIO SDK and no public copy could be found when v2.2.4 was built,
// so v2.2.4 reconstructed the flag bits from the order the official
// doc lists them. That reconstruction was WRONG. On 11 Dec 2026 the
// real ASIO4ALL 2.22 binary (asio4all64.dll, extracted, not
// installed) was reverse-engineered with REA 7.0.0 + Ghidra 12.2
// (notes: goals/audinaut-daw-routing-app/hidden_files/
// rea-asio4all-private-api.md). Confirmed: IID, vtable order, method
// signatures, property ids 0-11 / 0-3 / 0-5, success code 0.
// Corrected in v2.2.5, with binary proof in the REA notes:
//   * ENABLED = 0x80000000 (device/interface/pin), FORCESRC =
//     0x00020000, HWBUFFER 0x00010000, FORCE16 0x00040000,
//     RTAUDIO 0x00080000, PULLMODE 0x00200000, RUNNING 0x10000000,
//     ERROR 0x20000000, AVAILABLE 0x40000000. These also match
//     ASIO4ALL's official User Registry Settings doc.
//   * Error codes 0xA4AE0001 / 0002 / 1001 / 2001 (not 1/2/3/4).
//   * String properties return a const char* pointer (size 8),
//     they do not fill a text buffer.
//   * Enumerate returns an error code (not void); dwDataFlow is
//     1 = out, 2 = in.
//   * The IA4APRIVATE GUID is an IID only, not a registered CLSID,
//     so the v2.2.4 CoCreateInstance fallback using it as a CLSID
//     could never work and is removed. The registered driver CLSID
//     (HKLM\SOFTWARE\ASIO) route is the correct one.
// Two safety nets stay, now as defence in depth rather than the
// only thing between a guess and the user's panel:
//   1. Build time: windows-build.ps1 looks for an official
//      iaa4aprv.h on the PC and ABORTS on a flag-value mismatch
//      against the REA-confirmed values above.
//   2. Runtime: a4aApplySnapshot() never writes unless
//      a4aVerifySnapshot() passes on a fresh capture - the ENABLED
//      bit must discriminate (at least one device on, one off) and
//      device-level ENABLED must agree with every interface-level
//      ENABLED. Writes are read-modify-write (only ENABLED and
//      FORCESRC change) and only for devices that differ, and the
//      panel is re-read afterwards to confirm it stuck.
// v2.2.5 buffer fix: loading an ASIO/ASIO4ALL preset also sets the
// ASIO4ALL per-device buffer (dwBufferSize) to the preset's buffer
// size on the enabled devices, even when the preset has no captured
// <Asio4All> section (e.g. the seeded "PC -> Sample") and even when
// ASIO4ALL shows the hourglass (device enabled but inactive / not
// started). The buffer is re-applied once more just before routing
// starts, while the driver is still idle (the Private API only
// enumerates while idle, so it cannot be applied after Start).
//
// Windows-only: the COM capture/apply code is #if JUCE_WINDOWS.
// The data model, XML serialisation, merge plan and verification
// predicate are platform-independent and are unit-tested by the
// smoke test on every platform. Mac presets never touch this -
// BlackHole / CoreAudio have no ASIO4ALL.
// The registry route is deliberately NOT used: ASIO4ALL's own docs
// say not all information is loaded from / written back to the
// registry, so editing those keys is undocumented and
// version-dependent.

#include <juce_core/juce_core.h>
#include <optional>
#include <vector>

//==============================================================================
// Interface definition (shape REA-confirmed against the ASIO4ALL
// 2.22 binary - see the header comment above): IUnknown +
// GetVersion, Enumerate, EnumSetCallback, Get/SetDeviceProperty,
// Get/SetInterfaceProperty, Get/SetPinProperty, in that order.
// x64 has a single calling
// convention, so __stdcall vs __cdecl does not matter here; the
// callback type is a plain function pointer for the same reason.
//==============================================================================
#if JUCE_WINDOWS
struct IA4APrivate
{
    struct VTable
    {
        long (__stdcall *QueryInterface) (void*, const void* riid, void** ppv);
        unsigned long (__stdcall *AddRef) (void*);
        unsigned long (__stdcall *Release) (void*);
        unsigned long (__stdcall *GetVersion) (void*);
        int (__stdcall *Enumerate) (void*); // returns an A4AError (REA-confirmed)
        void* (__stdcall *EnumSetCallback) (void*, int (*callback) (void*), void* cbData);
        int (__stdcall *GetDeviceProperty) (void*, int property, long device,
                                            void* buffer, long bufferSize);
        int (__stdcall *SetDeviceProperty) (void*, int property, long device,
                                            void* buffer, long bufferSize);
        int (__stdcall *GetInterfaceProperty) (void*, int property, long device,
                                               long interfaceIndex, void* buffer,
                                               long bufferSize);
        int (__stdcall *SetInterfaceProperty) (void*, int property, long device,
                                               long interfaceIndex, void* buffer,
                                               long bufferSize);
        int (__stdcall *GetPinProperty) (void*, int property, long device,
                                         long interfaceIndex, long pin,
                                         void* buffer, long bufferSize);
        int (__stdcall *SetPinProperty) (void*, int property, long device,
                                         long interfaceIndex, long pin,
                                         void* buffer, long bufferSize);
    };

    VTable* lpVtbl;
};

// IID_IA4APRIVATE, from the official doc ("The interface CLSID
// (in CLSID.cpp) is {A26078C5-2840-4726-B427-E60FC8FEE403}").
inline constexpr unsigned long a4aIidData1 = 0xA26078C5ul;
inline constexpr unsigned short a4aIidData2 = 0x2840;
inline constexpr unsigned short a4aIidData3 = 0x4726;
inline constexpr unsigned char a4aIidData4[8] = { 0xB4, 0x27, 0xE6, 0x0F, 0xC8, 0xFE, 0xE4, 0x03 };
#endif

// Property ids, in doc order, REA-confirmed against the binary
// (device 0-11, interface 0-3, pin 0-5; undocumented extras exist
// beyond those and are not used).
enum A4ADeviceProperty
{
    kA4A_Device_dwFlags = 0,
    kA4A_Device_lpszName,
    kA4A_Device_lpszVendorName,
    kA4A_Device_lpszServiceName,
    kA4A_Device_lpszLocationInfo,
    kA4A_Device_lpszDeviceID,
    kA4A_Device_dwBusNumber,
    kA4A_Device_dwKsBuffers,
    kA4A_Device_dwIoDelay,
    kA4A_Device_dwInputComp,
    kA4A_Device_dwOutputComp,
    kA4A_Device_dwBufferSize
};

enum A4AInterfaceProperty
{
    kA4A_Interface_dwFlags = 0,
    kA4A_Interface_lpszName,
    kA4A_Interface_pSPDIDD,
    kA4A_Interface_dwProperties
};

enum A4APinProperty
{
    kA4A_Pin_dwFlags = 0,
    kA4A_Pin_dwDataFlow,
    kA4A_Pin_dwMaxChannels,
    kA4A_Pin_dwMaxBits,
    kA4A_Pin_dwMinSR,
    kA4A_Pin_dwMaxSR
};

// Error codes, REA-confirmed return values from the 2.22 binary
// (v2.2.4 assumed 1/2/3/4 - wrong; the device loop must break on
// kA4A_ErrNoSuchObject = 0xA4AE1001 at end of list).
enum A4AError : unsigned int
{
    kA4A_NoError            = 0x00000000u,
    kA4A_ErrEnumReentry     = 0xA4AE0001u,
    kA4A_ErrDriverNotIdle   = 0xA4AE0002u,
    kA4A_ErrNoSuchObject    = 0xA4AE1001u,
    kA4A_ErrIllegalArgument = 0xA4AE2001u
};

// dwFlags bits, REA-confirmed values (binary usage + ASIO4ALL's
// official User Registry Settings doc agree). ENABLED is the top
// bit at every level; the transient state bits RUNNING / ERROR /
// AVAILABLE are never written by Audinaut (read-modify-write
// preserves them).
inline constexpr unsigned long kA4A_DeviceHwBuffer   = 0x00010000ul;
inline constexpr unsigned long kA4A_DeviceForceSrc   = 0x00020000ul; // "Enforce 44.1 <-> 48 kHz resampling"
inline constexpr unsigned long kA4A_DeviceForce16    = 0x00040000ul;
inline constexpr unsigned long kA4A_DeviceRtAudio    = 0x00080000ul;
inline constexpr unsigned long kA4A_DevicePullMode   = 0x00200000ul;
inline constexpr unsigned long kA4A_DeviceRunning    = 0x10000000ul;
inline constexpr unsigned long kA4A_DeviceError      = 0x20000000ul;
inline constexpr unsigned long kA4A_DeviceAvailable  = 0x40000000ul;
inline constexpr unsigned long kA4A_DeviceEnabled    = 0x80000000ul;
inline constexpr unsigned long kA4A_InterfaceHwBuffer  = 0x00010000ul;
inline constexpr unsigned long kA4A_InterfaceRtAudio   = 0x00080000ul;
inline constexpr unsigned long kA4A_InterfaceRunning   = 0x10000000ul;
inline constexpr unsigned long kA4A_InterfaceError     = 0x20000000ul;
inline constexpr unsigned long kA4A_InterfaceAvailable = 0x40000000ul;
inline constexpr unsigned long kA4A_InterfaceEnabled   = 0x80000000ul;
inline constexpr unsigned long kA4A_PinRunning       = 0x10000000ul;
inline constexpr unsigned long kA4A_PinError         = 0x20000000ul;
inline constexpr unsigned long kA4A_PinAvailable     = 0x40000000ul;
inline constexpr unsigned long kA4A_PinEnabled       = 0x80000000ul;

//==============================================================================
// Data model - one snapshot of the ASIO4ALL panel. Matching on load
// is by lpszDeviceID first (stable across enumeration order), then
// by name. Devices present in a preset but absent now are skipped
// (noted, not an error); devices present now but not in the preset
// are left exactly as they are.
//==============================================================================
struct A4APinState
{
    bool enabled = false;
    long dataFlow = 0;      // dwDataFlow, REA-confirmed: 1 = out (DAC), 2 = in (ADC)
    long maxChannels = 0;
    long maxBits = 0;
    long minSampleRate = 0;
    long maxSampleRate = 0;
};

struct A4AInterfaceState
{
    juce::String name;
    bool enabled = false;
    long properties = 0;    // raw dwProperties (ADC / DAC / SPDIF bits) - read only
    std::vector<A4APinState> pins;
};

struct A4ADeviceState
{
    juce::String name;          // lpszName - what the panel shows
    juce::String deviceId;      // lpszDeviceID - stable match key
    bool enabled = false;       // A4A_FLAG_ENABLED on the device
    bool forceResample = false; // A4A_FLAG_FORCESRC ("Always Resample 44.1 <-> 48 kHz")
    long bufferSize = 0;        // dwBufferSize
    long ksBuffers = 0;         // dwKsBuffers
    long ioDelay = 0;           // dwIoDelay
    long inputComp = 0;         // dwInputComp (latency compensation, samples)
    long outputComp = 0;        // dwOutputComp
    std::vector<A4AInterfaceState> interfaces;
};

struct A4ASnapshot
{
    unsigned long apiVersion = 0; // iA4APrivateGetVersion()
    std::vector<A4ADeviceState> devices;
};

//==============================================================================
// Platform-independent helpers (unit-tested in the smoke test).
//==============================================================================

// True when the driver/device name is ASIO4ALL (either direction).
bool a4aIsAsio4AllDriverName (const juce::String& name);

// XML: a preset's <Asio4All> child element (nullptr when absent).
juce::XmlElement* a4aSnapshotToXml (const A4ASnapshot& snapshot);
std::optional<A4ASnapshot> a4aSnapshotFromXml (const juce::XmlElement& presetXml);

// Read-modify-write: returns currentFlags with only the ENABLED
// and FORCESRC bits set to the wanted states; every other bit
// (HWBUFFER, PULLMODE, FORCE16, RUNNING, ERROR, ...) is preserved.
unsigned long a4aDeviceFlagsWithState (unsigned long currentFlags, bool enabled,
                                       bool forceResample);
unsigned long a4aInterfaceFlagsWithState (unsigned long currentFlags, bool enabled);
unsigned long a4aPinFlagsWithState (unsigned long currentFlags, bool enabled);

// Runtime verification gate (see the header comment). Passes only
// when the captured ENABLED bit actually discriminates - at least
// one device on and at least one off - and every device's
// device-level ENABLED agrees with all of its interfaces' ENABLED.
// Kept in v2.2.5 as defence in depth even though the flag bits are
// now REA-confirmed: a panel state that does not look like this is
// not written to.
bool a4aVerifySnapshot (const A4ASnapshot& snapshot);

// Merge a desired snapshot against a fresh capture. `changes` holds
// (index into `current`, desired state) for every desired device
// that is present now and differs in any captured field; `skipped`
// names desired devices that are absent now. Devices present now
// but not in the preset are untouched.
struct A4ADeviceChange
{
    int currentIndex = -1;
    A4ADeviceState desired;
};
struct A4AApplyPlan
{
    std::vector<A4ADeviceChange> changes;
    juce::StringArray skipped;
};
A4AApplyPlan a4aPlanApply (const A4ASnapshot& desired, const A4ASnapshot& current);

bool a4aSnapshotsEqual (const A4ASnapshot& a, const A4ASnapshot& b);

// dwDataFlow label (REA-confirmed): 1 = "Out", 2 = "In", else "?".
juce::String a4aDataFlowText (long dataFlow);

// Copy of `snapshot` with dwBufferSize set to `bufferSize` on the
// enabled devices only (disabled devices keep theirs - the panel
// buffer that matters is the one on the devices in use). If no
// device is enabled, every device is set, so a buffer-only apply
// still does something sensible. Used by the v2.2.5 preset-load
// buffer fix: the panel buffer must match the preset buffer even
// when the device is inactive (hourglass) at load time.
A4ASnapshot a4aSnapshotWithBufferSize (A4ASnapshot snapshot, long bufferSize);

//==============================================================================
// Windows COM capture / apply (JUCE_WINDOWS only). Both run while the
// driver is idle - preset load stops routing first, and preset save
// only captures when routing is already off. Return codes:
//   0 ok, 1 Private API unavailable, 2 driver crashed / COM fault,
//   3 driver not idle, 4 verification failed (refused to write),
//   5 apply did not stick on re-check.
//==============================================================================
#if JUCE_WINDOWS
int a4aCaptureSnapshot (A4ASnapshot& out, juce::String& error);
int a4aApplySnapshot (const A4ASnapshot& desired, juce::String& note);
// Buffer-only apply (v2.2.5): capture the panel, set dwBufferSize
// to `bufferSize` on the enabled devices, apply + re-check via
// a4aApplySnapshot(). Works for a preset with no captured
// <Asio4All> section. Driver must be idle (routing stopped).
int a4aApplyBufferSize (long bufferSize, juce::String& note);
#endif
