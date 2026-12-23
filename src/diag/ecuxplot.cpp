#include "ecuxplot.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <utility>

namespace med9::diag {
namespace {

using Pair = std::pair<std::string_view, std::string_view>;

constexpr std::array<Pair, 33> kNames = {{
    {"Engine Speed (G28)", "RPM"},
    {"Engine Load", "EngineLoad"},
    {"Engine Load (actual Value)", "EngineLoadActual"},
    {"Engine Load (specified)", "EngineLoadSpecified"},
    {"Engine Load (spec. corrected)", "EngineLoadCorrected"},
    {"Boost Pressure (actual)", "BoostPressureActual"},
    {"Boost Pressure (specified)", "BoostPressureDesired"},
    {"Boost Pressure Control (N75)", "WastegateDutyCycle"},
    {"Mass Air Flow Sensor (G70)", "MassAirFlow"},
    {"Throttle Valve Angle", "ThrottlePlateAngle"},
    {"Ignition Timing Angle", "IgnitionTimingAngleOverall"},
    {"Timing Retardation Cylinder 1", "IgnitionRetardCyl1"},
    {"Timing Retardation Cylinder 2", "IgnitionRetardCyl2"},
    {"Timing Retardation Cylinder 3", "IgnitionRetardCyl3"},
    {"Timing Retardation Cylinder 4", "IgnitionRetardCyl4"},
    // ECUxPlot shows these two as AirFuelRatioActual / AirFuelRatioDesired, in lambda.
    {"Lambda Control Bank 1 (actual)", "AirFuelRatioCurrent"},
    {"Lambda Control Bank 1 (specified)", "AirFuelRatioRequired"},
    {"Lambda Control Bank 1", "LambdaControl"},
    {"Intake Air Temperature (G42)", "IntakeAirTemperature"},
    {"Coolant Temperature (G62)", "CoolantTemperature"},
    {"Injection Timing", "FuelInjectorOnTime"},
    {"Fuel Rail Pressure (actual)", "RailPressureActual"},
    {"Rail Pressure (actual)", "RailPressureActual"},
    {"Rail Pressure (specified)", "RailPressureDesired"},
    {"Rail Pressure Difference", "RailPressureDifference"},
    {"Engine Torque (actual)", "TorqueActual"},
    {"Torque specified by ASR", "TorqueLimitASR"},
    {"Transmission Status", "TorqueReductionActive"},
    {"Exhaust Gas Temp. Projection", "EGTModel"},
    {"Median Exhaust Gas Temperature", "EGTModelMedian"},
    {"Athmospheric Pressure", "BaroPressure"},
    {"Atmospheric Pressure", "BaroPressure"},
    {"Vehicle Speed", "VehicleSpeed"},
}};

constexpr std::array<Pair, 5> kUnits = {{
    {"/min", "rpm"},
    {"\xC2\xB0", "degrees"},
    {"\xC2\xB0KW", "degrees"},
    {"\xC2\xB0" "C", "degC"},
    {"s", "sec.ms"},
}};

// Text in the last brackets of a header that belongs to the name.
constexpr std::array<std::string_view, 4> kNotUnits = {"actual", "specified", "actual Value", "spec. corrected"};

[[nodiscard]] bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
[[nodiscard]] bool is_alnum(char c) noexcept {
    return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

[[nodiscard]] std::string_view trim(std::string_view s) noexcept {
    const std::size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1U);
}

template <std::size_t N>
[[nodiscard]] std::string_view lookup(const std::array<Pair, N>& table, std::string_view key) noexcept {
    const auto it = std::find_if(table.begin(), table.end(), [&](const Pair& p) { return p.first == key; });
    return it == table.end() ? std::string_view{} : it->second;
}

// Sensor codes such as G28 or N75.
[[nodiscard]] bool is_sensor_code(std::string_view s) noexcept {
    return s.size() >= 2U && s.front() >= 'A' && s.front() <= 'Z' &&
           std::all_of(s.begin() + 1, s.end(), is_digit);
}

// "Boost Pressure (actual) (mbar)" -> {"Boost Pressure (actual)", "mbar"}
[[nodiscard]] Pair split_header(std::string_view header) noexcept {
    if (header.ends_with(')')) {
        const std::size_t open = header.find_last_of('(');
        if (open != std::string_view::npos && open > 0U) {
            const std::string_view inner = header.substr(open + 1U, header.size() - open - 2U);
            const std::string_view base = trim(header.substr(0U, open));
            const bool in_name = std::find(kNotUnits.begin(), kNotUnits.end(), inner) != kNotUnits.end() ||
                                 is_sensor_code(inner);
            if (!in_name && !base.empty() && inner.find(')') == std::string_view::npos) {
                return {base, inner};
            }
        }
    }
    return {header, {}};
}

// "Misfire Recognition, cyl. 1" -> "MisfireRecognitionCyl1"
[[nodiscard]] std::string camel_case(std::string_view text) {
    std::string out;
    bool word_start = true;
    for (const char c : text) {
        if (!is_alnum(c)) {
            word_start = true;
            continue;
        }
        out.push_back(word_start && c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c);
        word_start = false;
    }
    return out;
}

// Every run of other characters becomes one underscore, none at the ends. Letters outside
// ASCII are kept; the degree sign is not a letter.
[[nodiscard]] std::string identifier(std::string_view text) {
    std::string out;
    for (std::size_t i = 0U; i < text.size(); ++i) {
        const bool degree = text.substr(i, 2U) == "\xC2\xB0";
        const bool keep = !degree && (is_alnum(text[i]) || text[i] == '_' || static_cast<unsigned char>(text[i]) >= 0x80U);
        if (keep) {
            out.push_back(text[i]);
        } else if (out.empty() || out.back() != '_') {
            out.push_back('_');
        }
        i += degree ? 1U : 0U;
    }
    const std::size_t first = out.find_first_not_of('_');
    return first == std::string::npos ? std::string{} : out.substr(first, out.find_last_not_of('_') - first + 1U);
}

} // namespace

EcuxColumn to_ecux_column(const CsvColumn& col) {
    const std::string header = format_csv_column_header(col);
    const auto [base, unit] = split_header(trim(header));
    EcuxColumn out;
    out.original = identifier(header);
    out.name = std::string{lookup(kNames, base)};
    if (out.name.empty()) {
        out.name = camel_case(base);
    }
    const std::string_view mapped = lookup(kUnits, unit);
    out.unit = std::string{mapped.empty() ? unit : mapped};
    if (out.name == "AirFuelRatioCurrent" || out.name == "AirFuelRatioRequired") {
        out.unit = "lambda";
    }
    return out;
}

std::string ecux_full_name(const CsvColumn& col) {
    return camel_case(format_csv_column_header(col));
}

std::string format_ecux_header(std::string_view file_name, std::span<const EcuxColumn> columns) {
    // ECUxPlot recognises the layout by the words "ME7-Logger", and finds the header by "TimeStamp".
    std::string out = "MED9.1 Flasher log for ECUxPlot (ME7-Logger layout)\nLog file: ";
    out.append(file_name);
    out.append("\n\n");
    std::string units = "sec.ms";
    std::string names = "TIME";
    out.append("TimeStamp");
    for (const EcuxColumn& col : columns) {
        out.append("," + csv_escape(col.original));
        units.append("," + csv_escape(col.unit));
        names.append("," + csv_escape(col.name));
    }
    return out + "\n" + units + "\n" + names + "\n";
}

std::string to_ecux_number(std::string_view cell) {
    const std::string_view s = trim(cell);
    if (s == "No Torq Red") {
        return "0";
    }
    if (s == "Torq. Reduc.") {
        return "1";
    }
    const std::string_view digits = (s.starts_with('-') || s.starts_with('+')) ? s.substr(1U) : s;
    const bool numeric = std::any_of(digits.begin(), digits.end(), is_digit) &&
                         std::all_of(digits.begin(), digits.end(), [](char c) { return is_digit(c) || c == '.'; }) &&
                         std::count(digits.begin(), digits.end(), '.') <= 1;
    return numeric ? std::string{s} : std::string{};
}

} // namespace med9::diag
