// The title's own output device: it opens the default playback device through the host's COM and
// renders through ISpatialAudioClient (aud_spatial_init_q, hooked in title_hooks.cpp). When that
// setup fails the title's audio engine runs without an output, silent (ref\larp's notes on
// aud_engine_init_devices_q). Each setup is logged with its result; a failed one with the COM step
// that failed on the device, read again here without changing the title's objects.

#include <windows.h>

#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <spatialaudioclient.h>
// The device's name key, defined in this file.
#include <initguid.h>
#include <functiondiscoverykeys_devpkey.h>

#include <cstdint>
#include <cstdio>
#include <string>

#include "runtime/hle/audio.h"
#include "runtime/log.h"

namespace am::rt::hle {
namespace {

std::string device_name(IMMDevice* device) {
  IPropertyStore* store = nullptr;
  std::string name = "?";
  if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) && store) {
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) {
      char text[256];
      const int n = WideCharToMultiByte(CP_UTF8, 0, v.pwszVal, -1, text, sizeof text, nullptr, nullptr);
      if (n > 0) name = text;
    }
    PropVariantClear(&v);
    store->Release();
  }
  return name;
}

// The mix format's channels and rate, as the title reads them first.
std::string mix_format(IMMDevice* device) {
  IAudioClient* client = nullptr;
  std::string text = "mix format unread";
  if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))) && client) {
    WAVEFORMATEX* f = nullptr;
    if (SUCCEEDED(client->GetMixFormat(&f)) && f) {
      char b[64];
      std::snprintf(b, sizeof b, "mix %u channels, %lu Hz", f->nChannels, f->nSamplesPerSec);
      text = b;
      CoTaskMemFree(f);
    }
    client->Release();
  }
  return text;
}

// The title's chain on the device again, to the first step that fails.
std::string spatial_steps(IMMDevice* device) {
  char b[160];
  ISpatialAudioClient* spatial = nullptr;
  HRESULT hr = device->Activate(__uuidof(ISpatialAudioClient), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(&spatial));
  if (FAILED(hr) || !spatial) {
    std::snprintf(b, sizeof b, "Activate(ISpatialAudioClient) 0x%08lx", hr);
    return b;
  }
  IAudioFormatEnumerator* formats = nullptr;
  hr = spatial->GetSupportedAudioObjectFormatEnumerator(&formats);
  UINT32 count = 0;
  if (FAILED(hr) || !formats) {
    std::snprintf(b, sizeof b, "GetSupportedAudioObjectFormatEnumerator 0x%08lx", hr);
  } else if (FAILED(hr = formats->GetCount(&count)) || !count) {
    std::snprintf(b, sizeof b, "GetCount 0x%08lx (%u formats)", hr, count);
  } else {
    WAVEFORMATEX* f = nullptr;
    if (FAILED(hr = formats->GetFormat(0, &f)) || !f) {
      std::snprintf(b, sizeof b, "GetFormat(0) 0x%08lx", hr);
    } else if (FAILED(hr = spatial->IsAudioObjectFormatSupported(f))) {
      std::snprintf(b, sizeof b, "IsAudioObjectFormatSupported 0x%08lx (%u formats)", hr, count);
    } else {
      UINT32 dynamic = 0;
      spatial->GetMaxDynamicObjectCount(&dynamic);
      std::snprintf(b, sizeof b, "every step before ActivateSpatialAudioStream passes (%u formats, %u dynamic objects)", count, dynamic);
    }
  }
  if (formats) formats->Release();
  spatial->Release();
  return b;
}

// AMERICAS_MUTE=1 (test runs, scripts\run-game.ps1 -Mute): the process's audio session on the device
// muted, the title's streams with it. Set either way at each setup, so a mute (which Windows keeps
// for the program) never carries into a run without the switch.
void set_mute(IMMDevice* device) {
  char v[8] = {};
  const bool mute = GetEnvironmentVariableA("AMERICAS_MUTE", v, sizeof v) && v[0] == '1';
  IAudioSessionManager* sessions = nullptr;
  HRESULT hr = device->Activate(__uuidof(IAudioSessionManager), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&sessions));
  if (SUCCEEDED(hr) && sessions) {
    ISimpleAudioVolume* volume = nullptr;
    hr = sessions->GetSimpleAudioVolume(nullptr, FALSE, &volume);  // the process's default session
    if (SUCCEEDED(hr) && volume) {
      hr = volume->SetMute(mute, nullptr);
      volume->Release();
    }
    sessions->Release();
  }
  if (mute || FAILED(hr)) logf("audio: the title's sound %s (0x%08lx)", mute ? "muted (AMERICAS_MUTE=1)" : "unmuted", hr);
}

}  // namespace

void audio_output_set_up(bool succeeded, void* device, uint32_t headphones, uint32_t device_changed, uint32_t force_stereo) {
  IMMDevice* d = static_cast<IMMDevice*>(device);
  const std::string name = d ? device_name(d) : "no device";
  const std::string mix = d ? mix_format(d) : "";
  if (succeeded) {
    logf("audio: the title's output: %s (%s; headphones %u, device changed %u, force stereo %u)", name.c_str(), mix.c_str(), headphones,
         device_changed, force_stereo);
    if (d) set_mute(d);
    return;
  }
  logf("audio: the title's output setup failed on %s (%s; headphones %u, device changed %u, force stereo %u): %s; the title runs "
       "without sound",
       name.c_str(), mix.c_str(), headphones, device_changed, force_stereo, d ? spatial_steps(d).c_str() : "no device");
}

}  // namespace am::rt::hle
