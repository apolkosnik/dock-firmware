// Host-side test of include/net/net_relay.h: frames cut into pieces and put
// together again, frames from an adapter's bulk packets, the packet queue.
// The piece format is the handheld's too (firmware/lightgun/src/net.rs has
// the same cases): the bytes of a few pieces are checked literally.
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "net/net_relay.h"

static int failures = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
            failures++;                                                \
        }                                                              \
    } while (0)

static std::vector<uint8_t> Frame(size_t len, uint8_t seed)
{
    std::vector<uint8_t> f(len);
    for (size_t i = 0; i < len; i++) {
        f[i] = static_cast<uint8_t>(i * 7 + seed);
    }
    return f;
}

// the frame through pieces and a reassembler: its length as it arrives, 0 if not
static size_t Carry(net::Reassembler& r, const std::vector<uint8_t>& f, int lose = -1)
{
    size_t got = 0;
    const size_t count = net::PieceCount(f.size());
    for (size_t i = 0; i < count; i++) {
        uint8_t packet[net::kPacket];
        const size_t n = net::MakePiece(f.data(), f.size(), i, packet);
        if (static_cast<int>(i) == lose) {
            continue;
        }
        const size_t len = r.Push(packet, n);
        if (len != 0) {
            CHECK(i + 1 == count);
            got = len;
        }
    }
    return got;
}

int main()
{
    // every length arrives as it was sent
    {
        net::Reassembler r;
        for (size_t len = net::kMinFrame; len <= net::kMaxFrame; len++) {
            const auto f = Frame(len, static_cast<uint8_t>(len));
            const size_t got = Carry(r, f);
            CHECK(got == len);
            CHECK(got == len && memcmp(r.data(), f.data(), len) == 0);
        }
        CHECK(r.dropped() == 0);
    }
    // the format, literally
    {
        const auto f = Frame(1518, 3);
        CHECK(net::PieceCount(1518) == 26);
        CHECK(net::PieceCount(60) == 1);
        CHECK(net::PieceCount(61) == 2);
        CHECK(net::PieceCount(13) == 0);
        CHECK(net::PieceCount(1519) == 0);
        uint8_t p[net::kPacket];
        CHECK(net::MakePiece(f.data(), f.size(), 0, p) == 64);
        CHECK(p[0] == 9 && p[1] == 1 && p[2] == 0 && p[3] == 60 && p[4] == f[0] && p[63] == f[59]);
        CHECK(net::MakePiece(f.data(), f.size(), 25, p) == 4 + 18);
        CHECK(p[0] == 9 && p[1] == 2 && p[2] == 25 && p[3] == 18 && p[4] == f[1500]);
        CHECK(net::MakePiece(f.data(), f.size(), 26, p) == 0);
        const auto one = Frame(60, 0);
        CHECK(net::MakePiece(one.data(), one.size(), 0, p) == 64 && p[1] == 3);
        CHECK(net::MakeLink(true, p) == 5 && p[0] == 10 && p[3] == 1 && p[4] == 1);
        CHECK(net::MakeLink(false, p) == 5 && p[4] == 0);
        const uint8_t report[3] = { 5, 0, 2 };
        CHECK(net::MakeLinkReport(net::kLinkAdapter, report, 3, p) == 8 && p[0] == 10 && p[3] == 4 && p[4] == 1 && p[5] == 5 && p[7] == 2);
        CHECK(net::MakeLinkReport(net::kLinkAdapter | net::kLinkNoCable, report, 3, p) == 8 && p[4] == 3);
        // an adapter's notifications: connected, not connected, the speed
        // (which says neither), a short one, one of another kind
        const uint8_t on[8] = { 0xA1, 0x00, 1, 0, 0, 0, 0, 0 };
        const uint8_t off[8] = { 0xA1, 0x00, 0, 0, 0, 0, 0, 0 };
        const uint8_t speed[16] = { 0xA1, 0x2A, 0, 0, 0, 0, 8, 0, 0, 0xE1, 0xF5, 0x05, 0, 0xE1, 0xF5, 0x05 };
        const uint8_t other[8] = { 0x21, 0x00, 1, 0, 0, 0, 0, 0 };
        CHECK(net::ParseConnection(on, 8) == 1);
        CHECK(net::ParseConnection(off, 8) == 0);
        CHECK(net::ParseConnection(speed, 16) == -1);
        CHECK(net::ParseConnection(on, 7) == -1);
        CHECK(net::ParseConnection(other, 8) == -1);
        // frames for the station: broadcasts always, its own address once
        // that is known; multicasts and other stations' never
        const uint8_t station[6] = { 0x00, 0x80, 0x10, 0x47, 0x42, 0x01 };
        uint8_t sf[60] = { 0 };
        memset(sf, 0xFF, 6);
        CHECK(net::ForStation(sf, 60, station, false));
        CHECK(net::ForStation(sf, 60, station, true));
        CHECK(!net::ForStation(sf, 13, station, true));
        memcpy(sf, station, 6);
        CHECK(!net::ForStation(sf, 60, station, false));
        CHECK(net::ForStation(sf, 60, station, true));
        sf[5] ^= 1;
        CHECK(!net::ForStation(sf, 60, station, true));
        const uint8_t group[6] = { 0x01, 0x00, 0x5E, 0x00, 0x00, 0xFB };
        memcpy(sf, group, 6);
        CHECK(!net::ForStation(sf, 60, station, true));
        const uint8_t group6[6] = { 0x33, 0x33, 0x00, 0x00, 0x00, 0x01 };
        memcpy(sf, group6, 6);
        CHECK(!net::ForStation(sf, 60, station, true));
    }
    // a lost piece drops the frame; the next arrives
    {
        net::Reassembler r;
        const auto a = Frame(300, 1);
        const auto b = Frame(200, 2);
        CHECK(Carry(r, a, 2) == 0);
        CHECK(r.dropped() == 1);
        CHECK(Carry(r, b) == 200 && memcmp(r.data(), b.data(), 200) == 0);
        CHECK(Carry(r, b, 3) == 0);    // its last piece lost
        CHECK(Carry(r, a) == 300 && memcmp(r.data(), a.data(), 300) == 0);
        CHECK(r.dropped() == 2);
    }
    // pieces without a start, a piece twice, packets that are not pieces
    {
        net::Reassembler r;
        const auto a = Frame(200, 5);
        uint8_t p0[net::kPacket], p1[net::kPacket];
        const size_t n0 = net::MakePiece(a.data(), a.size(), 0, p0);
        const size_t n1 = net::MakePiece(a.data(), a.size(), 1, p1);
        CHECK(r.Push(p1, n1) == 0);
        CHECK(r.dropped() == 0);
        CHECK(r.Push(p0, n0) == 0);
        CHECK(r.Push(p1, n1) == 0);
        CHECK(r.Push(p1, n1) == 0);
        CHECK(r.dropped() == 1);
        const uint8_t pad[8] = { 6, 0, 0, 0, 1, 2, 3, 4 };
        CHECK(r.Push(p0, n0) == 0);
        CHECK(r.Push(pad, sizeof(pad)) == 0);    // a gamepad report in between
        CHECK(r.Push(p1, n1) == 0);
        uint8_t bad[net::kPacket];
        memcpy(bad, p0, sizeof(bad));
        bad[3] = 61;
        CHECK(r.Push(bad, n0) == 0);
        bad[3] = 0;
        CHECK(r.Push(bad, n0) == 0);
        CHECK(r.Push(p0, 10) == 0);              // shorter than it says
        CHECK(Carry(r, a) == 200 && memcmp(r.data(), a.data(), 200) == 0);
    }
    // frames from an adapter's bulk packets: a short packet ends one
    {
        net::BulkFrame b(64);
        for (size_t len : { size_t(14), size_t(60), size_t(63), size_t(64), size_t(65), size_t(128), size_t(1514), size_t(1518) }) {
            const auto f = Frame(len, static_cast<uint8_t>(len));
            size_t got = 0;
            size_t off = 0;
            while (true) {
                const size_t n = (len - off < 64) ? len - off : 64;
                got = b.Push(f.data() + off, n);
                off += n;
                if (n < 64) {
                    break;                       // (after a multiple of 64: an empty packet)
                }
                CHECK(got == 0);
            }
            CHECK(got == len);
            CHECK(got == len && memcmp(b.data(), f.data(), len) == 0);
        }
        // too long: dropped whole, the next one arrives
        const auto big = Frame(1600, 1);
        size_t got = 0;
        for (size_t off = 0; off < 1600; off += 64) {
            got = b.Push(big.data() + off, 64);
        }
        got = b.Push(big.data(), 0);
        CHECK(got == 0 && b.dropped() == 1);
        const auto f = Frame(100, 9);
        CHECK(b.Push(f.data(), 64) == 0);
        CHECK(b.Push(f.data() + 64, 36) == 100 && memcmp(b.data(), f.data(), 100) == 0);
        // a runt
        CHECK(b.Push(f.data(), 10) == 0);
        CHECK(b.Push(f.data(), 64) == 0);
        CHECK(b.Push(f.data() + 64, 36) == 100);
    }
    // the queue: whole frames or nothing, in order
    {
        net::PacketQueue<52> q;
        net::Reassembler r;
        const auto a = Frame(1518, 1);
        const auto b = Frame(1518, 2);
        const auto c = Frame(60, 3);
        CHECK(q.PushFrame(a.data(), a.size()));
        CHECK(q.PushFrame(b.data(), b.size()));
        CHECK(q.size() == 52);
        CHECK(!q.PushFrame(c.data(), c.size()));     // full
        CHECK(q.dropped() == 1);
        uint8_t p[net::kPacket];
        size_t got = 0;
        for (int i = 0; i < 26; i++) {
            const size_t n = q.Pop(p);
            CHECK(n != 0);
            got = r.Push(p, n);
        }
        CHECK(got == 1518 && memcmp(r.data(), a.data(), 1518) == 0);
        CHECK(q.PushFrame(c.data(), c.size()));      // room again, behind b
        for (int i = 0; i < 26; i++) {
            got = r.Push(p, q.Pop(p));
        }
        CHECK(got == 1518 && memcmp(r.data(), b.data(), 1518) == 0);
        got = r.Push(p, q.Pop(p));
        CHECK(got == 60 && memcmp(r.data(), c.data(), 60) == 0);
        CHECK(q.Pop(p) == 0);
        CHECK(!q.PushFrame(c.data(), 13));           // not a frame
    }

    if (failures == 0) {
        printf("net_relay: all tests passed\n");
        return 0;
    }
    printf("net_relay: %d failures\n", failures);
    return 1;
}
