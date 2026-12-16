#include "Asio4AllPrivate.h"

#include <algorithm>
#include <utility>

#if JUCE_WINDOWS
#include <windows.h>
#include <objbase.h>
#endif

//==============================================================================
// Platform-independent helpers
//==============================================================================
bool a4aIsAsio4AllDriverName (const juce::String& name)
{
    return name.containsIgnoreCase ("ASIO4ALL");
}

juce::XmlElement* a4aSnapshotToXml (const A4ASnapshot& snapshot)
{
    auto* xml = new juce::XmlElement ("Asio4All");
    xml->setAttribute ("apiVersion", (int) snapshot.apiVersion);
    for (const auto& device : snapshot.devices)
    {
        auto* d = new juce::XmlElement ("Device");
        d->setAttribute ("name", device.name);
        d->setAttribute ("deviceId", device.deviceId);
        d->setAttribute ("enabled", device.enabled ? 1 : 0);
        d->setAttribute ("forceResample", device.forceResample ? 1 : 0);
        d->setAttribute ("bufferSize", (int) device.bufferSize);
        d->setAttribute ("ksBuffers", (int) device.ksBuffers);
        d->setAttribute ("ioDelay", (int) device.ioDelay);
        d->setAttribute ("inputComp", (int) device.inputComp);
        d->setAttribute ("outputComp", (int) device.outputComp);
        for (const auto& iface : device.interfaces)
        {
            auto* i = new juce::XmlElement ("Interface");
            i->setAttribute ("name", iface.name);
            i->setAttribute ("enabled", iface.enabled ? 1 : 0);
            i->setAttribute ("properties", (int) iface.properties);
            for (const auto& pin : iface.pins)
            {
                auto* p = new juce::XmlElement ("Pin");
                p->setAttribute ("enabled", pin.enabled ? 1 : 0);
                p->setAttribute ("dataFlow", (int) pin.dataFlow);
                p->setAttribute ("maxChannels", (int) pin.maxChannels);
                p->setAttribute ("maxBits", (int) pin.maxBits);
                p->setAttribute ("minSampleRate", (int) pin.minSampleRate);
                p->setAttribute ("maxSampleRate", (int) pin.maxSampleRate);
                i->addChildElement (p);
            }
            d->addChildElement (i);
        }
        xml->addChildElement (d);
    }
    return xml;
}

std::optional<A4ASnapshot> a4aSnapshotFromXml (const juce::XmlElement& presetXml)
{
    auto* xml = presetXml.getChildByName ("Asio4All");
    if (xml == nullptr)
        return std::nullopt;
    A4ASnapshot snapshot;
    snapshot.apiVersion = (unsigned long) xml->getIntAttribute ("apiVersion", 0);
    for (auto* d : xml->getChildIterator())
    {
        if (! d->hasTagName ("Device"))
            continue;
        A4ADeviceState device;
        device.name = d->getStringAttribute ("name");
        device.deviceId = d->getStringAttribute ("deviceId");
        device.enabled = d->getBoolAttribute ("enabled", false);
        device.forceResample = d->getBoolAttribute ("forceResample", false);
        device.bufferSize = d->getIntAttribute ("bufferSize", 0);
        device.ksBuffers = d->getIntAttribute ("ksBuffers", 0);
        device.ioDelay = d->getIntAttribute ("ioDelay", 0);
        device.inputComp = d->getIntAttribute ("inputComp", 0);
        device.outputComp = d->getIntAttribute ("outputComp", 0);
        for (auto* i : d->getChildIterator())
        {
            if (! i->hasTagName ("Interface"))
                continue;
            A4AInterfaceState iface;
            iface.name = i->getStringAttribute ("name");
            iface.enabled = i->getBoolAttribute ("enabled", false);
            iface.properties = i->getIntAttribute ("properties", 0);
            for (auto* p : i->getChildIterator())
            {
                if (! p->hasTagName ("Pin"))
                    continue;
                A4APinState pin;
                pin.enabled = p->getBoolAttribute ("enabled", false);
                pin.dataFlow = p->getIntAttribute ("dataFlow", 0);
                pin.maxChannels = p->getIntAttribute ("maxChannels", 0);
                pin.maxBits = p->getIntAttribute ("maxBits", 0);
                pin.minSampleRate = p->getIntAttribute ("minSampleRate", 0);
                pin.maxSampleRate = p->getIntAttribute ("maxSampleRate", 0);
                iface.pins.push_back (pin);
            }
            device.interfaces.push_back (iface);
        }
        snapshot.devices.push_back (device);
    }
    return snapshot;
}

unsigned long a4aDeviceFlagsWithState (unsigned long currentFlags, bool enabled,
                                       bool forceResample)
{
    unsigned long flags = currentFlags;
    if (enabled) flags |= kA4A_DeviceEnabled; else flags &= ~kA4A_DeviceEnabled;
    if (forceResample) flags |= kA4A_DeviceForceSrc; else flags &= ~kA4A_DeviceForceSrc;
    return flags;
}

unsigned long a4aInterfaceFlagsWithState (unsigned long currentFlags, bool enabled)
{
    unsigned long flags = currentFlags;
    if (enabled) flags |= kA4A_InterfaceEnabled; else flags &= ~kA4A_InterfaceEnabled;
    return flags;
}

unsigned long a4aPinFlagsWithState (unsigned long currentFlags, bool enabled)
{
    unsigned long flags = currentFlags;
    if (enabled) flags |= kA4A_PinEnabled; else flags &= ~kA4A_PinEnabled;
    return flags;
}

bool a4aVerifySnapshot (const A4ASnapshot& snapshot)
{
    // The ENABLED bit must discriminate (at least one device on,
    // one off) and every device's device-level ENABLED must agree
    // with all of its interfaces' ENABLED. The flag bits are
    // REA-confirmed since v2.2.5; the gate stays as defence in
    // depth - a panel state that does not look like this (e.g.
    // every device on) is not written to (see the header).
    if (snapshot.devices.empty())
        return false;
    bool anyOn = false, anyOff = false;
    for (const auto& device : snapshot.devices)
    {
        if (device.enabled) anyOn = true; else anyOff = true;
        for (const auto& iface : device.interfaces)
            if (iface.enabled != device.enabled)
                return false;
    }
    return anyOn && anyOff;
}

static bool a4aDevicesMatch (const A4ADeviceState& a, const A4ADeviceState& b)
{
    // Stable key first: lpszDeviceID. Fall back to the panel name.
    if (a.deviceId.isNotEmpty() && b.deviceId.isNotEmpty())
        return a.deviceId.equalsIgnoreCase (b.deviceId);
    return a.name.isNotEmpty() && a.name.equalsIgnoreCase (b.name);
}

static bool a4aDeviceStateDiffers (const A4ADeviceState& desired,
                                   const A4ADeviceState& current)
{
    if (desired.enabled != current.enabled
        || desired.forceResample != current.forceResample
        || desired.bufferSize != current.bufferSize
        || desired.ksBuffers != current.ksBuffers
        || desired.ioDelay != current.ioDelay
        || desired.inputComp != current.inputComp
        || desired.outputComp != current.outputComp)
        return true;
    const size_t n = std::min (desired.interfaces.size(), current.interfaces.size());
    for (size_t i = 0; i < n; ++i)
    {
        if (desired.interfaces[i].enabled != current.interfaces[i].enabled)
            return true;
        const size_t p = std::min (desired.interfaces[i].pins.size(),
                                   current.interfaces[i].pins.size());
        for (size_t k = 0; k < p; ++k)
            if (desired.interfaces[i].pins[k].enabled
                != current.interfaces[i].pins[k].enabled)
                return true;
    }
    return false;
}

A4AApplyPlan a4aPlanApply (const A4ASnapshot& desired, const A4ASnapshot& current)
{
    A4AApplyPlan plan;
    for (const auto& want : desired.devices)
    {
        int found = -1;
        for (int i = 0; i < (int) current.devices.size(); ++i)
        {
            if (a4aDevicesMatch (want, current.devices[(size_t) i]))
            {
                found = i;
                break;
            }
        }
        if (found < 0)
        {
            plan.skipped.add (want.name.isNotEmpty() ? want.name : want.deviceId);
            continue;
        }
        if (a4aDeviceStateDiffers (want, current.devices[(size_t) found]))
            plan.changes.push_back ({ found, want });
    }
    return plan;
}

bool a4aSnapshotsEqual (const A4ASnapshot& a, const A4ASnapshot& b)
{
    if (a.devices.size() != b.devices.size())
        return false;
    for (size_t i = 0; i < a.devices.size(); ++i)
    {
        const auto& da = a.devices[i];
        const auto& db = b.devices[i];
        if (da.name != db.name || da.deviceId != db.deviceId
            || da.enabled != db.enabled || da.forceResample != db.forceResample
            || da.bufferSize != db.bufferSize || da.ksBuffers != db.ksBuffers
            || da.ioDelay != db.ioDelay || da.inputComp != db.inputComp
            || da.outputComp != db.outputComp
            || da.interfaces.size() != db.interfaces.size())
            return false;
        for (size_t j = 0; j < da.interfaces.size(); ++j)
        {
            const auto& ia = da.interfaces[j];
            const auto& ib = db.interfaces[j];
            if (ia.name != ib.name || ia.enabled != ib.enabled
                || ia.properties != ib.properties
                || ia.pins.size() != ib.pins.size())
                return false;
            for (size_t k = 0; k < ia.pins.size(); ++k)
            {
                const auto& pa = ia.pins[k];
                const auto& pb = ib.pins[k];
                if (pa.enabled != pb.enabled || pa.dataFlow != pb.dataFlow
                    || pa.maxChannels != pb.maxChannels || pa.maxBits != pb.maxBits
                    || pa.minSampleRate != pb.minSampleRate
                    || pa.maxSampleRate != pb.maxSampleRate)
                    return false;
            }
        }
    }
    return true;
}

juce::String a4aDataFlowText (long dataFlow)
{
    // REA-confirmed GUI labelling: 1 -> "Out: ", otherwise "In: "
    // (values seen in the binary are 1 and 2).
    if (dataFlow == 1) return "Out";
    if (dataFlow == 2) return "In";
    return "?";
}

A4ASnapshot a4aSnapshotWithBufferSize (A4ASnapshot snapshot, long bufferSize)
{
    bool anyEnabled = false;
    for (const auto& device : snapshot.devices)
        anyEnabled = anyEnabled || device.enabled;
    for (auto& device : snapshot.devices)
        if (device.enabled || ! anyEnabled)
            device.bufferSize = bufferSize;
    return snapshot;
}

//==============================================================================
// Windows COM capture / apply
//==============================================================================
#if JUCE_WINDOWS

namespace
{

// JUCE already initialises COM on the message thread; CoInitializeEx
// then returns S_FALSE and we must NOT uninitialise. Only
// uninitialise when we were the ones who initialised it.
struct ComInit
{
    HRESULT hr = E_FAIL;
    ComInit() { hr = CoInitializeEx (nullptr, COINIT_APARTMENTTHREADED); }
    ~ComInit() { if (SUCCEEDED (hr) && hr != S_FALSE) CoUninitialize(); }
};

GUID a4aPrivateIid()
{
    GUID iid {};
    iid.Data1 = a4aIidData1;
    iid.Data2 = a4aIidData2;
    iid.Data3 = a4aIidData3;
    for (int i = 0; i < 8; ++i)
        iid.Data4[i] = a4aIidData4[i];
    return iid;
}

// ASIO driver CLSID from the registry: HKLM\SOFTWARE\ASIO, one
// subkey per driver, "CLSID" value. Same layout JUCE's ASIO scan
// reads (and the same layout DualAsio.cpp's findDriverClsid uses).
// The subkey is the driver name - "ASIO4ALL v2" - with an
// enumerate-and-match fallback in case the name differs.
bool findAsio4AllClsid (CLSID& clsid)
{
    HKEY hk = nullptr;
    if (RegOpenKeyExW (HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ, &hk)
        != ERROR_SUCCESS)
        return false;

    juce::String subkeyName = "ASIO4ALL v2";
    HKEY sub = nullptr;
    if (RegOpenKeyExW (hk, L"ASIO4ALL v2", 0, KEY_READ, &sub) != ERROR_SUCCESS)
    {
        // Fall back: first subkey whose name contains ASIO4ALL.
        bool foundName = false;
        DWORD index = 0;
        wchar_t nameBuf[256] = {};
        DWORD nameLen = 256;
        while (RegEnumKeyExW (hk, index, nameBuf, &nameLen, nullptr, nullptr,
                              nullptr, nullptr) == ERROR_SUCCESS)
        {
            if (juce::String (nameBuf).containsIgnoreCase ("ASIO4ALL"))
            {
                subkeyName = juce::String (nameBuf);
                foundName = true;
                break;
            }
            ++index;
            nameLen = 256;
        }
        if (! foundName)
        {
            RegCloseKey (hk);
            return false;
        }
        if (RegOpenKeyExW (hk, subkeyName.toWideCharPointer(), 0, KEY_READ, &sub)
            != ERROR_SUCCESS)
        {
            RegCloseKey (hk);
            return false;
        }
    }

    bool found = false;
    wchar_t clsidText[64] = {};
    DWORD size = sizeof (clsidText);
    if (RegQueryValueExW (sub, L"CLSID", nullptr, nullptr,
                          reinterpret_cast<LPBYTE> (clsidText), &size)
        == ERROR_SUCCESS)
        found = (CLSIDFromString (clsidText, &clsid) == S_OK);

    RegCloseKey (sub);
    RegCloseKey (hk);
    return found;
}

// SEH-guarded CoCreateInstance, same pattern as DualAsio.cpp's
// createAsioDriverGuarded: a fault inside the driver must fail the
// call, not kill Audinaut. Returns 0 ok, 1 unavailable, 2 crashed.
int createPrivateApiGuarded (const CLSID& clsid, IA4APrivate** apiOut)
{
    __try
    {
        const GUID iid = a4aPrivateIid();
        if (CoCreateInstance (clsid, nullptr, CLSCTX_INPROC_SERVER, iid,
                              reinterpret_cast<void**> (apiOut)) != S_OK
            || *apiOut == nullptr)
        {
            *apiOut = nullptr;
            return 1;
        }
        return 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *apiOut = nullptr;
        return 2;
    }
}

int createPrivateApi (IA4APrivate*& apiOut)
{
    apiOut = nullptr;
    CLSID driverClsid {};
    if (! findAsio4AllClsid (driverClsid))
        return 1;
    // REA-confirmed (v2.2.5): the registered ASIO driver CLSID from
    // HKLM\SOFTWARE\ASIO, queried for IID_IA4APRIVATE, is the only
    // route. {A26078C5-...} is an IID only, not a registered CLSID,
    // so the v2.2.4 fallback that passed it as the class id could
    // never succeed and is removed.
    return createPrivateApiGuarded (driverClsid, &apiOut);
}

void releasePrivateApi (IA4APrivate* api)
{
    if (api == nullptr)
        return;
    __try
    {
        api->lpVtbl->Release (api);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

// Property readers. String properties return a POINTER, not
// filled text (REA-confirmed, v2.2.5): for size-8 properties the
// driver copies the stored const char* (ANSI) into *buffer. The
// pointer is owned by the driver, so copy the string here, inside
// the enumeration callback. v2.2.4 passed a wchar_t buffer and
// read it as text - the driver wrote an 8-byte pointer into it.
// DWORD properties return `fallback` on error instead of failing
// the whole capture - only the flags read failing ends a list.
juce::String readDeviceString (IA4APrivate* api, int property, long device)
{
    const char* text = nullptr;
    const unsigned int rc = (unsigned int) api->lpVtbl->GetDeviceProperty (
        api, property, device, &text, 8);
    if (rc != kA4A_NoError || text == nullptr)
        return {};
    return juce::String (text).trim();
}

long readDeviceDword (IA4APrivate* api, int property, long device, long fallback)
{
    unsigned long value = 0;
    const unsigned int rc = (unsigned int) api->lpVtbl->GetDeviceProperty (
        api, property, device, &value, 4);
    return rc == kA4A_NoError ? (long) value : fallback;
}

juce::String readInterfaceString (IA4APrivate* api, int property, long device,
                                  long interfaceIndex)
{
    const char* text = nullptr;
    const unsigned int rc = (unsigned int) api->lpVtbl->GetInterfaceProperty (
        api, property, device, interfaceIndex, &text, 8);
    if (rc != kA4A_NoError || text == nullptr)
        return {};
    return juce::String (text).trim();
}

long readInterfaceDword (IA4APrivate* api, int property, long device,
                         long interfaceIndex, long fallback)
{
    unsigned long value = 0;
    const unsigned int rc = (unsigned int) api->lpVtbl->GetInterfaceProperty (
        api, property, device, interfaceIndex, &value, 4);
    return rc == kA4A_NoError ? (long) value : fallback;
}

long readPinDword (IA4APrivate* api, int property, long device,
                   long interfaceIndex, long pin, long fallback)
{
    unsigned long value = 0;
    const unsigned int rc = (unsigned int) api->lpVtbl->GetPinProperty (
        api, property, device, interfaceIndex, pin, &value, 4);
    return rc == kA4A_NoError ? (long) value : fallback;
}

void setDeviceDword (IA4APrivate* api, int property, long device, long value,
                     unsigned int& firstError)
{
    unsigned long v = (unsigned long) value;
    const unsigned int rc = (unsigned int) api->lpVtbl->SetDeviceProperty (api, property, device, &v, 4);
    if (rc != kA4A_NoError && firstError == kA4A_NoError)
        firstError = rc;
}

void setInterfaceDword (IA4APrivate* api, int property, long device,
                        long interfaceIndex, long value, unsigned int& firstError)
{
    unsigned long v = (unsigned long) value;
    const unsigned int rc = (unsigned int) api->lpVtbl->SetInterfaceProperty (api, property, device,
                                                      interfaceIndex, &v, 4);
    if (rc != kA4A_NoError && firstError == kA4A_NoError)
        firstError = rc;
}

void setPinDword (IA4APrivate* api, int property, long device,
                  long interfaceIndex, long pin, long value, unsigned int& firstError)
{
    unsigned long v = (unsigned long) value;
    const unsigned int rc = (unsigned int) api->lpVtbl->SetPinProperty (api, property, device,
                                                interfaceIndex, pin, &v, 4);
    if (rc != kA4A_NoError && firstError == kA4A_NoError)
        firstError = rc;
}

// Enumeration context. The API only lets properties be touched
// inside the enumeration callback, and only while the driver is
// idle, so both capture and apply do their work in the callback
// itself. The callback runs during Enumerate() - it returns FALSE
// (0) so the enumeration is not re-run.
struct EnumContext
{
    enum class Mode { capture, apply };

    IA4APrivate* api = nullptr;
    Mode mode = Mode::capture;
    A4ASnapshot* captureOut = nullptr;       // capture mode
    const A4AApplyPlan* plan = nullptr;      // apply mode
    const A4ASnapshot* current = nullptr;    // apply mode: fresh capture
    bool done = false;
    unsigned int error = kA4A_NoError;   // first callback error (A4AError)
    unsigned int enumerateError = kA4A_NoError; // Enumerate()'s own return
    juce::String errorText;
};

int a4aEnumCallback (void* cbData)
{
    auto* ctx = static_cast<EnumContext*> (cbData);
    IA4APrivate* api = ctx->api;

    if (ctx->mode == EnumContext::Mode::capture)
    {
        A4ASnapshot snapshot;
        for (long d = 0; ; ++d)
        {
            unsigned long flags = 0;
            const unsigned int rc = (unsigned int) api->lpVtbl->GetDeviceProperty (
                api, kA4A_Device_dwFlags, d, &flags, 4);
            if (rc == kA4A_ErrNoSuchObject)
                break;
            if (rc != kA4A_NoError)
            {
                ctx->error = rc;
                ctx->errorText = "reading device flags";
                return 0;
            }
            A4ADeviceState device;
            device.enabled = (flags & kA4A_DeviceEnabled) != 0;
            device.forceResample = (flags & kA4A_DeviceForceSrc) != 0;
            device.name = readDeviceString (api, kA4A_Device_lpszName, d);
            device.deviceId = readDeviceString (api, kA4A_Device_lpszDeviceID, d);
            device.bufferSize = readDeviceDword (api, kA4A_Device_dwBufferSize, d, 0);
            device.ksBuffers = readDeviceDword (api, kA4A_Device_dwKsBuffers, d, 0);
            device.ioDelay = readDeviceDword (api, kA4A_Device_dwIoDelay, d, 0);
            device.inputComp = readDeviceDword (api, kA4A_Device_dwInputComp, d, 0);
            device.outputComp = readDeviceDword (api, kA4A_Device_dwOutputComp, d, 0);

            for (long i = 0; ; ++i)
            {
                unsigned long iflags = 0;
                const unsigned int irc = (unsigned int) api->lpVtbl->GetInterfaceProperty (
                    api, kA4A_Interface_dwFlags, d, i, &iflags, 4);
                if (irc == kA4A_ErrNoSuchObject)
                    break;
                if (irc != kA4A_NoError)
                    break;
                A4AInterfaceState iface;
                iface.enabled = (iflags & kA4A_InterfaceEnabled) != 0;
                iface.name = readInterfaceString (api, kA4A_Interface_lpszName, d, i);
                iface.properties = readInterfaceDword (api, kA4A_Interface_dwProperties,
                                                       d, i, 0);
                for (long p = 0; ; ++p)
                {
                    unsigned long pflags = 0;
                    const unsigned int prc = (unsigned int) api->lpVtbl->GetPinProperty (
                        api, kA4A_Pin_dwFlags, d, i, p, &pflags, 4);
                    if (prc == kA4A_ErrNoSuchObject)
                        break;
                    if (prc != kA4A_NoError)
                        break;
                    A4APinState pin;
                    pin.enabled = (pflags & kA4A_PinEnabled) != 0;
                    pin.dataFlow = readPinDword (api, kA4A_Pin_dwDataFlow, d, i, p, 0);
                    pin.maxChannels = readPinDword (api, kA4A_Pin_dwMaxChannels, d, i, p, 0);
                    pin.maxBits = readPinDword (api, kA4A_Pin_dwMaxBits, d, i, p, 0);
                    pin.minSampleRate = readPinDword (api, kA4A_Pin_dwMinSR, d, i, p, 0);
                    pin.maxSampleRate = readPinDword (api, kA4A_Pin_dwMaxSR, d, i, p, 0);
                    iface.pins.push_back (pin);
                }
                device.interfaces.push_back (iface);
            }
            snapshot.devices.push_back (device);
        }
        *ctx->captureOut = std::move (snapshot);
        ctx->done = true;
        return 0;
    }

    // Apply mode: write only the fields that differ, read-modify-
    // write for the flags (only ENABLED / FORCESRC change, every
    // other bit is preserved). A single failing property does not
    // abort the rest - the first error is recorded and the
    // post-apply re-capture decides whether it stuck.
    unsigned int firstError = kA4A_NoError;
    for (const auto& change : ctx->plan->changes)
    {
        const long d = change.currentIndex;
        const auto& want = change.desired;
        const auto& now = ctx->current->devices[(size_t) d];

        unsigned long flags = 0;
        if (api->lpVtbl->GetDeviceProperty (api, kA4A_Device_dwFlags, d, &flags, 4)
            == kA4A_NoError)
        {
            const unsigned long wanted = a4aDeviceFlagsWithState (
                flags, want.enabled, want.forceResample);
            if (wanted != flags)
                setDeviceDword (api, kA4A_Device_dwFlags, d, (long) wanted, firstError);
        }
        if (want.bufferSize != now.bufferSize)
            setDeviceDword (api, kA4A_Device_dwBufferSize, d, want.bufferSize, firstError);
        if (want.ksBuffers != now.ksBuffers)
            setDeviceDword (api, kA4A_Device_dwKsBuffers, d, want.ksBuffers, firstError);
        if (want.ioDelay != now.ioDelay)
            setDeviceDword (api, kA4A_Device_dwIoDelay, d, want.ioDelay, firstError);
        if (want.inputComp != now.inputComp)
            setDeviceDword (api, kA4A_Device_dwInputComp, d, want.inputComp, firstError);
        if (want.outputComp != now.outputComp)
            setDeviceDword (api, kA4A_Device_dwOutputComp, d, want.outputComp, firstError);

        const size_t n = std::min (want.interfaces.size(), now.interfaces.size());
        for (size_t i = 0; i < n; ++i)
        {
            const long ii = (long) i;
            if (want.interfaces[i].enabled != now.interfaces[i].enabled)
            {
                unsigned long iflags = 0;
                if (api->lpVtbl->GetInterfaceProperty (api, kA4A_Interface_dwFlags,
                                                       d, ii, &iflags, 4)
                    == kA4A_NoError)
                {
                    const unsigned long wanted = a4aInterfaceFlagsWithState (
                        iflags, want.interfaces[i].enabled);
                    if (wanted != iflags)
                        setInterfaceDword (api, kA4A_Interface_dwFlags, d, ii,
                                           (long) wanted, firstError);
                }
            }
            const size_t p = std::min (want.interfaces[i].pins.size(),
                                       now.interfaces[i].pins.size());
            for (size_t k = 0; k < p; ++k)
            {
                if (want.interfaces[i].pins[k].enabled
                    != now.interfaces[i].pins[k].enabled)
                {
                    const long kk = (long) k;
                    unsigned long pflags = 0;
                    if (api->lpVtbl->GetPinProperty (api, kA4A_Pin_dwFlags,
                                                     d, ii, kk, &pflags, 4)
                        == kA4A_NoError)
                    {
                        const unsigned long wanted = a4aPinFlagsWithState (
                            pflags, want.interfaces[i].pins[k].enabled);
                        if (wanted != pflags)
                            setPinDword (api, kA4A_Pin_dwFlags, d, ii, kk,
                                        (long) wanted, firstError);
                    }
                }
            }
        }
    }
    ctx->error = firstError;
    ctx->done = true;
    return 0;
}

// SEH guard for GetVersion: __try cannot live in a4aCaptureSnapshot
// (MSVC C2712 - that function holds a ComInit RAII object, which
// needs destruction, so __try is illegal there). Same convention as
// DualAsio.cpp: the guarded driver call lives in a free function
// that holds no C++ objects. Returns false when the driver faulted.
bool getVersionGuarded (IA4APrivate* api, unsigned long& version) noexcept
{
    __try
    {
        version = api->lpVtbl->GetVersion (api);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// Runs one enumeration with the given context. The callback runs
// inside Enumerate(), so the whole call - including the callback's
// property reads/writes - is SEH-guarded here. Enumerate returns
// an A4AError (REA-confirmed; v2.2.4 declared it void and ignored
// it): kA4A_ErrDriverNotIdle / kA4A_ErrEnumReentry mean the
// callback never ran. Returns 0 ok, 2 crashed, -1 the callback
// never ran (ctx.enumerateError says why), -2 the callback ran
// but a property call failed (ctx.error holds the A4AError).
int runEnumeration (IA4APrivate* api, EnumContext& ctx)
{
    __try
    {
        api->lpVtbl->EnumSetCallback (api, a4aEnumCallback, &ctx);
        ctx.enumerateError = (unsigned int) api->lpVtbl->Enumerate (api);
        api->lpVtbl->EnumSetCallback (api, nullptr, nullptr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 2;
    }
    if (! ctx.done)
        return -1;
    return ctx.error == kA4A_NoError ? 0 : -2;
}

} // namespace

int a4aCaptureSnapshot (A4ASnapshot& out, juce::String& error)
{
    ComInit com;
    IA4APrivate* api = nullptr;
    const int created = createPrivateApi (api);
    if (created == 2)
    {
        error = "ASIO4ALL driver crashed while opening its Private API";
        return 2;
    }
    if (created != 0 || api == nullptr)
    {
        error = "ASIO4ALL Private API unavailable (ASIO4ALL not installed, or older than 2.9)";
        return 1;
    }

    unsigned long version = 0;
    if (! getVersionGuarded (api, version))
    {
        releasePrivateApi (api);
        error = "ASIO4ALL driver crashed while reading its Private API version";
        return 2;
    }

    EnumContext ctx;
    ctx.api = api;
    ctx.mode = EnumContext::Mode::capture;
    ctx.captureOut = &out;
    const int rc = runEnumeration (api, ctx);
    releasePrivateApi (api);

    if (rc == 2)
    {
        error = "ASIO4ALL driver crashed while enumerating devices";
        return 2;
    }
    if (rc == -1)
    {
        // Enumerate itself refused: not idle (routing on) or
        // re-entry. Its return code is the diagnostic.
        error = ctx.enumerateError == kA4A_ErrDriverNotIdle
              ? "ASIO4ALL driver is not idle (routing is on) - stop routing and try again"
              : "ASIO4ALL enumeration never ran (error 0x"
                + juce::String::toHexString (ctx.enumerateError)
                + ") - stop routing and try again";
        return 3;
    }
    if (rc != 0)
    {
        error = "ASIO4ALL enumeration failed" + (ctx.errorText.isNotEmpty()
                  ? " (" + ctx.errorText + ")" : juce::String());
        return 1;
    }
    out.apiVersion = version;
    return 0;
}

int a4aApplySnapshot (const A4ASnapshot& desired, juce::String& note)
{
    // 1. Fresh capture - proves the API is there, the driver is
    // idle, and gives the current state to plan against.
    A4ASnapshot current;
    juce::String error;
    const int capRc = a4aCaptureSnapshot (current, error);
    if (capRc != 0)
    {
        note = "ASIO4ALL settings could not be read (" + error
               + ") - set the ASIO4ALL panel by hand.";
        return capRc;
    }

    // 2. Verification gate - refuse to write unless the captured
    // ENABLED bit discriminates and agrees device/interface-wide.
    if (! a4aVerifySnapshot (current))
    {
        note = "ASIO4ALL settings NOT applied - the panel state could not be "
               "verified against the Private API (see README) - set the "
               "ASIO4ALL panel by hand.";
        return 4;
    }

    // 3. Plan: only devices that are present now and differ.
    const A4AApplyPlan plan = a4aPlanApply (desired, current);
    const juce::String skippedNote = plan.skipped.size() > 0
        ? " (not present now: " + plan.skipped.joinIntoString (", ") + ")"
        : juce::String();
    if (plan.changes.empty())
    {
        note = "ASIO4ALL panel already matches this preset." + skippedNote;
        return 0;
    }

    // 4. Apply inside the enumeration callback, driver idle.
    ComInit com;
    IA4APrivate* api = nullptr;
    const int created = createPrivateApi (api);
    if (created == 2)
    {
        note = "ASIO4ALL settings NOT applied - driver crashed while opening "
               "its Private API - set the panel by hand.";
        return 2;
    }
    if (created != 0 || api == nullptr)
    {
        note = "ASIO4ALL settings NOT applied - Private API unavailable - "
               "set the panel by hand.";
        return 1;
    }
    EnumContext ctx;
    ctx.api = api;
    ctx.mode = EnumContext::Mode::apply;
    ctx.plan = &plan;
    ctx.current = &current;
    const int rc = runEnumeration (api, ctx);
    releasePrivateApi (api);

    if (rc == 2)
    {
        note = "ASIO4ALL settings NOT applied - driver crashed while writing "
               "the panel - set the panel by hand.";
        return 2;
    }
    if (rc == -1)
    {
        note = ctx.enumerateError == kA4A_ErrDriverNotIdle
             ? "ASIO4ALL settings NOT applied - driver is not idle (routing "
               "is on) - stop routing and load the preset again."
             : "ASIO4ALL settings NOT applied - enumeration never ran (error 0x"
               + juce::String::toHexString (ctx.enumerateError)
               + ") - stop routing and load the preset again.";
        return 3;
    }
    if (rc != 0)
    {
        note = "ASIO4ALL settings may be partly applied (error while writing) "
               "- check the panel by hand.";
        return 1;
    }

    // 5. Re-capture and confirm it stuck.
    A4ASnapshot after;
    juce::String error2;
    if (a4aCaptureSnapshot (after, error2) != 0)
    {
        note = "ASIO4ALL settings applied but could not be re-checked ("
               + error2 + ") - verify the panel by hand.";
        return 5;
    }
    const A4AApplyPlan stillToDo = a4aPlanApply (desired, after);
    if (! stillToDo.changes.empty())
    {
        note = "ASIO4ALL settings did NOT stick for "
               + juce::String (stillToDo.changes.size())
               + " device(s) - check the panel by hand." + skippedNote;
        return 5;
    }
    note = "ASIO4ALL panel restored (" + juce::String (plan.changes.size())
           + (plan.changes.size() == 1 ? " device changed" : " devices changed")
           + ")." + skippedNote;
    return 0;
}

int a4aApplyBufferSize (long bufferSize, juce::String& note)
{
    // Buffer-only apply (v2.2.5). Capture the panel as it is, then
    // apply that same state with only dwBufferSize changed on the
    // enabled devices - so a preset with no captured <Asio4All>
    // section (the seeded "PC -> Sample"), or a device showing the
    // hourglass (enabled but inactive, buffer slider still on the
    // old size), still gets the preset's buffer in the panel.
    // a4aApplySnapshot() re-captures, runs the verification gate,
    // writes only the buffer difference, and re-checks it stuck.
    A4ASnapshot current;
    juce::String error;
    const int capRc = a4aCaptureSnapshot (current, error);
    if (capRc != 0)
    {
        note = "ASIO4ALL buffer NOT set (" + error
               + ") - set the ASIO4ALL buffer by hand.";
        return capRc;
    }
    const A4ASnapshot desired = a4aSnapshotWithBufferSize (current, bufferSize);
    juce::String applyNote;
    const int rc = a4aApplySnapshot (desired, applyNote);
    if (rc == 0)
        note = "ASIO4ALL buffer set to " + juce::String (bufferSize)
               + " samples on the enabled device(s).";
    else
        note = "ASIO4ALL buffer NOT set to " + juce::String (bufferSize)
               + " samples - " + applyNote;
    return rc;
}

#endif // JUCE_WINDOWS
