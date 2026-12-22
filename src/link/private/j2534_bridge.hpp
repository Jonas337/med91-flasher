#pragma once

#include "private/can_port.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

// Nearly every J2534 driver is a 32-bit DLL, which this 64-bit program cannot load. A small
// 32-bit helper (med91-j2534-bridge.exe) loads it instead and serves CanPort calls over a pipe,
// one request and one reply at a time. A driver that hangs or crashes takes only the helper down.
namespace med9::link_private {

// Carries one request to the helper and returns its reply.
class BridgeChannel {
public:
    virtual ~BridgeChannel() = default;
    BridgeChannel(const BridgeChannel&) = delete;
    BridgeChannel& operator=(const BridgeChannel&) = delete;
    BridgeChannel(BridgeChannel&&) = delete;
    BridgeChannel& operator=(BridgeChannel&&) = delete;

    // ErrorKind::Aborted when `cancel` was set, else ErrorKind::DeviceOpen. Any error is final.
    virtual Result<Bytes> exchange(
        std::span<const std::uint8_t> request,
        std::uint32_t timeout_ms,
        const std::atomic<bool>* cancel) = 0;

    virtual void close() noexcept = 0;

protected:
    BridgeChannel() = default;
};

// Application side: opens `dll_path` in the helper.
[[nodiscard]] HostOpenResult open_bridged_port(
    std::unique_ptr<BridgeChannel> channel,
    std::string_view dll_path,
    const std::atomic<bool>* cancel);

// Helper side.
class BridgeServer {
public:
    using Opener = std::function<HostOpenResult(const std::string& dll_path)>;
    explicit BridgeServer(Opener opener) : opener_(std::move(opener)) {}

    [[nodiscard]] Bytes handle(std::span<const std::uint8_t> request);

private:
    Opener opener_;
    std::unique_ptr<CanPort> port_;
};

inline constexpr std::size_t kMaxBridgeMessage = 64U * 1024U;

} // namespace med9::link_private
