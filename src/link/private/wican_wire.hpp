#pragma once

#include "transport.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

// Client side of the WiCAN Pro J2534 wire protocol (versions 1 and 2), written from MeatPi's
// J2534_WIRE_PROTOCOL.md. Every message is a 12-byte little-endian header plus a payload:
//   magic u16 0x4A35 | version u8 1 | type u8 | seq u16 | channel u16 | length u32
namespace med9::link_private::wican {

inline constexpr std::uint16_t kMagic = 0x4A35U;
inline constexpr std::uint8_t kFrameVersion = 1U;
inline constexpr std::size_t kHeaderSize = 12U;
inline constexpr std::size_t kMessageHeadSize = 24U;
inline constexpr std::size_t kMaxPayload = kMessageHeadSize + 4128U;

// Session version asked for in HELLO: SAE status numbers and EVENT frames. Older firmware
// answers 1 and keeps its original status numbers.
inline constexpr std::uint32_t kSessionVersion = 2U;

inline constexpr std::uint16_t kDefaultPort = 6809U;
inline constexpr std::uint16_t kUsbVid = 0x16D0U;
inline constexpr std::uint16_t kUsbPidCdc = 0x1263U;

enum class MsgType : std::uint8_t {
    Hello = 0x01,
    Open = 0x02,
    Close = 0x03,
    Connect = 0x04,
    WriteMsgs = 0x10,
    StartPeriodic = 0x13,
    StopPeriodic = 0x14,
    Ioctl = 0x15,
    Ack = 0x80,
    RxMsg = 0x81,
    Event = 0x82,
};

inline constexpr std::uint32_t kProtocolCan = 5U;
inline constexpr std::uint32_t kIoctlReadVbatt = 0x03U;
inline constexpr std::uint32_t kEventRxLost = 1U;
inline constexpr std::uint32_t kRxStatusTxMsg = 0x01U;

// SAE J2534-1 status numbers this client acts on.
inline constexpr std::uint32_t kStatusOk = 0x00U;
inline constexpr std::uint32_t kErrNotSupported = 0x01U;
inline constexpr std::uint32_t kErrInvalidChannelId = 0x02U;
inline constexpr std::uint32_t kErrFailed = 0x07U;
inline constexpr std::uint32_t kErrDeviceNotConnected = 0x08U;
inline constexpr std::uint32_t kErrDeviceInUse = 0x0EU;
inline constexpr std::uint32_t kErrInvalidBaudrate = 0x19U;

struct Frame {
    std::uint8_t type = 0U;
    std::uint16_t seq = 0U;
    std::uint16_t channel = 0U;
    Bytes payload;
};

void put_u32(Bytes& out, std::uint32_t v);
[[nodiscard]] std::uint32_t get_u32(std::span<const std::uint8_t> buf, std::size_t offset) noexcept;

[[nodiscard]] Bytes encode_frame(
    MsgType type,
    std::uint16_t seq,
    std::uint16_t channel,
    std::span<const std::uint8_t> payload);

// Appends one raw CAN PASSTHRU_MSG, zero-padded to DLC 8.
void append_can_message(Bytes& out, std::uint32_t can_id, std::span<const std::uint8_t> data);

struct CanMessage {
    std::uint32_t rx_status = 0U;
    std::uint32_t can_id = 0U;
    Bytes data;
};
[[nodiscard]] std::optional<CanMessage> decode_can_message(std::span<const std::uint8_t> payload);

// Converts a version 1 session's status into the SAE number.
[[nodiscard]] std::uint32_t normalize_status(std::uint32_t status, std::uint32_t session_version) noexcept;

// Plain-language meaning of a refusal, with what to do about it.
[[nodiscard]] std::string describe_status(std::uint32_t status);

// Reassembles frames from arbitrarily split or merged reads.
class FrameParser {
public:
    void feed(std::span<const std::uint8_t> bytes);

    // Next complete frame. Bytes in front of a valid header (left over from an earlier serial
    // session) are skipped and counted.
    [[nodiscard]] std::optional<Frame> next();

    [[nodiscard]] std::size_t skipped_bytes() const noexcept { return skipped_; }

private:
    Bytes buf_;
    std::size_t skipped_ = 0U;
};

} // namespace med9::link_private::wican
