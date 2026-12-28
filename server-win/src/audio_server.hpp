#pragma once

#include "audio_capture.hpp"
#include "config.hpp"
#include "protocol.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct OpusEncoder;

namespace airwave {

struct LocalInterfaceInfo {
    std::string ip;
    std::string broadcast_ip;
    std::string description;
    uint32_t net_addr = 0;   // host byte order
    uint32_t net_mask = 0;   // host byte order
    bool is_usb = false;
};

struct ConnectedClientView {
    uint32_t client_id = 0;
    std::string name;
    std::string ip;
    uint16_t port = 0;
    uint16_t requested_latency_ms = 35;
    uint64_t packets_sent = 0;
    uint32_t last_seen_ms_ago = 0;
    bool is_usb = false;
};

struct ServerStats {
    bool running = false;
    uint64_t frames_encoded = 0;
    uint64_t packets_sent = 0;
    uint64_t bytes_sent = 0;
    double current_kbps = 0.0;
    size_t client_count = 0;
    std::string active_device;
    std::string last_error;
    bool qos_active = false;
};

class AudioServer {
public:
    AudioServer();
    ~AudioServer();

    AudioServer(const AudioServer&) = delete;
    AudioServer& operator=(const AudioServer&) = delete;

    bool start(const ServerConfig& config);
    void stop();
    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }

    ServerStats get_stats() const;
    std::vector<ConnectedClientView> get_clients() const;
    static std::vector<LocalInterfaceInfo> get_local_interfaces();
    static std::vector<std::string> get_local_ipv4_addresses();
    static bool is_ip_on_usb_subnet(const std::string& ip);

private:
    struct ClientEntry {
        uint32_t client_id = 0;
        sockaddr_in addr{};
        std::string ip;
        uint16_t port = 0;
        std::string name;
        uint16_t requested_latency_ms = 35;
        std::chrono::steady_clock::time_point last_seen;
        uint64_t packets_sent = 0;
        uint32_t qos_flow_id = 0;
        bool is_usb = false;
    };

    struct EncodedHistory {
        std::array<uint8_t, kMaxOpusFrameBytes> data{};
        uint16_t len = 0;
        bool valid = false;
    };

    void init_qos();
    void cleanup_qos();
    void attach_client_qos(ClientEntry& client);
    void detach_client_qos(ClientEntry& client);

    bool init_sockets();
    void close_sockets();
    bool init_opus();
    void destroy_opus();

    void on_audio_frames(const float* pcm, size_t frames, bool is_silence);
    void control_thread_main();
    void discovery_thread_main();
    void send_ack(const sockaddr_in& addr);
    void send_announce(SOCKET sock, const sockaddr_in& addr);
    void send_idle_beacon(SOCKET sock);
    static uint32_t monotonic_ms();

    ServerConfig config_;
    uint32_t server_id_ = 0;
    std::atomic<bool> running_{false};

    SOCKET audio_sock_ = INVALID_SOCKET;
    SOCKET disc_sock_ = INVALID_SOCKET;

    OpusEncoder* encoder_ = nullptr;
    std::mutex encode_mutex_;
    uint32_t seq_ = 0;
    bool first_packet_ = true;
    std::array<EncodedHistory, 2> history_{}; // [0] = seq-1, [1] = seq-2

    mutable std::mutex clients_mutex_;
    std::vector<ClientEntry> clients_;

    WasapiLoopbackCapture capture_;
    std::thread control_thread_;
    std::thread discovery_thread_;

    // qWAVE dynamic function pointers (cleanly works on all Windows versions)
    HMODULE qwave_dll_ = nullptr;
    HANDLE qos_handle_ = nullptr;
    void* fn_qos_add_ = nullptr;
    void* fn_qos_remove_ = nullptr;
    void* fn_qos_close_ = nullptr;
    std::atomic<bool> qos_active_{false};

    // Stats
    std::atomic<uint64_t> frames_encoded_{0};
    std::atomic<uint64_t> packets_sent_{0};
    std::atomic<uint64_t> bytes_sent_{0};
    mutable std::mutex stats_mutex_;
    mutable uint64_t last_bytes_snapshot_ = 0;
    mutable std::chrono::steady_clock::time_point last_rate_time_{};
    mutable double last_kbps_ = 0.0;
    std::string last_error_;
};

} // namespace airwave
