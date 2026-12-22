#pragma once

#include "transport.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

// SAE J2534-1 v04.04 types, constants, and pure helpers. Builds on every platform so the
// driver logic can be tested without Windows.

#ifdef _WIN32
// PassThru functions are __stdcall; on 32-bit x86 anything else corrupts the stack.
#define MED9_J2534_CALL __stdcall
#else
#define MED9_J2534_CALL
#endif

namespace med9::link_private {

inline constexpr std::uint32_t kJ2534Can = 5U; // Raw CAN, never ISO15765.
inline constexpr std::uint32_t kJ2534PassFilter = 1U;
inline constexpr std::uint32_t kJ2534Can500k = 500'000U;

inline constexpr std::uint32_t kJ2534SetConfig = 0x02U;
inline constexpr std::uint32_t kJ2534CfgLoopback = 0x03U;
inline constexpr std::uint32_t kJ2534ClearRxBuffer = 0x08U;
inline constexpr std::uint32_t kJ2534ReadVbatt = 0x03U; // On the device handle, never the channel.

inline constexpr std::uint32_t kRxTxMsgType = 0x01U; // RxStatus: echo of our own transmit.

inline constexpr std::int32_t kJ2534Ok = 0x00;
inline constexpr std::int32_t kJ2534NotSupported = 0x01;
inline constexpr std::int32_t kJ2534InvalidChannelId = 0x02;
inline constexpr std::int32_t kJ2534DeviceNotConnected = 0x08;
inline constexpr std::int32_t kJ2534Timeout = 0x09;
inline constexpr std::int32_t kJ2534DeviceInUse = 0x0E;
inline constexpr std::int32_t kJ2534InvalidIoctlId = 0x0F;
inline constexpr std::int32_t kJ2534BufferOverflow = 0x12;
inline constexpr std::int32_t kJ2534InvalidDeviceId = 0x1A;

// PASSTHRU_MSG. `unsigned long` is 32 bits on 32-bit and 64-bit Windows alike.
struct PassThruMsg {
    std::uint32_t protocol_id = kJ2534Can;
    std::uint32_t rx_status = 0U;
    std::uint32_t tx_flags = 0U;
    std::uint32_t timestamp = 0U;
    std::uint32_t data_size = 0U;
    std::uint32_t extra_data_index = 0U;
    std::array<std::uint8_t, 4128> data{};
};
static_assert(sizeof(PassThruMsg) == 24U + 4128U, "PASSTHRU_MSG layout must match the J2534 ABI");

struct SConfig {
    std::uint32_t parameter = 0U;
    std::uint32_t value = 0U;
};
struct SConfigList {
    std::uint32_t num_of_params = 0U;
    const SConfig* config_ptr = nullptr;
};

struct J2534Functions {
    std::int32_t(MED9_J2534_CALL* open)(const void*, std::uint32_t*) = nullptr;
    std::int32_t(MED9_J2534_CALL* close)(std::uint32_t) = nullptr;
    std::int32_t(MED9_J2534_CALL* connect)(
        std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t*) = nullptr;
    std::int32_t(MED9_J2534_CALL* disconnect)(std::uint32_t) = nullptr;
    std::int32_t(MED9_J2534_CALL* read_msgs)(
        std::uint32_t, PassThruMsg*, std::uint32_t*, std::uint32_t) = nullptr;
    std::int32_t(MED9_J2534_CALL* write_msgs)(
        std::uint32_t, const PassThruMsg*, std::uint32_t*, std::uint32_t) = nullptr;
    std::int32_t(MED9_J2534_CALL* start_filter)(
        std::uint32_t, std::uint32_t, const PassThruMsg*, const PassThruMsg*, const PassThruMsg*,
        std::uint32_t*) = nullptr;
    std::int32_t(MED9_J2534_CALL* get_last_error)(char*) = nullptr;
    // Optional: without them there is no voltage readout and the host repeats 0xC0 itself.
    std::int32_t(MED9_J2534_CALL* ioctl)(std::uint32_t, std::uint32_t, const void*, void*) = nullptr;
    std::int32_t(MED9_J2534_CALL* start_periodic)(
        std::uint32_t, const PassThruMsg*, std::uint32_t*, std::uint32_t) = nullptr;
    std::int32_t(MED9_J2534_CALL* stop_periodic)(std::uint32_t, std::uint32_t) = nullptr;

    [[nodiscard]] bool has_required() const noexcept {
        return open != nullptr && close != nullptr && connect != nullptr && disconnect != nullptr &&
               read_msgs != nullptr && write_msgs != nullptr && start_filter != nullptr &&
               get_last_error != nullptr;
    }
};

// True when the device or channel handle is gone and the adapter has to be reopened.
[[nodiscard]] bool j2534_rc_is_fatal(std::int32_t rc) noexcept;

// Raw CAN message, zero-padded to DLC 8 with TxFlags 0. The ISO15765_FRAME_PAD flag is not
// used: on raw CAN it is up to the driver to honour it, and WiCAN firmware does not.
[[nodiscard]] PassThruMsg build_tx_msg(std::uint32_t can_id, std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] PassThruMsg build_filter_msg(std::uint32_t can_id) noexcept;

struct RawCanFrame;
[[nodiscard]] std::optional<RawCanFrame> decode_can_msg(const PassThruMsg& msg);

enum class DllMachine {
    Unknown,
    X86,
    X64,
};

// Machine type from the first bytes of a PE file (1 KB is enough for every real driver).
[[nodiscard]] DllMachine parse_pe_machine(std::span<const std::uint8_t> head) noexcept;

} // namespace med9::link_private
