#pragma once

#include "engine.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Limits and presets of the Live Data window, without Qt.
namespace med9::ui {

enum class AlertLevel {
    None,
    Yellow,
    Orange,
    Red,
};

enum class LimitSide {
    Above,
    Below,
};

// Up to three thresholds, reached by rising to (Above) or falling to (Below) the value.
struct Limit {
    LimitSide side = LimitSide::Above;
    std::optional<double> yellow;
    std::optional<double> orange;
    std::optional<double> red;

    [[nodiscard]] bool is_set() const noexcept { return yellow || orange || red; }
};

[[nodiscard]] bool operator==(const Limit& a, const Limit& b) noexcept;

// Level of the worst value of the last quarter second.
[[nodiscard]] AlertLevel evaluate_limit(const Limit& limit, const MeasuringRow& row) noexcept;

// Problem with the thresholds in plain words, or empty: they have to get stricter in order.
[[nodiscard]] std::string check_limit(const Limit& limit);

// "≥ 1800 / 2000 / 2200", or "" when nothing is set.
[[nodiscard]] std::string format_limit(const Limit& limit);

// Accepts "2.5" and "2,5". nullopt = not a number.
[[nodiscard]] std::optional<double> parse_number(std::string_view text);
[[nodiscard]] std::string format_number(double value);

struct WatchItem {
    MeasuringItem item;
    Limit limit;
};

// Alert levels per watched row. Red stays on for a moment after the value recovers, so that
// it cannot be missed.
class AlertTracker {
public:
    static constexpr std::int64_t kRedHoldMs = 2'000;

    void update(const std::vector<WatchItem>& items, const std::vector<MeasuringRow>& rows, std::int64_t now_ms);
    void clear();

    [[nodiscard]] AlertLevel level(std::size_t row) const noexcept;
    [[nodiscard]] AlertLevel worst() const noexcept;

private:
    struct State {
        AlertLevel level = AlertLevel::None;
        std::optional<std::int64_t> red_until;
    };
    std::vector<State> rows_;
};

struct AlertBanner {
    AlertLevel level = AlertLevel::None;
    std::string text;
};
[[nodiscard]] AlertBanner format_alert_banner(
    const std::vector<WatchItem>& items,
    const std::vector<MeasuringRow>& rows,
    const AlertTracker& alerts,
    bool live);

struct Preset {
    std::string name;
    std::vector<WatchItem> items;
};

struct ResolvedPreset {
    std::vector<WatchItem> items;
    std::vector<std::string> missing; // names this ECU does not have
};

// Finds a preset's measurements in the ECU's catalog. The same measurement can sit in another
// group on another engine, so the name decides, never the stored position alone.
[[nodiscard]] ResolvedPreset resolve_preset(
    const Preset& preset,
    const std::vector<MeasuringItem>& available);

[[nodiscard]] bool ascii_iequals(std::string_view a, std::string_view b) noexcept;

// ECUxPlot cannot use a log without engine speed.
[[nodiscard]] bool has_engine_speed(const std::vector<WatchItem>& items) noexcept;

} // namespace med9::ui
