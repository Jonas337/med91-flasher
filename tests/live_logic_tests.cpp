#include "ui/live_logic.hpp"

#include <doctest/doctest.h>

#include <string>
#include <vector>

namespace {

using namespace med9::ui;

med9::MeasuringRow row_at(double lo, double hi) {
    med9::MeasuringRow row;
    row.has_number = true;
    row.recent_min = lo;
    row.recent_max = hi;
    row.value_text = format_number(hi);
    return row;
}

Limit limit(LimitSide side, std::optional<double> y, std::optional<double> o, std::optional<double> r) {
    Limit out;
    out.side = side;
    out.yellow = y;
    out.orange = o;
    out.red = r;
    return out;
}

WatchItem watch(const char* name, Limit l = {}) {
    WatchItem w;
    w.item.group = 1U;
    w.item.field = 1U;
    w.item.name = name;
    w.limit = l;
    return w;
}

} // namespace

TEST_CASE("Limits: rising values go yellow, orange, red at the thresholds") {
    const Limit boost = limit(LimitSide::Above, 2000.0, 2200.0, 2400.0);
    CHECK(evaluate_limit(boost, row_at(900, 1999.9)) == AlertLevel::None);
    CHECK(evaluate_limit(boost, row_at(900, 2000)) == AlertLevel::Yellow);
    CHECK(evaluate_limit(boost, row_at(900, 2200)) == AlertLevel::Orange);
    CHECK(evaluate_limit(boost, row_at(900, 2400)) == AlertLevel::Red); // the peak counts, not the latest value
    CHECK(evaluate_limit(boost, med9::MeasuringRow{}) == AlertLevel::None);
}

TEST_CASE("Limits: falling values, e.g. knock retard, use the lowest value") {
    const Limit knock = limit(LimitSide::Below, -3.0, -6.0, -9.0);
    CHECK(evaluate_limit(knock, row_at(-2.9, 0)) == AlertLevel::None);
    CHECK(evaluate_limit(knock, row_at(-3, 0)) == AlertLevel::Yellow);
    CHECK(evaluate_limit(knock, row_at(-6.5, 0)) == AlertLevel::Orange);
    CHECK(evaluate_limit(knock, row_at(-12, 0)) == AlertLevel::Red);
}

TEST_CASE("Limits: every threshold is optional, and they have to get stricter") {
    const Limit only_red = limit(LimitSide::Above, {}, {}, 5.0);
    CHECK(evaluate_limit(only_red, row_at(0, 4.9)) == AlertLevel::None);
    CHECK(evaluate_limit(only_red, row_at(0, 5.0)) == AlertLevel::Red);
    CHECK_FALSE(Limit{}.is_set());
    CHECK(evaluate_limit(Limit{}, row_at(-1e9, 1e9)) == AlertLevel::None);

    CHECK(check_limit(only_red).empty());
    CHECK(check_limit(limit(LimitSide::Above, 1.0, 2.0, 3.0)).empty());
    CHECK(check_limit(limit(LimitSide::Below, -1.0, {}, -3.0)).empty());
    CHECK(check_limit(limit(LimitSide::Above, 1.0, 1.0, {})).find("higher") != std::string::npos);
    CHECK(check_limit(limit(LimitSide::Below, -3.0, {}, -1.0)).find("lower") != std::string::npos);

    CHECK(format_limit(Limit{}).empty());
    CHECK(format_limit(limit(LimitSide::Above, 2000.0, {}, 2400.0)) == "\xE2\x89\xA5 2000 / \xE2\x80\x93 / 2400");
    CHECK(format_limit(limit(LimitSide::Below, 0.85, 0.8, 0.75)) == "\xE2\x89\xA4 0.85 / 0.8 / 0.75");
}

TEST_CASE("Limits: numbers may be typed with a decimal comma") {
    CHECK(parse_number(" 2,5 ") == 2.5);
    CHECK(parse_number("-9") == -9.0);
    CHECK(parse_number("+3.25") == 3.25);
    for (const char* bad : {"", " ", "abc", "1.2.3", "5 bar", "nan", "inf", "1e999"}) {
        CHECK_FALSE(parse_number(bad).has_value());
    }
}

TEST_CASE("AlertTracker holds red after the value recovers; yellow and orange follow it at once") {
    const std::vector<WatchItem> items = {watch("Knock", limit(LimitSide::Below, -3.0, -6.0, -9.0)), watch("RPM")};
    AlertTracker alerts;
    alerts.update(items, {row_at(-4, -4), row_at(6000, 6000)}, 1'000);
    CHECK(alerts.level(0) == AlertLevel::Yellow);
    CHECK(alerts.level(1) == AlertLevel::None);
    alerts.update(items, {row_at(0, 0), row_at(6000, 6000)}, 1'050);
    CHECK(alerts.worst() == AlertLevel::None);

    alerts.update(items, {row_at(-9.5, 0), row_at(6000, 6000)}, 2'000);
    CHECK(alerts.worst() == AlertLevel::Red);
    alerts.update(items, {row_at(0, 0), row_at(6000, 6000)}, 2'000 + AlertTracker::kRedHoldMs - 1);
    CHECK(alerts.level(0) == AlertLevel::Red);
    alerts.update(items, {row_at(0, 0), row_at(6000, 6000)}, 2'000 + AlertTracker::kRedHoldMs);
    CHECK(alerts.level(0) == AlertLevel::None);
    alerts.clear();
    CHECK(alerts.level(7) == AlertLevel::None);
}

TEST_CASE("Alert banner names the worst measurements in large letters") {
    const std::vector<WatchItem> items = {
        watch("Boost", limit(LimitSide::Above, 2000.0, {}, 2400.0)),
        watch("Knock 1", limit(LimitSide::Below, {}, {}, -9.0)),
    };
    AlertTracker alerts;
    std::vector<med9::MeasuringRow> rows = {row_at(2100, 2100), row_at(-1, -1)};
    CHECK(format_alert_banner(items, rows, alerts, false).text.find("while live data") != std::string::npos);
    CHECK(format_alert_banner(items, rows, alerts, true).text == "All limits OK");
    alerts.update(items, rows, 0);
    CHECK(format_alert_banner(items, rows, alerts, true).text == "WATCH: Boost 2100");
    rows[1] = row_at(-10, -10);
    alerts.update(items, rows, 50);
    const AlertBanner red = format_alert_banner(items, rows, alerts, true);
    CHECK(red.level == AlertLevel::Red);
    CHECK(red.text == "LET OFF: Knock 1 -10");
}

TEST_CASE("Presets follow a measurement to its place on another ECU and report what is missing") {
    Preset preset{"Pull", {watch("Engine Speed (G28)"), watch("Boost", limit(LimitSide::Above, {}, {}, 2400.0)), watch("CDL only")}};
    const std::vector<med9::MeasuringItem> axx = {
        {1U, 1U, "Something else", "", ""}, // sits where the preset had engine speed
        {3U, 2U, "engine speed (g28)", "/min", ""},
        {115U, 4U, "Boost", "mbar", "spec"},
    };
    const ResolvedPreset out = resolve_preset(preset, axx);
    REQUIRE(out.items.size() == 2U);
    CHECK(out.items[0].item.group == 3U);
    CHECK(out.items[0].item.field == 2U);
    CHECK(out.items[1].item.group == 115U);
    CHECK(out.items[1].limit.red == 2400.0);
    CHECK(out.missing == std::vector<std::string>{"CDL only"});

    CHECK(resolve_preset(preset, {}).items.size() == 3U); // no catalog: used as stored
    CHECK(has_engine_speed(preset.items));
    CHECK_FALSE(has_engine_speed({watch("Boost")}));
}
