#pragma once

#include "result.hpp"
#include "transport.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace med9::link_private {

// Blocking byte pipe to an adapter (TCP socket or serial port).
// Errors are always ErrorKind::DeviceOpen: once a stream fails it is unusable.
class ByteStream {
public:
    virtual ~ByteStream() = default;
    ByteStream(const ByteStream&) = delete;
    ByteStream& operator=(const ByteStream&) = delete;
    ByteStream(ByteStream&&) = delete;
    ByteStream& operator=(ByteStream&&) = delete;

    virtual Done write_all(std::span<const std::uint8_t> data) = 0;

    // Returns the number of bytes read; 0 when nothing arrived within timeout_ms.
    virtual Result<std::size_t> read_some(std::span<std::uint8_t> buf, std::uint32_t timeout_ms) = 0;

    virtual void close() noexcept = 0;

protected:
    ByteStream() = default;
};

// TCP with Nagle's algorithm off. `cancel` is polled while connecting.
[[nodiscard]] Result<std::unique_ptr<ByteStream>> open_tcp_stream(
    const std::string& host,
    std::uint16_t port,
    std::uint32_t timeout_ms,
    const std::atomic<bool>* cancel);

// Raw 8N1 serial port with DTR asserted. `port` is "COM7" or "/dev/ttyACM0".
[[nodiscard]] Result<std::unique_ptr<ByteStream>> open_serial_stream(const std::string& port);

// Serial ports that are present right now and belong to USB device vid:pid.
// macOS cannot tell USB IDs from the device node, so it reports every usbmodem port.
[[nodiscard]] std::vector<std::string> list_usb_serial_ports(std::uint16_t vid, std::uint16_t pid);

// IPv4 addresses of this computer's interfaces that are up, in host byte order.
[[nodiscard]] std::vector<std::uint32_t> local_ipv4_addresses();

} // namespace med9::link_private
