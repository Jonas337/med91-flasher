#include "live_logic.hpp"

#include "ui_format.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <system_error>

namespace med9::ui {
namespace {

constexpr const char* kDash = "\xE2\x80\x93";

// `sign` turns a lower bound into an upper one: stricter is then always the larger number.
constexpr double kUpper = 1.0;
constexpr double kLower = -1.0;

[[nodiscard]] AlertLevel evaluate_bound(const Bound& bound, double value, double sign) noexcept {
    const auto reached = [&](const std::optional<double>& threshold) {
        return threshold.has_value() && sign * value >= sign * *threshold;
    };
    if (reached(bound.red)) {
        return AlertLevel::Red;
    }
    if (reached(bound.orange)) {
        return AlertLevel::Orange;
    }
    return reached(bound.yellow) ? AlertLevel::Yellow : AlertLevel::None;
}

[[nodiscard]] bool gets_stricter(const Bound& bound, double sign) noexcept {
    std::optional<double> previous;
    for (const auto& threshold : {bound.yellow, bound.orange, bound.red}) {
        if (!threshold.has_value()) {
            continue;
        }
        if (previous.has_value() && sign * *threshold <= sign * *previous) {
            return false;
        }
        previous = threshold;
    }
    return true;
}

// The threshold reached first.
[[nodiscard]] std::optional<double> first_threshold(const Bound& bound) noexcept {
    return bound.yellow ? bound.yellow : (bound.orange ? bound.orange : bound.red);
}

[[nodiscard]] std::string format_bound(const char* sign, const Bound& bound) {
    const auto part = [](const std::optional<double>& v) { return v.has_value() ? format_number(*v) : kDash; };
    return std::string{sign} + " " + part(bound.yellow) + " / " + part(bound.orange) + " / " + part(bound.red);
}

} // namespace

bool operator==(const Bound& a, const Bound& b) noexcept {
    return a.yellow == b.yellow && a.orange == b.orange && a.red == b.red;
}

bool operator==(const Limit& a, const Limit& b) noexcept {
    return a.lower == b.lower && a.upper == b.upper;
}

AlertLevel evaluate_limit(const Limit& limit, const MeasuringRow& row) noexcept {
    if (!row.has_number) {
        return AlertLevel::None;
    }
    return std::max(
        evaluate_bound(limit.lower, row.recent_min, kLower),
        evaluate_bound(limit.upper, row.recent_max, kUpper));
}

std::string check_limit(const Limit& limit) {
    if (!gets_stricter(limit.lower, kLower)) {
        return "Too low: each next limit has to be lower, yellow, then orange, then red.";
    }
    if (!gets_stricter(limit.upper, kUpper)) {
        return "Too high: each next limit has to be higher, yellow, then orange, then red.";
    }
    const auto low = first_threshold(limit.lower);
    const auto high = first_threshold(limit.upper);
    if (low.has_value() && high.has_value() && *low >= *high) {
        return "The \"too low\" limits have to be below the \"too high\" limits.";
    }
    return {};
}

std::string format_number(double value) {
    std::array<char, 40> buf{};
    (void)std::snprintf(buf.data(), buf.size(), "%.6g", value);
    return std::string{buf.data()};
}

std::string format_limit(const Limit& limit) {
    std::string out;
    if (limit.lower.is_set()) {
        out = format_bound("\xE2\x89\xA4", limit.lower);
    }
    if (limit.upper.is_set()) {
        out += (out.empty() ? "" : "   ") + format_bound("\xE2\x89\xA5", limit.upper);
    }
    return out;
}

std::optional<double> parse_number(std::string_view text) {
    std::string s{text};
    std::replace(s.begin(), s.end(), ',', '.');
    const std::size_t first = s.find_first_not_of(" \t+");
    const std::size_t last = s.find_last_not_of(" \t");
    if (first == std::string::npos || last < first) {
        return std::nullopt;
    }
    s = s.substr(first, last - first + 1U);
    double value = 0.0;
    const auto parsed = std::from_chars(s.data(), s.data() + s.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != s.data() + s.size() || !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

void AlertTracker::update(
    const std::vector<WatchItem>& items,
    const std::vector<MeasuringRow>& rows,
    std::int64_t now_ms) {
    rows_.resize(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        State& state = rows_[i];
        state.level = i < rows.size() ? evaluate_limit(items[i].limit, rows[i]) : AlertLevel::None;
        if (!items[i].limit.has_red()) {
            state.red_until.reset();
        } else if (state.level == AlertLevel::Red) {
            state.red_until = now_ms + kRedHoldMs;
        } else if (state.red_until.has_value() && now_ms < *state.red_until) {
            state.level = AlertLevel::Red;
        }
    }
}

void AlertTracker::clear() {
    rows_.clear();
}

AlertLevel AlertTracker::level(std::size_t row) const noexcept {
    return row < rows_.size() ? rows_[row].level : AlertLevel::None;
}

AlertLevel AlertTracker::worst() const noexcept {
    AlertLevel out = AlertLevel::None;
    for (const State& s : rows_) {
        out = std::max(out, s.level);
    }
    return out;
}

AlertBanner format_alert_banner(
    const std::vector<WatchItem>& items,
    const std::vector<MeasuringRow>& rows,
    const AlertTracker& alerts,
    bool live) {
    AlertBanner out;
    if (!live) {
        out.text = "Limits are watched while live data is running";
        return out;
    }
    out.level = alerts.worst();
    // One measurement and a count, so that the first words stay readable however many alarm.
    std::string values;
    std::size_t more = 0;
    for (std::size_t i = 0; i < items.size() && i < rows.size(); ++i) {
        if (out.level == AlertLevel::None || alerts.level(i) != out.level) {
            continue;
        }
        if (values.empty()) {
            values = items[i].item.name + " " + format_measuring_value(rows[i].value_text, rows[i].unit);
        } else {
            ++more;
        }
    }
    if (more > 0) {
        values += "  (+" + std::to_string(more) + " more)";
    }
    switch (out.level) {
    case AlertLevel::None:
        out.text = "All limits OK";
        break;
    case AlertLevel::Yellow:
        out.text = "WATCH: " + values;
        break;
    case AlertLevel::Orange:
        out.text = "WARNING: " + values;
        break;
    case AlertLevel::Red:
        out.text = "LET OFF: " + values;
        break;
    }
    return out;
}

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    const auto lower = [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; };
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [&](char x, char y) { return lower(x) == lower(y); });
}

ResolvedPreset resolve_preset(const Preset& preset, const std::vector<MeasuringItem>& available) {
    ResolvedPreset out;
    for (const WatchItem& wanted : preset.items) {
        const auto found = std::find_if(available.begin(), available.end(), [&](const MeasuringItem& cand) {
            return ascii_iequals(cand.name, wanted.item.name);
        });
        if (found != available.end()) {
            out.items.push_back(WatchItem{*found, wanted.limit});
        } else if (available.empty()) {
            out.items.push_back(wanted); // No catalog to check against.
        } else {
            out.missing.push_back(wanted.item.name);
        }
    }
    return out;
}

std::vector<int> measuring_blocks(const std::vector<WatchItem>& items) {
    std::vector<int> out;
    out.reserve(items.size());
    for (const WatchItem& w : items) {
        out.push_back(w.item.group);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool has_engine_speed(const std::vector<WatchItem>& items) noexcept {
    return std::any_of(items.begin(), items.end(), [](const WatchItem& w) {
        return w.item.name == "Engine Speed (G28)";
    });
}

} // namespace med9::ui
