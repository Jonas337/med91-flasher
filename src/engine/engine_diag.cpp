#include "private/engine_impl.hpp"
#include "private/engine_mapping.hpp"

#include "csv.hpp"
#include "faults.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace med9 {

namespace {

constexpr auto kMeasuringYieldInterval = std::chrono::milliseconds(10);
constexpr auto kMemoryMinSampleTime = std::chrono::milliseconds(2);

} // namespace

void Engine::Impl::handle_start_measuring(const CmdStartMeasuring& cmd) {
    const bool memory = cmd.source == LiveSource::Memory;
    const std::vector<std::uint8_t> poll_groups =
        memory ? std::vector<std::uint8_t>{} : engine_private::derive_poll_groups(cmd);

    // From here on, RAM values are fields of the lists they are read with, just like the values of
    // a measuring block. Only the published rows keep the numbers of the command.
    std::vector<MeasuringItem> items = cmd.items;
    const diag::MemoryTable* table = nullptr;
    diag::MemoryPlan plan;
    std::string plan_error;
    if (memory) {
        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            table = memory_table;
            plan_error = table == nullptr ? state.memory_note : std::string{};
        }
        if (table != nullptr) {
            auto planned = engine_private::plan_memory_items(*table, items);
            if (planned.ok()) {
                plan = std::move(planned).value();
                for (std::size_t i = 0U; i < items.size(); ++i) {
                    items.at(i).group = plan.places.at(i).list;
                    items.at(i).field = plan.places.at(i).field;
                }
            } else {
                plan_error = planned.error().message;
            }
        }
    }
    const auto published = [&](std::vector<MeasuringRow> rows) {
        for (std::size_t i = 0U; memory && i < rows.size(); ++i) {
            rows.at(i).group = cmd.items.at(i).group;
            rows.at(i).field = cmd.items.at(i).field;
        }
        return rows;
    };

    std::vector<MeasuringRow> prev_rows;
    if (!items.empty()) {
        prev_rows.reserve(items.size());
        for (const auto& item : items) {
            MeasuringRow row;
            row.group = item.group;
            row.field = item.field;
            row.name = item.name;
            row.unit = item.unit;
            row.spec = item.spec;
            prev_rows.push_back(std::move(row));
        }
    }

    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity == Activity::PreparingFlash) {
            append_log_locked(LogLevel::Warning, "Cannot start measuring while a calibration write is staged.");
            return;
        }
        if (!plan_error.empty() || (memory ? plan.lists.empty() : poll_groups.empty())) {
            state.activity = Activity::Idle;
            state.csv_recording_active = false;
            state.fast_timing_active = false;
            state.last_flash_verdict = FlashVerdict::None;
            state.last_error = plan_error.empty() ? "Select at least one measurement before starting." : plan_error;
            state.status_text = state.last_error;
            state.gates = engine_private::compute_gates(
                state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
            append_log_locked(LogLevel::Error, state.last_error);
            return;
        }
        state.activity = Activity::Measuring;
        state.last_flash_verdict = FlashVerdict::None;
        state.last_error.clear();
        state.measuring_rows = published(prev_rows);
        state.measuring_samples = 0U;
        state.fast_timing_active = false;
        state.csv_recording_active = false;
        state.csv_rows_written = 0U;
        state.status_text = "Starting live data...";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    const Done ready = ensure_transport_on_worker();
    if (!ready.ok()) {
        set_idle_error(ready.error().message);
        return;
    }

    if (diag_session->channel_generation() == 0U) {
        const Done linked = diag_session->reconnect("measuring");
        if (!linked.ok()) {
            set_idle_error(
                linked.error().message,
                linked.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
            return;
        }
    }

    bool fast_active = false;
    if (cmd.fast_timing) {
        const auto ft = diag_session->enable_fast_timing();
        if (ft.ok()) {
            fast_active = (ft.value() == diag::FastTimingStatus::Engaged);
            append_log(
                LogLevel::Info,
                fast_active ? "Fast Timing (0x83) engaged."
                            : "ECU does not support Fast Timing; using standard timing.");
        } else {
            // Unsupported ECUs return Ok(FastTimingStatus::Unsupported); any error here means
            // link/device/abort failure and must return cleanly to Idle rather than spinning.
            set_idle_error(
                ft.error().message,
                ft.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
            return;
        }
    } else {
        const Done disabled = diag_session->disable_fast_timing();
        if (!disabled.ok()) {
            set_idle_error(
                disabled.error().message,
                disabled.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
            return;
        }
    }

    if (memory) {
        const Done checked = diag_session->check_memory_table(*table);
        if (!checked.ok()) {
            set_idle_error(
                checked.error().message,
                checked.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
            return;
        }
        append_log(
            LogLevel::Info,
            "Reading " + std::to_string(items.size()) + " RAM values with " + std::to_string(plan.lists.size()) +
                (plan.lists.size() == 1U ? " request" : " requests") + " per sample.");
    }

    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.fast_timing_active = fast_active;
        state.status_text = "Streaming live data...";
    }

    // One recording: requested by a command, opened with the first sample after it.
    struct Recording {
        std::string base_path;
        LogFormat format = LogFormat::Original;
        bool numbered = false;
        double start_sec = 0.0;
        std::optional<diag::DiagnosticCsvWriter> writer;
    };
    std::optional<Recording> recording;

    const auto finish_recording = [&]() {
        if (recording.has_value() && recording->writer.has_value()) {
            const std::size_t rows = recording->writer->rows_written();
            const Done finished = recording->writer->finish();
            if (finished.ok()) {
                append_log(LogLevel::Info, "Recording finished: " + std::to_string(rows) + " rows.");
            } else {
                append_log(LogLevel::Warning, "CSV warning: " + finished.error().message);
            }
        }
        recording.reset();
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.csv_recording_active = false;
    };

    const auto begin_recording = [&](const std::string& path, LogFormat format, bool numbered) {
        finish_recording();
        recording.emplace(Recording{path, format, numbered, clock->now_sec(), std::nullopt});
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.csv_rows_written = 0U;
        state.last_error.clear();
    };

    const auto fail_recording = [&](const Error& err) {
        recording.reset();
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.csv_recording_active = false;
        state.last_error = err.message;
        append_log_locked(LogLevel::Error, err.message);
    };

    const auto open_recording = [&](const std::vector<diag::MeasuringGroup>& sample) -> Done {
        std::vector<diag::CsvColumn> cols;
        if (!items.empty()) {
            std::vector<diag::CsvColumn> requested;
            requested.reserve(items.size());
            for (const auto& item : items) {
                requested.push_back(diag::CsvColumn{item.group, item.field, item.name, item.unit});
            }
            cols = diag::resolve_csv_columns(requested, sample);
        } else {
            cols = diag::build_csv_columns(sample, catalog_ptr(), detected_family);
        }
        MED9_TRY(path, engine_private::path_from_utf8(recording->base_path));
        if (recording->numbered) {
            path = diag::next_run_path(path);
        }
        MED9_TRY(writer, diag::DiagnosticCsvWriter::open(
            path, cols,
            recording->format == LogFormat::EcuxPlot ? diag::CsvFormat::EcuxPlot : diag::CsvFormat::Original));
        recording->writer = std::move(writer);
        const std::string file = engine_private::path_to_utf8(path);
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.csv_file = file;
        append_log_locked(LogLevel::Info, "Recording diagnostic CSV: " + file);
        return ok();
    };

    const auto record_sample = [&](const std::vector<diag::MeasuringGroup>& sample) {
        if (!recording.has_value() || sample.empty()) {
            return;
        }
        if (!recording->writer.has_value()) {
            const Done opened = open_recording(sample);
            if (!opened.ok()) {
                fail_recording(opened.error());
                return;
            }
        }
        const double elapsed = std::max(0.0, clock->now_sec() - recording->start_sec);
        const Done written = recording->writer->write_sample(elapsed, sample, catalog_ptr());
        if (!written.ok()) {
            fail_recording(written.error());
        }
    };

    if (!cmd.csv_path.empty()) {
        begin_recording(cmd.csv_path, cmd.csv_format, cmd.csv_numbered);
    }
    engine_private::RecentRange recent;

    bool stop_measuring = false;
    while (!stop_measuring &&
           !stop_requested.load(std::memory_order_acquire) &&
           !abort_requested.load(std::memory_order_acquire)) {
        const auto sample_start = std::chrono::steady_clock::now();
        const auto sample_res =
            memory ? diag_session->read_memory(plan) : diag_session->read_measuring_blocks(poll_groups);
        if (!sample_res.ok()) {
            finish_recording();
            set_idle_error(
                sample_res.error().message,
                sample_res.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
            return;
        }
        const auto& sample = sample_res.value();
        std::vector<MeasuringRow> rows;
        if (!items.empty()) {
            rows = engine_private::build_watched_measuring_rows(items, sample, prev_rows, catalog_ptr());
            prev_rows = rows;
        } else {
            rows = engine_private::build_measuring_rows(sample, catalog_ptr(), detected_family);
        }

        recent.update(sample, clock->now_sec());
        recent.apply(rows);
        record_sample(sample);

        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            state.measuring_rows = published(std::move(rows));
            if (!sample.empty()) {
                ++state.measuring_samples;
            }
            state.fast_timing_active =
                diag_session->fast_timing_enabled() &&
                diag_session->fast_timing_generation().has_value() &&
                *diag_session->fast_timing_generation() == diag_session->channel_generation() &&
                diag_session->channel_generation() > 0U;
            state.csv_recording_active = recording.has_value() && recording->writer.has_value();
            if (state.csv_recording_active) {
                state.csv_rows_written = recording->writer->rows_written();
            }
        }

        if (stop_requested.load(std::memory_order_acquire) ||
            abort_requested.load(std::memory_order_acquire)) {
            break;
        }

        // A RAM sample is one short request, so a pause would cost a good part of the rate. It is
        // only needed when the answers come without any delay.
        const auto pause = !memory ? kMeasuringYieldInterval
            : std::chrono::steady_clock::now() - sample_start < kMemoryMinSampleTime ? kMemoryMinSampleTime
                                                                                     : std::chrono::milliseconds(0);
        std::unique_lock<std::mutex> qlock(queue_mutex);
        queue_cv.wait_for(qlock, pause, [this] {
            return stop_requested.load(std::memory_order_acquire) ||
                   !queue.empty() ||
                   abort_requested.load(std::memory_order_acquire);
        });
        if (stop_requested.load(std::memory_order_acquire) ||
            abort_requested.load(std::memory_order_acquire)) {
            break;
        }
        while (!queue.empty()) {
            if (stop_requested.load(std::memory_order_acquire) ||
                abort_requested.load(std::memory_order_acquire)) {
                break;
            }
            if (std::holds_alternative<CmdStopMeasuring>(queue.front().cmd)) {
                queue.pop_front();
                stop_measuring = true;
                break;
            }
            if (std::holds_alternative<CmdStartRecording>(queue.front().cmd) ||
                std::holds_alternative<CmdStopRecording>(queue.front().cmd)) {
                const Command recording_cmd = std::move(queue.front().cmd);
                queue.pop_front();
                qlock.unlock();
                if (const auto* start = std::get_if<CmdStartRecording>(&recording_cmd)) {
                    begin_recording(start->csv_path, start->format, true);
                } else {
                    finish_recording();
                }
                qlock.lock();
                continue;
            }
            // Any non-stop command posted during measuring is refused so live measuring stays
            // single-flight (if a CmdStopMeasuring was queued behind it, stop cleanly).
            const bool has_stop = std::any_of(
                queue.begin(),
                queue.end(),
                [](const engine_private::QueuedCommand& q) {
                    return std::holds_alternative<CmdStopMeasuring>(q.cmd);
                });
            queue.pop_front();
            qlock.unlock();
            append_log(
                LogLevel::Warning,
                has_stop ? "Ignored command queued before StopMeasuring."
                         : "Stop measuring before starting another operation.");
            qlock.lock();
        }
    }

    finish_recording();

    const bool aborted_exit =
        !stop_measuring &&
        !stop_requested.load(std::memory_order_acquire) &&
        abort_requested.load(std::memory_order_acquire);
    const std::lock_guard<std::mutex> lock(state_mutex);
    state.activity = Activity::Idle;
    state.csv_recording_active = false;
    if (aborted_exit) {
        state.fast_timing_active = false;
        state.last_error = "Measuring aborted.";
        state.status_text = state.last_error;
        append_log_locked(LogLevel::Warning, state.status_text);
    } else {
        state.status_text = "Live data stopped.";
    }
    state.gates = engine_private::compute_gates(
        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
}

void Engine::Impl::handle_read_faults() {
    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity == Activity::PreparingFlash) {
            append_log_locked(LogLevel::Warning, "Cannot read fault codes while a calibration write is staged.");
            return;
        }
        state.activity = Activity::ReadingFaults;
        state.last_flash_verdict = FlashVerdict::None;
        state.last_error.clear();
        state.status_text = "Reading fault codes...";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    const Done ready = ensure_transport_on_worker();
    if (!ready.ok()) {
        set_idle_error(ready.error().message);
        return;
    }

    const auto res = faults::read_faults(*diag_session, catalog_ptr());
    if (!res.ok()) {
        set_idle_error(
            res.error().message,
            res.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
        return;
    }

    auto mapped = engine_private::map_faults(res.value());
    const std::size_t count = mapped.size();
    const std::lock_guard<std::mutex> lock(state_mutex);
    state.activity = Activity::Idle;
    state.fast_timing_active = false;
    state.faults = std::move(mapped);
    state.has_read_faults = true;
    state.faults_reread_ok = true;
    state.freeze_frame = FreezeFrameSnapshot{};
    state.status_text = count == 0U
                            ? "No fault codes stored."
                            : ("Found " + std::to_string(count) +
                               (count == 1U ? " fault code." : " fault codes."));
    state.gates = engine_private::compute_gates(
        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    append_log_locked(LogLevel::Info, state.status_text);
}

void Engine::Impl::handle_read_freeze_frame(const CmdReadFreezeFrame& cmd) {
    std::uint16_t code16 = cmd.dtc_code;
    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity == Activity::PreparingFlash) {
            append_log_locked(LogLevel::Warning, "Cannot read freeze frame while a calibration write is staged.");
            return;
        }
        state.last_flash_verdict = FlashVerdict::None;
        if (code16 == 0U && !state.faults.empty()) {
            code16 = state.faults.front().code;
        }
        if (code16 == 0U) {
            state.last_error = "No fault code selected for freeze frame.";
            state.status_text = state.last_error;
            append_log_locked(LogLevel::Warning, state.last_error);
            return;
        }
        state.activity = Activity::ReadingFreezeFrame;
        state.last_error.clear();
        state.status_text = "Reading freeze frame...";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    const Done ready = ensure_transport_on_worker();
    if (!ready.ok()) {
        set_idle_error(ready.error().message);
        return;
    }

    const auto res = faults::read_freeze_frame(*diag_session, code16);
    if (!res.ok()) {
        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            state.freeze_frame = FreezeFrameSnapshot{};
        }
        set_idle_error(
            res.error().message,
            res.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
        return;
    }

    auto lines = faults::format_freeze_frame_lines(res.value(), catalog_ptr());
    const std::uint16_t echoed_code = res.value().code16;

    const std::lock_guard<std::mutex> lock(state_mutex);
    state.activity = Activity::Idle;
    state.fast_timing_active = false;
    state.freeze_frame.available = true;
    state.freeze_frame.dtc_code = echoed_code != 0U ? echoed_code : code16;
    state.freeze_frame.lines = std::move(lines);
    state.status_text = "Freeze frame loaded.";
    state.gates = engine_private::compute_gates(
        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    append_log_locked(LogLevel::Info, state.status_text);
}

void Engine::Impl::handle_clear_faults() {
    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity == Activity::PreparingFlash) {
            append_log_locked(LogLevel::Warning, "Cannot clear fault codes while a calibration write is staged.");
            return;
        }
        state.activity = Activity::ClearingFaults;
        state.last_flash_verdict = FlashVerdict::None;
        state.last_error.clear();
        state.status_text = "Clearing fault codes...";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    const Done ready = ensure_transport_on_worker();
    if (!ready.ok()) {
        set_idle_error(ready.error().message);
        return;
    }

    const auto res = faults::clear_faults_and_reread(*diag_session, catalog_ptr());
    if (!res.ok()) {
        set_idle_error(
            res.error().message,
            res.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
        return;
    }

    const auto& report = res.value();
    auto remaining = engine_private::map_faults(report.remaining);
    const std::size_t rem_count = remaining.size();

    const std::lock_guard<std::mutex> lock(state_mutex);
    state.activity = Activity::Idle;
    state.fast_timing_active = false;
    state.freeze_frame = FreezeFrameSnapshot{};
    state.faults_reread_ok = report.reread_ok;
    if (report.reread_ok) {
        state.faults = std::move(remaining);
        state.has_read_faults = true;
        state.status_text = rem_count == 0U
                                ? "Fault codes cleared (0 remaining)."
                                : ("Fault codes cleared; " + std::to_string(rem_count) +
                                   (rem_count == 1U ? " code remains." : " codes remain."));
        append_log_locked(LogLevel::Info, state.status_text);
    } else {
        // Never present old codes as clean when the post-clear re-read fails.
        state.faults.clear();
        state.last_error = report.reread_error;
        state.status_text = "Fault codes cleared, but verification re-read failed. Read faults again.";
        append_log_locked(LogLevel::Warning, state.status_text + " (" + report.reread_error + ")");
    }
    state.gates = engine_private::compute_gates(
        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
}

} // namespace med9
