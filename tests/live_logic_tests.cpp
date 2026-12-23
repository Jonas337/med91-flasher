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

using Step = std::optional<double>;

Limit above(Step y, Step o, Step r) { return Limit{{}, {y, o, r}}; }
Limit below(Step y, Step o, Step r) { return Limit{{y, o, r}, {}}; }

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
    const Limit boost = above(2000.0, 2200.0, 2400.0);
    CHECK(evaluate_limit(boost, row_at(900, 1999.9)) == AlertLevel::None);
    CHECK(evaluate_limit(boost, row_at(900, 2000)) == AlertLevel::Yellow);
    CHECK(evaluate_limit(boost, row_at(900, 2200)) == AlertLevel::Orange);
    CHECK(evaluate_limit(boost, row_at(900, 2400)) == AlertLevel::Red); // the peak counts, not the latest value
    CHECK(evaluate_limit(boost, med9::MeasuringRow{}) == AlertLevel::None);
}

TEST_CASE("Limits: falling values, e.g. knock retard, use the lowest value") {
    const Limit knock = below(-3.0, -6.0, -9.0);
    CHECK(evaluate_limit(knock, row_at(-2.9, 0)) == AlertLevel::None);
    CHECK(evaluate_limit(knock, row_at(-3, 0)) == AlertLevel::Yellow);
    CHECK(evaluate_limit(knock, row_at(-6.5, 0)) == AlertLevel::Orange);
    CHECK(evaluate_limit(knock, row_at(-12, 0)) == AlertLevel::Red);
}

TEST_CASE("Limits: a lower and an upper bound watch the value at the same time") {
    const Limit lambda{{0.85, 0.80, 0.75}, {1.00, 1.05, 1.10}};
    CHECK(evaluate_limit(lambda, row_at(0.90, 0.95)) == AlertLevel::None);
    CHECK(evaluate_limit(lambda, row_at(0.84, 0.90)) == AlertLevel::Yellow);
    CHECK(evaluate_limit(lambda, row_at(0.90, 1.06)) == AlertLevel::Orange);
    CHECK(evaluate_limit(lambda, row_at(0.70, 0.90)) == AlertLevel::Red);
    CHECK(evaluate_limit(lambda, row_at(0.90, 1.10)) == AlertLevel::Red);
    // Both sides reached within the window: the worse one counts.
    CHECK(evaluate_limit(lambda, row_at(0.84, 1.20)) == AlertLevel::Red);
    CHECK(evaluate_limit(lambda, row_at(0.74, 1.01)) == AlertLevel::Red);

    CHECK(check_limit(lambda).empty());
    CHECK(format_limit(lambda) == "\xE2\x89\xA4 0.85 / 0.8 / 0.75   \xE2\x89\xA5 1 / 1.05 / 1.1");
    CHECK(lambda.has_red());
    // Overlapping bounds would alarm at every value.
    CHECK(check_limit(Limit{{1.2, {}, {}}, {1.0, {}, {}}}).find("below") != std::string::npos);
    CHECK(check_limit(Limit{{{}, {}, 1.0}, {{}, {}, 1.0}}).find("below") != std::string::npos);
    CHECK(check_limit(Limit{{0.8, 0.9, {}}, {1.0, {}, {}}}).find("Too low") != std::string::npos);

    AlertTracker alerts; // red is held for the lower side too
    alerts.update({watch("Lambda", lambda)}, {row_at(0.74, 0.9)}, 0);
    alerts.update({watch("Lambda", lambda)}, {row_at(0.9, 0.9)}, 1'000);
    CHECK(alerts.worst() == AlertLevel::Red);
}

TEST_CASE("Measuring blocks are counted once, however many of their values are watched") {
    std::vector<WatchItem> items = {watch("a"), watch("b"), watch("c"), watch("d")};
    items[0].item.group = 115U;
    items[1].item.group = 3U;
    items[2].item.group = 115U;
    items[2].item.field = 4U;
    items[3].item.group = 20U;
    CHECK(measuring_blocks(items) == std::vector<int>{3, 20, 115});
    CHECK(measuring_blocks({}).empty());
}

TEST_CASE("Limits: every threshold is optional, and they have to get stricter") {
    const Limit only_red = above({}, {}, 5.0);
    CHECK(evaluate_limit(only_red, row_at(0, 4.9)) == AlertLevel::None);
    CHECK(evaluate_limit(only_red, row_at(0, 5.0)) == AlertLevel::Red);
    CHECK_FALSE(Limit{}.is_set());
    CHECK(evaluate_limit(Limit{}, row_at(-1e9, 1e9)) == AlertLevel::None);

    CHECK(check_limit(only_red).empty());
    CHECK(check_limit(above(1.0, 2.0, 3.0)).empty());
    CHECK(check_limit(below(-1.0, {}, -3.0)).empty());
    CHECK(check_limit(above(1.0, 1.0, {})).find("higher") != std::string::npos);
    CHECK(check_limit(below(-3.0, {}, -1.0)).find("lower") != std::string::npos);

    CHECK(format_limit(Limit{}).empty());
    CHECK(format_limit(above(2000.0, {}, 2400.0)) == "\xE2\x89\xA5 2000 / \xE2\x80\x93 / 2400");
    CHECK(format_limit(below(0.85, 0.8, 0.75)) == "\xE2\x89\xA4 0.85 / 0.8 / 0.75");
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
    const std::vector<WatchItem> items = {watch("Knock", below(-3.0, -6.0, -9.0)), watch("RPM")};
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
        watch("Boost", above(2000.0, {}, 2400.0)),
        watch("Knock 1", below({}, {}, -9.0)),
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
    rows[0] = row_at(2500, 2500);
    alerts.update(items, rows, 100);
    CHECK(format_alert_banner(items, rows, alerts, true).text == "LET OFF: Boost 2500  (+1 more)");
}

TEST_CASE("Presets follow a measurement to its place on another ECU and report what is missing") {
    Preset preset{"Pull", {watch("Engine Speed (G28)"), watch("Boost", above({}, {}, 2400.0)), watch("CDL only")}};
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
    CHECK(out.items[1].limit.upper.red == 2400.0);
    CHECK(out.missing == std::vector<std::string>{"CDL only"});

    CHECK(resolve_preset(preset, {}).items.size() == 3U); // no catalog: used as stored
    CHECK(has_engine_speed(preset.items));
    CHECK_FALSE(has_engine_speed({watch("Boost")}));
}
