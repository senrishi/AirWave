#include "protocol.hpp"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

using namespace airwave;

static int g_passed = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            return 1;                                                                \
        }                                                                            \
    } while (0)

static int test_malformed_and_boundary_packets() {
    DiscoveryPacket out;

    // Empty and truncated headers (1..21 bytes for Announce)
    uint8_t empty[1] = {0};
    CHECK(!parse_discovery_packet(empty, 0, out));
    uint8_t valid[128];
    DiscoveryPacket ann;
    ann.type = DiscoveryType::Announce;
    ann.audio_port = 48100;
    ann.server_id = 0x12345678;
    ann.sample_rate = 48000;
    ann.bitrate_kbps = 128;
    ann.client_count = 1;
    ann.redundancy = 2;
    ann.flags = DiscoveryFlags::kActive;
    ann.name = "PC-TEST";
    const size_t n = serialize_discovery_packet(valid, sizeof(valid), ann);
    CHECK(n == 22 + 7);

    // Every truncated length must fail cleanly
    for (size_t trunc = 0; trunc < n; ++trunc) {
        CHECK(!parse_discovery_packet(valid, trunc, out));
    }

    // Exact valid packet must pass
    CHECK(parse_discovery_packet(valid, n, out));
    CHECK(out.name == "PC-TEST" && out.audio_port == 48100 && out.server_id == 0x12345678);

    // Wrong magic
    uint8_t bad[128];
    std::memcpy(bad, valid, n);
    bad[3] = '2';
    CHECK(!parse_discovery_packet(bad, n, out));

    // Wrong version
    std::memcpy(bad, valid, n);
    bad[5] = 99;
    CHECK(!parse_discovery_packet(bad, n, out));

    // Unknown discovery type
    std::memcpy(bad, valid, n);
    bad[4] = 42;
    CHECK(!parse_discovery_packet(bad, n, out));

    // Invalid audio ports: 0 and privileged port 80
    std::memcpy(bad, valid, n);
    bad[6] = 0;
    bad[7] = 0;
    CHECK(!parse_discovery_packet(bad, n, out));
    bad[6] = 80;
    bad[7] = 0;
    CHECK(!parse_discovery_packet(bad, n, out));

    // Oversized name_len (65 > kMaxNameLen=64)
    std::memcpy(bad, valid, n);
    bad[21] = 65;
    CHECK(!parse_discovery_packet(bad, n, out));

    // name_len exceeds remaining payload
    std::memcpy(bad, valid, n);
    bad[21] = 20;
    CHECK(!parse_discovery_packet(bad, n, out));

    // Exact max 64-byte name succeeds
    ann.name = std::string(64, 'A');
    const size_t n64 = serialize_discovery_packet(valid, sizeof(valid), ann);
    CHECK(n64 == 22 + 64);
    CHECK(parse_discovery_packet(valid, n64, out) && out.name.size() == 64);

    // Name > 64 bytes is safely clamped during serialization
    ann.name = std::string(100, 'Z');
    const size_t n100 = serialize_discovery_packet(valid, sizeof(valid), ann);
    CHECK(n100 == 22 + 64);
    CHECK(parse_discovery_packet(valid, n100, out) && out.name.size() == 64);

    // Empty name roundtrips cleanly
    ann.name = "";
    const size_t n0 = serialize_discovery_packet(valid, sizeof(valid), ann);
    CHECK(n0 == 22);
    CHECK(parse_discovery_packet(valid, n0, out) && out.name.empty());

    // Valid Discover packet
    DiscoveryPacket disc;
    disc.type = DiscoveryType::Discover;
    const size_t nd = serialize_discovery_packet(valid, sizeof(valid), disc);
    CHECK(nd == 8);
    CHECK(parse_discovery_packet(valid, nd, out) && out.type == DiscoveryType::Discover);
    ++g_passed;
    return 0;
}

static int test_udp_loopback_discovery_no_storm() {
    int srv = socket(AF_INET, SOCK_DGRAM, 0);
    int cli = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(srv >= 0 && cli >= 0);

    timeval tv{0, 150000}; // 150 ms
    setsockopt(srv, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    sockaddr_in srv_addr{};
    srv_addr.sin_family = AF_INET;
    srv_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    srv_addr.sin_port = 0; // ephemeral
    CHECK(bind(srv, reinterpret_cast<sockaddr*>(&srv_addr), sizeof(srv_addr)) == 0);

    socklen_t slen = sizeof(srv_addr);
    CHECK(getsockname(srv, reinterpret_cast<sockaddr*>(&srv_addr), &slen) == 0);

    // 1. Send garbage + ANNOUNCE to server -> server must IGNORE both (no reply, no loop!)
    uint8_t junk[5] = {1, 2, 3, 4, 5};
    sendto(cli, junk, sizeof(junk), 0, reinterpret_cast<sockaddr*>(&srv_addr), sizeof(srv_addr));

    DiscoveryPacket ann;
    ann.type = DiscoveryType::Announce;
    ann.audio_port = 48100;
    ann.server_id = 0xCAFEBABE;
    ann.name = "PEER";
    uint8_t buf[128];
    size_t n = serialize_discovery_packet(buf, sizeof(buf), ann);
    sendto(cli, buf, n, 0, reinterpret_cast<sockaddr*>(&srv_addr), sizeof(srv_addr));

    auto server_step = [&]() -> int {
        sockaddr_in from{};
        socklen_t flen = sizeof(from);
        uint8_t rx[256];
        ssize_t r = recvfrom(srv, rx, sizeof(rx), 0, reinterpret_cast<sockaddr*>(&from), &flen);
        if (r <= 0) return 0;
        DiscoveryPacket req;
        if (parse_discovery_packet(rx, static_cast<size_t>(r), req) && req.type == DiscoveryType::Discover) {
            uint8_t out[128];
            size_t on = serialize_discovery_packet(out, sizeof(out), ann);
            sendto(srv, out, on, 0, reinterpret_cast<sockaddr*>(&from), flen);
            return 1;
        }
        return 0;
    };

    CHECK(server_step() == 0); // junk ignored
    CHECK(server_step() == 0); // announce ignored (no broadcast storm!)

    // 2. Valid DISCOVER -> server responds with ANNOUNCE
    DiscoveryPacket disc;
    disc.type = DiscoveryType::Discover;
    n = serialize_discovery_packet(buf, sizeof(buf), disc);
    sendto(cli, buf, n, 0, reinterpret_cast<sockaddr*>(&srv_addr), sizeof(srv_addr));
    CHECK(server_step() == 1);

    uint8_t rx[256];
    ssize_t r = recvfrom(cli, rx, sizeof(rx), 0, nullptr, nullptr);
    CHECK(r > 0);
    DiscoveryPacket parsed;
    CHECK(parse_discovery_packet(rx, static_cast<size_t>(r), parsed));
    CHECK(parsed.type == DiscoveryType::Announce && parsed.server_id == 0xCAFEBABE && parsed.name == "PEER");

    close(srv);
    close(cli);
    ++g_passed;
    return 0;
}

int main() {
    if (test_malformed_and_boundary_packets()) return 1;
    if (test_udp_loopback_discovery_no_storm()) return 1;
    std::printf("ALL %d DISCOVERY EDGE-CASE TESTS PASSED!\n", g_passed);
    return 0;
}
