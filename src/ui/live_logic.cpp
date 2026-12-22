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

// Written so that "stricter" is always the larger number, for both sides.
[[nodiscard]] double strictness(LimitSide side, double value) noexcept {
    return side == LimitSide::Above ? value : -value;
}

} // namespace

bool operator==(const Limit& a, const Limit& b) noexcept {
    return a.side == b.side && a.yellow == b.yellow && a.orange == b.orange && a.red == b.red;
}

AlertLevel evaluate_limit(const Limit& limit, const MeasuringRow& row) noexcept {
    if (!row.has_number) {
        return AlertLevel::None;
    }
    const double value = strictness(limit.side, limit.side == LimitSide::Above ? row.recent_max : row.recent_min);
    const auto reached = [&](const std::optional<double>& threshold) {
        return threshold.has_value() && value >= strictness(limit.side, *threshold);
    };
    if (reached(limit.red)) {
        return AlertLevel::Red;
    }
    if (reached(limit.orange)) {
        return AlertLevel::Orange;
    }
    return reached(limit.yellow) ? AlertLevel::Yellow : AlertLevel::None;
}

std::string check_limit(const Limit& limit) {
    std::optional<double> previous;
    for (const auto& threshold : {limit.yellow, limit.orange, limit.red}) {
        if (!threshold.has_value()) {
            continue;
        }
        const double strict = strictness(limit.side, *threshold);
        if (previous.has_value() && strict <= *previous) {
            return limit.side == LimitSide::Above ? "Each next limit has to be higher: yellow, then orange, then red."
                                                  : "Each next limit has to be lower: yellow, then orange, then red.";
        }
        previous = strict;
    }
    return {};
}

std::string format_number(double value) {
    std::array<char, 40> buf{};
    (void)std::snprintf(buf.data(), buf.size(), "%.6g", value);
    return std::string{buf.data()};
}

std::string format_limit(const Limit& limit) {
    if (!limit.is_set()) {
        return {};
    }
    const auto part = [](const std::optional<double>& v) {
        return v.has_value() ? format_number(*v) : std::string{"\xE2\x80\x93"};
    };
    return (limit.side == LimitSide::Above ? "\xE2\x89\xA5 " : "\xE2\x89\xA4 ") + part(limit.yellow) + " / " +
           part(limit.orange) + " / " + part(limit.red);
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
        if (!items[i].limit.red.has_value()) {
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
    std::string values;
    for (std::size_t i = 0; i < items.size() && i < rows.size(); ++i) {
        if (out.level != AlertLevel::None && alerts.level(i) == out.level) {
            values += (values.empty() ? "" : "   ") + items[i].item.name + " " +
                      format_measuring_value(rows[i].value_text, rows[i].unit);
        }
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

bool has_engine_speed(const std::vector<WatchItem>& items) noexcept {
    return std::any_of(items.begin(), items.end(), [](const WatchItem& w) {
        return w.item.name == "Engine Speed (G28)";
    });
}

} // namespace med9::ui
