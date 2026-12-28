#pragma once

#include "drift_resampler.hpp"
#include "jitter_buffer.hpp"
#include "protocol.hpp"
#include "spsc_ring_buffer.hpp"

#include <oboe/Oboe.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

struct OpusDecoder;

namespace airwave {

struct ClientStats {
    bool running = false;
    bool connected = false;
    double rtt_ms = 0.0;
    double jitter_ms = 0.0;
    double target_delay_ms = 35.0;
    double buffer_ms = 0.0;
    uint64_t packets_received = 0;
    uint64_t recovered_frames = 0;
    uint64_t fec_used = 0;
    uint64_t plc_used = 0;
    uint64_t underruns = 0;
    uint32_t bitrate_kbps = 0;
    uint32_t redundancy = 0;
    int32_t oboe_burst_frames = 0;
    bool oboe_low_latency = false;
    bool oboe_exclusive = false;
    std::string error;
};

class AudioClient : public oboe::AudioStreamDataCallback,
                    public oboe::AudioStreamErrorCallback {
public:
    AudioClient();
    ~AudioClient() override;

    bool start(const std::string& host,
               uint16_t port,
               const std::string& device_name,
               uint16_t target_latency_ms,
               bool is_usb = false);
    void stop();
    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }

    void set_target_latency_ms(uint16_t ms);
    void set_volume(float vol);
    ClientStats get_stats() const;
    std::string get_diagnostics_text() const;

    // oboe::AudioStreamDataCallback
    oboe::DataCallbackResult onAudioReady(oboe::AudioStream* stream,
                                          void* audio_data,
                                          int32_t num_frames) override;

    // oboe::AudioStreamErrorCallback
    void onErrorAfterClose(oboe::AudioStream* stream, oboe::Result error) override;

private:
    bool open_oboe_stream();
    void close_oboe_stream();
    void net_thread_main(std::string host, uint16_t port);
    void send_control(int sock, const void* addr, uint32_t addr_len, const ControlPacket& msg);
    static uint32_t monotonic_ms();
    static uint64_t monotonic_us();

    std::atomic<bool> running_{false};
    std::atomic<bool> connected_{false};
    std::atomic<bool> is_usb_{false};
    std::atomic<uint16_t> target_latency_ms_{35};
    std::atomic<float> volume_{1.0f};
    std::atomic<bool> restart_stream_{false};

    uint32_t client_id_ = 0;
    std::string device_name_;

    SpscRingBuffer ring_buffer_{48000 * 2}; // 1s stereo capacity
    JitterBuffer jitter_buffer_{35};
    DriftResampler resampler_{48000.0};

    std::shared_ptr<oboe::AudioStream> stream_;
    std::mutex stream_mutex_;
    OpusDecoder* decoder_ = nullptr;
    std::thread net_thread_;

    // Stats
    std::atomic<double> rtt_ms_{0.0};
    std::atomic<double> jitter_ms_{0.0};
    std::atomic<double> target_delay_ms_{35.0};
    std::atomic<uint64_t> packets_received_{0};
    std::atomic<uint64_t> recovered_frames_{0};
    std::atomic<uint64_t> fec_used_{0};
    std::atomic<uint64_t> plc_used_{0};
    std::atomic<uint64_t> underruns_{0};
    std::atomic<uint32_t> server_bitrate_kbps_{0};
    std::atomic<uint32_t> server_redundancy_{0};
    std::atomic<int32_t> oboe_burst_frames_{0};
    std::atomic<bool> oboe_low_latency_{false};
    std::atomic<bool> oboe_exclusive_{false};
    mutable std::mutex err_mutex_;
    std::string last_error_;
};

} // namespace airwave
