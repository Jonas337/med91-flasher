#include "private/wican_can_port.hpp"
#include "capture.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <deque>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

namespace med9::link_private {
namespace {

using SteadyTime = std::chrono::steady_clock::time_point;

constexpr std::uint32_t kCan500k = 500'000U;
constexpr std::uint32_t kConnectTimeoutMs = 2'000U;
constexpr std::uint32_t kReadSliceMs = 50U;
// The WiCAN takes up to 0.7 s to move its own polling off the bus before it answers HELLO.
constexpr std::uint32_t kHelloTimeoutMs = 1'500U;
constexpr int kHelloTries = 3;
// CONNECT may first have to bring the CAN node up and listen (1.5 s at most).
constexpr std::uint32_t kConnectAckTimeoutMs = 5'000U;
constexpr std::uint32_t kAckTimeoutMs = 2'000U;
constexpr std::uint32_t kCloseTimeoutMs = 300U;
constexpr std::size_t kMaxQueuedFrames = 8'192U;

[[nodiscard]] SteadyTime deadline_in(std::uint32_t ms) {
    return std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
}

[[nodiscard]] std::uint32_t ms_left(SteadyTime deadline) {
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(
                          deadline - std::chrono::steady_clock::now())
                          .count();
    return left > 0 ? static_cast<std::uint32_t>(left) : 0U;
}

struct Ack {
    std::uint32_t status = 0U;
    std::optional<std::uint32_t> result;
};

class WicanCanPort final : public CanPort {
public:
    explicit WicanCanPort(std::unique_ptr<ByteStream> stream) noexcept
        : stream_(std::move(stream)) {}

    ~WicanCanPort() override { close(); }

    // On failure `in_use` tells a busy WiCAN from every other problem.
    Done start(const std::atomic<bool>* cancel, bool& in_use) {
        in_use = false;
        cancel_ = cancel;
        const Done done = start_session(in_use);
        cancel_ = nullptr;
        return done;
    }

    Done write_can(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t timeout_ms) override {
        if (data.size() > 8U) {
            return Error::invalid_input("CAN payload cannot exceed 8 bytes");
        }
        Bytes payload;
        wican::put_u32(payload, 1U);
        wican::append_can_message(payload, can_id, data);
        // Waiting for the acknowledgement keeps the frame spacing the TP2.0 layer asks for.
        MED9_TRY(ack, request(wican::MsgType::WriteMsgs, channel_, payload, std::max(timeout_ms, kAckTimeoutMs)));
        return check(ack, "The WiCAN did not send the CAN frame");
    }

    Result<std::optional<CanFrame>> read_can(std::uint32_t timeout_ms) override {
        return read_past_echoes(*this, echo_ring_, timeout_ms);
    }

    Result<std::optional<RawCanFrame>> read_raw(std::uint32_t timeout_ms) override {
        const SteadyTime deadline = deadline_in(timeout_ms);
        bool polled = false;
        while (rx_queue_.empty()) {
            const std::uint32_t left = ms_left(deadline);
            if (left == 0U && polled) {
                return std::optional<RawCanFrame>{std::nullopt};
            }
            polled = true;
            MED9_TRY_DONE(pump(left));
        }
        RawCanFrame frame = std::move(rx_queue_.front());
        rx_queue_.pop_front();
        return std::optional<RawCanFrame>{std::move(frame)};
    }

    Result<std::optional<std::uint32_t>> read_vbatt() override {
        Bytes payload;
        wican::put_u32(payload, wican::kIoctlReadVbatt);
        MED9_TRY(ack, request(wican::MsgType::Ioctl, 0U, payload, kAckTimeoutMs));
        if (ack.status == wican::kErrNotSupported ||
            (ack.status == wican::kStatusOk && !ack.result.has_value())) {
            return std::optional<std::uint32_t>{std::nullopt}; // Firmware without a voltage reading.
        }
        if (ack.status == wican::kErrFailed) {
            return Error::link("The WiCAN has no battery voltage reading yet");
        }
        MED9_TRY_DONE(check(ack, "The WiCAN voltage read failed"));
        return ack.result;
    }

    Result<std::uint32_t> start_periodic(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t interval_ms) override {
        Bytes payload;
        wican::put_u32(payload, interval_ms);
        wican::append_can_message(payload, can_id, data);
        MED9_TRY(ack, request(wican::MsgType::StartPeriodic, channel_, payload, kAckTimeoutMs));
        MED9_TRY_DONE(check(ack, "The WiCAN did not start the periodic message"));
        return ack.result.value_or(0U);
    }

    void stop_periodic(std::uint32_t msg_id) noexcept override {
        try {
            // Not waiting for the acknowledgement: the 0xA0 that follows has to reach the ECU
            // within its short 0xD0 window. The WiCAN handles requests in order.
            Bytes payload;
            wican::put_u32(payload, msg_id);
            (void)send(wican::MsgType::StopPeriodic, channel_, payload).ok();
        } catch (...) {
        }
    }

    void close() noexcept override {
        if (stream_ == nullptr) {
            return;
        }
        try {
            if (!broken_ && opened_) {
                // Also makes sure the last CAN frame left before the link goes away.
                (void)request(wican::MsgType::Close, 0U, {}, kCloseTimeoutMs).ok();
            }
        } catch (...) {
        }
        stream_->close();
        stream_.reset();
        rx_queue_.clear();
    }

private:
    Done start_session(bool& in_use) {
        Bytes hello;
        wican::put_u32(hello, wican::kSessionVersion);
        std::optional<Ack> answer;
        for (int i = 0; i < kHelloTries && !answer.has_value(); ++i) {
            auto res = request(wican::MsgType::Hello, 0U, hello, kHelloTimeoutMs);
            if (res.ok()) {
                answer = res.value();
            } else if (res.error().kind != ErrorKind::Link) {
                return res.error();
            }
        }
        if (!answer.has_value()) {
            return Error::device_open(
                "The WiCAN does not answer. On its web page switch on J2534 > J2534 settings > Enabled "
                "and submit (it restarts)");
        }
        if (answer->status != wican::kStatusOk) {
            // Refused before the session version is known: both numberings mean "in use" here.
            in_use = answer->status == 0x1AU || answer->status == wican::kErrDeviceInUse;
            return Error::device_open(
                "The WiCAN refused the session: " +
                wican::describe_status(in_use ? wican::kErrDeviceInUse : answer->status));
        }
        session_version_ = answer->result.value_or(1U);

        MED9_TRY(open_ack, request(wican::MsgType::Open, 0U, {}, kAckTimeoutMs));
        MED9_TRY_DONE(check(open_ack, "The WiCAN refused to open"));
        opened_ = true;

        Bytes connect;
        wican::put_u32(connect, wican::kProtocolCan);
        wican::put_u32(connect, 0U);
        wican::put_u32(connect, kCan500k);
        MED9_TRY(conn, request(wican::MsgType::Connect, 0U, connect, kConnectAckTimeoutMs));
        MED9_TRY_DONE(check(conn, "The WiCAN refused a 500 kbit/s CAN channel"));
        // A raw CAN channel without filters receives every frame.
        channel_ = static_cast<std::uint16_t>(conn.result.value_or(1U));
        return ok();
    }

    [[nodiscard]] Error lost(std::string msg) {
        broken_ = true;
        return Error::device_open(std::move(msg));
    }

    Result<std::uint16_t> send(
        wican::MsgType type,
        std::uint16_t channel,
        std::span<const std::uint8_t> payload) {
        if (stream_ == nullptr || broken_) {
            return Error::device_open("The WiCAN connection is closed");
        }
        seq_ = (seq_ == 0xFFFFU) ? std::uint16_t{1U} : static_cast<std::uint16_t>(seq_ + 1U);
        const Done wrote = stream_->write_all(wican::encode_frame(type, seq_, channel, payload));
        if (!wrote.ok()) {
            return lost("WiCAN connection lost: " + wrote.error().message);
        }
        return seq_;
    }

    Result<Ack> request(
        wican::MsgType type,
        std::uint16_t channel,
        std::span<const std::uint8_t> payload,
        std::uint32_t timeout_ms) {
        MED9_TRY(seq, send(type, channel, payload));
        ack_.reset();
        awaited_seq_ = seq;
        const SteadyTime deadline = deadline_in(timeout_ms);
        while (!ack_.has_value()) {
            if (cancel_ != nullptr && cancel_->load(std::memory_order_acquire)) {
                return Error::aborted("WiCAN open cancelled");
            }
            const std::uint32_t left = ms_left(deadline);
            if (left == 0U) {
                awaited_seq_.reset();
                if (opened_ && ++missed_acks_ >= 2) {
                    return lost("The WiCAN stopped answering");
                }
                return Error::link("The WiCAN did not answer in time");
            }
            MED9_TRY_DONE(pump(std::min(left, kReadSliceMs)));
        }
        missed_acks_ = 0;
        awaited_seq_.reset();
        return *std::exchange(ack_, std::nullopt);
    }

    // Reads whatever is there (waiting up to timeout_ms for the first byte) and sorts it.
    Done pump(std::uint32_t timeout_ms) {
        if (stream_ == nullptr || broken_) {
            return Error::device_open("The WiCAN connection is closed");
        }
        std::array<std::uint8_t, 4096> buf{};
        const auto got = stream_->read_some(buf, timeout_ms);
        if (!got.ok()) {
            return lost("WiCAN connection lost: " + got.error().message);
        }
        parser_.feed(std::span<const std::uint8_t>{buf}.first(got.value()));
        while (auto frame = parser_.next()) {
            handle(*frame);
        }
        if (opened_ && parser_.skipped_bytes() > skipped_seen_) {
            return lost("The WiCAN sent garbled data");
        }
        skipped_seen_ = parser_.skipped_bytes();
        return ok();
    }

    void handle(const wican::Frame& frame) {
        const std::span<const std::uint8_t> body{frame.payload};
        if (frame.type == static_cast<std::uint8_t>(wican::MsgType::Ack) && body.size() >= 4U) {
            const std::uint32_t status = wican::normalize_status(wican::get_u32(body, 0U), session_version_);
            if (awaited_seq_ == frame.seq) {
                ack_ = Ack{status, std::nullopt};
                if (body.size() >= 8U) {
                    ack_->result = wican::get_u32(body, 4U);
                }
            } else if (status != wican::kStatusOk) {
                capture_line("WiCAN: request " + std::to_string(frame.seq) + " failed: " +
                             wican::describe_status(status));
            }
        } else if (frame.type == static_cast<std::uint8_t>(wican::MsgType::RxMsg)) {
            auto msg = wican::decode_can_message(body);
            if (!msg.has_value()) {
                return;
            }
            if (rx_queue_.size() >= kMaxQueuedFrames) {
                rx_queue_.pop_front();
            }
            rx_queue_.push_back(RawCanFrame{
                msg->can_id, std::move(msg->data), (msg->rx_status & wican::kRxStatusTxMsg) != 0U});
        } else if (frame.type == static_cast<std::uint8_t>(wican::MsgType::Event) && body.size() >= 8U &&
                   wican::get_u32(body, 0U) == wican::kEventRxLost) {
            capture_line("WiCAN: " + std::to_string(wican::get_u32(body, 4U)) + " received CAN frame(s) lost");
        }
    }

    Done check(const Ack& ack, std::string_view what) {
        if (ack.status == wican::kStatusOk) {
            return ok();
        }
        std::string msg = std::string{what} + ": " + wican::describe_status(ack.status);
        if (ack.status == wican::kErrInvalidChannelId || ack.status == wican::kErrDeviceNotConnected) {
            return lost(std::move(msg));
        }
        return Error::link(std::move(msg));
    }

    std::unique_ptr<ByteStream> stream_;
    const std::atomic<bool>* cancel_ = nullptr;
    wican::FrameParser parser_;
    std::size_t skipped_seen_ = 0U;
    std::deque<RawCanFrame> rx_queue_;
    std::deque<CanFrame> echo_ring_; // Stays empty: the WiCAN marks its own echoes.
    std::optional<std::uint16_t> awaited_seq_;
    std::optional<Ack> ack_;
    std::uint32_t session_version_ = 1U;
    std::uint16_t seq_ = 0U;
    std::uint16_t channel_ = 0U;
    int missed_acks_ = 0;
    bool opened_ = false;
    bool broken_ = false;
};

[[nodiscard]] HostOpenResult open_failed(Error err, LinkHealth health = LinkHealth::OpenFailed) {
    HostOpenResult out;
    const bool aborted = err.kind == ErrorKind::Aborted;
    out.health = aborted ? LinkHealth::Searching : health;
    out.guidance = err.message;
    out.error = aborted ? std::move(err) : Error::device_open(std::move(err.message));
    return out;
}

[[nodiscard]] HostOpenResult open_wican_endpoint(std::string_view id, const std::atomic<bool>* cancel) {
    if (id.starts_with(kWicanUsbPrefix)) {
        const std::string port{id.substr(kWicanUsbPrefix.size())};
        auto stream = open_serial_stream(port);
        if (!stream.ok()) {
            return open_failed(stream.error());
        }
        return open_wican_session(std::move(stream).value(), "WiCAN Pro (USB, " + port + ")", cancel);
    }
    const NetAddress addr = parse_net_address(id.substr(std::min(id.size(), kWicanNetPrefix.size())));
    if (addr.host.empty()) {
        return open_failed(Error::device_open("Not a valid WiCAN address"));
    }
    auto stream = open_tcp_stream(addr.host, addr.port, kConnectTimeoutMs, cancel);
    if (!stream.ok()) {
        Error err = stream.error();
        if (err.kind != ErrorKind::Aborted) {
            err.message += ". Check that the WiCAN is reachable and that J2534 > J2534 settings > Enabled is "
                           "on (over your home network also Expose on LAN)";
        }
        return open_failed(std::move(err));
    }
    return open_wican_session(std::move(stream).value(), "WiCAN Pro (" + addr.host + ")", cancel);
}

// Fixed address of the WiCAN on one of its own networks.
struct KnownNet {
    std::uint32_t address;
    const char* text;
    const char* label;
    bool manual_only;
};

constexpr std::array<KnownNet, 3> kKnownNets = {{
    {0xC0A85201U, "192.168.82.1", "WiCAN Pro (USB network)", false},
    // These subnets are common in homes too, so the user picks them.
    {0xC0A85001U, "192.168.80.1", "WiCAN Pro (Wi-Fi, 192.168.80.1)", true},
    {0xC0A8000AU, "192.168.0.10", "WiCAN Pro (Wi-Fi, 192.168.0.10)", true},
}};

[[nodiscard]] HostProbe probe_wican(const std::string& custom_id) {
    HostProbe out;
    out.guidance = "Connect an interface: OpenPort 2.0, a WiCAN Pro with its J2534 server enabled, "
                   "or pick an installed J2534 driver from the list.";
    for (const std::string& port : list_usb_serial_ports(wican::kUsbVid, wican::kUsbPidCdc)) {
        CableChoice choice;
        choice.id = std::string{kWicanUsbPrefix} + port;
        choice.label = "WiCAN Pro (USB, " + port + ")";
#ifdef __APPLE__
        choice.manual_only = true; // Any USB modem looks alike here.
#endif
        out.choices.push_back(std::move(choice));
    }
    const std::vector<std::uint32_t> local = local_ipv4_addresses();
    for (const KnownNet& net : kKnownNets) {
        // Only looks at this computer's own addresses: connecting would start a session, and
        // that stops the WiCAN's other work.
        const bool on_subnet = std::any_of(local.begin(), local.end(), [&](std::uint32_t addr) {
            return (addr & 0xFFFFFF00U) == (net.address & 0xFFFFFF00U) && addr != net.address;
        });
        if (on_subnet) {
            CableChoice choice;
            choice.id = std::string{kWicanNetPrefix} + net.text;
            choice.label = net.label;
            choice.manual_only = net.manual_only;
            out.choices.push_back(std::move(choice));
        }
    }
    const bool listed = std::any_of(out.choices.begin(), out.choices.end(), [&](const CableChoice& c) {
        return c.id == custom_id;
    });
    if (!custom_id.empty() && !listed) {
        CableChoice choice;
        choice.id = custom_id;
        choice.label = "WiCAN Pro (" + custom_id.substr(kWicanNetPrefix.size()) + ")";
        choice.manual_only = true;
        out.choices.push_back(std::move(choice));
    }
    return out;
}

} // namespace

NetAddress parse_net_address(std::string_view text) {
    NetAddress out;
    const std::size_t colon = text.rfind(':');
    std::string_view host = text;
    if (colon != std::string_view::npos) {
        host = text.substr(0U, colon);
        const std::string_view digits = text.substr(colon + 1U);
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), out.port);
        if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size() || out.port == 0U) {
            return NetAddress{};
        }
    }
    const bool valid = !host.empty() && std::all_of(host.begin(), host.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-';
    });
    if (valid) {
        out.host = std::string{host};
    }
    return out;
}

HostOpenResult open_wican_session(
    std::unique_ptr<ByteStream> stream,
    std::string label,
    const std::atomic<bool>* cancel) {
    auto port = std::make_unique<WicanCanPort>(std::move(stream));
    bool in_use = false;
    const Done started = port->start(cancel, in_use);
    if (!started.ok()) {
        return open_failed(started.error(), in_use ? LinkHealth::Busy : LinkHealth::OpenFailed);
    }
    HostOpenResult out;
    out.health = LinkHealth::Connected;
    out.label = std::move(label);
    out.port = std::move(port);
    return out;
}

LinkHost make_wican_host() {
    const auto custom_id = std::make_shared<std::string>();
    LinkHost host;
    host.probe = [custom_id]() { return probe_wican(*custom_id); };
    host.open_cancellable = [](std::string_view id, const std::atomic<bool>* cancel) {
        return open_wican_endpoint(id, cancel);
    };
    host.on_select = [custom_id](std::string_view id) {
        // The WiCAN's own networks come and go with probing; any other address is remembered.
        const bool known = std::any_of(kKnownNets.begin(), kKnownNets.end(), [&](const KnownNet& net) {
            return id == std::string{kWicanNetPrefix} + net.text;
        });
        if (id.starts_with(kWicanNetPrefix) && !known) {
            *custom_id = std::string{id};
        }
    };
    return host;
}

} // namespace med9::link_private

namespace med9 {

std::string wican_cable_id(std::string_view address) {
    const link_private::NetAddress parsed = link_private::parse_net_address(address);
    return parsed.host.empty() ? std::string{} : std::string{link_private::kWicanNetPrefix} + std::string{address};
}

} // namespace med9
