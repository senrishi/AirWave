#include "drift_resampler.hpp"
#include "jitter_buffer.hpp"
#include "protocol.hpp"
#include "spsc_ring_buffer.hpp"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace airwave;

static int g_passed = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                            \
        }                                                                        \
    } while (0)

static int test_audio_packet_roundtrip() {
    uint8_t f0[] = {1, 2, 3, 4, 5};
    uint8_t f1[] = {10, 20, 30};
    uint8_t f2[] = {99};
    AudioFrameRef refs[3] = {
        {f0, sizeof(f0)},
        {f1, sizeof(f1)},
        {f2, sizeof(f2)},
    };
    uint8_t buf[kMaxUdpPayload];
    size_t n = serialize_audio_packet(buf, sizeof(buf), 123456, 7890, AudioFlags::kFecEnabled, refs, 3);
    CHECK(n > 16);

    ParsedAudioPacket parsed;
    CHECK(parse_audio_packet(buf, n, parsed));
    CHECK(parsed.seq == 123456);
    CHECK(parsed.timestamp_ms == 7890);
    CHECK(parsed.flags == AudioFlags::kFecEnabled);
    CHECK(parsed.frame_count == 3);
    CHECK(parsed.frames[0].len == sizeof(f0));
    CHECK(std::memcmp(parsed.frames[0].data, f0, sizeof(f0)) == 0);
    CHECK(parsed.frames[1].len == sizeof(f1));
    CHECK(std::memcmp(parsed.frames[1].data, f1, sizeof(f1)) == 0);
    CHECK(parsed.frames[2].len == sizeof(f2));
    CHECK(std::memcmp(parsed.frames[2].data, f2, sizeof(f2)) == 0);

    // Reject truncated / bad magic
    CHECK(!parse_audio_packet(buf, n - 1, parsed));
    buf[0] = 'X';
    CHECK(!parse_audio_packet(buf, n, parsed));
    ++g_passed;
    return 0;
}

static int test_control_and_discovery_roundtrip() {
    uint8_t buf[256];
    ControlPacket hello;
    hello.type = ControlType::Hello;
    hello.flags = ControlFlags::kTransportUsb;
    hello.client_id = 0xDEADBEEF;
    hello.requested_latency_ms = 15;
    hello.name = "Pixel 8 Pro";
    size_t n = serialize_control_packet(buf, sizeof(buf), hello);
    CHECK(n > 8);

    ControlPacket parsed_c;
    CHECK(parse_control_packet(buf, n, parsed_c));
    CHECK(parsed_c.type == ControlType::Hello);
    CHECK(parsed_c.flags == ControlFlags::kTransportUsb);
    CHECK(parsed_c.client_id == 0xDEADBEEF);
    CHECK(parsed_c.requested_latency_ms == 15);
    CHECK(parsed_c.name == "Pixel 8 Pro");

    ControlPacket ping;
    ping.type = ControlType::Ping;
    ping.client_id = 42;
    ping.time_us = 1234567890123ULL;
    n = serialize_control_packet(buf, sizeof(buf), ping);
    CHECK(parse_control_packet(buf, n, parsed_c));
    CHECK(parsed_c.type == ControlType::Ping);
    CHECK(parsed_c.flags == 0);
    CHECK(parsed_c.client_id == 42);
    CHECK(parsed_c.time_us == 1234567890123ULL);

    DiscoveryPacket ann;
    ann.type = DiscoveryType::Announce;
    ann.audio_port = 48123;
    ann.server_id = 0x11223344;
    ann.sample_rate = 48000;
    ann.bitrate_kbps = 128;
    ann.client_count = 2;
    ann.redundancy = 2;
    ann.flags = DiscoveryFlags::kActive | DiscoveryFlags::kUsbTether;
    ann.name = "DESKTOP-GAMING";
    n = serialize_discovery_packet(buf, sizeof(buf), ann);
    CHECK(n > 20);

    DiscoveryPacket parsed_d;
    CHECK(parse_discovery_packet(buf, n, parsed_d));
    CHECK(parsed_d.type == DiscoveryType::Announce);
    CHECK(parsed_d.audio_port == 48123);
    CHECK(parsed_d.server_id == 0x11223344);
    CHECK(parsed_d.bitrate_kbps == 128);
    CHECK(parsed_d.client_count == 2);
    CHECK(parsed_d.redundancy == 2);
    CHECK(parsed_d.flags == (DiscoveryFlags::kActive | DiscoveryFlags::kUsbTether));
    CHECK(parsed_d.name == "DESKTOP-GAMING");

    DiscoveryPacket disc;
    disc.type = DiscoveryType::Discover;
    n = serialize_discovery_packet(buf, sizeof(buf), disc);
    CHECK(parse_discovery_packet(buf, n, parsed_d));
    CHECK(parsed_d.type == DiscoveryType::Discover);
    ++g_passed;
    return 0;
}

static int test_spsc_ring_buffer() {
    SpscRingBuffer rb(2048);
    std::vector<float> in(1500), out(1500);
    for (size_t i = 0; i < in.size(); ++i) in[i] = static_cast<float>(i);

    CHECK(rb.push(in.data(), 1000) == 1000);
    CHECK(rb.available_read() == 1000);
    CHECK(rb.pop(out.data(), 600) == 600);
    for (size_t i = 0; i < 600; ++i) CHECK(out[i] == static_cast<float>(i));

    // Wrap around boundary
    CHECK(rb.push(in.data(), 1200) == 1200);
    CHECK(rb.available_read() == 1600);
    CHECK(rb.pop(out.data(), 400) == 400);
    for (size_t i = 0; i < 400; ++i) CHECK(out[i] == static_cast<float>(600 + i));
    CHECK(rb.pop(out.data(), 1200) == 1200);
    for (size_t i = 0; i < 1200; ++i) CHECK(out[i] == static_cast<float>(i));
    CHECK(rb.available_read() == 0);
    ++g_passed;
    return 0;
}

static int test_jitter_buffer_redundancy_recovery() {
    JitterBuffer jb(20); // 4 frames target
    auto make_frame = [](uint8_t seq) -> std::array<uint8_t, 4> {
        return {seq, static_cast<uint8_t>(seq + 1), 0xAA, 0x55};
    };

    // Simulate packets 0, 1, [DROP 2 & 3!], 4 (carrying 4, 3, 2 via piggyback redundancy!)
    auto f0 = make_frame(0);
    auto f1 = make_frame(1);
    auto f2 = make_frame(2);
    auto f3 = make_frame(3);
    auto f4 = make_frame(4);

    jb.insert_frame(0, f0.data(), 4, false);
    jb.insert_frame(1, f1.data(), 4, false);
    // Drop packet 2 and packet 3 completely!
    // Packet 4 arrives with piggyback copies of 3 and 2:
    jb.insert_frame(4, f4.data(), 4, false);
    jb.insert_frame(3, f3.data(), 4, true);
    jb.insert_frame(2, f2.data(), 4, true);

    for (uint8_t expected = 0; expected <= 4; ++expected) {
        auto r = jb.pop_next();
        CHECK(r.status == JitterBuffer::PopStatus::HasFrame);
        CHECK(r.seq == expected);
        CHECK(r.len == 4);
        CHECK(r.data[0] == expected);
    }
    CHECK(jb.stats().recovered_by_redundancy == 2);
    CHECK(jb.stats().plc_used == 0);
    CHECK(jb.stats().fec_used == 0);
    ++g_passed;
    return 0;
}

static int test_jitter_buffer_fec_and_plc() {
    JitterBuffer jb(20, /*enable_fec=*/true);
    uint8_t dummy[4] = {1, 2, 3, 4};
    jb.insert_frame(10, dummy, 4, false);
    // 11 missing, 12 present -> should trigger UseFec for 11
    jb.insert_frame(12, dummy, 4, false);
    // 13, 14, 15 present to prime buffer
    jb.insert_frame(13, dummy, 4, false);
    jb.insert_frame(15, dummy, 4, false);

    CHECK(jb.pop_next(true).status == JitterBuffer::PopStatus::HasFrame); // 10
    CHECK(jb.pop_next(true).status == JitterBuffer::PopStatus::UseFec);   // 11 recovered via 12
    CHECK(jb.pop_next(true).status == JitterBuffer::PopStatus::HasFrame); // 12
    CHECK(jb.pop_next(true).status == JitterBuffer::PopStatus::HasFrame); // 13
    CHECK(jb.pop_next(true).status == JitterBuffer::PopStatus::UseFec);   // 14 recovered via 15
    CHECK(jb.pop_next(true).status == JitterBuffer::PopStatus::HasFrame); // 15
    // With allow_conceal=false, missing frame 16 at tail MUST wait (never invent fake PLC!)
    CHECK(jb.pop_next(false).status == JitterBuffer::PopStatus::Wait);
    CHECK(jb.pop_next(true).status == JitterBuffer::PopStatus::Wait); // span == 0 waits cleanly

    // Now verify allow_conceal=false holds a small in-flight gap until the packet arrives
    JitterBuffer jb2(20, /*enable_fec=*/false);
    jb2.insert_frame(0, dummy, 4, false);
    jb2.insert_frame(2, dummy, 4, false);
    jb2.insert_frame(3, dummy, 4, false);
    jb2.insert_frame(4, dummy, 4, false);
    CHECK(jb2.pop_next(false).status == JitterBuffer::PopStatus::HasFrame); // 0
    CHECK(jb2.pop_next(false).status == JitterBuffer::PopStatus::Wait);     // 1 missing -> WAIT!
    // Delayed frame 1 arrives -> exact recovery with ZERO PLC!
    jb2.insert_frame(1, dummy, 4, true);
    CHECK(jb2.pop_next(false).status == JitterBuffer::PopStatus::HasFrame); // 1 recovered!
    CHECK(jb2.stats().plc_used == 0);
    ++g_passed;
    return 0;
}

static int test_drift_resampler() {
    DriftResampler rs(48000.0);
    // Buffer consistently overfull -> ratio should rise > 1.0
    double ratio = 1.0;
    for (int i = 0; i < 200; ++i) {
        ratio = rs.update_ratio(3000.0, 1500.0);
    }
    CHECK(ratio > 1.0005 && ratio <= 1.0016);

    // Feed continuous 440 Hz sine wave, verify smooth finite output
    std::vector<float> in(240 * 2);
    std::vector<float> out(260 * 2);
    for (int i = 0; i < 240; ++i) {
        float s = std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / 48000.0f);
        in[i * 2] = s;
        in[i * 2 + 1] = -s;
    }
    size_t produced = rs.process_stereo(in.data(), 240, out.data(), 260);
    CHECK(produced >= 236 && produced <= 241);
    for (size_t i = 0; i < produced * 2; ++i) {
        CHECK(std::isfinite(out[i]) && std::abs(out[i]) < 1.2f);
    }
    ++g_passed;
    return 0;
}

static int test_jitter_buffer_usb_low_latency() {
    JitterBuffer jb(5, /*enable_fec=*/false);
    CHECK(jb.target_frames() == 1);
    uint8_t frame[4] = {1, 2, 3, 4};
    for (uint32_t seq = 0; seq < 10; ++seq) {
        frame[0] = static_cast<uint8_t>(seq);
        jb.update_arrival_jitter(seq * 5, seq * 5);
        jb.insert_frame(seq, frame, 4, false);
        auto r = jb.pop_next(false);
        CHECK(r.status == JitterBuffer::PopStatus::HasFrame);
        CHECK(r.seq == seq);
        CHECK(r.data[0] == static_cast<uint8_t>(seq));
    }
    CHECK(jb.stats().plc_used == 0);
    ++g_passed;
    return 0;
}

int main() {
    if (test_audio_packet_roundtrip()) return 1;
    if (test_control_and_discovery_roundtrip()) return 1;
    if (test_spsc_ring_buffer()) return 1;
    if (test_jitter_buffer_redundancy_recovery()) return 1;
    if (test_jitter_buffer_fec_and_plc()) return 1;
    if (test_drift_resampler()) return 1;
    if (test_jitter_buffer_usb_low_latency()) return 1;
    std::printf("ALL %d CORE TESTS PASSED!\n", g_passed);
    return 0;
}
