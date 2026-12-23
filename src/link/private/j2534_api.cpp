#include "private/j2534_api.hpp"
#include "private/can_port.hpp"

#include <algorithm>

namespace med9::link_private {
namespace {

void put_can_id(PassThruMsg& msg, std::uint32_t can_id) noexcept {
    for (std::size_t i = 0U; i < 4U; ++i) {
        msg.data.at(i) = static_cast<std::uint8_t>((can_id >> (24U - 8U * i)) & 0xFFU);
    }
}

} // namespace

bool j2534_rc_is_fatal(std::int32_t rc) noexcept {
    return rc == kJ2534InvalidChannelId || rc == kJ2534DeviceNotConnected || rc == kJ2534InvalidDeviceId;
}

PassThruMsg build_tx_msg(std::uint32_t can_id, std::span<const std::uint8_t> data) noexcept {
    PassThruMsg msg;
    put_can_id(msg, can_id);
    const std::array<std::uint8_t, 8> frame = pad_to_8(data);
    std::copy(frame.begin(), frame.end(), msg.data.begin() + 4);
    msg.data_size = static_cast<std::uint32_t>(4U + frame.size());
    return msg;
}

PassThruMsg build_filter_msg(std::uint32_t can_id) noexcept {
    PassThruMsg msg;
    put_can_id(msg, can_id);
    msg.data_size = 4U;
    return msg;
}

std::optional<RawCanFrame> decode_can_msg(const PassThruMsg& msg) {
    // A raw CAN message is the 4-byte ID plus at most 8 bytes; anything else is a driver fault.
    if (msg.data_size < 4U || msg.data_size > 12U) {
        return std::nullopt;
    }
    RawCanFrame out;
    for (std::size_t i = 0U; i < 4U; ++i) {
        out.can_id = (out.can_id << 8U) | msg.data.at(i);
    }
    out.data.assign(msg.data.begin() + 4, msg.data.begin() + static_cast<std::ptrdiff_t>(msg.data_size));
    out.is_tx_echo = (msg.rx_status & kRxTxMsgType) != 0U;
    return out;
}

DllMachine parse_pe_machine(std::span<const std::uint8_t> head) noexcept {
    const auto u16 = [&](std::size_t at) {
        return static_cast<std::uint32_t>(head[at]) | (static_cast<std::uint32_t>(head[at + 1U]) << 8U);
    };
    if (head.size() < 0x40U || head[0] != 'M' || head[1] != 'Z') {
        return DllMachine::Unknown;
    }
    const std::size_t pe = u16(0x3CU) | (u16(0x3EU) << 16U);
    if (pe > head.size() || head.size() - pe < 6U || head[pe] != 'P' || head[pe + 1U] != 'E' ||
        head[pe + 2U] != 0U || head[pe + 3U] != 0U) {
        return DllMachine::Unknown;
    }
    switch (u16(pe + 4U)) {
        case 0x014CU:
            return DllMachine::X86;
        case 0x8664U:
            return DllMachine::X64;
        default:
            return DllMachine::Unknown;
    }
}

} // namespace med9::link_private
