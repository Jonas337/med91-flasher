#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

// WiCAN Pro J2534 PassThru wire protocol, wire version 1, over TCP port 6809.
// Contract: wican-components/components/j2534_server/J2534_WIRE_PROTOCOL.md
//
// The WiCAN's Windows J2534 DLL is 32-bit only (wican_j2534.dll, installed in
// C:\Program Files (x86)\WiCAN and registered in both registry views).  The
// v1.2.0 flasher is a 64-bit process and cannot load it, so this speaks the
// device's own TCP protocol instead: no DLL, no driver install, and it works
// on Windows, Linux and macOS alike.
namespace med9::link_private::wican_wire {

inline constexpr std::uint16_t kMagic = 0x4A35U;
inline constexpr std::uint8_t kFramingVersion = 1U;
inline constexpr std::size_t kHeaderSize = 12U;
inline constexpr std::size_t kMessageHeadSize = 24U;
inline constexpr std::size_t kMaxFrameLength = 4164U;

enum class Type : std::uint8_t {
    Hello = 0x01,
    Open = 0x02,
    Close = 0x03,
    Connect = 0x04,
    Disconnect = 0x05,
    WriteMsgs = 0x10,
    StartFilter = 0x11,
    StopFilter = 0x12,
    StartPeriodic = 0x13,
    StopPeriodic = 0x14,
    Ioctl = 0x15,
    Ack = 0x80,
    RxMsg = 0x81,
    Event = 0x82,
};

inline constexpr std::uint32_t kProtocolCan = 5U;
inline constexpr std::uint32_t kCan500k = 500'000U;
inline constexpr std::uint32_t kFilterPass = 1U;
inline constexpr std::uint32_t kIoctlReadVbatt = 3U;

// Status codes returned in an ACK; wire version 1 numbering (the numbering the
// session gets when HELLO asks for version 1).
inline constexpr std::uint32_t kStatusNoError = 0x00U;
inline constexpr std::uint32_t kStatusNotSupported = 0x01U;
inline constexpr std::uint32_t kStatusInvalidChannelId = 0x02U;
inline constexpr std::uint32_t kStatusInvalidProtocolId = 0x03U;
inline constexpr std::uint32_t kStatusNullParameter = 0x04U;
inline constexpr std::uint32_t kStatusInvalidIoctlValue = 0x05U;
inline constexpr std::uint32_t kStatusInvalidFlags = 0x06U;
inline constexpr std::uint32_t kStatusFailed = 0x07U;
inline constexpr std::uint32_t kStatusDeviceNotConnected = 0x08U;
inline constexpr std::uint32_t kStatusTimeout = 0x09U;
inline constexpr std::uint32_t kStatusInvalidMsg = 0x0AU;
inline constexpr std::uint32_t kStatusExceededLimit = 0x0CU;
inline constexpr std::uint32_t kStatusMsgProtocolId = 0x14U;
inline constexpr std::uint32_t kStatusInvalidFilterId = 0x15U;
inline constexpr std::uint32_t kStatusNoFlowControl = 0x16U;
inline constexpr std::uint32_t kStatusNotUnique = 0x17U;
inline constexpr std::uint32_t kStatusInvalidBaudrate = 0x18U;
inline constexpr std::uint32_t kStatusInvalidDeviceId = 0x19U;
inline constexpr std::uint32_t kStatusDeviceInUse = 0x1AU;

// rx_status bits (device -> tester).
inline constexpr std::uint32_t kRxTxMsgType = 0x00000001U;

struct Header {
    std::uint8_t version = kFramingVersion;
    Type type = Type::Ack;
    std::uint16_t seq = 0U;
    std::uint16_t channel = 0U;
    std::uint32_t length = 0U;
};

struct Frame {
    Type type = Type::Ack;
    std::uint16_t seq = 0U;
    std::uint16_t channel = 0U;
    std::vector<std::uint8_t> payload;
};

struct Ack {
    std::uint32_t status = 0U;
    std::optional<std::uint32_t> result;
};

// One PASSTHRU_MSG from an RX_MSG payload: 24-byte head, then data_size bytes.
struct Message {
    std::uint32_t protocol_id = 0U;
    std::uint32_t rx_status = 0U;
    std::uint32_t tx_flags = 0U;
    std::uint32_t timestamp = 0U;
    std::uint32_t data_size = 0U;
    std::vector<std::uint8_t> data;
};

// 12-byte little-endian header + payload.
[[nodiscard]] std::vector<std::uint8_t> encode_frame(
    Type type,
    std::uint16_t seq,
    std::uint16_t channel,
    std::span<const std::uint8_t> payload);

// Parses exactly the 12-byte header; nullopt on bad magic/version or a length
// over the device's maximum frame.
[[nodiscard]] std::optional<Header> parse_header(std::span<const std::uint8_t> header);

// ACK payload: status u32 [, result u32].  Longer list answers keep `result`
// as the first result word; callers that need the body use the raw payload.
[[nodiscard]] std::optional<Ack> parse_ack(std::span<const std::uint8_t> payload);

[[nodiscard]] std::optional<Message> parse_message(std::span<const std::uint8_t> payload);

// Tester -> device payload builders.
[[nodiscard]] std::vector<std::uint8_t> hello_payload();
[[nodiscard]] std::vector<std::uint8_t> connect_can_payload(std::uint32_t baud);
[[nodiscard]] std::vector<std::uint8_t> pass_filter_payload();

[[nodiscard]] std::vector<std::uint8_t> write_can_payload(
    std::uint32_t can_id,
    std::span<const std::uint8_t> data);

[[nodiscard]] std::vector<std::uint8_t> start_periodic_payload(
    std::uint32_t can_id,
    std::span<const std::uint8_t> data,
    std::uint32_t interval_ms);

// CAN message data is [4-byte big-endian CAN id][0..8 frame bytes].
[[nodiscard]] bool can_message_id(std::span<const std::uint8_t> data, std::uint32_t& id) noexcept;
[[nodiscard]] std::span<const std::uint8_t> can_message_bytes(std::span<const std::uint8_t> data) noexcept;

// Human-readable name of a wire status (for error messages).
[[nodiscard]] const char* status_name(std::uint32_t status) noexcept;

} // namespace med9::link_private::wican_wire
