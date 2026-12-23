#include "private/wican_wire.hpp"
#include "private/can_port.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <utility>

namespace med9::link_private::wican {
namespace {

void put_u16(Bytes& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
}

[[nodiscard]] std::uint16_t get_u16(std::span<const std::uint8_t> buf, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(buf[offset] | (static_cast<std::uint16_t>(buf[offset + 1U]) << 8U));
}

} // namespace

void put_u32(Bytes& out, std::uint32_t v) {
    for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
        out.push_back(static_cast<std::uint8_t>((v >> shift) & 0xFFU));
    }
}

std::uint32_t get_u32(std::span<const std::uint8_t> buf, std::size_t offset) noexcept {
    std::uint32_t v = 0U;
    for (std::size_t i = 0U; i < 4U; ++i) {
        v |= static_cast<std::uint32_t>(buf[offset + i]) << (8U * i);
    }
    return v;
}

Bytes encode_frame(
    MsgType type,
    std::uint16_t seq,
    std::uint16_t channel,
    std::span<const std::uint8_t> payload) {
    Bytes out;
    out.reserve(kHeaderSize + payload.size());
    put_u16(out, kMagic);
    out.push_back(kFrameVersion);
    out.push_back(static_cast<std::uint8_t>(type));
    put_u16(out, seq);
    put_u16(out, channel);
    put_u32(out, static_cast<std::uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

void append_can_message(Bytes& out, std::uint32_t can_id, std::span<const std::uint8_t> data) {
    const std::array<std::uint8_t, 8> frame = pad_to_8(data);
    put_u32(out, kProtocolCan);
    put_u32(out, 0U); // rx_status
    put_u32(out, 0U); // tx_flags
    put_u32(out, 0U); // timestamp
    put_u32(out, 0U); // extra_data_index
    put_u32(out, static_cast<std::uint32_t>(4U + frame.size()));
    // The CAN ID inside message data is big-endian, unlike everything else.
    for (std::uint32_t shift = 32U; shift > 0U; shift -= 8U) {
        out.push_back(static_cast<std::uint8_t>((can_id >> (shift - 8U)) & 0xFFU));
    }
    out.insert(out.end(), frame.begin(), frame.end());
}

std::optional<CanMessage> decode_can_message(std::span<const std::uint8_t> payload) {
    if (payload.size() < kMessageHeadSize + 4U || get_u32(payload, 0U) != kProtocolCan) {
        return std::nullopt;
    }
    const std::size_t size = get_u32(payload, 20U);
    if (size < 4U || size > 12U || size > payload.size() - kMessageHeadSize) {
        return std::nullopt;
    }
    CanMessage out;
    out.rx_status = get_u32(payload, 4U);
    const auto data = payload.subspan(kMessageHeadSize, size);
    for (const std::uint8_t b : data.first(4U)) {
        out.can_id = (out.can_id << 8U) | b;
    }
    out.data.assign(data.begin() + 4, data.end());
    return out;
}

std::uint32_t normalize_status(std::uint32_t status, std::uint32_t session_version) noexcept {
    if (session_version >= 2U) {
        return status;
    }
    if (status == 0x1AU) {
        return kErrDeviceInUse;
    }
    return (status >= 0x14U && status <= 0x19U) ? status + 1U : status;
}

std::string describe_status(std::uint32_t status) {
    switch (status) {
        case kErrNotSupported:
            return "not supported. Update the WiCAN firmware (before 27 Oct 2026 it also refused "
                   "some frames unless \"Allow ECU flashing\" was on)";
        case kErrInvalidChannelId:
            return "its CAN channel is closed (the WiCAN restarted or reset the session)";
        case kErrFailed:
            return "its CAN side is not transmitting. On the WiCAN's web page set CAN bus > Bit rate "
                   "to 500 kbit/s and normal mode (not Automatic or listen-only), and check that the "
                   "ignition is on";
        case kErrDeviceNotConnected:
            return "the J2534 session is closed";
        case kErrDeviceInUse:
            return "another tool is already connected to it (USB, Wi-Fi or Bluetooth)";
        case kErrInvalidBaudrate:
            return "its CAN bus is set to another bit rate. Set CAN bus > Bit rate to 500 kbit/s on "
                   "the WiCAN's web page";
        default:
            break;
    }
    std::array<char, 32> buf{};
    (void)std::snprintf(buf.data(), buf.size(), "J2534 status 0x%02X", static_cast<unsigned>(status));
    return std::string{buf.data()};
}

void FrameParser::feed(std::span<const std::uint8_t> bytes) {
    buf_.insert(buf_.end(), bytes.begin(), bytes.end());
}

std::optional<Frame> FrameParser::next() {
    std::size_t start = 0U;
    const std::span<const std::uint8_t> view{buf_};
    const auto header_ok = [&](std::size_t at) {
        return get_u16(view, at) == kMagic && view[at + 2U] == kFrameVersion && view[at + 3U] >= 0x80U &&
               get_u32(view, at + 8U) <= kMaxPayload;
    };
    while (view.size() - start >= kHeaderSize && !header_ok(start)) {
        ++start;
    }
    skipped_ += start;
    std::optional<Frame> out;
    std::size_t used = start;
    if (view.size() - start >= kHeaderSize) {
        const std::size_t len = get_u32(view, start + 8U);
        if (view.size() - start >= kHeaderSize + len) {
            const auto payload = view.subspan(start + kHeaderSize, len);
            Frame frame;
            frame.type = view[start + 3U];
            frame.seq = get_u16(view, start + 4U);
            frame.channel = get_u16(view, start + 6U);
            frame.payload.assign(payload.begin(), payload.end());
            used = start + kHeaderSize + len;
            out = std::move(frame);
        }
    }
    buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(used));
    return out;
}

} // namespace med9::link_private::wican
