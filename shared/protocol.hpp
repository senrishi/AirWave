#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace airwave {

// Protocol constants tuned for 2.4 GHz Wi-Fi low-latency streaming
inline constexpr uint8_t kProtocolVersion = 1;
inline constexpr uint16_t kDefaultAudioPort = 48100;
inline constexpr uint16_t kDiscoveryPort = 48101;
inline constexpr char kMulticastGroup[] = "239.255.77.88";

inline constexpr uint32_t kSampleRate = 48000;
inline constexpr uint32_t kChannels = 2;
inline constexpr uint32_t kFrameDurationMs = 5;
inline constexpr uint32_t kFrameSamples = (kSampleRate * kFrameDurationMs) / 1000; // 240 samples/ch
inline constexpr uint32_t kMaxRedundancy = 2; // 1 current + up to 2 previous frames
inline constexpr uint32_t kMaxFramesPerPacket = 1 + kMaxRedundancy;
inline constexpr size_t kMaxOpusFrameBytes = 1024;
inline constexpr size_t kMaxNameLen = 64;
inline constexpr size_t kMaxUdpPayload = 1400;

inline constexpr uint32_t kKeepaliveIntervalMs = 1500;
inline constexpr uint32_t kClientTimeoutMs = 6000;

// Magic headers
inline constexpr std::array<uint8_t, 4> kMagicAudio   = {'A', 'W', 'A', '1'};
inline constexpr std::array<uint8_t, 4> kMagicControl = {'A', 'W', 'C', '1'};
inline constexpr std::array<uint8_t, 4> kMagicDisc    = {'A', 'W', 'D', '1'};

// Audio packet flags
namespace AudioFlags {
inline constexpr uint8_t kFecEnabled   = 1u << 0;
inline constexpr uint8_t kSilence      = 1u << 1;
inline constexpr uint8_t kStreamStart  = 1u << 2;
} // namespace AudioFlags

// Control packet flags (carried in ControlPacket header flags field)
namespace ControlFlags {
inline constexpr uint16_t kTransportUsb = 1u << 0;
} // namespace ControlFlags

// Discovery flags
namespace DiscoveryFlags {
inline constexpr uint8_t kActive    = 1u << 0;
inline constexpr uint8_t kUsbTether = 1u << 1;
} // namespace DiscoveryFlags

enum class ControlType : uint8_t {
    Hello     = 1,
    Keepalive = 2,
    Bye       = 3,
    Ack       = 4,
    Ping      = 5,
    Pong      = 6,
};

enum class DiscoveryType : uint8_t {
    Discover = 1,
    Announce = 2,
};

// Little-endian safe read/write helpers
namespace wire {

inline void write_u8(uint8_t*& p, uint8_t v) { *p++ = v; }

inline void write_u16(uint8_t*& p, uint16_t v) {
    *p++ = static_cast<uint8_t>(v & 0xFFu);
    *p++ = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void write_u32(uint8_t*& p, uint32_t v) {
    *p++ = static_cast<uint8_t>(v & 0xFFu);
    *p++ = static_cast<uint8_t>((v >> 8) & 0xFFu);
    *p++ = static_cast<uint8_t>((v >> 16) & 0xFFu);
    *p++ = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void write_u64(uint8_t*& p, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        *p++ = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    }
}

inline void write_bytes(uint8_t*& p, const void* src, size_t n) {
    if (n > 0) {
        std::memcpy(p, src, n);
        p += n;
    }
}

inline bool read_u8(const uint8_t*& p, const uint8_t* end, uint8_t& out) {
    if (end - p < 1) return false;
    out = *p++;
    return true;
}

inline bool read_u16(const uint8_t*& p, const uint8_t* end, uint16_t& out) {
    if (end - p < 2) return false;
    out = static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
    p += 2;
    return true;
}

inline bool read_u32(const uint8_t*& p, const uint8_t* end, uint32_t& out) {
    if (end - p < 4) return false;
    out = static_cast<uint32_t>(p[0]) |
          (static_cast<uint32_t>(p[1]) << 8) |
          (static_cast<uint32_t>(p[2]) << 16) |
          (static_cast<uint32_t>(p[3]) << 24);
    p += 4;
    return true;
}

inline bool read_u64(const uint8_t*& p, const uint8_t* end, uint64_t& out) {
    if (end - p < 8) return false;
    out = 0;
    for (int i = 0; i < 8; ++i) {
        out |= static_cast<uint64_t>(p[i]) << (i * 8);
    }
    p += 8;
    return true;
}

inline bool check_magic(const uint8_t* data, size_t len, const std::array<uint8_t, 4>& magic) {
    return len >= 4 && std::memcmp(data, magic.data(), 4) == 0;
}

} // namespace wire

// ---------------- Audio Packet ----------------

struct AudioFrameRef {
    const uint8_t* data = nullptr;
    uint16_t len = 0;
};

struct ParsedAudioPacket {
    uint8_t flags = 0;
    uint8_t frame_count = 0;
    uint32_t seq = 0;           // sequence number of frames[0] (newest)
    uint32_t timestamp_ms = 0;  // sender monotonic ms
    std::array<AudioFrameRef, kMaxFramesPerPacket> frames{};
};

// Serializes an audio packet with piggyback redundancy into `out_buf`.
// `frame_ptrs[0]` is newest (`seq`), `frame_ptrs[1]` is `seq-1`, `frame_ptrs[2]` is `seq-2`.
inline size_t serialize_audio_packet(
    uint8_t* out_buf,
    size_t out_cap,
    uint32_t seq,
    uint32_t timestamp_ms,
    uint8_t flags,
    const AudioFrameRef* frames,
    uint8_t frame_count)
{
    if (frame_count == 0 || frame_count > kMaxFramesPerPacket) return 0;
    size_t needed = 16;
    for (uint8_t i = 0; i < frame_count; ++i) {
        if (frames[i].len > kMaxOpusFrameBytes) return 0;
        needed += 2 + frames[i].len;
    }
    if (needed > out_cap) return 0;

    uint8_t* p = out_buf;
    wire::write_bytes(p, kMagicAudio.data(), 4);
    wire::write_u8(p, kProtocolVersion);
    wire::write_u8(p, flags);
    wire::write_u8(p, frame_count);
    wire::write_u8(p, 0); // reserved
    wire::write_u32(p, seq);
    wire::write_u32(p, timestamp_ms);
    for (uint8_t i = 0; i < frame_count; ++i) {
        wire::write_u16(p, frames[i].len);
        if (frames[i].len > 0 && frames[i].data != nullptr) {
            wire::write_bytes(p, frames[i].data, frames[i].len);
        }
    }
    return static_cast<size_t>(p - out_buf);
}

inline bool parse_audio_packet(const uint8_t* data, size_t len, ParsedAudioPacket& out) {
    if (!wire::check_magic(data, len, kMagicAudio) || len < 16) return false;
    const uint8_t* p = data + 4;
    const uint8_t* end = data + len;

    uint8_t version = 0, reserved = 0;
    if (!wire::read_u8(p, end, version) || version != kProtocolVersion) return false;
    if (!wire::read_u8(p, end, out.flags)) return false;
    if (!wire::read_u8(p, end, out.frame_count)) return false;
    if (!wire::read_u8(p, end, reserved)) return false;
    if (out.frame_count == 0 || out.frame_count > kMaxFramesPerPacket) return false;
    if (!wire::read_u32(p, end, out.seq)) return false;
    if (!wire::read_u32(p, end, out.timestamp_ms)) return false;

    for (uint8_t i = 0; i < out.frame_count; ++i) {
        uint16_t flen = 0;
        if (!wire::read_u16(p, end, flen)) return false;
        if (flen > kMaxOpusFrameBytes || static_cast<size_t>(end - p) < flen) return false;
        out.frames[i].data = (flen > 0) ? p : nullptr;
        out.frames[i].len = flen;
        p += flen;
    }
    return true;
}

// ---------------- Control Packet ----------------

struct ControlPacket {
    ControlType type = ControlType::Keepalive;
    uint16_t flags = 0;
    uint32_t client_id = 0;
    uint16_t requested_latency_ms = 35;
    std::string name;

    // Ack fields
    uint32_t sample_rate = kSampleRate;
    uint8_t channels = static_cast<uint8_t>(kChannels);
    uint8_t frame_ms = static_cast<uint8_t>(kFrameDurationMs);
    uint8_t redundancy = kMaxRedundancy;
    uint16_t bitrate_kbps = 128;

    // Ping / Pong fields
    uint64_t time_us = 0;
};

inline size_t serialize_control_packet(uint8_t* out_buf, size_t out_cap, const ControlPacket& msg) {
    if (out_cap < 8) return 0;
    uint8_t* p = out_buf;
    wire::write_bytes(p, kMagicControl.data(), 4);
    wire::write_u8(p, static_cast<uint8_t>(msg.type));
    wire::write_u8(p, kProtocolVersion);
    wire::write_u16(p, msg.flags);

    switch (msg.type) {
        case ControlType::Hello:
        case ControlType::Keepalive: {
            const size_t nlen = msg.name.size() > kMaxNameLen ? kMaxNameLen : msg.name.size();
            if (static_cast<size_t>(out_cap) < 8 + 7 + nlen) return 0;
            wire::write_u32(p, msg.client_id);
            wire::write_u16(p, msg.requested_latency_ms);
            wire::write_u8(p, static_cast<uint8_t>(nlen));
            wire::write_bytes(p, msg.name.data(), nlen);
            break;
        }
        case ControlType::Bye:
            if (out_cap < 8 + 4) return 0;
            wire::write_u32(p, msg.client_id);
            break;
        case ControlType::Ack:
            if (out_cap < 8 + 9) return 0;
            wire::write_u32(p, msg.sample_rate);
            wire::write_u8(p, msg.channels);
            wire::write_u8(p, msg.frame_ms);
            wire::write_u8(p, msg.redundancy);
            wire::write_u16(p, msg.bitrate_kbps);
            break;
        case ControlType::Ping:
        case ControlType::Pong:
            if (out_cap < 8 + 12) return 0;
            wire::write_u32(p, msg.client_id);
            wire::write_u64(p, msg.time_us);
            break;
        default:
            return 0;
    }
    return static_cast<size_t>(p - out_buf);
}

inline bool parse_control_packet(const uint8_t* data, size_t len, ControlPacket& out) {
    if (!wire::check_magic(data, len, kMagicControl) || len < 8) return false;
    const uint8_t* p = data + 4;
    const uint8_t* end = data + len;

    uint8_t type_raw = 0, version = 0;
    uint16_t flags = 0;
    if (!wire::read_u8(p, end, type_raw)) return false;
    if (!wire::read_u8(p, end, version) || version != kProtocolVersion) return false;
    if (!wire::read_u16(p, end, flags)) return false;

    out = ControlPacket{};
    out.type = static_cast<ControlType>(type_raw);
    out.flags = flags;

    switch (out.type) {
        case ControlType::Hello:
        case ControlType::Keepalive: {
            uint8_t nlen = 0;
            if (!wire::read_u32(p, end, out.client_id)) return false;
            if (!wire::read_u16(p, end, out.requested_latency_ms)) return false;
            if (!wire::read_u8(p, end, nlen)) return false;
            if (nlen > kMaxNameLen || static_cast<size_t>(end - p) < nlen) return false;
            out.name.assign(reinterpret_cast<const char*>(p), nlen);
            return true;
        }
        case ControlType::Bye:
            return wire::read_u32(p, end, out.client_id);
        case ControlType::Ack:
            if (!wire::read_u32(p, end, out.sample_rate)) return false;
            if (!wire::read_u8(p, end, out.channels)) return false;
            if (!wire::read_u8(p, end, out.frame_ms)) return false;
            if (!wire::read_u8(p, end, out.redundancy)) return false;
            if (!wire::read_u16(p, end, out.bitrate_kbps)) return false;
            return true;
        case ControlType::Ping:
        case ControlType::Pong:
            if (!wire::read_u32(p, end, out.client_id)) return false;
            return wire::read_u64(p, end, out.time_us);
        default:
            return false;
    }
}

// ---------------- Discovery Packet ----------------

struct DiscoveryPacket {
    DiscoveryType type = DiscoveryType::Discover;
    uint16_t audio_port = kDefaultAudioPort;
    uint32_t server_id = 0;
    uint32_t sample_rate = kSampleRate;
    uint16_t bitrate_kbps = 128;
    uint8_t client_count = 0;
    uint8_t redundancy = kMaxRedundancy;
    uint8_t flags = 0;
    std::string name;
};

inline size_t serialize_discovery_packet(uint8_t* out_buf, size_t out_cap, const DiscoveryPacket& msg) {
    if (out_cap < 8) return 0;
    uint8_t* p = out_buf;
    wire::write_bytes(p, kMagicDisc.data(), 4);
    wire::write_u8(p, static_cast<uint8_t>(msg.type));
    wire::write_u8(p, kProtocolVersion);

    if (msg.type == DiscoveryType::Discover) {
        wire::write_u16(p, 0);
        return static_cast<size_t>(p - out_buf);
    }
    if (msg.type == DiscoveryType::Announce) {
        const size_t nlen = msg.name.size() > kMaxNameLen ? kMaxNameLen : msg.name.size();
        if (out_cap < 22 + nlen) return 0;
        wire::write_u16(p, msg.audio_port);
        wire::write_u32(p, msg.server_id);
        wire::write_u32(p, msg.sample_rate);
        wire::write_u16(p, msg.bitrate_kbps);
        wire::write_u8(p, msg.client_count);
        wire::write_u8(p, msg.redundancy);
        wire::write_u8(p, msg.flags);
        wire::write_u8(p, static_cast<uint8_t>(nlen));
        wire::write_bytes(p, msg.name.data(), nlen);
        return static_cast<size_t>(p - out_buf);
    }
    return 0;
}

inline bool parse_discovery_packet(const uint8_t* data, size_t len, DiscoveryPacket& out) {
    if (!wire::check_magic(data, len, kMagicDisc) || len < 8) return false;
    const uint8_t* p = data + 4;
    const uint8_t* end = data + len;

    uint8_t type_raw = 0, version = 0;
    if (!wire::read_u8(p, end, type_raw)) return false;
    if (!wire::read_u8(p, end, version) || version != kProtocolVersion) return false;

    out = DiscoveryPacket{};
    out.type = static_cast<DiscoveryType>(type_raw);

    if (out.type == DiscoveryType::Discover) {
        return true;
    }
    if (out.type == DiscoveryType::Announce) {
        uint8_t nlen = 0;
        if (!wire::read_u16(p, end, out.audio_port)) return false;
        if (out.audio_port < 1024) return false;
        if (!wire::read_u32(p, end, out.server_id)) return false;
        if (!wire::read_u32(p, end, out.sample_rate)) return false;
        if (!wire::read_u16(p, end, out.bitrate_kbps)) return false;
        if (!wire::read_u8(p, end, out.client_count)) return false;
        if (!wire::read_u8(p, end, out.redundancy)) return false;
        if (!wire::read_u8(p, end, out.flags)) return false;
        if (!wire::read_u8(p, end, nlen)) return false;
        if (nlen > kMaxNameLen || static_cast<size_t>(end - p) < nlen) return false;
        out.name.assign(reinterpret_cast<const char*>(p), nlen);
        return true;
    }
    return false;
}

} // namespace airwave
