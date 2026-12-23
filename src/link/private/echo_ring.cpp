#include "private/can_port.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <utility>

namespace med9::link_private {

bool echo_ring_take(
    std::deque<CanFrame>& ring,
    std::uint32_t can_id,
    std::span<const std::uint8_t> data) {
    const auto it = std::find_if(ring.begin(), ring.end(), [&](const CanFrame& rec) {
        if (rec.can_id != can_id || data.size() < rec.data.size()) {
            return false;
        }
        // Only exact-length echoes or DLC-8 zero-padded echoes match.
        if (data.size() != rec.data.size() && data.size() != 8U) {
            return false;
        }
        if (!std::equal(rec.data.begin(), rec.data.end(), data.begin())) {
            return false;
        }
        const auto tail = data.subspan(rec.data.size());
        return std::all_of(tail.begin(), tail.end(), [](std::uint8_t b) { return b == 0U; });
    });
    if (it == ring.end()) {
        return false;
    }
    ring.erase(it);
    return true;
}

Result<std::optional<CanFrame>> read_past_echoes(
    CanPort& port,
    std::deque<CanFrame>& ring,
    std::uint32_t timeout_ms) {
    // Frames already queued behind an echo are drained without waiting once the deadline passed.
    constexpr std::uint32_t kMaxPostDeadlineDrain = 4096U;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::uint32_t wait_ms = timeout_ms;
    std::uint32_t post_deadline_drains = 0U;
    for (;;) {
        MED9_TRY(raw, port.read_raw(wait_ms));
        if (!raw.has_value()) {
            return std::optional<CanFrame>{std::nullopt};
        }
        if (!raw->is_tx_echo && !echo_ring_take(ring, raw->can_id, raw->data)) {
            return std::optional<CanFrame>{CanFrame{raw->can_id, std::move(raw->data)}};
        }
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now())
                              .count();
        wait_ms = (left > 0) ? static_cast<std::uint32_t>(left) : 0U;
        if (wait_ms == 0U && ++post_deadline_drains > kMaxPostDeadlineDrain) {
            return std::optional<CanFrame>{std::nullopt};
        }
    }
}

void remember_tx(std::deque<CanFrame>& ring, std::uint32_t can_id, std::span<const std::uint8_t> data) {
    if (ring.size() >= kEchoRingSize) {
        ring.pop_front();
    }
    ring.push_back(CanFrame{can_id, Bytes(data.begin(), data.end())});
}

std::array<std::uint8_t, 8> pad_to_8(std::span<const std::uint8_t> data) noexcept {
    std::array<std::uint8_t, 8> out{};
    std::copy_n(data.begin(), std::min(data.size(), out.size()), out.begin());
    return out;
}

} // namespace med9::link_private
