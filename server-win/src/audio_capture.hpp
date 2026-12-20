#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace airwave {

struct AudioDeviceInfo {
    std::string id;    // Empty string represents "Default System Audio"
    std::string name;
};

// Event-driven WASAPI Loopback audio capture (48 kHz, 2ch, IEEE float32).
// Automatically falls back to polling mode if a driver rejects event-driven loopback.
// Uses MMCSS "Pro Audio" priority for deterministic low-latency scheduling.
class WasapiLoopbackCapture {
public:
    // Called with interleaved stereo float32 frames (48 kHz).
    // `is_silence` is true if the engine emitted a silent flag or idle heartbeat.
    using FrameCallback = std::function<void(const float* pcm, size_t frames, bool is_silence)>;

    WasapiLoopbackCapture();
    ~WasapiLoopbackCapture();

    WasapiLoopbackCapture(const WasapiLoopbackCapture&) = delete;
    WasapiLoopbackCapture& operator=(const WasapiLoopbackCapture&) = delete;

    static std::vector<AudioDeviceInfo> enumerate_devices();

    bool start(const std::string& device_id, FrameCallback callback);
    void stop();
    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }

    std::string active_device_name() const { return active_device_name_; }
    std::string last_error() const { return last_error_; }

private:
    void capture_thread_main(std::string device_id);

    std::atomic<bool> running_{false};
    std::thread thread_;
    FrameCallback callback_;
    std::string active_device_name_;
    std::string last_error_;
};

} // namespace airwave
