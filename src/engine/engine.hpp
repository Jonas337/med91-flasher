#pragma once

// C++17-clean Engine facade: the only project header included by src/ui/.
// Verified under /std:c++17 by the engine_hpp_cxx17 target.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace med9 {

class Transport;
class Clock;

using TransportFactory = std::function<std::unique_ptr<Transport>()>;
using ClockFactory = std::function<std::unique_ptr<Clock>()>;

struct EngineConfig {
    std::string data_dir;
};

enum class Activity {
    Idle,
    Identifying,
    ConnectingSecurity,
    PreparingFlash,
    Writing,
    Measuring,
    ReadingFaults,
    ReadingFreezeFrame,
    ClearingFaults,
};

struct UiGates {
    bool can_identify = false;
    bool can_write = false;
    bool can_measure = false;
    bool can_faults = false;
    bool can_abort = false;
    bool can_change_cable = false;
};

enum class CableState {
    Searching,
    Connected,
    DriverBlocked,
    PermissionDenied,
    Busy,
    OpenFailed,
};

struct CableOption {
    std::string id;
    std::string label;
    bool ready = true;
    // Only used when the user picks it (J2534 drivers, WiCAN over Wi-Fi or a custom address).
    bool manual_only = false;
};

struct LinkSnapshot {
    CableState state = CableState::Searching;
    std::string active_id;
    std::string active_label;
    std::string guidance;
    std::vector<CableOption> choices;
    bool auto_selected = true;
    std::string preferred_id;
};

enum class VoltageStatus {
    Millivolts,
    Unavailable,
    ReadFailed,
};

struct VoltageSnapshot {
    VoltageStatus status = VoltageStatus::Unavailable;
    std::uint32_t millivolts = 0;
    std::string detail;
};

struct EcuIdentity {
    std::string bosch_hw;
    std::string bosch_sw;
    std::string vw_sw;
    std::string part_number;
    std::string system_name;
    std::string flash_counter;
};

struct ImageCheck {
    bool ok = false;
    std::uint64_t ticket_id = 0;
    std::size_t checksums_fixed = 0;
    std::vector<std::string> advisories;
    std::string reject_reason;
};

enum class FlashVerdict {
    None,
    Confirmed,
    ChecksumUnconfirmed,
    FinalizeUnconfirmed,
    Failed,
    Aborted,
};

// Where live values come from.
enum class LiveSource {
    MeasuringBlocks,
    Memory, // The ECU's RAM, for ECU software whose addresses are known.
};

struct MeasuringItem {
    std::uint8_t group = 0; // 0 = a RAM value; its name identifies it
    std::uint8_t field = 0; // 1..4 (RAM: number in the list)
    std::string name;
    std::string unit;
    std::string spec;
};

struct MeasuringRow {
    std::uint8_t group = 0;
    std::uint8_t field = 0;
    std::string name;
    std::string value_text;
    std::string unit;
    std::string spec;
    // Lowest and highest value of the last quarter second, so that a spike lasting one sample
    // is still seen by a UI that polls slower than the ECU answers. Set when has_number.
    bool has_number = false;
    double recent_min = 0.0;
    double recent_max = 0.0;
};

struct FaultEntry {
    std::uint16_t code = 0;
    std::uint8_t status = 0;
    std::string sae_code;
    std::string vag_code;
    std::string status_bits;
    std::string description;
};

struct FreezeFrameSnapshot {
    bool available = false;
    std::uint16_t dtc_code = 0;
    std::vector<std::string> lines;
};

enum class LogLevel {
    Info,
    Warning,
    Error,
};

struct LogEntry {
    double timestamp_sec = 0.0;
    LogLevel level = LogLevel::Info;
    std::string text;
    std::uint64_t seq = 0;
};

struct CmdSelectCable {
    std::string cable_id;
};

struct CmdIdentify {};

struct CmdConnectSecurity {};

struct CmdFlashCal {
    std::uint64_t ticket_id = 0;
    std::string confirm_token;
};

struct CmdCancelFlash {
    std::uint64_t ticket_id = 0;
};

enum class LogFormat {
    Original,
    EcuxPlot,
};

struct CmdStartMeasuring {
    std::vector<std::uint8_t> groups;
    bool fast_timing = false;
    std::string csv_path; // Record from the first sample on; empty = live data only.
    std::vector<MeasuringItem> items;
    LiveSource source = LiveSource::MeasuringBlocks; // Memory needs items, not groups.
    LogFormat csv_format = LogFormat::Original;
    // Record into the next free file of the series csv_path, _2, _3, ... instead of
    // overwriting csv_path.
    bool csv_numbered = false;
};

struct CmdStopMeasuring {};

// Starts a new recording while live data keeps running, always into the next free file of the
// series ("log.csv", "log_2.csv", ...). Snapshot::csv_file tells which one it became.
struct CmdStartRecording {
    std::string csv_path;
    LogFormat format = LogFormat::Original;
};

// Ends the recording; live data keeps running.
struct CmdStopRecording {};

struct CmdReadFaults {};

struct CmdReadFreezeFrame {
    std::uint16_t dtc_code = 0;
};

struct CmdClearFaults {};

using Command = std::variant<
    CmdSelectCable,
    CmdIdentify,
    CmdConnectSecurity,
    CmdFlashCal,
    CmdCancelFlash,
    CmdStartMeasuring,
    CmdStopMeasuring,
    CmdStartRecording,
    CmdStopRecording,
    CmdReadFaults,
    CmdReadFreezeFrame,
    CmdClearFaults>;

struct Snapshot {
    Activity activity = Activity::Idle;
    UiGates gates;
    LinkSnapshot link;
    VoltageSnapshot voltage;
    bool has_identity = false;
    EcuIdentity identity;
    std::string engine_family;
    double progress = 0.0;
    std::string status_text;
    FlashVerdict last_flash_verdict = FlashVerdict::None;
    std::string last_error;
    std::vector<MeasuringItem> available_measurements;
    std::vector<MeasuringItem> available_memory; // RAM values; spec holds the ECU's own name.
    std::string memory_note; // Why available_memory is empty.
    std::vector<MeasuringRow> measuring_rows;
    std::uint64_t measuring_samples = 0;
    bool fast_timing_active = false;
    bool csv_recording_active = false;
    std::size_t csv_rows_written = 0;
    std::string csv_file; // Path of the current or latest recording.
    std::vector<FaultEntry> faults;
    bool has_read_faults = false;
    bool faults_reread_ok = true;
    FreezeFrameSnapshot freeze_frame;
    bool abort_pending = false;
    std::uint64_t completed_cmd_seq = 0;
    std::vector<LogEntry> log;
};

// Cable ID to pass to CmdSelectCable for a WiCAN Pro at "host" or "host:port"; empty when that
// is not a usable address.
[[nodiscard]] std::string wican_cable_id_for(const std::string& address);

enum class DriverRepairLaunch {
    Started,
    AlreadyRunning,
    MissingInstaller,
    UserCancelled,
    Failed,
    UnsupportedPlatform,
};

struct DriverRepairResult {
    DriverRepairLaunch status = DriverRepairLaunch::Failed;
    std::string installer_path;
    std::string detail;
};

// Resolves <app_dir>/drivers/openport-winusb-setup.exe as a normalized UTF-8 path.
[[nodiscard]] std::string resolve_driver_installer_path(const std::string& app_dir);

// Checks that <app_dir>/drivers/openport-winusb-setup.exe exists, guards against
// duplicate launches, and launches it elevated on Windows (UAC "runas").
[[nodiscard]] DriverRepairResult launch_driver_installer(const std::string& app_dir);

// Returns true while a previously launched driver installer process is still running.
[[nodiscard]] bool is_driver_installer_running() noexcept;

class Engine {
public:
    explicit Engine(EngineConfig cfg);
    Engine(EngineConfig cfg, TransportFactory transport_factory, ClockFactory clock_factory);
    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    Engine(Engine&&) = delete;
    Engine& operator=(Engine&&) = delete;

    // Offline pre-check: validates and stages a 2 MB MED9.1 binary behind ticket_id.
    [[nodiscard]] ImageCheck prepare_cal(const std::string& bin_path);

    // Non-blocking command dispatch to the ECU worker thread.
    void post(Command cmd);

    // Lock-free abort request; never waits behind queued work.
    void abort() noexcept;

    // Requests that one sample of these RAM values takes.
    [[nodiscard]] std::size_t count_memory_requests(const std::vector<MeasuringItem>& items) const;

    // Thread-safe copy of current UI-facing state and derived UiGates.
    [[nodiscard]] Snapshot snapshot() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace med9
