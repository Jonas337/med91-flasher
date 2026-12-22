#pragma once

#include "measuring.hpp"
#include "protocol.hpp"
#include "result.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Live values read straight from the ECU's memory. The tester defines lists of addresses once
// (KWP2000 DynamicallyDefineLocalIdentifier, 2C) and then reads a whole list with one short
// request (21 F0). Addresses belong to one ECU software and mean something else in any other.
namespace med9::diag {

struct MemoryVariable {
    std::string name;
    std::string symbol; // name in the ECU software
    std::uint32_t address = 0U;
    std::uint8_t bytes = 0U; // 1, 2 or 4, high byte first
    bool is_signed = false;
    double scale = 1.0; // value = raw * scale + offset
    double offset = 0.0;
    std::string unit;
    std::uint8_t decimals = 0U;
    std::optional<std::uint32_t> invalid; // raw value that means "no signal"
};

// The variables of one ECU software.
struct MemoryTable {
    std::string software; // Bosch software number
    std::vector<std::string> part_numbers;
    // This text at this address in the ECU's program proves that the addresses are right.
    std::uint32_t check_address = 0U;
    std::string check_text;
    std::vector<MemoryVariable> variables;

    [[nodiscard]] const MemoryVariable* find(std::string_view name) const noexcept;
};

struct MemorySegment {
    std::uint32_t address = 0U;
    std::uint8_t bytes = 0U;

    [[nodiscard]] friend bool operator==(const MemorySegment&, const MemorySegment&) = default;
};

// One list in the ECU, read with one request.
struct MemoryList {
    struct Value {
        MemoryVariable variable;
        std::size_t offset = 0U; // of its first byte in the reply data
    };

    std::uint8_t id = 0U;
    std::vector<MemorySegment> segments;
    std::size_t bytes = 0U;
    std::vector<Value> values;
};

struct MemoryPlan {
    // Where a variable of the plan ended up: the list id, and its number in the list from 1.
    // That is the (group, field) of its value in a sample.
    struct Place {
        std::uint8_t list = 0U;
        std::uint8_t field = 0U;
    };

    std::vector<MemoryList> lists;
    std::vector<Place> places; // one per requested variable, in the requested order
};

// MED9.1 has ten lists: F0 with up to 20 segments and F1..F9 with up to 3 each.
inline constexpr std::uint8_t kFirstMemoryList = 0xF0U;
inline constexpr std::array<std::size_t, 10> kMemoryListSegments = {20U, 3U, 3U, 3U, 3U, 3U, 3U, 3U, 3U, 3U};
// Its message buffer takes 254 bytes.
inline constexpr std::size_t kMaxMemoryListBytes = 240U;

// Spreads the variables over as few requests as possible. Neighbours in memory share a segment;
// gaps are read along where that saves a request.
[[nodiscard]] Result<MemoryPlan> plan_memory(std::span<const MemoryVariable> variables);

[[nodiscard]] Bytes memory_clear_request(std::uint8_t list);
[[nodiscard]] Bytes memory_define_request(const MemoryList& list);

// `raw` holds the bytes of the variable. No value (and no text) when the ECU has no signal.
[[nodiscard]] MeasuringField decode_memory(const MemoryVariable& variable, std::span<const std::uint8_t> raw);

} // namespace med9::diag
