#include "audio_client.hpp"

#include <android/log.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <opus.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>

#define LOG_TAG "AirWaveNative"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace airwave {

AudioClient::AudioClient() {
    std::random_device rd;
    client_id_ = (rd() << 16) ^ rd();
    if (client_id_ == 0) client_id_ = 0x5A17C0DEu;
}

AudioClient::~AudioClient() {
    stop();
}

uint32_t AudioClient::monotonic_ms() {
    using namespace std::chrono;
    return static_cast<uint32_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

uint64_t AudioClient::monotonic_us() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

void AudioClient::set_target_latency_ms(uint16_t ms) {
    const uint16_t clamped = std::clamp<uint16_t>(ms, 10, 100);
    target_latency_ms_.store(clamped, std::memory_order_relaxed);
}

void AudioClient::set_volume(float vol) {
    volume_.store(std::clamp(vol, 0.0f, 1.5f), std::memory_order_relaxed);
}

bool AudioClient::open_oboe_stream() {
    std::lock_guard<std::mutex> lock(stream_mutex_);
    if (stream_) {
        stream_->close();
        stream_.reset();
    }

    oboe::AudioStreamBuilder builder;
    builder.setDirection(oboe::Direction::Output)
           ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
           ->setSharingMode(oboe::SharingMode::Exclusive)
           ->setFormat(oboe::AudioFormat::Float)
           ->setChannelCount(oboe::ChannelCount::Stereo)
           ->setSampleRate(static_cast<int32_t>(kSampleRate))
           ->setSampleRateConversionQuality(oboe::SampleRateConversionQuality::Medium)
           ->setUsage(oboe::Usage::Media)
           ->setContentType(oboe::ContentType::Music)
           ->setDataCallback(this)
           ->setErrorCallback(this);

    oboe::Result result = builder.openStream(stream_);
    if (result != oboe::Result::OK) {
        // Fallback to Shared mode if Exclusive mode is unavailable on this OEM device
        builder.setSharingMode(oboe::SharingMode::Shared);
        result = builder.openStream(stream_);
    }
    if (result != oboe::Result::OK || !stream_) {
        LOGE("Failed to open Oboe stream: %s", oboe::convertToText(result));
        std::lock_guard<std::mutex> el(err_mutex_);
        last_error_ = std::string("Audio output error: ") + oboe::convertToText(result);
        return false;
    }

    // Use 2x burst over zero-loss USB tethering (~8 ms HW) and 3x burst over Wi-Fi (~12 ms HW)
    const int32_t burst = stream_->getFramesPerBurst();
    if (burst > 0) {
        const int32_t mult = is_usb_.load(std::memory_order_relaxed) ? 2 : 3;
        stream_->setBufferSizeInFrames(burst * mult);
    }

    oboe_burst_frames_.store(burst, std::memory_order_relaxed);
    oboe_low_latency_.store(stream_->getPerformanceMode() == oboe::PerformanceMode::LowLatency,
                            std::memory_order_relaxed);
    oboe_exclusive_.store(stream_->getSharingMode() == oboe::SharingMode::Exclusive,
                          std::memory_order_relaxed);

    result = stream_->requestStart();
    if (result != oboe::Result::OK) {
        LOGE("Failed to start Oboe stream: %s", oboe::convertToText(result));
        stream_->close();
        stream_.reset();
        return false;
    }

    LOGI("Oboe started: rate=%d burst=%d mode=%s sharing=%s",
         stream_->getSampleRate(),
         burst,
         oboe::convertToText(stream_->getPerformanceMode()),
         oboe::convertToText(stream_->getSharingMode()));
    return true;
}

void AudioClient::close_oboe_stream() {
    std::lock_guard<std::mutex> lock(stream_mutex_);
    if (stream_) {
        stream_->requestStop();
        stream_->close();
        stream_.reset();
    }
}

void AudioClient::onErrorAfterClose(oboe::AudioStream*, oboe::Result error) {
    LOGI("Oboe stream error after close: %s", oboe::convertToText(error));
    if (running_.load(std::memory_order_acquire) &&
        error == oboe::Result::ErrorDisconnected) {
        restart_stream_.store(true, std::memory_order_release);
    }
}

oboe::DataCallbackResult AudioClient::onAudioReady(oboe::AudioStream*,
                                                   void* audio_data,
                                                   int32_t num_frames) {
    auto* out = static_cast<float*>(audio_data);
    const size_t needed = static_cast<size_t>(num_frames) * kChannels;
    const size_t got = ring_buffer_.pop(out, needed);

    const float vol = volume_.load(std::memory_order_relaxed);
    if (vol != 1.0f) {
        for (size_t i = 0; i < got; ++i) {
            out[i] *= vol;
        }
    }

    if (got < needed) {
        std::memset(out + got, 0, (needed - got) * sizeof(float));
        if (connected_.load(std::memory_order_relaxed)) {
            underruns_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return oboe::DataCallbackResult::Continue;
}

bool AudioClient::start(const std::string& host,
                        uint16_t port,
                        const std::string& device_name,
                        uint16_t target_latency_ms,
                        bool is_usb) {
    stop();

    is_usb_.store(is_usb, std::memory_order_relaxed);
    device_name_ = device_name.empty() ? "Android Device" : device_name;
    set_target_latency_ms(target_latency_ms);
    {
        std::lock_guard<std::mutex> el(err_mutex_);
        last_error_.clear();
    }

    packets_received_.store(0, std::memory_order_relaxed);
    recovered_frames_.store(0, std::memory_order_relaxed);
    fec_used_.store(0, std::memory_order_relaxed);
    plc_used_.store(0, std::memory_order_relaxed);
    underruns_.store(0, std::memory_order_relaxed);
    rtt_ms_.store(0.0, std::memory_order_relaxed);
    connected_.store(false, std::memory_order_release);
    restart_stream_.store(false, std::memory_order_release);

    ring_buffer_.clear();
    const uint16_t req = target_latency_ms_.load(std::memory_order_relaxed);
    const uint32_t init_jb = is_usb ? (req > 10 ? (req - 5) : 5u) : (req > 25 ? (req - 15) : 10u);
    jitter_buffer_.set_base_target_ms(init_jb);
    jitter_buffer_.reset();
    resampler_.reset();

    int err = OPUS_OK;
    decoder_ = opus_decoder_create(static_cast<opus_int32>(kSampleRate),
                                   static_cast<int>(kChannels), &err);
    if (err != OPUS_OK || !decoder_) {
        std::lock_guard<std::mutex> el(err_mutex_);
        last_error_ = "Failed to initialize Opus decoder";
        return false;
    }

    if (!open_oboe_stream()) {
        opus_decoder_destroy(decoder_);
        decoder_ = nullptr;
        return false;
    }

    running_.store(true, std::memory_order_release);
    net_thread_ = std::thread(&AudioClient::net_thread_main, this, host, port);
    return true;
}

void AudioClient::stop() {
    running_.store(false, std::memory_order_release);
    if (net_thread_.joinable()) {
        net_thread_.join();
    }
    close_oboe_stream();
    if (decoder_) {
        opus_decoder_destroy(decoder_);
        decoder_ = nullptr;
    }
    connected_.store(false, std::memory_order_release);
    ring_buffer_.clear();
}

void AudioClient::send_control(int sock, const void* addr, uint32_t addr_len, const ControlPacket& msg) {
    uint8_t buf[160];
    const size_t n = serialize_control_packet(buf, sizeof(buf), msg);
    if (n > 0) {
        sendto(sock, buf, n, 0, static_cast<const sockaddr*>(addr), static_cast<socklen_t>(addr_len));
    }
}

void AudioClient::net_thread_main(std::string host, uint16_t port) {
    // Boost thread priority so Wi-Fi packets are decoded promptly without scheduling jitter
    setpriority(PRIO_PROCESS, 0, -16);

    addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    const std::string port_str = std::to_string(port);
    if (getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
        std::lock_guard<std::mutex> el(err_mutex_);
        last_error_ = "Could not resolve host " + host;
        running_.store(false, std::memory_order_release);
        return;
    }

    sockaddr_in server_addr = {};
    std::memcpy(&server_addr, res->ai_addr, sizeof(sockaddr_in));
    freeaddrinfo(res);

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        std::lock_guard<std::mutex> el(err_mutex_);
        last_error_ = "Failed to create UDP socket";
        running_.store(false, std::memory_order_release);
        return;
    }

    int rcv_buf = 256 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcv_buf, sizeof(rcv_buf));
    int tos = 0xB8;
    setsockopt(sock, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));

    timeval tv = {};
    tv.tv_sec = 0;
    tv.tv_usec = 4000; // 4 ms poll wake-up for timely 5 ms jitter-buffer drain
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    const bool usb_mode = is_usb_.load(std::memory_order_relaxed);
    const uint16_t ctrl_flags = usb_mode ? ControlFlags::kTransportUsb : 0;

    auto send_hello = [&]() {
        ControlPacket p;
        p.type = ControlType::Hello;
        p.flags = ctrl_flags;
        p.client_id = client_id_;
        p.requested_latency_ms = target_latency_ms_.load(std::memory_order_relaxed);
        p.name = device_name_;
        send_control(sock, &server_addr, sizeof(server_addr), p);
    };

    auto send_ping = [&]() {
        ControlPacket p;
        p.type = ControlType::Ping;
        p.client_id = client_id_;
        p.time_us = monotonic_us();
        send_control(sock, &server_addr, sizeof(server_addr), p);
    };

    send_hello();
    send_ping();

    auto last_keepalive = std::chrono::steady_clock::now();
    auto last_ping = std::chrono::steady_clock::now();
    auto last_server_rx = std::chrono::steady_clock::now();
    bool got_any_rx = false;

    uint8_t rx_buf[kMaxUdpPayload];
    std::array<float, kFrameSamples * kChannels> pcm_frame{};
    std::array<float, (kFrameSamples + 16) * kChannels> resampled{};

    // Use a 1 ms poll on USB (ultra-low latency) or 2 ms on Wi-Fi; subsequent drains use MSG_DONTWAIT
    timeval tv_poll = {};
    tv_poll.tv_sec = 0;
    tv_poll.tv_usec = usb_mode ? 1000 : 2000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv_poll, sizeof(tv_poll));

    // Leaner decoded ring cushion on USB (5 ms target) vs Wi-Fi (15 ms target)
    const double ring_target_ms = usb_mode ? 5.0 : 15.0;
    const double ring_target_frames = (ring_target_ms * static_cast<double>(kSampleRate)) / 1000.0;
    const size_t ring_max_frames = usb_mode ? 480u : 1440u;       // 10 ms USB / 30 ms Wi-Fi
    const size_t ring_low_water_frames = usb_mode ? 192u : 480u;  // 4 ms USB / 10 ms Wi-Fi
    const size_t ring_hard_cap = usb_mode ? 1920u : 3840u;        // 40 ms USB / 80 ms Wi-Fi

    bool server_exited = false;
    bool timed_out = false;

    while (running_.load(std::memory_order_acquire)) {
        if (restart_stream_.exchange(false, std::memory_order_acq_rel)) {
            open_oboe_stream();
        }

        // Split user slider target into ring cushion + adaptive jitter buffer
        const uint16_t user_target_ms = target_latency_ms_.load(std::memory_order_relaxed);
        const uint32_t jb_base_ms = usb_mode
            ? (user_target_ms > 10 ? (user_target_ms - 5) : 5u)
            : (user_target_ms > 25 ? (user_target_ms - 15) : 10u);
        jitter_buffer_.set_base_target_ms(jb_base_ms);

        // Read up to 1 packet waiting max 1-2 ms, then drain up to 15 more with MSG_DONTWAIT
        for (int rx_iter = 0; rx_iter < 16 && running_.load(std::memory_order_acquire); ++rx_iter) {
            sockaddr_in from = {};
            socklen_t from_len = sizeof(from);
            const int flags = (rx_iter == 0) ? 0 : MSG_DONTWAIT;
            const ssize_t n = recvfrom(sock, rx_buf, sizeof(rx_buf), flags,
                                       reinterpret_cast<sockaddr*>(&from), &from_len);
            if (n <= 0) break;

            const auto now_ms = monotonic_ms();
            last_server_rx = std::chrono::steady_clock::now();
            got_any_rx = true;
            connected_.store(true, std::memory_order_release);

            if (wire::check_magic(rx_buf, static_cast<size_t>(n), kMagicAudio)) {
                ParsedAudioPacket pkt;
                if (parse_audio_packet(rx_buf, static_cast<size_t>(n), pkt)) {
                    packets_received_.fetch_add(1, std::memory_order_relaxed);
                    jitter_buffer_.update_arrival_jitter(now_ms, pkt.timestamp_ms);

                    if ((pkt.flags & AudioFlags::kStreamStart) != 0) {
                        jitter_buffer_.reset();
                        ring_buffer_.clear();
                        resampler_.reset();
                    }

                    // Insert oldest redundant copy first so gaps fill cleanly before newest
                    for (int i = static_cast<int>(pkt.frame_count) - 1; i >= 0; --i) {
                        const uint32_t fseq = pkt.seq - static_cast<uint32_t>(i);
                        const bool is_red = (i > 0);
                        jitter_buffer_.insert_frame(fseq, pkt.frames[i].data, pkt.frames[i].len, is_red);
                    }
                }
            } else if (wire::check_magic(rx_buf, static_cast<size_t>(n), kMagicControl)) {
                ControlPacket ctrl;
                if (parse_control_packet(rx_buf, static_cast<size_t>(n), ctrl)) {
                    if (ctrl.type == ControlType::Ack) {
                        server_bitrate_kbps_.store(ctrl.bitrate_kbps, std::memory_order_relaxed);
                        server_redundancy_.store(ctrl.redundancy, std::memory_order_relaxed);
                    } else if (ctrl.type == ControlType::Bye) {
                        server_exited = true;
                        break;
                    } else if (ctrl.type == ControlType::Pong && ctrl.client_id == client_id_) {
                        const uint64_t rtt_us = monotonic_us() - ctrl.time_us;
                        const double sample_ms = static_cast<double>(rtt_us) / 1000.0;
                        const double prev = rtt_ms_.load(std::memory_order_relaxed);
                        rtt_ms_.store(prev <= 0.0 ? sample_ms : (prev * 0.7 + sample_ms * 0.3),
                                      std::memory_order_relaxed);
                    }
                }
            }
        }

        if (server_exited) break;

        // Hard safety cap: if OS stalled and ring buffer swelled way past target, trim cleanly
        size_t cur_ring_frames = ring_buffer_.available_read() / kChannels;
        if (cur_ring_frames > ring_hard_cap) {
            const size_t drop_frames = cur_ring_frames - static_cast<size_t>(ring_target_frames);
            ring_buffer_.discard(drop_frames * kChannels);
            cur_ring_frames = ring_buffer_.available_read() / kChannels;
        }

        // Decode frames from jitter buffer into the lean ring buffer.
        int decoded_this_loop = 0;
        while (cur_ring_frames < ring_max_frames && decoded_this_loop < 4) {
            const bool allow_conceal = (cur_ring_frames < ring_low_water_frames);
            auto pop = jitter_buffer_.pop_next(allow_conceal);
            if (pop.status == JitterBuffer::PopStatus::Wait) break;

            int decoded_samples = 0;
            if (pop.status == JitterBuffer::PopStatus::HasFrame) {
                decoded_samples = opus_decode_float(
                    decoder_, pop.data, pop.len,
                    pcm_frame.data(), static_cast<int>(kFrameSamples), 0);
            } else if (pop.status == JitterBuffer::PopStatus::UseFec) {
                decoded_samples = opus_decode_float(
                    decoder_, pop.data, pop.len,
                    pcm_frame.data(), static_cast<int>(kFrameSamples), 1);
            } else {
                decoded_samples = opus_decode_float(
                    decoder_, nullptr, 0,
                    pcm_frame.data(), static_cast<int>(kFrameSamples), 0);
            }

            if (decoded_samples > 0) {
                const double total_frames = static_cast<double>(cur_ring_frames) +
                    static_cast<double>(jitter_buffer_.buffered_span_frames() * kFrameSamples);
                const double total_target_frames = ring_target_frames +
                    (jitter_buffer_.stats().target_delay_ms * static_cast<double>(kSampleRate)) / 1000.0;
                resampler_.update_ratio(total_frames, total_target_frames);
                const size_t out_frames = resampler_.process_stereo(
                    pcm_frame.data(), static_cast<size_t>(decoded_samples),
                    resampled.data(), resampled.size() / kChannels);
                if (out_frames > 0) {
                    ring_buffer_.push(resampled.data(), out_frames * kChannels);
                }
            }
            cur_ring_frames = ring_buffer_.available_read() / kChannels;
            ++decoded_this_loop;
        }

        // Update atomic stats (report total latency target = ring + jitter)
        const auto& js = jitter_buffer_.stats();
        jitter_ms_.store(js.jitter_ms, std::memory_order_relaxed);
        target_delay_ms_.store(js.target_delay_ms + ring_target_ms, std::memory_order_relaxed);
        recovered_frames_.store(js.recovered_by_redundancy, std::memory_order_relaxed);
        fec_used_.store(js.fec_used, std::memory_order_relaxed);
        plc_used_.store(js.plc_used, std::memory_order_relaxed);

        const auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_keepalive).count() >=
            static_cast<long long>(kKeepaliveIntervalMs)) {
            last_keepalive = now;
            ControlPacket ka;
            ka.type = ControlType::Keepalive;
            ka.flags = ctrl_flags;
            ka.client_id = client_id_;
            ka.requested_latency_ms = target_latency_ms_.load(std::memory_order_relaxed);
            ka.name = device_name_;
            send_control(sock, &server_addr, sizeof(server_addr), ka);
        }

        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_ping).count() >= 2000) {
            last_ping = now;
            send_ping();
        }

        const auto silent_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - last_server_rx).count();
        if ((got_any_rx && silent_ms > 4500) || (!got_any_rx && silent_ms > 7500)) {
            timed_out = true;
            break;
        }
    }

    if (!server_exited && !timed_out) {
        // Send graceful BYE only on client-initiated disconnect
        ControlPacket bye;
        bye.type = ControlType::Bye;
        bye.client_id = client_id_;
        send_control(sock, &server_addr, sizeof(server_addr), bye);
    }
    close(sock);

    // If server exited or timed out, immediately release audio hardware & clear UI state
    if (server_exited || timed_out) {
        connected_.store(false, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        ring_buffer_.clear();
        close_oboe_stream();
        std::lock_guard<std::mutex> el(err_mutex_);
        last_error_ = server_exited ? "Server closed" : "Connection lost";
    }
}

ClientStats AudioClient::get_stats() const {
    ClientStats s;
    s.running = running_.load(std::memory_order_acquire);
    s.connected = connected_.load(std::memory_order_acquire);
    s.rtt_ms = rtt_ms_.load(std::memory_order_relaxed);
    s.jitter_ms = jitter_ms_.load(std::memory_order_relaxed);
    s.target_delay_ms = target_delay_ms_.load(std::memory_order_relaxed);
    s.buffer_ms = (static_cast<double>(ring_buffer_.available_read()) /
                   static_cast<double>(kChannels * kSampleRate)) * 1000.0;
    s.packets_received = packets_received_.load(std::memory_order_relaxed);
    s.recovered_frames = recovered_frames_.load(std::memory_order_relaxed);
    s.fec_used = fec_used_.load(std::memory_order_relaxed);
    s.plc_used = plc_used_.load(std::memory_order_relaxed);
    s.underruns = underruns_.load(std::memory_order_relaxed);
    s.bitrate_kbps = server_bitrate_kbps_.load(std::memory_order_relaxed);
    s.redundancy = server_redundancy_.load(std::memory_order_relaxed);
    s.oboe_burst_frames = oboe_burst_frames_.load(std::memory_order_relaxed);
    s.oboe_low_latency = oboe_low_latency_.load(std::memory_order_relaxed);
    s.oboe_exclusive = oboe_exclusive_.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> el(err_mutex_);
    s.error = last_error_;
    return s;
}

std::string AudioClient::get_diagnostics_text() const {
    const auto s = get_stats();
    const auto& js = jitter_buffer_.stats();
    int32_t rate = 0;
    int32_t burst = 0;
    int32_t buf_frames = 0;
    int32_t oboe_xruns = -1;
    std::string mode = "closed";
    {
        std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(stream_mutex_));
        if (stream_) {
            rate = stream_->getSampleRate();
            burst = stream_->getFramesPerBurst();
            buf_frames = stream_->getBufferSizeInFrames();
            auto xr = stream_->getXRunCount();
            if (xr) oboe_xruns = xr.value();
            mode = std::string(oboe::convertToText(stream_->getPerformanceMode())) + "/" +
                   oboe::convertToText(stream_->getSharingMode());
        }
    }

    char out[400];
    std::snprintf(out, sizeof(out),
                  "link=%s oboe=%s %dHz burst=%d buf=%d xruns=%d | rtt=%.1fms jit=%.1fms ring=%.1fms "
                  "jb_span=%u target=%.1fms | rx=%llu saved=%llu plc=%llu late=%llu resets=%llu "
                  "underruns=%llu ratio=%.5f",
                  is_usb_.load(std::memory_order_relaxed) ? "USB" : "Wi-Fi",
                  mode.c_str(), rate, burst, buf_frames, oboe_xruns,
                  s.rtt_ms, s.jitter_ms, s.buffer_ms,
                  jitter_buffer_.buffered_span_frames(), s.target_delay_ms,
                  static_cast<unsigned long long>(s.packets_received),
                  static_cast<unsigned long long>(s.recovered_frames),
                  static_cast<unsigned long long>(s.plc_used),
                  static_cast<unsigned long long>(js.late_dropped),
                  static_cast<unsigned long long>(js.resets),
                  static_cast<unsigned long long>(s.underruns),
                  resampler_.current_ratio());
    return std::string(out);
}

} // namespace airwave
