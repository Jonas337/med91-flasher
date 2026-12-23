#pragma once

#include "link/private/byte_stream.hpp"
#include "link/private/can_port.hpp"
#include "link/private/wican_wire.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace med9::test {

// MED9.1 side of VW TP2.0 on raw CAN: channel setup, parameters, and the KWP replies to each
// request (several when it first answers "response pending").
class MiniTp20Ecu {
public:
    std::function<std::vector<Bytes>(std::span<const std::uint8_t> kwp)> on_kwp;
    std::function<void()> on_channel;
    bool saw_short_frame = false;

    std::vector<link_private::CanFrame> handle(std::uint32_t can_id, const Bytes& d) {
        using link_private::CanFrame;
        saw_short_frame = saw_short_frame || d.size() != 8U;
        if (can_id == 0x200U && d.at(1U) == 0xC0U) {
            rx_seq_ = 0U;
            tx_seq_ = 0U;
            message_.clear();
            if (on_channel) {
                on_channel();
            }
            return {CanFrame{0x201U, {0x00U, 0xD0U, 0x00U, 0x03U, 0x40U, 0x07U, 0x01U}}};
        }
        if (can_id != 0x740U) {
            return {};
        }
        if (d.at(0U) == 0xA0U) {
            return {CanFrame{0x300U, {0xA1U, 0x0FU, 0x8AU, 0xFFU, 0x4AU, 0xFFU}}};
        }
        const auto op = static_cast<std::uint8_t>(d.at(0U) >> 4U);
        if (op > 3U) {
            return {};
        }
        message_.insert(message_.end(), d.begin() + 1, d.end());
        rx_seq_ = static_cast<std::uint8_t>((d.at(0U) + 1U) & 0x0FU);
        std::vector<CanFrame> out;
        if (op == 0U || op == 1U) {
            out.push_back(CanFrame{0x300U, {static_cast<std::uint8_t>(0xB0U | rx_seq_)}});
        }
        if (op == 1U && on_kwp) {
            const std::size_t len = (static_cast<std::size_t>(message_.at(0U)) << 8U) | message_.at(1U);
            const auto replies = on_kwp(std::span<const std::uint8_t>{message_}.subspan(2U, len));
            message_.clear();
            for (const Bytes& reply : replies) {
                append_message(out, reply);
            }
        }
        return out;
    }

private:
    void append_message(std::vector<link_private::CanFrame>& out, const Bytes& reply) {
        Bytes wire = {static_cast<std::uint8_t>(reply.size() >> 8U), static_cast<std::uint8_t>(reply.size() & 0xFFU)};
        wire.insert(wire.end(), reply.begin(), reply.end());
        for (std::size_t at = 0U; at < wire.size(); at += 7U) {
            const auto end = std::min(wire.size(), at + 7U);
            const std::uint8_t op = end == wire.size() ? 0x10U : 0x20U;
            link_private::CanFrame f{0x300U, {static_cast<std::uint8_t>(op | tx_seq_)}};
            tx_seq_ = static_cast<std::uint8_t>((tx_seq_ + 1U) & 0x0FU);
            f.data.insert(
                f.data.end(),
                wire.begin() + static_cast<std::ptrdiff_t>(at),
                wire.begin() + static_cast<std::ptrdiff_t>(end));
            out.push_back(std::move(f));
        }
    }

    Bytes message_;
    std::uint8_t rx_seq_ = 0U;
    std::uint8_t tx_seq_ = 0U;
};

// The device side of the WiCAN J2534 wire protocol.
struct FakeWican {
    std::uint32_t firmware_version = 2U; // wire versions the firmware speaks
    std::uint32_t hello_status = 0U;
    std::uint32_t connect_status = 0U;
    std::uint32_t write_status = 0U;
    std::optional<std::uint32_t> millivolts = 13'890U;
    std::uint32_t vbatt_status = 0U;
    bool silent = false;
    std::function<std::vector<link_private::CanFrame>(std::uint32_t, const Bytes&)> on_can;

    std::vector<std::uint8_t> request_types;
    std::vector<link_private::CanFrame> sent; // what reached the bus
    bool keep_sent = true;
    std::size_t max_read = 7U; // odd-sized pieces: frames must be reassembled by length, not by read
    std::uint32_t periodic_interval = 0U;
    bool closed = false;

    void receive(std::span<const std::uint8_t> bytes) {
        namespace w = link_private::wican;
        const std::lock_guard<std::mutex> lock(mutex_);
        in_.insert(in_.end(), bytes.begin(), bytes.end());
        while (in_.size() >= w::kHeaderSize) {
            const std::uint32_t len = w::get_u32(in_, 8U);
            if (in_.size() < w::kHeaderSize + len) {
                return;
            }
            const std::uint8_t type = in_[3U];
            const auto seq = static_cast<std::uint16_t>(in_[4U] | (in_[5U] << 8U));
            const Bytes body(in_.begin() + 12, in_.begin() + 12 + static_cast<std::ptrdiff_t>(len));
            in_.erase(in_.begin(), in_.begin() + 12 + static_cast<std::ptrdiff_t>(len));
            request_types.push_back(type);
            if (!silent) {
                handle(type, seq, body);
            }
        }
    }

    void push_can(std::uint32_t can_id, const Bytes& data, std::uint32_t rx_status = 0U) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            queue_can(can_id, data, rx_status);
        }
        cv_.notify_all();
    }

    void push_raw(std::span<const std::uint8_t> bytes) {
        const std::lock_guard<std::mutex> lock(mutex_);
        out_.insert(out_.end(), bytes.begin(), bytes.end());
    }

    std::size_t read(std::span<std::uint8_t> buf, std::uint32_t timeout_ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return !out_.empty(); });
        const std::size_t n = std::min({buf.size(), out_.size(), max_read});
        std::copy_n(out_.begin(), n, buf.begin());
        out_.erase(out_.begin(), out_.begin() + static_cast<std::ptrdiff_t>(n));
        return n;
    }

private:
    void ack(std::uint16_t seq, std::uint32_t status, std::optional<std::uint32_t> result = std::nullopt) {
        namespace w = link_private::wican;
        Bytes body;
        w::put_u32(body, status);
        if (result.has_value()) {
            w::put_u32(body, *result);
        }
        const Bytes frame = w::encode_frame(w::MsgType::Ack, seq, 0U, body);
        out_.insert(out_.end(), frame.begin(), frame.end());
    }

    void queue_can(std::uint32_t can_id, const Bytes& data, std::uint32_t rx_status) {
        namespace w = link_private::wican;
        Bytes body;
        w::put_u32(body, 5U);
        w::put_u32(body, rx_status);
        w::put_u32(body, 0U);
        w::put_u32(body, 123U);
        w::put_u32(body, 0U);
        w::put_u32(body, static_cast<std::uint32_t>(4U + data.size()));
        for (const std::uint32_t shift : {24U, 16U, 8U, 0U}) {
            body.push_back(static_cast<std::uint8_t>((can_id >> shift) & 0xFFU));
        }
        body.insert(body.end(), data.begin(), data.end());
        const Bytes frame = w::encode_frame(w::MsgType::RxMsg, 0U, 1U, body);
        out_.insert(out_.end(), frame.begin(), frame.end());
    }

    void transmit(std::span<const std::uint8_t> msg) {
        const auto decoded = link_private::wican::decode_can_message(msg);
        if (!decoded.has_value()) {
            return;
        }
        if (keep_sent) {
            sent.push_back(link_private::CanFrame{decoded->can_id, decoded->data});
        }
        if (on_can) {
            for (const auto& reply : on_can(decoded->can_id, decoded->data)) {
                queue_can(reply.can_id, reply.data, 0U);
            }
        }
    }

    void handle(std::uint8_t type, std::uint16_t seq, const Bytes& body) {
        namespace w = link_private::wican;
        switch (type) {
            case 0x01U:
                ack(seq, hello_status, hello_status == 0U ? std::optional<std::uint32_t>{std::min(firmware_version, w::get_u32(body, 0U))} : std::nullopt);
                return;
            case 0x04U:
                ack(seq, connect_status, connect_status == 0U ? std::optional<std::uint32_t>{1U} : std::nullopt);
                return;
            case 0x10U:
                if (write_status == 0U) {
                    transmit(std::span<const std::uint8_t>{body}.subspan(4U));
                }
                ack(seq, write_status);
                return;
            case 0x13U:
                periodic_interval = w::get_u32(body, 0U);
                ack(seq, 0U, 9U);
                transmit(std::span<const std::uint8_t>{body}.subspan(4U));
                return;
            case 0x15U:
                ack(seq, vbatt_status, vbatt_status == 0U ? millivolts : std::nullopt);
                return;
            case 0x03U:
                closed = true;
                ack(seq, 0U);
                return;
            default:
                ack(seq, 0U, 1U);
                return;
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    Bytes in_;
    Bytes out_;
};

class FakeWicanStream final : public link_private::ByteStream {
public:
    explicit FakeWicanStream(std::shared_ptr<FakeWican> dev) : dev_(std::move(dev)) {}

    Done write_all(std::span<const std::uint8_t> data) override {
        if (unplugged) {
            return Error::device_open("unplugged");
        }
        dev_->receive(data);
        return ok();
    }
    Result<std::size_t> read_some(std::span<std::uint8_t> buf, std::uint32_t timeout_ms) override {
        if (unplugged) {
            return Error::device_open("unplugged");
        }
        return dev_->read(buf, timeout_ms);
    }
    void close() noexcept override {}

    bool unplugged = false;

private:
    std::shared_ptr<FakeWican> dev_;
};

} // namespace med9::test
