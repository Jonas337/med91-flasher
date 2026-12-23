#include "private/j2534_bridge.hpp"

#include <algorithm>
#include <deque>
#include <optional>
#include <utility>

namespace med9::link_private {
namespace {

// Drivers may search for their device, or ask the user which one to use.
constexpr std::uint32_t kOpenTimeoutMs = 30'000U;
// How much longer than its own timeout a driver call may take before the helper is given up.
constexpr std::uint32_t kCallMarginMs = 5'000U;
constexpr std::uint32_t kCloseTimeoutMs = 3'000U;

enum class Op : std::uint8_t {
    Open = 1,
    Write = 2,
    Read = 3,
    ReadVbatt = 4,
    StartPeriodic = 5,
    StopPeriodic = 6,
    Close = 7,
};

enum class ReplyStatus : std::uint8_t {
    Ok = 0,
    Failed = 1,
};

class Writer {
public:
    explicit Writer(Op op) { u8(static_cast<std::uint8_t>(op)); }
    explicit Writer(ReplyStatus status) { u8(static_cast<std::uint8_t>(status)); }

    Writer& u8(std::uint8_t v) {
        out_.push_back(v);
        return *this;
    }
    Writer& u32(std::uint32_t v) {
        for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
            out_.push_back(static_cast<std::uint8_t>((v >> shift) & 0xFFU));
        }
        return *this;
    }
    Writer& bytes(std::span<const std::uint8_t> data) {
        u32(static_cast<std::uint32_t>(data.size()));
        out_.insert(out_.end(), data.begin(), data.end());
        return *this;
    }
    Writer& text(std::string_view s) {
        const Bytes raw(s.begin(), s.end());
        return bytes(raw);
    }
    [[nodiscard]] Bytes take() { return std::move(out_); }

private:
    Bytes out_;
};

// Reads past the end yield zeros and clear good().
class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> in) : in_(in) {}

    [[nodiscard]] std::uint8_t u8() {
        if (in_.empty()) {
            good_ = false;
            return 0U;
        }
        const std::uint8_t v = in_.front();
        in_ = in_.subspan(1U);
        return v;
    }
    [[nodiscard]] std::uint32_t u32() {
        std::uint32_t v = 0U;
        for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
            v |= static_cast<std::uint32_t>(u8()) << shift;
        }
        return v;
    }
    [[nodiscard]] Bytes bytes() {
        const std::uint32_t n = u32();
        if (n > in_.size()) {
            good_ = false;
            return {};
        }
        const auto part = in_.first(n);
        in_ = in_.subspan(n);
        return Bytes(part.begin(), part.end());
    }
    [[nodiscard]] std::string text() {
        const Bytes raw = bytes();
        return std::string(raw.begin(), raw.end());
    }
    [[nodiscard]] bool good() const noexcept { return good_; }

private:
    std::span<const std::uint8_t> in_;
    bool good_ = true;
};

[[nodiscard]] Bytes encode_error(const Error& err) {
    return Writer{ReplyStatus::Failed}
        .u8(err.kind == ErrorKind::DeviceOpen ? 1U : 0U)
        .text(err.message)
        .take();
}

[[nodiscard]] Error decode_error(Reader& in) {
    const bool gone = in.u8() == 1U;
    std::string msg = in.text();
    return gone ? Error::device_open(std::move(msg)) : Error::link(std::move(msg));
}

[[nodiscard]] Bytes encode_open_failure(const HostOpenResult& res) {
    return Writer{ReplyStatus::Failed}
        .u8(res.health == LinkHealth::Busy ? 1U : 0U)
        .text(res.guidance)
        .text(res.error.message)
        .take();
}

class BridgeCanPort final : public CanPort {
public:
    explicit BridgeCanPort(std::unique_ptr<BridgeChannel> channel) noexcept
        : channel_(std::move(channel)) {}

    ~BridgeCanPort() override { close(); }

    Done write_can(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t timeout_ms) override {
        MED9_TRY(reply, call(Writer{Op::Write}.u32(can_id).u32(timeout_ms).bytes(data).take(), timeout_ms));
        (void)reply;
        return ok();
    }

    Result<std::optional<CanFrame>> read_can(std::uint32_t timeout_ms) override {
        // The helper has already dropped TX echoes.
        MED9_TRY(raw, read(timeout_ms, false));
        if (!raw.has_value()) {
            return std::optional<CanFrame>{std::nullopt};
        }
        return std::optional<CanFrame>{CanFrame{raw->can_id, std::move(raw->data)}};
    }

    Result<std::optional<RawCanFrame>> read_raw(std::uint32_t timeout_ms) override {
        return read(timeout_ms, true);
    }

    Result<std::optional<std::uint32_t>> read_vbatt() override {
        MED9_TRY(reply, call(Writer{Op::ReadVbatt}.take(), 0U));
        Reader in{reply};
        const bool has_value = in.u8() == 1U;
        const std::uint32_t mv = in.u32();
        return has_value ? std::optional<std::uint32_t>{mv} : std::nullopt;
    }

    Result<std::uint32_t> start_periodic(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t interval_ms) override {
        MED9_TRY(reply, call(Writer{Op::StartPeriodic}.u32(can_id).u32(interval_ms).bytes(data).take(), 0U));
        return Reader{reply}.u32();
    }

    void stop_periodic(std::uint32_t msg_id) noexcept override {
        try {
            (void)call(Writer{Op::StopPeriodic}.u32(msg_id).take(), 0U).ok();
        } catch (...) {
        }
    }

    void close() noexcept override {
        if (channel_ == nullptr) {
            return;
        }
        try {
            if (!broken_) {
                (void)channel_->exchange(Writer{Op::Close}.take(), kCloseTimeoutMs, nullptr).ok();
            }
        } catch (...) {
        }
        channel_->close();
        channel_.reset();
    }

private:
    // Returns the reply body after its status byte.
    Result<Bytes> call(const Bytes& request, std::uint32_t timeout_ms) {
        if (channel_ == nullptr || broken_) {
            return Error::device_open("The J2534 device is closed");
        }
        auto reply = channel_->exchange(request, timeout_ms + kCallMarginMs, nullptr);
        if (!reply.ok()) {
            broken_ = true;
            return reply.error();
        }
        Reader in{reply.value()};
        if (in.u8() != static_cast<std::uint8_t>(ReplyStatus::Ok) || !in.good()) {
            return decode_error(in);
        }
        return Bytes(reply.value().begin() + 1, reply.value().end());
    }

    Result<std::optional<RawCanFrame>> read(std::uint32_t timeout_ms, bool raw) {
        MED9_TRY(reply, call(Writer{Op::Read}.u32(timeout_ms).u8(raw ? 1U : 0U).take(), timeout_ms));
        Reader in{reply};
        if (in.u8() == 0U) {
            return std::optional<RawCanFrame>{std::nullopt};
        }
        RawCanFrame frame;
        frame.is_tx_echo = in.u8() == 1U;
        frame.can_id = in.u32();
        frame.data = in.bytes();
        return std::optional<RawCanFrame>{std::move(frame)};
    }

    std::unique_ptr<BridgeChannel> channel_;
    bool broken_ = false;
};

} // namespace

HostOpenResult open_bridged_port(
    std::unique_ptr<BridgeChannel> channel,
    std::string_view dll_path,
    const std::atomic<bool>* cancel) {
    HostOpenResult out;
    out.health = LinkHealth::OpenFailed;
    const auto reply = channel->exchange(Writer{Op::Open}.text(dll_path).take(), kOpenTimeoutMs, cancel);
    if (!reply.ok()) {
        channel->close();
        out.error = reply.error();
        if (out.error.kind == ErrorKind::Aborted) {
            out.health = LinkHealth::Searching;
        } else {
            out.guidance = out.error.message;
        }
        return out;
    }
    Reader in{reply.value()};
    if (in.u8() != static_cast<std::uint8_t>(ReplyStatus::Ok) || !in.good()) {
        const bool busy = in.u8() == 1U;
        out.health = busy ? LinkHealth::Busy : LinkHealth::OpenFailed;
        out.guidance = in.text();
        out.error = Error::device_open(in.text());
        channel->close();
        return out;
    }
    out.health = LinkHealth::Connected;
    out.port = std::make_unique<BridgeCanPort>(std::move(channel));
    return out;
}

Bytes BridgeServer::handle(std::span<const std::uint8_t> request) {
    Reader in{request};
    const Op op{in.u8()};
    if (op == Op::Open) {
        port_.reset();
        HostOpenResult opened = opener_(in.text());
        if (!opened.ok()) {
            return encode_open_failure(opened);
        }
        port_ = std::move(opened.port);
        return Writer{ReplyStatus::Ok}.take();
    }
    if (op == Op::Close) {
        port_.reset();
        return Writer{ReplyStatus::Ok}.take();
    }
    if (port_ == nullptr) {
        return encode_error(Error::device_open("The J2534 device is closed"));
    }
    const std::uint32_t first = (op == Op::ReadVbatt) ? 0U : in.u32();
    switch (op) {
        case Op::Write: {
            const std::uint32_t timeout_ms = in.u32();
            const Bytes data = in.bytes();
            const Done done = in.good() ? port_->write_can(first, data, timeout_ms)
                                        : Done{Error::link("malformed request")};
            return done.ok() ? Writer{ReplyStatus::Ok}.take() : encode_error(done.error());
        }
        case Op::Read: {
            std::optional<RawCanFrame> frame;
            if (in.u8() == 1U) {
                auto res = port_->read_raw(first);
                if (!res.ok()) {
                    return encode_error(res.error());
                }
                frame = std::move(res).value();
            } else {
                auto res = port_->read_can(first);
                if (!res.ok()) {
                    return encode_error(res.error());
                }
                if (auto& got = res.value(); got.has_value()) {
                    frame = RawCanFrame{got->can_id, std::move(got->data), false};
                }
            }
            if (!frame.has_value()) {
                return Writer{ReplyStatus::Ok}.u8(0U).take();
            }
            return Writer{ReplyStatus::Ok}
                .u8(1U)
                .u8(frame->is_tx_echo ? 1U : 0U)
                .u32(frame->can_id)
                .bytes(frame->data)
                .take();
        }
        case Op::ReadVbatt: {
            const auto res = port_->read_vbatt();
            if (!res.ok()) {
                return encode_error(res.error());
            }
            return Writer{ReplyStatus::Ok}
                .u8(res.value().has_value() ? 1U : 0U)
                .u32(res.value().value_or(0U))
                .take();
        }
        case Op::StartPeriodic: {
            const std::uint32_t interval_ms = in.u32();
            const Bytes data = in.bytes();
            const auto res = port_->start_periodic(first, data, interval_ms);
            return res.ok() ? Writer{ReplyStatus::Ok}.u32(res.value()).take() : encode_error(res.error());
        }
        case Op::StopPeriodic:
            port_->stop_periodic(first);
            return Writer{ReplyStatus::Ok}.take();
        case Op::Open:
        case Op::Close:
            break;
    }
    return encode_error(Error::link("unknown request"));
}

} // namespace med9::link_private
