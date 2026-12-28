#include "audio_capture.hpp"
#include "config.hpp"
#include "logger.hpp"
#include "protocol.hpp"

#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <propkey.h>

#include <chrono>
#include <cstring>
#include <vector>

// MinGW sometimes omits PKEY_Device_FriendlyName definition unless initguid.h is included once.
#ifndef INITGUID
static const PROPERTYKEY kFriendlyNameKey = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14
};
#else
static const PROPERTYKEY& kFriendlyNameKey = PKEY_Device_FriendlyName;
#endif

namespace airwave {

namespace {

template <typename T>
void safe_release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

std::string get_device_friendly_name(IMMDevice* dev) {
    IPropertyStore* store = nullptr;
    std::string result = "Unknown Device";
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store) {
        PROPVARIANT var;
        PropVariantInit(&var);
        if (SUCCEEDED(store->GetValue(kFriendlyNameKey, &var)) && var.vt == VT_LPWSTR && var.pwszVal) {
            result = ServerConfig::wide_to_utf8(var.pwszVal);
        }
        PropVariantClear(&var);
        safe_release(store);
    }
    return result;
}

std::string get_device_id(IMMDevice* dev) {
    LPWSTR wid = nullptr;
    std::string out;
    if (SUCCEEDED(dev->GetId(&wid)) && wid) {
        out = ServerConfig::wide_to_utf8(wid);
        CoTaskMemFree(wid);
    }
    return out;
}

} // namespace

WasapiLoopbackCapture::WasapiLoopbackCapture() = default;

WasapiLoopbackCapture::~WasapiLoopbackCapture() {
    stop();
}

std::vector<AudioDeviceInfo> WasapiLoopbackCapture::enumerate_devices() {
    std::vector<AudioDeviceInfo> list;
    list.push_back({"", "Default System Audio (Recommended)"});

    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool did_init = SUCCEEDED(co_hr);

    IMMDeviceEnumerator* enumerator = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator)))) {
        IMMDeviceCollection* collection = nullptr;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) && collection) {
            UINT count = 0;
            collection->GetCount(&count);
            for (UINT i = 0; i < count; ++i) {
                IMMDevice* dev = nullptr;
                if (SUCCEEDED(collection->Item(i, &dev)) && dev) {
                    AudioDeviceInfo info;
                    info.id = get_device_id(dev);
                    info.name = get_device_friendly_name(dev);
                    if (!info.id.empty()) {
                        list.push_back(std::move(info));
                    }
                    safe_release(dev);
                }
            }
            safe_release(collection);
        }
        safe_release(enumerator);
    }

    if (did_init) {
        CoUninitialize();
    }
    return list;
}

bool WasapiLoopbackCapture::start(const std::string& device_id, FrameCallback callback) {
    stop();
    callback_ = std::move(callback);
    last_error_.clear();
    running_.store(true, std::memory_order_release);
    thread_ = std::thread(&WasapiLoopbackCapture::capture_thread_main, this, device_id);
    return true;
}

void WasapiLoopbackCapture::stop() {
    running_.store(false, std::memory_order_release);
    if (thread_.joinable()) {
        thread_.join();
    }
}

void WasapiLoopbackCapture::capture_thread_main(std::string device_id) {
    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool did_init = SUCCEEDED(co_hr);

    DWORD task_index = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);

    // Requested format: 48 kHz, 2ch IEEE float32 (matches Opus & Android native rate).
    WAVEFORMATEX wfx = {};
    wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels = static_cast<WORD>(kChannels);
    wfx.nSamplesPerSec = kSampleRate;
    wfx.wBitsPerSample = 32;
    wfx.nBlockAlign = static_cast<WORD>(wfx.nChannels * (wfx.wBitsPerSample / 8));
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
    wfx.cbSize = 0;

    std::vector<float> accum;
    accum.reserve(kFrameSamples * kChannels * 8);
    std::vector<float> silence_block(kFrameSamples * kChannels, 0.0f);

    while (running_.load(std::memory_order_acquire)) {
        IMMDeviceEnumerator* enumerator = nullptr;
        IMMDevice* device = nullptr;
        IAudioClient* audio_client = nullptr;
        IAudioCaptureClient* capture_client = nullptr;
        HANDLE event_handle = nullptr;
        bool event_mode = false;

        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator));
        if (SUCCEEDED(hr) && enumerator) {
            if (!device_id.empty()) {
                std::wstring wid = ServerConfig::utf8_to_wide(device_id);
                hr = enumerator->GetDevice(wid.c_str(), &device);
                if (FAILED(hr)) {
                    // Selected device unplugged -> fall back to default endpoint
                    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
                }
            } else {
                hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
            }
        }

        if (SUCCEEDED(hr) && device) {
            active_device_name_ = get_device_friendly_name(device);
            hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(&audio_client));
        }

        if (SUCCEEDED(hr) && audio_client) {
            // 10 ms requested buffer duration (matches native Windows shared-mode quantum)
            const REFERENCE_TIME hns_buffer = 100000;
            const DWORD base_flags = AUDCLNT_STREAMFLAGS_LOOPBACK |
                                     AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                     AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

            // Try event-driven loopback first (lowest latency on Win 10/11)
            event_handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (event_handle) {
                hr = audio_client->Initialize(
                    AUDCLNT_SHAREMODE_SHARED,
                    base_flags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                    hns_buffer, 0, &wfx, nullptr);
                if (SUCCEEDED(hr)) {
                    hr = audio_client->SetEventHandle(event_handle);
                    if (SUCCEEDED(hr)) {
                        event_mode = true;
                    }
                }
            }

            // Fallback: polling loopback if driver rejects EVENTCALLBACK
            if (!event_mode) {
                safe_release(audio_client);
                hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                      reinterpret_cast<void**>(&audio_client));
                if (SUCCEEDED(hr) && audio_client) {
                    hr = audio_client->Initialize(
                        AUDCLNT_SHAREMODE_SHARED,
                        base_flags,
                        hns_buffer, 0, &wfx, nullptr);
                }
            }
        }

        if (SUCCEEDED(hr) && audio_client) {
            hr = audio_client->GetService(__uuidof(IAudioCaptureClient),
                                          reinterpret_cast<void**>(&capture_client));
        }

        if (SUCCEEDED(hr) && audio_client && capture_client) {
            hr = audio_client->Start();
        }

        if (FAILED(hr) || !capture_client) {
            last_error_ = "WASAPI loopback init failed (HRESULT 0x" +
                          std::to_string(static_cast<unsigned long>(hr)) + ")";
            ServerLogger::log("ERROR: %s", last_error_.c_str());
            if (event_handle) CloseHandle(event_handle);
            safe_release(capture_client);
            safe_release(audio_client);
            safe_release(device);
            safe_release(enumerator);
            Sleep(500);
            continue;
        }

        // Log native device mix format so we can diagnose driver/sample-rate mismatches
        WAVEFORMATEX* mix_fmt = nullptr;
        if (SUCCEEDED(audio_client->GetMixFormat(&mix_fmt)) && mix_fmt) {
            ServerLogger::log("WASAPI_OPEN dev='%s' mode=%s mix=%luHz/%uch/%ubits tag=0x%X",
                              active_device_name_.c_str(),
                              event_mode ? "EVENT" : "POLL",
                              static_cast<unsigned long>(mix_fmt->nSamplesPerSec),
                              mix_fmt->nChannels, mix_fmt->wBitsPerSample, mix_fmt->wFormatTag);
            CoTaskMemFree(mix_fmt);
        } else {
            ServerLogger::log("WASAPI_OPEN dev='%s' mode=%s",
                              active_device_name_.c_str(), event_mode ? "EVENT" : "POLL");
        }

        last_error_.clear();
        accum.clear();
        auto last_real_audio = std::chrono::steady_clock::now();
        auto next_heartbeat = std::chrono::steady_clock::now();
        auto last_diag = std::chrono::steady_clock::now();
        auto prev_pkt_time = std::chrono::steady_clock::now();
        uint32_t diag_chunks = 0;
        uint32_t diag_silence = 0;
        long long diag_max_gap_ms = 0;
        float diag_peak = 0.0f;
        bool device_lost = false;

        while (running_.load(std::memory_order_acquire) && !device_lost) {
            if (event_mode && event_handle) {
                WaitForSingleObject(event_handle, 5);
            } else {
                Sleep(2);
            }

            UINT32 packet_len = 0;
            bool got_any = false;
            while (running_.load(std::memory_order_acquire)) {
                hr = capture_client->GetNextPacketSize(&packet_len);
                if (FAILED(hr)) {
                    device_lost = true;
                    break;
                }
                if (packet_len == 0) break;

                BYTE* data = nullptr;
                UINT32 frames_avail = 0;
                DWORD flags = 0;
                hr = capture_client->GetBuffer(&data, &frames_avail, &flags, nullptr, nullptr);
                if (FAILED(hr)) {
                    device_lost = true;
                    break;
                }

                if (frames_avail > 0) {
                    got_any = true;
                    const auto pkt_now = std::chrono::steady_clock::now();
                    const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(pkt_now - prev_pkt_time).count();
                    prev_pkt_time = pkt_now;
                    if (gap > diag_max_gap_ms && gap < 5000) diag_max_gap_ms = gap;

                    const size_t total_samples = static_cast<size_t>(frames_avail) * kChannels;
                    const bool is_silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr;
                    if (is_silent) {
                        accum.insert(accum.end(), total_samples, 0.0f);
                    } else {
                        const float* fdata = reinterpret_cast<const float*>(data);
                        for (size_t s = 0; s < total_samples; ++s) {
                            const float a = fdata[s] < 0.0f ? -fdata[s] : fdata[s];
                            if (a > diag_peak) diag_peak = a;
                        }
                        accum.insert(accum.end(), fdata, fdata + total_samples);
                        last_real_audio = pkt_now;
                    }
                }
                capture_client->ReleaseBuffer(frames_avail);

                // Emit exact 5 ms (240 stereo frames) Opus chunks immediately as soon as ready
                const size_t chunk_samples = kFrameSamples * kChannels;
                size_t offset = 0;
                while (accum.size() - offset >= chunk_samples) {
                    if (callback_) {
                        callback_(accum.data() + offset, kFrameSamples, false);
                    }
                    ++diag_chunks;
                    offset += chunk_samples;
                }
                if (offset > 0) {
                    accum.erase(accum.begin(), accum.begin() + static_cast<ptrdiff_t>(offset));
                }
            }

            // When Windows plays no audio, WASAPI loopback stops delivering packets.
            // Wait 35 ms (3+ mix quanta) before emitting silence so normal Windows
            // scheduling jitter never injects fake silence holes during active playback.
            const auto now = std::chrono::steady_clock::now();
            if (!got_any && now >= next_heartbeat) {
                const auto idle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - last_real_audio).count();
                if (idle_ms >= 35) {
                    if (callback_) {
                        callback_(silence_block.data(), kFrameSamples, idle_ms > 250);
                    }
                    ++diag_silence;
                }
                next_heartbeat = now + std::chrono::milliseconds(kFrameDurationMs);
            } else if (got_any) {
                next_heartbeat = now + std::chrono::milliseconds(kFrameDurationMs);
            }

            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_diag).count() >= 2000) {
                if (diag_chunks > 0 || diag_peak > 0.001f) {
                    ServerLogger::log("CAPTURE chunks=%u silence_hb=%u max_gap=%lldms peak=%.3f",
                                      diag_chunks, diag_silence, diag_max_gap_ms, diag_peak);
                }
                diag_chunks = 0;
                diag_silence = 0;
                diag_max_gap_ms = 0;
                diag_peak = 0.0f;
                last_diag = now;
            }
        }

        audio_client->Stop();
        if (event_handle) CloseHandle(event_handle);
        safe_release(capture_client);
        safe_release(audio_client);
        safe_release(device);
        safe_release(enumerator);

        if (device_lost && running_.load(std::memory_order_acquire)) {
            Sleep(250); // Brief wait before re-opening changed/reconnected audio device
        }
    }

    if (mmcss) {
        AvRevertMmThreadCharacteristics(mmcss);
    }
    if (did_init) {
        CoUninitialize();
    }
}

} // namespace airwave
