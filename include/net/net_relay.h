#pragma once

// Ethernet frames between a USB Ethernet adapter on the dock (CDC Ethernet)
// and the handheld, for a core with a network board (the Minimig core's
// A2065). Pure logic, tested on the host: make -C tests/net_relay
//
// The dock and the handheld exchange vendor bulk packets of at most 64
// bytes: a 4 byte header and up to 60 bytes of payload (the gamepad
// reports' transport). A frame travels in pieces, in either direction (the
// handheld's side: firmware/lightgun/src/net.rs):
//
//   byte 0   kRequestNet
//   byte 1   bit 0: the frame's first piece, bit 1: its last
//   byte 2   the piece's number in the frame, from 0
//   byte 3   bytes of payload (1..60)
//
// A piece that is not the next one drops the frame; the next frame's first
// piece starts afresh. kRequestNetLink (payload: one byte, 0 or 1) tells
// the handheld whether the dock has an adapter.
//
// The adapter gives a frame as bulk packets of the endpoint's size (64 at
// full speed): a packet shorter than that, an empty one included, ends it.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace net {

constexpr uint8_t kRequestNet = 9;
constexpr uint8_t kRequestNetLink = 10;

constexpr size_t kMaxFrame = 1518;
constexpr size_t kMinFrame = 14;
constexpr size_t kPacket = 64;
constexpr size_t kHeader = 4;
constexpr size_t kPayload = kPacket - kHeader;

constexpr uint8_t kFlagFirst = 1;
constexpr uint8_t kFlagLast = 2;

/// The pieces a frame of `len` bytes is cut into (0: not carried).
constexpr size_t PieceCount(size_t len)
{
    return (len < kMinFrame || len > kMaxFrame) ? 0 : (len + kPayload - 1) / kPayload;
}

/// Piece `index` of the frame into `packet` (kPacket bytes); its length.
inline size_t MakePiece(const uint8_t* frame, size_t len, size_t index, uint8_t* packet)
{
    const size_t count = PieceCount(len);
    if (index >= count) {
        return 0;
    }
    const size_t offset = index * kPayload;
    const size_t n = (len - offset < kPayload) ? len - offset : kPayload;
    packet[0] = kRequestNet;
    packet[1] = static_cast<uint8_t>((index == 0 ? kFlagFirst : 0) | (index + 1 == count ? kFlagLast : 0));
    packet[2] = static_cast<uint8_t>(index);
    packet[3] = static_cast<uint8_t>(n);
    memcpy(packet + kHeader, frame + offset, n);
    return kHeader + n;
}

/// The packet that tells the handheld of the adapter; its length.
inline size_t MakeLink(bool up, uint8_t* packet)
{
    packet[0] = kRequestNetLink;
    packet[1] = 0;
    packet[2] = 0;
    packet[3] = 1;
    packet[4] = up ? 1 : 0;
    return kHeader + 1;
}

/// Whether a frame from the network is one for the handheld's station: a
/// broadcast, or addressed to the station (its address is known from the
/// frames it sends: `known`). The adapter takes everything (the station's
/// address is not its own), and a busy network's multicasts and what a
/// switch floods would fill the slow link to the handheld.
inline bool ForStation(const uint8_t* frame, size_t len, const uint8_t* station, bool known)
{
    if (len < 14) {
        return false;
    }
    bool broadcast = true;
    bool own = known;
    for (size_t i = 0; i < 6; i++) {
        broadcast = broadcast && frame[i] == 0xFF;
        own = own && frame[i] == station[i];
    }
    return broadcast || own;
}

/// The link packet's flags: an adapter is there, and its cable is not (the
/// adapter said so: kLinkAdapter stays).
constexpr uint8_t kLinkAdapter = 1;
constexpr uint8_t kLinkNoCable = 2;

/// A notification from a CDC Ethernet adapter's interrupt endpoint (USB CDC
/// 1.2, 6.3: the header is a setup packet's eight bytes). 1: the network is
/// connected, 0: it is not, -1: the notification says neither.
inline int ParseConnection(const uint8_t* n, size_t len)
{
    if (len < 8 || n[0] != 0xA1 || n[1] != 0x00) {
        return -1;
    }
    return (n[2] | n[3]) != 0 ? 1 : 0;
}

/// The same with what the dock knows of the adapter after the flags (see
/// ecm::Report: the handheld shows it), n bytes.
inline size_t MakeLinkReport(uint8_t flags, const uint8_t* report, size_t n, uint8_t* packet)
{
    packet[0] = kRequestNetLink;
    packet[1] = 0;
    packet[2] = 0;
    packet[3] = static_cast<uint8_t>(1 + n);
    packet[4] = flags;
    for (size_t i = 0; i < n; i++) {
        packet[kHeader + 1 + i] = report[i];
    }
    return kHeader + 1 + n;
}

/// Frames from their pieces.
class Reassembler {
public:
    /// A packet (header and payload). The frame's length when this was its
    /// last piece (the frame is in data() until the next call), else 0.
    size_t Push(const uint8_t* packet, size_t packet_len)
    {
        if (packet_len < kHeader + 1 || packet[0] != kRequestNet) {
            return 0;
        }
        const uint8_t flags = packet[1];
        const uint8_t number = packet[2];
        const size_t n = packet[3];
        if (n == 0 || n > kPayload || packet_len < kHeader + n) {
            GiveUp();
            return 0;
        }
        if (flags & kFlagFirst) {
            GiveUp();
            if (number != 0) {
                return 0;
            }
            open_ = true;
            next_ = 0;
        }
        if (!open_ || number != next_ || len_ + n > kMaxFrame) {
            GiveUp();
            return 0;
        }
        memcpy(buffer_ + len_, packet + kHeader, n);
        len_ += n;
        next_++;
        if (!(flags & kFlagLast)) {
            return 0;
        }
        open_ = false;
        const size_t len = len_;
        len_ = 0;
        if (len < kMinFrame) {
            dropped_++;
            return 0;
        }
        return len;
    }

    const uint8_t* data() const { return buffer_; }
    uint32_t dropped() const { return dropped_; }

private:
    void GiveUp()
    {
        if (open_) {
            dropped_++;
        }
        open_ = false;
        len_ = 0;
    }

    uint8_t buffer_[kMaxFrame];
    size_t len_ = 0;
    uint8_t next_ = 0;
    bool open_ = false;
    uint32_t dropped_ = 0;
};

/// Frames from the adapter's bulk IN packets.
class BulkFrame {
public:
    explicit BulkFrame(size_t max_packet = kPacket)
        : max_packet_(max_packet)
    {
    }

    void set_max_packet(size_t max_packet) { max_packet_ = max_packet; }

    /// A packet of `n` bytes as it was transferred. The frame's length when
    /// it ended the frame (in data() until the next call), else 0. A frame
    /// longer than kMaxFrame is dropped whole.
    size_t Push(const uint8_t* packet, size_t n)
    {
        if (!over_) {
            if (len_ + n > kMaxFrame) {
                over_ = true;
            } else {
                memcpy(buffer_ + len_, packet, n);
                len_ += n;
            }
        }
        if (n >= max_packet_) {
            return 0;
        }
        const size_t len = over_ ? 0 : len_;
        if (over_) {
            dropped_++;
        }
        over_ = false;
        len_ = 0;
        return (len < kMinFrame) ? 0 : len;
    }

    void Reset()
    {
        len_ = 0;
        over_ = false;
    }

    const uint8_t* data() const { return buffer_; }
    uint32_t dropped() const { return dropped_; }

private:
    size_t max_packet_;
    uint8_t buffer_[kMaxFrame];
    size_t len_ = 0;
    bool over_ = false;
    uint32_t dropped_ = 0;
};

/// A queue of packets for the handheld: whole frames or nothing.
template <size_t kPackets>
class PacketQueue {
public:
    /// The frame's pieces, if all of them fit.
    bool PushFrame(const uint8_t* frame, size_t len)
    {
        const size_t count = PieceCount(len);
        if (count == 0 || count > kPackets - size_) {
            dropped_++;
            return false;
        }
        for (size_t i = 0; i < count; i++) {
            Slot& slot = slots_[(head_ + size_) % kPackets];
            slot.len = static_cast<uint8_t>(MakePiece(frame, len, i, slot.bytes));
            size_++;
        }
        return true;
    }

    /// The next packet into `packet` (kPacket bytes); its length, 0 if none.
    size_t Pop(uint8_t* packet)
    {
        if (size_ == 0) {
            return 0;
        }
        const Slot& slot = slots_[head_];
        memcpy(packet, slot.bytes, slot.len);
        head_ = (head_ + 1) % kPackets;
        size_--;
        return slot.len;
    }

    void Clear()
    {
        head_ = 0;
        size_ = 0;
    }

    size_t size() const { return size_; }
    uint32_t dropped() const { return dropped_; }

private:
    struct Slot {
        uint8_t bytes[kPacket];
        uint8_t len;
    };
    Slot slots_[kPackets];
    size_t head_ = 0;
    size_t size_ = 0;
    uint32_t dropped_ = 0;
};

} // namespace net
