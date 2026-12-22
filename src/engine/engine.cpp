#include "engine.hpp"

#include "capture.hpp"
#include "driver_repair.hpp"
#include "private/engine_impl.hpp"
#include "private/engine_mapping.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>

namespace med9 {

namespace {

constexpr std::size_t kMaxLogEntries = 200U;
constexpr auto kProdSearchingPollInterval = std::chrono::milliseconds(500);
constexpr auto kProdConnectedPollInterval = std::chrono::milliseconds(1500);
constexpr auto kProdOpenFailedPollInterval = std::chrono::milliseconds(2000);
constexpr auto kTestIdlePollInterval = std::chrono::milliseconds(25);

} // namespace

Engine::Impl::Impl(EngineConfig cfg, TransportFactory tf, ClockFactory cf)
    : config(std::move(cfg)),
      transport_factory(std::move(tf)),
      clock_factory(std::move(cf)),
      use_test_poll_interval(static_cast<bool>(clock_factory)) {
    if (!config.data_dir.empty()) {
        auto dir_path = engine_private::path_from_utf8(config.data_dir);
        if (!dir_path.ok()) {
            append_log_locked(
                LogLevel::Warning,
                "Diagnostic catalog unavailable (" + dir_path.error().message +
                    "); measuring labels and fault descriptions will use defaults.");
        } else {
            auto loaded = diag::DiagCatalog::load(dir_path.value());
            if (loaded.ok()) {
                catalog = std::move(loaded).value();
                // Populate named measurements immediately with the CDL catalog as default until
                // ECU identification resolves the exact family (AXX vs CDL).
                state.available_measurements =
                    engine_private::map_available_measurements(*catalog, diag::EngineFamily::Cdl);
                state.memory_note = engine_private::describe_missing_memory_table(*catalog, false);
                if (!catalog->memory_error().empty()) {
                    append_log_locked(LogLevel::Warning, state.memory_note);
                }
            } else {
                append_log_locked(
                    LogLevel::Warning,
                    "Diagnostic catalog unavailable (" + loaded.error().message +
                        "); measuring labels and fault descriptions will use defaults.");
            }
        }
    }

    state.link.state = CableState::Searching;
    state.link.auto_selected = true;
    state.gates = engine_private::compute_gates(state.activity, state.voltage, false);

    worker = std::thread([this] { worker_loop(); });
}

Engine::Impl::~Impl() {
    {
        const std::lock_guard<std::mutex> qlock(queue_mutex);
        stop_requested.store(true, std::memory_order_seq_cst);
    }
    abort_requested.store(true, std::memory_order_seq_cst);
    abort_pending.store(true, std::memory_order_seq_cst);
    queue_cv.notify_all();
    if (worker.joinable()) {
        worker.join();
    }
}

std::chrono::milliseconds Engine::Impl::current_idle_poll_interval() const {
    if (use_test_poll_interval) {
        return kTestIdlePollInterval;
    }
    const std::lock_guard<std::mutex> lock(state_mutex);
    if (state.link.state == CableState::Connected) {
        return kProdConnectedPollInterval;
    }
    if (state.link.state == CableState::OpenFailed) {
        return kProdOpenFailedPollInterval;
    }
    return kProdSearchingPollInterval;
}

void Engine::Impl::append_log_locked(LogLevel level, std::string_view text) {
    if (log_ring.size() >= kMaxLogEntries) {
        log_ring.pop_front();
    }
    log_ring.push_back(LogEntry{capture_now_sec(), level, std::string(text), ++next_log_seq});
}

void Engine::Impl::append_log(LogLevel level, std::string_view text) {
    const std::lock_guard<std::mutex> lock(state_mutex);
    append_log_locked(level, text);
}

void Engine::Impl::set_idle_error(std::string_view err_text, LogLevel level) {
    const std::lock_guard<std::mutex> lock(state_mutex);
    state.activity = Activity::Idle;
    state.csv_recording_active = false;
    state.fast_timing_active = false;
    state.last_error = std::string(err_text);
    state.status_text = std::string(err_text);
    state.gates = engine_private::compute_gates(
        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    append_log_locked(level, err_text);
}

const diag::DiagCatalog* Engine::Impl::catalog_ptr() const noexcept {
    return catalog.has_value() ? &(*catalog) : nullptr;
}

void Engine::Impl::reset_transport_on_worker() noexcept {
    diag_session.reset();
    link_ptr = nullptr;
    if (transport) {
        transport->set_abort_flag(nullptr);
        transport->close();
        transport.reset();
    }
}

Done Engine::Impl::ensure_transport_on_worker() {
    if (!clock) {
        if (clock_factory) {
            clock = clock_factory();
        }
        if (!clock) {
            clock = std::make_unique<SteadyClock>();
        }
    }
    if (transport) {
        return ok();
    }

    if (transport_factory) {
        transport = transport_factory();
        if (!transport) {
            return Error::device_open("Transport factory returned a null transport.");
        }
        link_ptr = dynamic_cast<Link*>(transport.get());
    } else {
        auto link = std::make_unique<Link>();
        link_ptr = link.get();
        transport = std::move(link);
    }

    if (link_ptr != nullptr && !selected_cable_id.empty()) {
        link_ptr->select_cable(selected_cable_id);
    }
    transport->set_abort_flag(&abort_requested);

    diag::DiagCallbacks diag_cbs;
    diag_cbs.log = [this](std::string_view line) {
        append_log(engine_private::classify_log_level(line), line);
    };
    diag_cbs.abort_flag = &abort_requested;
    diag_session = std::make_unique<diag::DiagSession>(*transport, *clock, std::move(diag_cbs));
    return ok();
}

void Engine::Impl::poll_idle_link() {
    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity != Activity::Idle) {
            return;
        }
    }

    if (!transport) {
        const Done created = ensure_transport_on_worker();
        if (!created.ok()) {
            const std::lock_guard<std::mutex> lock(state_mutex);
            state.voltage = VoltageSnapshot{VoltageStatus::Unavailable, 0U, created.error().message};
            state.gates = engine_private::compute_gates(
                state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
            return;
        }
    }

    if (link_ptr != nullptr) {
        const LinkStatus status = link_ptr->poll();
        const LinkSnapshot snap_link = engine_private::to_link_snapshot(status);
        const VoltageSnapshot snap_v = engine_private::to_voltage_snapshot(status.voltage);
        if (snap_link.state != CableState::Connected && diag_session) {
            diag_session->notify_channel_generation(0U);
        }
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity == Activity::Idle) {
            state.link = snap_link;
            state.voltage = snap_v;
            if (snap_link.state != CableState::Connected) {
                state.fast_timing_active = false;
            }
            if (snap_link.state == CableState::Connected || snap_link.state == CableState::Searching) {
                last_logged_link_issue.clear();
            } else {
                // Keep the lower-level open detail (endpoint label + OS error code) in the log
                // while leaving snap_link.guidance concise for the UI banner.
                const std::string& detail =
                    !snap_v.detail.empty() ? snap_v.detail : snap_link.guidance;
                std::string issue_msg;
                LogLevel level = LogLevel::Error;
                switch (snap_link.state) {
                    case CableState::DriverBlocked:
                        issue_msg = "OpenPort 2.0 driver blocked";
                        break;
                    case CableState::PermissionDenied:
                        issue_msg = "Interface permission denied";
                        break;
                    case CableState::Busy:
                        issue_msg = "Interface in use";
                        level = LogLevel::Warning;
                        break;
                    case CableState::OpenFailed:
                        issue_msg = "Interface open failed";
                        break;
                    case CableState::Searching:
                    case CableState::Connected:
                        break;
                }
                if (!detail.empty()) {
                    issue_msg += ": " + detail;
                }
                if (!issue_msg.empty() && issue_msg != last_logged_link_issue) {
                    last_logged_link_issue = issue_msg;
                    append_log_locked(level, issue_msg);
                }
            }
            state.gates = engine_private::compute_gates(
                state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
        }
        return;
    }

    const VoltageReading reading = transport->read_voltage();
    const VoltageSnapshot snap_v = engine_private::to_voltage_snapshot(reading);
    const std::lock_guard<std::mutex> lock(state_mutex);
    if (state.activity == Activity::Idle) {
        state.link.state = CableState::Connected;
        state.voltage = snap_v;
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }
}

void Engine::Impl::handle_select_cable(const CmdSelectCable& cmd) {
    std::string next_cable_id = cmd.cable_id;
    std::string prev_active_id;
    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity == Activity::PreparingFlash) {
            append_log_locked(LogLevel::Warning, "Cannot change cable while a calibration write is staged.");
            return;
        }
        // Mark cable switch in progress under state_mutex so prepare_cal() cannot race
        // while the adapter handle is being closed outside the lock.
        selecting_cable = true;
        prev_active_id = state.link.active_id;
    }

    selected_cable_id = std::move(next_cable_id);
    last_logged_link_issue.clear();
    if (link_ptr != nullptr) {
        link_ptr->select_cable(selected_cable_id);
        if (diag_session && !selected_cable_id.empty() && prev_active_id != selected_cable_id) {
            diag_session->notify_channel_generation(0U);
        }
    } else {
        reset_transport_on_worker();
    }

    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        selecting_cable = false;
        state.link.auto_selected = selected_cable_id.empty();
        state.link.preferred_id = selected_cable_id;
        if (link_ptr == nullptr) {
            state.link.state = CableState::Searching;
            state.link.active_id = selected_cable_id;
            state.link.active_label.clear();
            state.link.guidance.clear();
            state.fast_timing_active = false;
        } else if (!selected_cable_id.empty() && state.link.active_id != selected_cable_id) {
            state.link.state = CableState::Searching;
            state.link.active_id.clear();
            state.link.active_label.clear();
            state.link.guidance.clear();
            state.fast_timing_active = false;
        } else if (state.link.active_id.empty()) {
            state.link.state = CableState::Searching;
            state.link.guidance.clear();
        }
        state.voltage = VoltageSnapshot{};
        state.last_flash_verdict = FlashVerdict::None;
        state.last_error.clear();
        state.status_text = selected_cable_id.empty() ? "Auto-selecting the interface." : "Interface selected.";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
        append_log_locked(
            LogLevel::Info,
            "Selected interface: " + (selected_cable_id.empty() ? std::string{"Auto"} : selected_cable_id));
    }

    bool queue_empty = false;
    bool stopping = false;
    {
        const std::lock_guard<std::mutex> qlock(queue_mutex);
        queue_empty = queue.empty();
        stopping = stop_requested.load(std::memory_order_acquire);
    }
    if (link_ptr != nullptr && queue_empty && !stopping) {
        poll_idle_link();
    }
}

void Engine::Impl::resolve_aborted_command(const Command& cmd) {
    std::visit(
        [this](const auto& c) {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, CmdCancelFlash>) {
                handle_cancel_flash(c);
            } else if constexpr (std::is_same_v<T, CmdStopMeasuring> ||
                                 std::is_same_v<T, CmdStartRecording> ||
                                 std::is_same_v<T, CmdStopRecording>) {
                // Already idle; safe no-op.
            } else if constexpr (std::is_same_v<T, CmdFlashCal>) {
                const std::lock_guard<std::mutex> lock(state_mutex);
                if (staged_cal.has_value() && staged_cal->ticket_id != c.ticket_id) {
                    append_log_locked(
                        LogLevel::Warning,
                        "Skipped aborted flash request for stale calibration ticket.");
                    return;
                }
                staged_cal.reset();
                if (state.activity == Activity::PreparingFlash) {
                    state.activity = Activity::Idle;
                }
                state.last_flash_verdict = FlashVerdict::Aborted;
                state.last_error = "Calibration write aborted before starting (ECU untouched).";
                state.status_text = state.last_error;
                state.gates = engine_private::compute_gates(
                    state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
                append_log_locked(LogLevel::Warning, state.last_error);
            } else {
                const std::lock_guard<std::mutex> lock(state_mutex);
                if (state.activity == Activity::PreparingFlash) {
                    append_log_locked(LogLevel::Warning, "Queued operation cancelled by abort.");
                    return;
                }
                state.activity = Activity::Idle;
                state.csv_recording_active = false;
                state.last_flash_verdict = FlashVerdict::None;
                state.last_error = "Operation aborted.";
                state.status_text = state.last_error;
                state.gates = engine_private::compute_gates(
                    state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
                append_log_locked(LogLevel::Warning, state.last_error);
            }
        },
        cmd);
}

void Engine::Impl::dispatch_command(Command&& cmd) {
    std::visit(
        [this](auto&& c) {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, CmdSelectCable>) {
                handle_select_cable(c);
            } else if constexpr (std::is_same_v<T, CmdIdentify>) {
                handle_identify();
            } else if constexpr (std::is_same_v<T, CmdConnectSecurity>) {
                handle_connect_security();
            } else if constexpr (std::is_same_v<T, CmdFlashCal>) {
                handle_flash_cal(c);
            } else if constexpr (std::is_same_v<T, CmdCancelFlash>) {
                handle_cancel_flash(c);
            } else if constexpr (std::is_same_v<T, CmdStartMeasuring>) {
                handle_start_measuring(c);
            } else if constexpr (std::is_same_v<T, CmdStopMeasuring> ||
                                 std::is_same_v<T, CmdStopRecording>) {
                // Already idle; safe no-op.
            } else if constexpr (std::is_same_v<T, CmdStartRecording>) {
                append_log(LogLevel::Warning, "Start live data before recording.");
            } else if constexpr (std::is_same_v<T, CmdReadFaults>) {
                handle_read_faults();
            } else if constexpr (std::is_same_v<T, CmdReadFreezeFrame>) {
                handle_read_freeze_frame(c);
            } else if constexpr (std::is_same_v<T, CmdClearFaults>) {
                handle_clear_faults();
            }
        },
        std::move(cmd));
}

void Engine::Impl::worker_loop() {
    while (!stop_requested.load(std::memory_order_acquire)) {
        std::optional<engine_private::QueuedCommand> next;
        bool timed_out = false;
        const auto wait_interval = current_idle_poll_interval();
        {
            std::unique_lock<std::mutex> lock(queue_mutex);
            if (queue.empty() && abort_pending.load(std::memory_order_acquire)) {
                // All commands posted before abort() have completed; return cleanly to Idle.
                abort_requested.store(false, std::memory_order_seq_cst);
                abort_pending.store(false, std::memory_order_seq_cst);
            }
            const bool woken = queue_cv.wait_for(
                lock,
                wait_interval,
                [this] {
                    return stop_requested.load(std::memory_order_acquire) ||
                           !queue.empty() ||
                           abort_pending.load(std::memory_order_acquire);
                });
            if (stop_requested.load(std::memory_order_acquire)) {
                break;
            }
            if (woken && !queue.empty()) {
                next = std::move(queue.front());
                queue.pop_front();
            } else if (queue.empty() && abort_pending.load(std::memory_order_acquire)) {
                abort_requested.store(false, std::memory_order_seq_cst);
                abort_pending.store(false, std::memory_order_seq_cst);
            } else {
                timed_out = true;
            }
        }

        if (next.has_value()) {
            const auto mark_completed = [this]() {
                const std::lock_guard<std::mutex> lock(state_mutex);
                ++state.completed_cmd_seq;
            };
            const bool is_control =
                std::holds_alternative<CmdCancelFlash>(next->cmd) ||
                std::holds_alternative<CmdStopMeasuring>(next->cmd);
            if (!is_control && next->seq <= aborted_up_to_seq.load(std::memory_order_seq_cst)) {
                resolve_aborted_command(next->cmd);
                mark_completed();
                continue;
            }
            if (!is_control) {
                // Clear prior abort state, then re-verify against concurrent abort() / shutdown.
                abort_requested.store(false, std::memory_order_seq_cst);
                abort_pending.store(false, std::memory_order_seq_cst);
                if (stop_requested.load(std::memory_order_seq_cst)) {
                    abort_requested.store(true, std::memory_order_seq_cst);
                    break;
                }
                if (next->seq <= aborted_up_to_seq.load(std::memory_order_seq_cst)) {
                    abort_pending.store(true, std::memory_order_seq_cst);
                    abort_requested.store(true, std::memory_order_seq_cst);
                    resolve_aborted_command(next->cmd);
                    mark_completed();
                    continue;
                }
            }
            dispatch_command(std::move(next->cmd));
            mark_completed();
        } else if (timed_out) {
            poll_idle_link();
        }
    }

    // Release hardware/transport deterministically on the owning ECU worker thread.
    reset_transport_on_worker();
    clock.reset();
}

Engine::Engine(EngineConfig cfg)
    : Engine(std::move(cfg), TransportFactory{}, ClockFactory{}) {}

Engine::Engine(EngineConfig cfg, TransportFactory transport_factory, ClockFactory clock_factory)
    : impl_(std::make_unique<Impl>(
          std::move(cfg),
          std::move(transport_factory),
          std::move(clock_factory))) {}

Engine::~Engine() = default;

ImageCheck Engine::prepare_cal(const std::string& bin_path) {
    ImageCheck out;
    {
        const std::lock_guard<std::mutex> lock(impl_->state_mutex);
        if (impl_->selecting_cable ||
            (impl_->state.activity != Activity::Idle &&
             impl_->state.activity != Activity::PreparingFlash)) {
            out.ok = false;
            out.reject_reason = "Cannot prepare a calibration file while another operation is running.";
            return out;
        }
        if (!engine_private::voltage_allows_write(impl_->state.voltage)) {
            out.ok = false;
            out.reject_reason =
                "Cannot prepare calibration write: OBD power is unavailable or voltage read failed.";
            return out;
        }
    }

    auto file_path = engine_private::path_from_utf8(bin_path);
    if (!file_path.ok()) {
        out.ok = false;
        out.reject_reason = file_path.error().message;
        return out;
    }

    auto raw = engine_private::read_exact_2mb_file(file_path.value());
    if (!raw.ok()) {
        out.ok = false;
        out.reject_reason = raw.error().message;
        return out;
    }

    auto prepared = flash::prepare_cal(raw.value());
    if (!prepared.ok()) {
        out.ok = false;
        out.reject_reason = prepared.error().message;
        return out;
    }

    auto cal = std::move(prepared).value();
    const std::lock_guard<std::mutex> lock(impl_->state_mutex);
    if (impl_->selecting_cable ||
        (impl_->state.activity != Activity::Idle &&
         impl_->state.activity != Activity::PreparingFlash)) {
        out.ok = false;
        out.reject_reason = "Another operation started while checking the calibration file.";
        return out;
    }
    if (!engine_private::voltage_allows_write(impl_->state.voltage)) {
        out.ok = false;
        out.reject_reason =
            "Cannot prepare calibration write: OBD power is unavailable or voltage read failed.";
        return out;
    }

    const std::uint64_t ticket = ++impl_->next_ticket_id;
    out.ok = true;
    out.ticket_id = ticket;
    out.checksums_fixed = cal.checksums_fixed();
    out.advisories = cal.advisories();

    impl_->staged_cal.emplace(engine_private::StagedCal{ticket, std::move(cal)});
    impl_->state.activity = Activity::PreparingFlash;
    impl_->state.last_flash_verdict = FlashVerdict::None;
    impl_->state.last_error.clear();
    impl_->state.status_text = "Calibration verified. Confirm to begin write.";
    impl_->state.gates = engine_private::compute_gates(
        impl_->state.activity, impl_->state.voltage, impl_->abort_pending.load(std::memory_order_acquire));

    impl_->append_log_locked(
        LogLevel::Info,
        "Prepared calibration image (checksums auto-fixed: " + std::to_string(out.checksums_fixed) + ").");
    for (const auto& adv : out.advisories) {
        impl_->append_log_locked(LogLevel::Warning, adv);
    }

    return out;
}

void Engine::post(Command cmd) {
    {
        const std::lock_guard<std::mutex> qlock(impl_->queue_mutex);
        const std::uint64_t seq = impl_->next_cmd_seq.fetch_add(1U, std::memory_order_seq_cst) + 1U;
        impl_->queue.push_back(engine_private::QueuedCommand{seq, std::move(cmd)});
    }
    impl_->queue_cv.notify_one();
}

void Engine::abort() noexcept {
    const std::uint64_t up_to = impl_->next_cmd_seq.load(std::memory_order_seq_cst);
    std::uint64_t prev = impl_->aborted_up_to_seq.load(std::memory_order_seq_cst);
    while (prev < up_to && !impl_->aborted_up_to_seq.compare_exchange_weak(
                               prev, up_to, std::memory_order_seq_cst, std::memory_order_seq_cst)) {
    }
    impl_->abort_pending.store(true, std::memory_order_seq_cst);
    impl_->abort_requested.store(true, std::memory_order_seq_cst);
    impl_->queue_cv.notify_all();
}

std::size_t Engine::count_memory_requests(const std::vector<MeasuringItem>& items) const {
    const std::lock_guard<std::mutex> lock(impl_->state_mutex);
    if (impl_->memory_table == nullptr) {
        return 0U;
    }
    const auto plan = engine_private::plan_memory_items(*impl_->memory_table, items);
    return plan.ok() ? plan.value().lists.size() : 0U;
}

Snapshot Engine::snapshot() const {
    const std::lock_guard<std::mutex> lock(impl_->state_mutex);
    Snapshot snap = impl_->state;
    snap.abort_pending = impl_->abort_pending.load(std::memory_order_acquire);
    snap.gates = engine_private::compute_gates(snap.activity, snap.voltage, snap.abort_pending);
    snap.log.assign(impl_->log_ring.begin(), impl_->log_ring.end());
    return snap;
}

namespace {

[[nodiscard]] DriverRepairLaunch map_driver_repair_status(
    driver_repair::LaunchStatus status) noexcept {
    switch (status) {
        case driver_repair::LaunchStatus::Started:
            return DriverRepairLaunch::Started;
        case driver_repair::LaunchStatus::AlreadyRunning:
            return DriverRepairLaunch::AlreadyRunning;
        case driver_repair::LaunchStatus::MissingInstaller:
            return DriverRepairLaunch::MissingInstaller;
        case driver_repair::LaunchStatus::UserCancelled:
            return DriverRepairLaunch::UserCancelled;
        case driver_repair::LaunchStatus::Failed:
            return DriverRepairLaunch::Failed;
        case driver_repair::LaunchStatus::UnsupportedPlatform:
            return DriverRepairLaunch::UnsupportedPlatform;
    }
    return DriverRepairLaunch::Failed;
}

} // namespace

std::string wican_cable_id_for(const std::string& address) {
    return wican_cable_id(address);
}

std::string resolve_driver_installer_path(const std::string& app_dir) {
    return driver_repair::resolve_installer_path(app_dir);
}

DriverRepairResult launch_driver_installer(const std::string& app_dir) {
    driver_repair::LaunchResult raw = driver_repair::launch_installer(app_dir);
    DriverRepairResult out;
    out.status = map_driver_repair_status(raw.status);
    out.installer_path = std::move(raw.installer_path);
    out.detail = std::move(raw.detail);
    return out;
}

bool is_driver_installer_running() noexcept {
    return driver_repair::is_installer_running();
}

} // namespace med9
