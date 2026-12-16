#include "WasapiPeriods.h"

juce::String WasapiEnginePeriods::toString() const
{
    if (! available)
        return deviceName + ": engine period unavailable"
               + (error.isNotEmpty() ? " (" + error + ")" : juce::String());

    juce::String s = deviceName + ": engine period min " + juce::String (minFrames)
                   + " / default " + juce::String (defaultFrames)
                   + " / fundamental " + juce::String (fundamentalFrames)
                   + " / max " + juce::String (maxFrames) + " frames";
    if (sampleRate > 0.0)
        s += " @ " + juce::String ((int) sampleRate) + " Hz";
    return s;
}

juce::uint32 WasapiEnginePeriods::roundToValid (juce::uint32 requested, const WasapiEnginePeriods& p)
{
    if (! p.available || p.fundamentalFrames == 0)
        return requested;

    const juce::uint32 fund = p.fundamentalFrames;
    juce::uint32 clamped = juce::jlimit (p.minFrames, p.maxFrames, requested);
    // Round up to a multiple of the fundamental period.
    juce::uint32 rounded = ((clamped + fund - 1) / fund) * fund;
    // Rounding up must not exceed max; round down instead.
    if (rounded > p.maxFrames)
        rounded = (p.maxFrames / fund) * fund;
    // The API guarantees min is a multiple of the fundamental, so
    // this is only a safety net.
    if (rounded < p.minFrames)
        rounded = p.minFrames;
    return rounded;
}

juce::uint32 WasapiEnginePeriods::validOrDefault (juce::uint32 requested, const WasapiEnginePeriods& p)
{
    if (! p.available)
        return requested;
    if (requested < p.minFrames || requested > p.maxFrames)
        return p.defaultFrames;
    return roundToValid (requested, p);
}

#if JUCE_WINDOWS

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <objbase.h> // CoInitializeEx / CoUninitialize
#include <wrl/client.h> // Microsoft::WRL::ComPtr - used instead of
                         // juce::ComSmartPtr, which needs the global
                         // JUCE_CORE_INCLUDE_COM_SMART_PTR=1 define
                         // that poisoned every app TU (Dec 2026).

namespace
{
    // Minimal replacement for JUCE's (removed) ScopedCOMInitializer:
    // it does not exist anywhere in JUCE 8.0.8. COM must be
    // initialised on the calling thread before any
    // IMMDeviceEnumerator / IAudioClient use. COINIT_APARTMENTTHREADED
    // matches what JUCE used; S_OK and S_FALSE both need a matching
    // CoUninitialize, RPC_E_CHANGED_MODE must not get one.
    struct ComInit
    {
        ComInit() : result (CoInitializeEx (nullptr, COINIT_APARTMENTTHREADED)) {}
        ~ComInit() { if (result == S_OK || result == S_FALSE) CoUninitialize(); }
        HRESULT result;
    };

    juce::String friendlyNameOf (IMMDevice* device)
    {
        Microsoft::WRL::ComPtr<IPropertyStore> props;
        if (device->OpenPropertyStore (STGM_READ, props.GetAddressOf()) != S_OK)
            return {};
        PROPVARIANT nameVar;
        PropVariantInit (&nameVar);
        juce::String name;
        if (props->GetValue (PKEY_Device_FriendlyName, &nameVar) == S_OK
            && nameVar.vt == VT_LPWSTR && nameVar.pwszVal != nullptr)
        {
            name = juce::String (nameVar.pwszVal);
        }
        PropVariantClear (&nameVar);
        return name;
    }

    double mixFormatRateOf (IMMDevice* device)
    {
        Microsoft::WRL::ComPtr<IAudioClient> client;
        if (device->Activate (__uuidof (IAudioClient), CLSCTX_ALL, nullptr,
                              (void**) client.GetAddressOf()) != S_OK)
            return 0.0;
        WAVEFORMATEX* fmt = nullptr;
        if (client->GetMixFormat (&fmt) != S_OK || fmt == nullptr)
            return 0.0;
        const double rate = (double) fmt->nSamplesPerSec;
        CoTaskMemFree (fmt);
        return rate;
    }
}

WasapiEnginePeriods WasapiPeriods::queryForDevice (const juce::String& deviceName, bool isInput)
{
    WasapiEnginePeriods result;
    result.deviceName = deviceName;

    ComInit com;
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    if (::CoCreateInstance (__uuidof (MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                            __uuidof (IMMDeviceEnumerator), (void**) enumerator.GetAddressOf()) != S_OK)
    {
        result.error = "Could not create the audio device enumerator.";
        return result;
    }
    Microsoft::WRL::ComPtr<IMMDeviceCollection> collection;
    if (enumerator->EnumAudioEndpoints (isInput ? eCapture : eRender, DEVICE_STATE_ACTIVE,
                                        collection.GetAddressOf()) != S_OK)
    {
        result.error = "Could not enumerate audio endpoints.";
        return result;
    }
    UINT count = 0;
    if (collection->GetCount (&count) != S_OK)
    {
        result.error = "Could not count audio endpoints.";
        return result;
    }

    for (UINT i = 0; i < count; ++i)
    {
        Microsoft::WRL::ComPtr<IMMDevice> device;
        if (collection->Item (i, device.GetAddressOf()) != S_OK)
            continue;
        if (friendlyNameOf (device.Get()) != deviceName)
            continue;

        // Preferred path: IAudioClient3 engine periods, in frames.
        Microsoft::WRL::ComPtr<IAudioClient3> client3;
        if (device->Activate (__uuidof (IAudioClient3), CLSCTX_ALL, nullptr,
                              (void**) client3.GetAddressOf()) == S_OK
            && client3 != nullptr)
        {
            UINT32 def = 0, fund = 0, minP = 0, maxP = 0;
            if (client3->GetSharedModeEnginePeriod (nullptr, &def, &fund, &minP, &maxP) == S_OK)
            {
                result.available = true;
                result.defaultFrames = def;
                result.fundamentalFrames = fund;
                result.minFrames = minP;
                result.maxFrames = maxP;
            }
        }

        if (! result.available)
        {
            // Fallback: IAudioClient::GetDevicePeriod gives the
            // default/minimum periods in 100 ns units; convert to
            // frames at the mix-format rate.
            Microsoft::WRL::ComPtr<IAudioClient> client;
            if (device->Activate (__uuidof (IAudioClient), CLSCTX_ALL, nullptr,
                                  (void**) client.GetAddressOf()) == S_OK
                && client != nullptr)
            {
                REFERENCE_TIME defT = 0, minT = 0;
                if (client->GetDevicePeriod (&defT, &minT) == S_OK)
                {
                    const double rate = mixFormatRateOf (device.Get());
                    if (rate > 0.0)
                    {
                        result.available = true;
                        result.sampleRate = rate;
                        result.defaultFrames = (juce::uint32) (defT * rate / 10000000.0 + 0.5);
                        result.minFrames = (juce::uint32) (minT * rate / 10000000.0 + 0.5);
                        // GetDevicePeriod has no fundamental/max; the
                        // default period is the only safe fallback.
                        result.fundamentalFrames = result.defaultFrames;
                        result.maxFrames = result.defaultFrames;
                    }
                }
            }
        }

        if (result.available && result.sampleRate <= 0.0)
            result.sampleRate = mixFormatRateOf (device.Get());
        if (! result.available)
            result.error = "Could not read the engine period for \"" + deviceName + "\".";
        return result;
    }

    result.error = "Device \"" + deviceName + "\" not found among active audio endpoints.";
    return result;
}

juce::Array<WasapiEnginePeriods> WasapiPeriods::queryAll (bool isInput)
{
    juce::Array<WasapiEnginePeriods> results;

    ComInit com;
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    if (::CoCreateInstance (__uuidof (MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                            __uuidof (IMMDeviceEnumerator), (void**) enumerator.GetAddressOf()) != S_OK)
        return results;
    Microsoft::WRL::ComPtr<IMMDeviceCollection> collection;
    if (enumerator->EnumAudioEndpoints (isInput ? eCapture : eRender, DEVICE_STATE_ACTIVE,
                                        collection.GetAddressOf()) != S_OK)
        return results;
    UINT count = 0;
    if (collection->GetCount (&count) != S_OK)
        return results;

    juce::StringArray names;
    for (UINT i = 0; i < count; ++i)
    {
        Microsoft::WRL::ComPtr<IMMDevice> device;
        if (collection->Item (i, device.GetAddressOf()) != S_OK)
            continue;
        const juce::String name = friendlyNameOf (device.Get());
        if (name.isNotEmpty())
            names.add (name);
    }
    for (const auto& name : names)
        results.add (queryForDevice (name, isInput));
    return results;
}

#else // ! JUCE_WINDOWS

WasapiEnginePeriods WasapiPeriods::queryForDevice (const juce::String& deviceName, bool /*isInput*/)
{
    WasapiEnginePeriods result;
    result.deviceName = deviceName;
    result.error = "Engine-period queries are Windows-only.";
    return result;
}

juce::Array<WasapiEnginePeriods> WasapiPeriods::queryAll (bool /*isInput*/)
{
    return {};
}

#endif // JUCE_WINDOWS
