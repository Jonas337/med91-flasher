#pragma once

#include "private/byte_stream.hpp"
#include "private/can_port.hpp"
#include "private/wican_wire.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace med9::link_private {

// Endpoint IDs of the WiCAN host.
inline constexpr std::string_view kWicanUsbPrefix = "wican-usb:"; // + serial port name
inline constexpr std::string_view kWicanNetPrefix = "wican-net:"; // + host[:port]

struct NetAddress {
    std::string host;
    std::uint16_t port = wican::kDefaultPort;
};

// Parses "host" or "host:port"; host is empty when the text is not a usable address.
[[nodiscard]] NetAddress parse_net_address(std::string_view text);

// Starts a J2534 session (HELLO, OPEN, CONNECT CAN 500k) on a connected stream.
[[nodiscard]] HostOpenResult open_wican_session(
    std::unique_ptr<ByteStream> stream,
    std::string label,
    const std::atomic<bool>* cancel);

} // namespace med9::link_private
