#include "audio_server.hpp"
#include "logger.hpp"

#include <iphlpapi.h>
#include <opus.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace airwave {

namespace {

// Minimal qWAVE ABI definitions so we don't depend on MinGW shipping libqwave.a.
struct AwQosVersion {
    USHORT MajorVersion;
    USHORT MinorVersion;
};
enum AwQosTrafficType {
    AwQosTrafficTypeAudioVideo = 3,
    AwQosTrafficTypeVoice = 4,
};
using FnQOSCreateHandle = BOOL(WINAPI*)(AwQosVersion*, PHANDLE);
using FnQOSCloseHandle = BOOL(WINAPI*)(HANDLE);
using FnQOSAddSocketToFlow = BOOL(WINAPI*)(HANDLE, SOCKET, PSOCKADDR, AwQosTrafficType, DWORD, PULONG);
using FnQOSRemoveSocketFromFlow = BOOL(WINAPI*)(HANDLE, SOCKET, ULONG, DWORD);
constexpr DWORD kQosNonAdaptiveFlow = 0x00000002;

uint32_t stable_server_id(const std::string& name, uint16_t port) {
    uint32_t hash = 2166136261u;
    std::string key = name + ":" + std::to_string(port);
    for (unsigned char c : key) {
        hash ^= c;
        hash *= 16777619u;
    }
    return hash == 0 ? 0xA17B9E01u : hash;
}

} // namespace

AudioServer::AudioServer() : server_id_(stable_server_id(ServerConfig::get_default_hostname(), kDefaultAudioPort)) {
    WSADATA wsa = {};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    last_rate_time_ = std::chrono::steady_clock::now();
}

AudioServer::~AudioServer() {
    stop();
    WSACleanup();
}

uint32_t AudioServer::monotonic_ms() {
    using namespace std::chrono;
    return static_cast<uint32_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

namespace {

std::string to_lower_ascii(std::string s) {
    for (char& ch : s) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return s;
}

bool adapter_looks_like_usb_tether(const std::string& friendly_lower,
                                   const std::string& desc_lower,
                                   uint32_t ip_host) {
    const std::string combined = friendly_lower + " " + desc_lower;
    auto has = [&](const char* tok) { return combined.find(tok) != std::string::npos; };

    if (has("bluetooth") || has("hyper-v") || has("virtualbox") ||
        has("vmware") || has("vethernet") || has("wsl") || has("loopback")) {
        return false;
    }
    if (has("rndis") || has("remote ndis") || has("usb ethernet") ||
        has("usb ncm") || has("usbnet") || has("android") || has("tether")) {
        return true;
    }
    // Common Android USB tethering default subnet fallback (192.168.42.0/24)
    if ((ip_host & 0xFFFFFF00u) == 0xC0A82A00u) {
        return true;
    }
    return false;
}

bool parse_ipv4_host(const std::string& ip, uint32_t& out_host) {
    in_addr addr = {};
    if (inet_pton(AF_INET, ip.c_str(), &addr) != 1) return false;
    out_host = ntohl(addr.s_addr);
    return true;
}

std::string format_ipv4_host(uint32_t ip_host) {
    in_addr addr = {};
    addr.s_addr = htonl(ip_host);
    char str[INET_ADDRSTRLEN] = {};
    if (inet_ntop(AF_INET, &addr, str, sizeof(str))) {
        return std::string(str);
    }
    return {};
}

} // namespace

std::vector<LocalInterfaceInfo> AudioServer::get_local_interfaces() {
    std::vector<LocalInterfaceInfo> list;
    ULONG buf_len = 16384;
    std::vector<uint8_t> buf(buf_len);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG ret = GetAdaptersAddresses(AF_INET,
                                     GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                     nullptr, addrs, &buf_len);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(buf_len);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        ret = GetAdaptersAddresses(AF_INET,
                                   GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                   nullptr, addrs, &buf_len);
    }
    if (ret == NO_ERROR) {
        for (auto* a = addrs; a != nullptr; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;

            const std::string friendly = a->FriendlyName ? ServerConfig::wide_to_utf8(a->FriendlyName) : "";
            const std::string desc = a->Description ? ServerConfig::wide_to_utf8(a->Description) : "";
            const std::string friendly_l = to_lower_ascii(friendly);
            const std::string desc_l = to_lower_ascii(desc);

            for (auto* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
                if (u->Address.lpSockaddr && u->Address.lpSockaddr->sa_family == AF_INET) {
                    char str[INET_ADDRSTRLEN] = {};
                    auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
                    if (inet_ntop(AF_INET, &sin->sin_addr, str, sizeof(str))) {
                        std::string s(str);
                        if (s.rfind("169.254.", 0) == 0) continue;

                        const uint32_t ip_host = ntohl(sin->sin_addr.s_addr);
                        const uint32_t prefix = std::min<uint32_t>(u->OnLinkPrefixLength, 32u);
                        const uint32_t mask = (prefix == 0) ? 0u : (0xFFFFFFFFu << (32u - prefix));
                        const uint32_t net = ip_host & mask;
                        const uint32_t bcast = net | (~mask);

                        LocalInterfaceInfo info;
                        info.ip = std::move(s);
                        info.broadcast_ip = format_ipv4_host(bcast);
                        info.description = !desc.empty() ? desc : friendly;
                        info.net_addr = net;
                        info.net_mask = mask;
                        info.is_usb = adapter_looks_like_usb_tether(friendly_l, desc_l, ip_host);
                        list.push_back(std::move(info));
                    }
                }
            }
        }
    }

    // Sort USB tethering interfaces first so users immediately see the lowest-latency address
    std::stable_sort(list.begin(), list.end(), [](const LocalInterfaceInfo& a, const LocalInterfaceInfo& b) {
        return a.is_usb && !b.is_usb;
    });

    if (list.empty()) {
        LocalInterfaceInfo fb;
        fb.ip = "127.0.0.1";
        fb.broadcast_ip = "127.255.255.255";
        fb.description = "Loopback";
        list.push_back(std::move(fb));
    }
    return list;
}

std::vector<std::string> AudioServer::get_local_ipv4_addresses() {
    std::vector<std::string> ips;
    for (const auto& info : get_local_interfaces()) {
        ips.push_back(info.ip);
    }
    return ips;
}

bool AudioServer::is_ip_on_usb_subnet(const std::string& ip) {
    uint32_t ip_host = 0;
    if (!parse_ipv4_host(ip, ip_host)) return false;
    for (const auto& info : get_local_interfaces()) {
        if (info.is_usb && info.net_mask != 0 && (ip_host & info.net_mask) == info.net_addr) {
            return true;
        }
    }
    return false;
}

void AudioServer::init_qos() {
    qos_active_.store(false, std::memory_order_release);
    if (!config_.enable_qos) return;

    qwave_dll_ = LoadLibraryW(L"qwave.dll");
    if (!qwave_dll_) return;

    auto fn_create = reinterpret_cast<FnQOSCreateHandle>(GetProcAddress(qwave_dll_, "QOSCreateHandle"));
    fn_qos_add_ = reinterpret_cast<void*>(GetProcAddress(qwave_dll_, "QOSAddSocketToFlow"));
    fn_qos_remove_ = reinterpret_cast<void*>(GetProcAddress(qwave_dll_, "QOSRemoveSocketFromFlow"));
    fn_qos_close_ = reinterpret_cast<void*>(GetProcAddress(qwave_dll_, "QOSCloseHandle"));

    if (!fn_create || !fn_qos_add_ || !fn_qos_remove_ || !fn_qos_close_) {
        cleanup_qos();
        return;
    }

    AwQosVersion ver = {1, 0};
    if (!fn_create(&ver, &qos_handle_)) {
        cleanup_qos();
        return;
    }
    qos_active_.store(true, std::memory_order_release);
}

void AudioServer::cleanup_qos() {
    if (qos_handle_ && fn_qos_close_) {
        reinterpret_cast<FnQOSCloseHandle>(fn_qos_close_)(qos_handle_);
    }
    qos_handle_ = nullptr;
    fn_qos_add_ = nullptr;
    fn_qos_remove_ = nullptr;
    fn_qos_close_ = nullptr;
    if (qwave_dll_) {
        FreeLibrary(qwave_dll_);
        qwave_dll_ = nullptr;
    }
    qos_active_.store(false, std::memory_order_release);
}

void AudioServer::attach_client_qos(ClientEntry& client) {
    if (!qos_handle_ || !fn_qos_add_ || audio_sock_ == INVALID_SOCKET) return;
    if (client.qos_flow_id != 0) return;

    auto fn_add = reinterpret_cast<FnQOSAddSocketToFlow>(fn_qos_add_);
    ULONG flow_id = 0;
    // Try WMM Voice first (highest Wi-Fi priority); fall back to AudioVideo if router/OS declines.
    if (fn_add(qos_handle_, audio_sock_, reinterpret_cast<PSOCKADDR>(&client.addr),
               AwQosTrafficTypeVoice, kQosNonAdaptiveFlow, &flow_id)) {
        client.qos_flow_id = flow_id;
    } else if (fn_add(qos_handle_, audio_sock_, reinterpret_cast<PSOCKADDR>(&client.addr),
                      AwQosTrafficTypeAudioVideo, kQosNonAdaptiveFlow, &flow_id)) {
        client.qos_flow_id = flow_id;
    }
}

void AudioServer::detach_client_qos(ClientEntry& client) {
    if (!qos_handle_ || !fn_qos_remove_ || client.qos_flow_id == 0) return;
    reinterpret_cast<FnQOSRemoveSocketFromFlow>(fn_qos_remove_)(qos_handle_, audio_sock_, client.qos_flow_id, 0);
    client.qos_flow_id = 0;
}

bool AudioServer::init_opus() {
    destroy_opus();
    int err = OPUS_OK;
    encoder_ = opus_encoder_create(static_cast<opus_int32>(kSampleRate),
                                   static_cast<int>(kChannels),
                                   OPUS_APPLICATION_RESTRICTED_LOWDELAY,
                                   &err);
    if (err != OPUS_OK || !encoder_) {
        last_error_ = "Failed to initialize Opus encoder";
        return false;
    }

    opus_encoder_ctl(encoder_, OPUS_SET_BITRATE(static_cast<opus_int32>(config_.bitrate_kbps) * 1000));
    opus_encoder_ctl(encoder_, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(encoder_, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
    opus_encoder_ctl(encoder_, OPUS_SET_VBR(1));
    opus_encoder_ctl(encoder_, OPUS_SET_INBAND_FEC(1));
    // Tuned for 2.4 GHz Wi-Fi: slightly more resilient packet-loss signaling
    opus_encoder_ctl(encoder_, OPUS_SET_PACKET_LOSS_PERC(8));
    opus_encoder_ctl(encoder_, OPUS_SET_DTX(0));
    return true;
}

void AudioServer::destroy_opus() {
    std::lock_guard<std::mutex> lock(encode_mutex_);
    if (encoder_) {
        opus_encoder_destroy(encoder_);
        encoder_ = nullptr;
    }
    history_[0] = {};
    history_[1] = {};
    seq_ = 0;
    first_packet_ = true;
}

bool AudioServer::init_sockets() {
    close_sockets();

    audio_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (audio_sock_ == INVALID_SOCKET) {
        last_error_ = "Failed to create audio UDP socket";
        return false;
    }

    BOOL yes = TRUE;
#ifdef SO_EXCLUSIVEADDRUSE
    setsockopt(audio_sock_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&yes), sizeof(yes));
#else
    setsockopt(audio_sock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
#endif

    int snd_buf = 256 * 1024;
    int rcv_buf = 64 * 1024;
    setsockopt(audio_sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&snd_buf), sizeof(snd_buf));
    setsockopt(audio_sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv_buf), sizeof(rcv_buf));

    // Set DSCP EF as secondary hint (qWAVE handles Windows 10/11 WMM properly)
    int tos = 0xB8;
    setsockopt(audio_sock_, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&tos), sizeof(tos));

    DWORD timeout_ms = 200;
    setsockopt(audio_sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

    sockaddr_in bind_addr = {};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = INADDR_ANY;
    bind_addr.sin_port = htons(config_.audio_port);
    if (bind(audio_sock_, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) == SOCKET_ERROR) {
        const int wsa_err = WSAGetLastError();
        last_error_ = "Port " + std::to_string(config_.audio_port) +
                      " is already in use (another AirWaveServer may be running).";
        ServerLogger::log("ERROR: bind audio port %u failed (WSA %d)", config_.audio_port, wsa_err);
        close_sockets();
        return false;
    }

    // Discovery UDP socket on fixed port 48101 (exclusive so duplicate servers cannot respond)
    disc_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (disc_sock_ != INVALID_SOCKET) {
#ifdef SO_EXCLUSIVEADDRUSE
        setsockopt(disc_sock_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&yes), sizeof(yes));
#else
        setsockopt(disc_sock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
#endif
        setsockopt(disc_sock_, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
        setsockopt(disc_sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

        sockaddr_in daddr = {};
        daddr.sin_family = AF_INET;
        daddr.sin_addr.s_addr = INADDR_ANY;
        daddr.sin_port = htons(config_.discovery_port);
        if (bind(disc_sock_, reinterpret_cast<sockaddr*>(&daddr), sizeof(daddr)) == SOCKET_ERROR) {
            ServerLogger::log("WARN: bind discovery port %u failed (WSA %d)", config_.discovery_port, WSAGetLastError());
            closesocket(disc_sock_);
            disc_sock_ = INVALID_SOCKET;
        } else {
            // Join multicast group on every active IPv4 interface
            for (const auto& ip : get_local_ipv4_addresses()) {
                ip_mreq mreq = {};
                inet_pton(AF_INET, kMulticastGroup, &mreq.imr_multiaddr);
                inet_pton(AF_INET, ip.c_str(), &mreq.imr_interface);
                setsockopt(disc_sock_, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                           reinterpret_cast<const char*>(&mreq), sizeof(mreq));
            }
        }
    }
    return true;
}

void AudioServer::close_sockets() {
    if (audio_sock_ != INVALID_SOCKET) {
        closesocket(audio_sock_);
        audio_sock_ = INVALID_SOCKET;
    }
    if (disc_sock_ != INVALID_SOCKET) {
        closesocket(disc_sock_);
        disc_sock_ = INVALID_SOCKET;
    }
}

bool AudioServer::start(const ServerConfig& config) {
    stop();
    config_ = config;
    if (config_.display_name.empty()) {
        config_.display_name = ServerConfig::get_default_hostname();
    }
    server_id_ = stable_server_id(config_.display_name, config_.audio_port);
    last_error_.clear();

    if (!init_opus()) return false;
    if (!init_sockets()) {
        destroy_opus();
        return false;
    }
    init_qos();
    ServerLogger::log("START pid=%lu name='%s' port=%u disc=%u bitrate=%u red=%u qos=%d server_id=0x%08X",
                      GetCurrentProcessId(), config_.display_name.c_str(),
                      config_.audio_port, config_.discovery_port,
                      config_.bitrate_kbps, config_.redundancy,
                      qos_active_.load() ? 1 : 0, server_id_);

    frames_encoded_.store(0, std::memory_order_relaxed);
    packets_sent_.store(0, std::memory_order_relaxed);
    bytes_sent_.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        last_bytes_snapshot_ = 0;
        last_rate_time_ = std::chrono::steady_clock::now();
        last_kbps_ = 0.0;
    }

    running_.store(true, std::memory_order_release);
    control_thread_ = std::thread(&AudioServer::control_thread_main, this);
    if (disc_sock_ != INVALID_SOCKET) {
        discovery_thread_ = std::thread(&AudioServer::discovery_thread_main, this);
    }

    capture_.start(config_.device_id, [this](const float* pcm, size_t frames, bool is_silence) {
        on_audio_frames(pcm, frames, is_silence);
    });
    return true;
}

void AudioServer::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    capture_.stop();

    if (control_thread_.joinable()) control_thread_.join();
    if (discovery_thread_.joinable()) discovery_thread_.join();

    // Notify connected Android clients immediately (sent twice for 2.4 GHz reliability)
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        if (audio_sock_ != INVALID_SOCKET) {
            uint8_t bye_buf[32];
            for (auto& c : clients_) {
                ControlPacket bye;
                bye.type = ControlType::Bye;
                bye.client_id = c.client_id;
                const size_t n = serialize_control_packet(bye_buf, sizeof(bye_buf), bye);
                if (n > 0) {
                    sendto(audio_sock_, reinterpret_cast<const char*>(bye_buf), static_cast<int>(n), 0,
                           reinterpret_cast<const sockaddr*>(&c.addr), sizeof(c.addr));
                    sendto(audio_sock_, reinterpret_cast<const char*>(bye_buf), static_cast<int>(n), 0,
                           reinterpret_cast<const sockaddr*>(&c.addr), sizeof(c.addr));
                }
                detach_client_qos(c);
            }
        }
        clients_.clear();
    }

    cleanup_qos();
    close_sockets();
    destroy_opus();
}

void AudioServer::on_audio_frames(const float* pcm, size_t frames, bool is_silence) {
    if (!running_.load(std::memory_order_acquire) || frames != kFrameSamples) return;

    bool has_usb = false;
    bool has_wifi = false;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        if (clients_.empty()) {
            first_packet_ = true;
            return;
        }
        for (const auto& c : clients_) {
            if (c.is_usb) has_usb = true;
            else has_wifi = true;
        }
    }

    uint8_t wifi_pkt[kMaxUdpPayload];
    size_t wifi_len = 0;
    uint8_t usb_pkt[kMaxUdpPayload];
    size_t usb_len = 0;

    {
        std::lock_guard<std::mutex> lock(encode_mutex_);
        if (!encoder_) return;

        std::array<uint8_t, kMaxOpusFrameBytes> encoded{};
        const opus_int32 nbytes = opus_encode_float(
            encoder_, pcm, static_cast<int>(kFrameSamples),
            encoded.data(), static_cast<opus_int32>(encoded.size()));
        if (nbytes <= 0) return;

        frames_encoded_.fetch_add(1, std::memory_order_relaxed);

        const uint32_t ts_ms = monotonic_ms();
        uint8_t flags = AudioFlags::kFecEnabled;
        if (is_silence) flags |= AudioFlags::kSilence;
        if (first_packet_) {
            flags |= AudioFlags::kStreamStart;
            first_packet_ = false;
        }

        // Single-frame packet for zero-loss USB tethering (~80-100 bytes)
        if (has_usb) {
            AudioFrameRef single_ref = {encoded.data(), static_cast<uint16_t>(nbytes)};
            usb_len = serialize_audio_packet(
                usb_pkt, sizeof(usb_pkt),
                seq_, ts_ms, flags, &single_ref, 1);
        }

        // Piggyback-redundant packet [seq, seq-1, seq-2] for Wi-Fi clients
        if (has_wifi) {
            std::array<AudioFrameRef, kMaxFramesPerPacket> refs{};
            uint8_t frame_count = 0;
            refs[frame_count++] = {encoded.data(), static_cast<uint16_t>(nbytes)};

            const uint8_t red = std::min<uint8_t>(config_.redundancy, kMaxRedundancy);
            if (red >= 1 && history_[0].valid) {
                refs[frame_count++] = {history_[0].data.data(), history_[0].len};
            }
            if (red >= 2 && history_[1].valid) {
                refs[frame_count++] = {history_[1].data.data(), history_[1].len};
            }
            wifi_len = serialize_audio_packet(
                wifi_pkt, sizeof(wifi_pkt),
                seq_, ts_ms, flags, refs.data(), frame_count);
        }

        // Shift rolling redundancy history
        history_[1] = history_[0];
        std::memcpy(history_[0].data.data(), encoded.data(), static_cast<size_t>(nbytes));
        history_[0].len = static_cast<uint16_t>(nbytes);
        history_[0].valid = true;
        ++seq_;
    }

    std::lock_guard<std::mutex> lock(clients_mutex_);
    for (auto& c : clients_) {
        const uint8_t* ptr = c.is_usb ? usb_pkt : wifi_pkt;
        const size_t len = c.is_usb ? usb_len : wifi_len;
        if (len == 0) continue;
        const int sent = sendto(audio_sock_,
                                reinterpret_cast<const char*>(ptr),
                                static_cast<int>(len), 0,
                                reinterpret_cast<const sockaddr*>(&c.addr),
                                sizeof(c.addr));
        if (sent > 0) {
            c.packets_sent++;
            packets_sent_.fetch_add(1, std::memory_order_relaxed);
            bytes_sent_.fetch_add(static_cast<uint64_t>(sent), std::memory_order_relaxed);
        }
    }
}

void AudioServer::send_ack(const sockaddr_in& addr) {
    ControlPacket ack;
    ack.type = ControlType::Ack;
    ack.sample_rate = kSampleRate;
    ack.channels = static_cast<uint8_t>(kChannels);
    ack.frame_ms = static_cast<uint8_t>(kFrameDurationMs);
    ack.redundancy = config_.redundancy;
    ack.bitrate_kbps = config_.bitrate_kbps;

    uint8_t buf[64];
    const size_t n = serialize_control_packet(buf, sizeof(buf), ack);
    if (n > 0) {
        sendto(audio_sock_, reinterpret_cast<const char*>(buf), static_cast<int>(n), 0,
               reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    }
}

void AudioServer::control_thread_main() {
    uint8_t buf[512];
    auto last_prune = std::chrono::steady_clock::now();

    while (running_.load(std::memory_order_acquire)) {
        sockaddr_in from = {};
        int from_len = sizeof(from);
        const int n = recvfrom(audio_sock_, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                               reinterpret_cast<sockaddr*>(&from), &from_len);

        const auto now = std::chrono::steady_clock::now();
        if (n > 0) {
            ControlPacket msg;
            if (parse_control_packet(buf, static_cast<size_t>(n), msg)) {
                char ip_str[INET_ADDRSTRLEN] = {};
                inet_ntop(AF_INET, &from.sin_addr, ip_str, sizeof(ip_str));
                const uint16_t port = ntohs(from.sin_port);

                if (msg.type == ControlType::Hello || msg.type == ControlType::Keepalive) {
                    const bool client_is_usb =
                        ((msg.flags & ControlFlags::kTransportUsb) != 0) ||
                        is_ip_on_usb_subnet(ip_str);
                    std::lock_guard<std::mutex> lock(clients_mutex_);
                    auto it = std::find_if(clients_.begin(), clients_.end(), [&](const ClientEntry& c) {
                        return (c.client_id == msg.client_id) || (c.ip == ip_str && c.port == port);
                    });
                    if (it == clients_.end()) {
                        ClientEntry entry;
                        entry.client_id = msg.client_id;
                        entry.addr = from;
                        entry.ip = ip_str;
                        entry.port = port;
                        entry.name = msg.name.empty() ? "Android Device" : msg.name;
                        entry.requested_latency_ms = msg.requested_latency_ms;
                        entry.last_seen = now;
                        entry.is_usb = client_is_usb;
                        if (!entry.is_usb) {
                            attach_client_qos(entry);
                        }
                        ServerLogger::log("CLIENT_JOIN '%s' %s:%u id=0x%08X transport=%s target=%ums qos_flow=%lu",
                                          entry.name.c_str(), entry.ip.c_str(), entry.port,
                                          entry.client_id, entry.is_usb ? "USB" : "Wi-Fi",
                                          entry.requested_latency_ms,
                                          static_cast<unsigned long>(entry.qos_flow_id));
                        clients_.push_back(std::move(entry));
                    } else {
                        it->client_id = msg.client_id;
                        it->addr = from;
                        it->ip = ip_str;
                        it->port = port;
                        if (!msg.name.empty()) it->name = msg.name;
                        it->requested_latency_ms = msg.requested_latency_ms;
                        it->last_seen = now;
                        it->is_usb = client_is_usb;
                    }
                    send_ack(from);
                } else if (msg.type == ControlType::Bye) {
                    std::lock_guard<std::mutex> lock(clients_mutex_);
                    auto it = std::find_if(clients_.begin(), clients_.end(), [&](const ClientEntry& c) {
                        return c.client_id == msg.client_id || (c.ip == ip_str && c.port == port);
                    });
                    if (it != clients_.end()) {
                        ServerLogger::log("CLIENT_BYE '%s' %s:%u pkts=%llu",
                                          it->name.c_str(), it->ip.c_str(), it->port,
                                          static_cast<unsigned long long>(it->packets_sent));
                        detach_client_qos(*it);
                        clients_.erase(it);
                    }
                } else if (msg.type == ControlType::Ping) {
                    // Refresh client keepalive on ping and echo exact timestamp back
                    {
                        std::lock_guard<std::mutex> lock(clients_mutex_);
                        for (auto& c : clients_) {
                            if (c.client_id == msg.client_id) {
                                c.last_seen = now;
                                break;
                            }
                        }
                    }
                    ControlPacket pong;
                    pong.type = ControlType::Pong;
                    pong.client_id = msg.client_id;
                    pong.time_us = msg.time_us;
                    uint8_t out[64];
                    const size_t on = serialize_control_packet(out, sizeof(out), pong);
                    if (on > 0) {
                        sendto(audio_sock_, reinterpret_cast<const char*>(out), static_cast<int>(on), 0,
                               reinterpret_cast<const sockaddr*>(&from), sizeof(from));
                    }
                }
            }
        }

        // Prune timed-out clients every 1 second
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_prune).count() >= 1000) {
            last_prune = now;
            std::lock_guard<std::mutex> lock(clients_mutex_);
            for (auto it = clients_.begin(); it != clients_.end();) {
                const auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - it->last_seen).count();
                if (age_ms > static_cast<long long>(kClientTimeoutMs)) {
                    detach_client_qos(*it);
                    it = clients_.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
}

void AudioServer::send_announce(SOCKET sock, const sockaddr_in& addr) {
    char target_ip[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &addr.sin_addr, target_ip, sizeof(target_ip));

    DiscoveryPacket ann;
    ann.type = DiscoveryType::Announce;
    ann.audio_port = config_.audio_port;
    ann.server_id = server_id_;
    ann.sample_rate = kSampleRate;
    ann.bitrate_kbps = config_.bitrate_kbps;
    ann.redundancy = config_.redundancy;
    ann.flags = DiscoveryFlags::kActive;
    if (is_ip_on_usb_subnet(target_ip)) {
        ann.flags |= DiscoveryFlags::kUsbTether;
    }
    ann.name = config_.display_name;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        ann.client_count = static_cast<uint8_t>(std::min<size_t>(clients_.size(), 255));
    }

    uint8_t out[160];
    const size_t n = serialize_discovery_packet(out, sizeof(out), ann);
    if (n > 0) {
        sendto(sock, reinterpret_cast<const char*>(out), static_cast<int>(n), 0,
               reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    }
}

void AudioServer::send_idle_beacon(SOCKET sock) {
    // Only send periodic beacons when idle; include every interface's directed broadcast
    // so USB tethering (RNDIS/NCM) receives discovery announcements even when Wi-Fi is also up.
    for (const auto& iface : get_local_interfaces()) {
        if (!iface.broadcast_ip.empty() && iface.ip != "127.0.0.1") {
            sockaddr_in dbcast = {};
            dbcast.sin_family = AF_INET;
            dbcast.sin_port = htons(config_.discovery_port);
            if (inet_pton(AF_INET, iface.broadcast_ip.c_str(), &dbcast.sin_addr) == 1) {
                send_announce(sock, dbcast);
            }
        }
    }

    sockaddr_in bcast = {};
    bcast.sin_family = AF_INET;
    bcast.sin_port = htons(config_.discovery_port);
    bcast.sin_addr.s_addr = INADDR_BROADCAST;
    send_announce(sock, bcast);

    sockaddr_in mcast = {};
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(config_.discovery_port);
    inet_pton(AF_INET, kMulticastGroup, &mcast.sin_addr);
    send_announce(sock, mcast);
}

void AudioServer::discovery_thread_main() {
    uint8_t buf[256];
    auto last_beacon = std::chrono::steady_clock::now();

    while (running_.load(std::memory_order_acquire)) {
        sockaddr_in from = {};
        int from_len = sizeof(from);
        const int n = recvfrom(disc_sock_, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                               reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n > 0) {
            DiscoveryPacket req;
            if (parse_discovery_packet(buf, static_cast<size_t>(n), req) &&
                req.type == DiscoveryType::Discover) {
                send_announce(disc_sock_, from);
            }
        }

        const auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_beacon).count() >= 4000) {
            last_beacon = now;
            size_t cnt = 0;
            {
                std::lock_guard<std::mutex> lock(clients_mutex_);
                cnt = clients_.size();
            }
            if (cnt == 0) {
                send_idle_beacon(disc_sock_);
            }
        }
    }
}

ServerStats AudioServer::get_stats() const {
    ServerStats s;
    s.running = running_.load(std::memory_order_acquire);
    s.frames_encoded = frames_encoded_.load(std::memory_order_relaxed);
    s.packets_sent = packets_sent_.load(std::memory_order_relaxed);
    s.bytes_sent = bytes_sent_.load(std::memory_order_relaxed);
    s.active_device = capture_.active_device_name();
    s.last_error = last_error_.empty() ? capture_.last_error() : last_error_;
    s.qos_active = qos_active_.load(std::memory_order_acquire);

    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        s.client_count = clients_.size();
    }

    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        const auto now = std::chrono::steady_clock::now();
        const double dt = std::chrono::duration<double>(now - last_rate_time_).count();
        if (dt >= 0.4) {
            const uint64_t delta_bytes = s.bytes_sent >= last_bytes_snapshot_
                                             ? (s.bytes_sent - last_bytes_snapshot_)
                                             : 0;
            last_kbps_ = (static_cast<double>(delta_bytes) * 8.0) / (dt * 1000.0);
            last_bytes_snapshot_ = s.bytes_sent;
            last_rate_time_ = now;
        }
        s.current_kbps = s.running ? last_kbps_ : 0.0;
    }
    return s;
}

std::vector<ConnectedClientView> AudioServer::get_clients() const {
    std::vector<ConnectedClientView> out;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(clients_mutex_);
    out.reserve(clients_.size());
    for (const auto& c : clients_) {
        ConnectedClientView v;
        v.client_id = c.client_id;
        v.name = c.name;
        v.ip = c.ip;
        v.port = c.port;
        v.requested_latency_ms = c.requested_latency_ms;
        v.packets_sent = c.packets_sent;
        v.last_seen_ms_ago = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - c.last_seen).count());
        v.is_usb = c.is_usb;
        out.push_back(std::move(v));
    }
    return out;
}

} // namespace airwave
