#pragma once

#include "link.hpp"
#include "result.hpp"
#include "transport.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace med9::link_private {

// Content-based echo backstop ring size (covers a burst; TP2.0 tester-TX and ECU-TX IDs always differ).
inline constexpr std::size_t kEchoRingSize = 16U;

struct CanFrame {
    std::uint32_t can_id = 0U;
    Bytes data;

    [[nodiscard]] friend bool operator==(const CanFrame&, const CanFrame&) = default;
};

struct RawCanFrame {
    std::uint32_t can_id = 0U;
    Bytes data;
    bool is_tx_echo = false;

    [[nodiscard]] friend bool operator==(const RawCanFrame&, const RawCanFrame&) = default;
};

// Internal interface over raw CAN adapter calls so Link (VW TP2.0) can be unit-tested offline.
// Error convention: ErrorKind::DeviceOpen means the cable/port is disconnected or gone;
// ErrorKind::Link is any other transient or protocol failure.
class CanPort {
public:
    virtual ~CanPort() = default;
    CanPort(const CanPort&) = delete;
    CanPort& operator=(const CanPort&) = delete;
    CanPort(CanPort&&) = delete;
    CanPort& operator=(CanPort&&) = delete;

    virtual Done write_can(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t timeout_ms) = 0;

    // Ok(nullopt) = no frame this time; Error(DeviceOpen) = cable gone (stop at once).
    virtual Result<std::optional<CanFrame>> read_can(std::uint32_t timeout_ms) = 0;

    // Diagnostic raw read with no echo suppression and without touching the echo ring.
    virtual Result<std::optional<RawCanFrame>> read_raw(std::uint32_t timeout_ms) = 0;

    // Tri-state OBD-line voltage read:
    // - Ok(mv): measured millivolts (including 0 mV = unpowered OBD line)
    // - Ok(nullopt): voltmeter unavailable on this cable
    // - Error(DeviceOpen): cable disconnected
    // - Error(Link): transient read failure on an open cable
    virtual Result<std::optional<std::uint32_t>> read_vbatt() = 0;

    virtual void close() noexcept = 0;

    // Optional on-chip periodic CAN message (used for 5 ms 0xC0 TP2.0 setup broadcast).
    virtual Result<std::uint32_t> start_periodic(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t interval_ms) {
        (void)can_id;
        (void)data;
        (void)interval_ms;
        return Error::link("periodic messages not supported by this transport");
    }

    virtual void stop_periodic(std::uint32_t msg_id) noexcept {
        (void)msg_id;
    }

protected:
    CanPort() = default;
};

struct HostProbe {
    LinkHealth health = LinkHealth::Searching;
    std::string guidance;
    std::vector<CableChoice> choices;
};

struct HostOpenResult {
    std::unique_ptr<CanPort> port;
    std::string label;
    LinkHealth health = LinkHealth::Searching;
    std::string guidance;
    Error error = Error::device_open("No diagnostic interface detected.");

    [[nodiscard]] bool ok() const noexcept { return port != nullptr; }
};

// Host seam for probing and opening raw CAN adapters (real interfaces or test double).
struct LinkHost {
    std::function<HostProbe()> probe;
    std::function<HostOpenResult(std::string_view endpoint_id)> open;
    std::function<HostOpenResult(std::string_view endpoint_id, const std::atomic<bool>* cancel)>
        open_cancellable;
    // Told about every explicit cable selection, so a host can offer an endpoint that
    // probing cannot discover (e.g. a WiCAN at a user-supplied network address).
    std::function<void(std::string_view endpoint_id)> on_select;
};

// Native OpenPort 2.0 driver (only built when the openport2 library is available).
[[nodiscard]] LinkHost make_openport_host();

// WiCAN Pro running its J2534 server, over a USB COM port, the USB network link, or Wi-Fi.
[[nodiscard]] LinkHost make_wican_host();

// Installed SAE J2534-1 v04.04 driver DLLs (Windows; no choices elsewhere).
[[nodiscard]] LinkHost make_j2534_host();

// Merges several hosts into one; `prefix` routes endpoint IDs, and the entry with an empty
// prefix takes everything that matches no other.
struct HostEntry {
    std::string prefix;
    LinkHost host;
};
[[nodiscard]] LinkHost make_multi_host(std::vector<HostEntry> entries);

// Every interface supported by this build.
[[nodiscard]] LinkHost make_default_host();

// Removes and returns true if (can_id, data) matches a recently transmitted frame
// (including DLC-8 zero-padded echoes of shorter frames).
[[nodiscard]] bool echo_ring_take(
    std::deque<CanFrame>& ring,
    std::uint32_t can_id,
    std::span<const std::uint8_t> data);

// Records a transmitted frame for echo_ring_take().
void remember_tx(
    std::deque<CanFrame>& ring,
    std::uint32_t can_id,
    std::span<const std::uint8_t> data);

// CanPort::read_can() on top of read_raw(): skips TX echoes within the caller's deadline.
[[nodiscard]] Result<std::optional<CanFrame>> read_past_echoes(
    CanPort& port,
    std::deque<CanFrame>& ring,
    std::uint32_t timeout_ms);

// Zero-pads a short frame to 8 bytes. MED9.1 expects DLC 8, and only some adapters honour a
// padding flag on raw CAN, so the padding is put into the frame itself.
[[nodiscard]] std::array<std::uint8_t, 8> pad_to_8(std::span<const std::uint8_t> data) noexcept;

} // namespace med9::link_private
