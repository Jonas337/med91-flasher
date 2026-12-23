#pragma once

#include "csv.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Log layout that ECUxPlot opens directly: an ME7-Logger file (identification lines, original
// names, units, ECUxPlot's own names, then numbers only).
namespace med9::diag {

struct EcuxColumn {
    std::string original; // e.g. "Engine_Speed_G28_min"
    std::string unit;     // e.g. "rpm"
    std::string name;     // e.g. "RPM"

    [[nodiscard]] friend bool operator==(const EcuxColumn&, const EcuxColumn&) = default;
};

inline constexpr std::string_view kEcuxRpm = "RPM";

[[nodiscard]] EcuxColumn to_ecux_column(const CsvColumn& col);

// Name made of the whole header, for a column whose usual name is taken.
[[nodiscard]] std::string ecux_full_name(const CsvColumn& col);

// Header block for the given columns (without TIME, which always comes first).
[[nodiscard]] std::string format_ecux_header(std::string_view file_name, std::span<const EcuxColumn> columns);

// The cell as a number, or empty when it has none. "No Torq Red" / "Torq. Reduc." become 0 / 1.
[[nodiscard]] std::string to_ecux_number(std::string_view cell);

} // namespace med9::diag
