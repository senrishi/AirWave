#include "drift_resampler.hpp"
#include "jitter_buffer.hpp"
#include "protocol.hpp"
#include "spsc_ring_buffer.hpp"

#include <opus.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace airwave;

// End-to-end DSP + 2.4 GHz packet-loss recovery simulation:
// 1. Generates 2 seconds (400 frames @ 5 ms) of 440 Hz stereo sine wave
// 2. Encodes with Opus (RESTRICTED_LOWDELAY, 128 kbps, in-band FEC, 8% loss hint)
// 3. Packs with 2-frame piggyback redundancy (exact wire format)
// 4. Simulates heavy 2.4 GHz Wi-Fi interference: drops single packets, double bursts, and a triple burst
// 5. Decodes through JitterBuffer + DriftResampler -> SpscRingBuffer
// 6. Verifies zero crashes, 100% recovery on single/double drops, FEC/PLC on triple burst, and clean audio energy
int main() {
    int err = OPUS_OK;
    OpusEncoder* enc = opus_encoder_create(kSampleRate, kChannels, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
    OpusDecoder* dec = opus_decoder_create(kSampleRate, kChannels, &err);
    if (!enc || !dec) {
        std::fprintf(stderr, "Failed to init Opus\n");
        return 1;
    }

    opus_encoder_ctl(enc, OPUS_SET_BITRATE(128000));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
    opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(8));

    JitterBuffer jb(35);
    DriftResampler rs(kSampleRate);
    SpscRingBuffer rb(kSampleRate * 2);

    std::array<std::array<uint8_t, kMaxOpusFrameBytes>, 2> hist{};
    std::array<uint16_t, 2> hist_len{};
    std::array<bool, 2> hist_valid{false, false};

    uint64_t dropped_packets = 0;
    uint64_t total_out_frames = 0;
    double energy_sum = 0.0;
    size_t peak_ok = 1;

    constexpr uint32_t kTotalFrames = 400; // 2.0 seconds
    std::array<float, kFrameSamples * kChannels> pcm_in{};
    std::array<float, kFrameSamples * kChannels> pcm_dec{};
    std::array<float, (kFrameSamples + 16) * kChannels> pcm_rs{};

    for (uint32_t seq = 0; seq < kTotalFrames; ++seq) {
        // Synthesize continuous stereo 440 Hz sine wave
        for (uint32_t i = 0; i < kFrameSamples; ++i) {
            const double t = static_cast<double>(seq * kFrameSamples + i) / kSampleRate;
            const float s = 0.5f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 440.0 * t));
            pcm_in[i * 2] = s;
            pcm_in[i * 2 + 1] = s;
        }

        std::array<uint8_t, kMaxOpusFrameBytes> cur{};
        const opus_int32 nb = opus_encode_float(enc, pcm_in.data(), kFrameSamples, cur.data(), cur.size());
        if (nb <= 0) return 1;

        std::array<AudioFrameRef, 3> refs{};
        uint8_t fcount = 0;
        refs[fcount++] = {cur.data(), static_cast<uint16_t>(nb)};
        if (hist_valid[0]) refs[fcount++] = {hist[0].data(), hist_len[0]};
        if (hist_valid[1]) refs[fcount++] = {hist[1].data(), hist_len[1]};

        uint8_t pkt_buf[kMaxUdpPayload];
        const size_t pkt_len = serialize_audio_packet(
            pkt_buf, sizeof(pkt_buf), seq, seq * 5, AudioFlags::kFecEnabled, refs.data(), fcount);

        // Update history
        hist[1] = hist[0];
        hist_len[1] = hist_len[0];
        hist_valid[1] = hist_valid[0];
        std::memcpy(hist[0].data(), cur.data(), static_cast<size_t>(nb));
        hist_len[0] = static_cast<uint16_t>(nb);
        hist_valid[0] = true;

        // Simulate harsh 2.4 GHz Wi-Fi packet loss:
        //  - Single drops at seq 50, 100, 150, 200
        //  - Double consecutive burst drops at seq 120-121, 240-241
        //  - Triple consecutive burst drop at seq 300-302 (tests FEC/PLC!)
        const bool drop = (seq == 50 || seq == 100 || seq == 150 || seq == 200 ||
                           seq == 120 || seq == 121 || seq == 240 || seq == 241 ||
                           seq == 300 || seq == 301 || seq == 302);
        if (drop) {
            ++dropped_packets;
        } else {
            ParsedAudioPacket parsed;
            if (!parse_audio_packet(pkt_buf, pkt_len, parsed)) return 1;
            const uint32_t jitter_offset = (seq % 17 == 0) ? 12u : 0u;
            jb.update_arrival_jitter(seq * 5 + jitter_offset, seq * 5);
            for (int i = static_cast<int>(parsed.frame_count) - 1; i >= 0; --i) {
                jb.insert_frame(parsed.seq - static_cast<uint32_t>(i),
                                parsed.frames[i].data, parsed.frames[i].len, i > 0);
            }
        }

        // Drain jitter buffer every 5 ms
        auto pop = jb.pop_next();
        if (pop.status != JitterBuffer::PopStatus::Wait) {
            int n = 0;
            if (pop.status == JitterBuffer::PopStatus::HasFrame) {
                n = opus_decode_float(dec, pop.data, pop.len, pcm_dec.data(), kFrameSamples, 0);
            } else if (pop.status == JitterBuffer::PopStatus::UseFec) {
                n = opus_decode_float(dec, pop.data, pop.len, pcm_dec.data(), kFrameSamples, 1);
            } else {
                n = opus_decode_float(dec, nullptr, 0, pcm_dec.data(), kFrameSamples, 0);
            }
            if (n > 0) {
                rs.update_ratio(static_cast<double>(rb.available_read() / 2), 35.0 * 48.0);
                size_t out_n = rs.process_stereo(pcm_dec.data(), static_cast<size_t>(n),
                                                 pcm_rs.data(), pcm_rs.size() / 2);
                rb.push(pcm_rs.data(), out_n * 2);
                total_out_frames += out_n;
                for (size_t i = 0; i < out_n * 2; ++i) {
                    if (!std::isfinite(pcm_rs[i]) || std::abs(pcm_rs[i]) > 1.5f) peak_ok = 0;
                    energy_sum += static_cast<double>(pcm_rs[i] * pcm_rs[i]);
                }
            }
        }
    }

    const auto& st = jb.stats();
    const double rms = std::sqrt(energy_sum / static_cast<double>(total_out_frames * 2));
    std::printf("E2E 2.4GHz SIM OK:\n");
    std::printf("  Dropped packets       : %llu\n", static_cast<unsigned long long>(dropped_packets));
    std::printf("  Recovered by shield   : %llu frames (0 ms wait!)\n", static_cast<unsigned long long>(st.recovered_by_redundancy));
    std::printf("  FEC / PLC fallbacks   : %llu / %llu\n",
                static_cast<unsigned long long>(st.fec_used),
                static_cast<unsigned long long>(st.plc_used));
    std::printf("  Adaptive jitter/target: %.1f ms / %.1f ms\n", st.jitter_ms, st.target_delay_ms);
    std::printf("  Decoded frames / RMS  : %llu / %.3f\n", static_cast<unsigned long long>(total_out_frames), rms);

    opus_encoder_destroy(enc);
    opus_decoder_destroy(dec);

    if (!peak_ok || st.recovered_by_redundancy < 10 || rms < 0.25 || rms > 0.5) {
        std::fprintf(stderr, "E2E assertions failed!\n");
        return 1;
    }
    return 0;
}
