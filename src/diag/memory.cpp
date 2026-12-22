#include "memory.hpp"

#include <algorithm>
#include <limits>
#include <numeric>
#include <utility>

namespace med9::diag {
namespace {

constexpr std::uint8_t kDefineList = 0x2CU;
constexpr std::uint8_t kByAddress = 0x03U;
constexpr std::uint8_t kClearList = 0x04U;

// What another request costs, in CAN frames of 7 bytes: the ECU's answer time and the frames
// around the data.
constexpr std::size_t kRequestCost = 12U;

struct Block {
    std::uint32_t begin = 0U;
    std::uint32_t end = 0U;
    std::vector<std::size_t> variables; // indexes, by address
};

void join(std::vector<Block>& blocks, std::size_t i) {
    Block& a = blocks.at(i);
    const Block& b = blocks.at(i + 1U);
    a.end = std::max(a.end, b.end);
    a.variables.insert(a.variables.end(), b.variables.begin(), b.variables.end());
    blocks.erase(blocks.begin() + static_cast<std::ptrdiff_t>(i) + 1);
}

// Joins the two blocks with the smallest gap between them. False when none fit one segment.
[[nodiscard]] bool join_nearest(std::vector<Block>& blocks) {
    std::optional<std::size_t> best;
    std::uint32_t best_gap = std::numeric_limits<std::uint32_t>::max();
    for (std::size_t i = 0U; i + 1U < blocks.size(); ++i) {
        const Block& a = blocks.at(i);
        const Block& b = blocks.at(i + 1U);
        const std::uint32_t gap = b.begin - std::min(a.end, b.begin);
        if (gap < best_gap && std::max(a.end, b.end) - a.begin <= kMaxMemoryListBytes) {
            best = i;
            best_gap = gap;
        }
    }
    if (best.has_value()) {
        join(blocks, *best);
    }
    return best.has_value();
}

// One block for every run of variables without a gap.
[[nodiscard]] std::vector<Block> make_blocks(std::span<const MemoryVariable> variables) {
    std::vector<std::size_t> order(variables.size());
    std::iota(order.begin(), order.end(), std::size_t{0U});
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return variables[a].address < variables[b].address;
    });
    std::vector<Block> blocks;
    for (const std::size_t i : order) {
        const std::uint32_t begin = variables[i].address;
        const std::uint32_t end = begin + variables[i].bytes;
        blocks.push_back(Block{begin, end, {i}});
        if (blocks.size() >= 2U && begin <= blocks.at(blocks.size() - 2U).end &&
            end - blocks.at(blocks.size() - 2U).begin <= kMaxMemoryListBytes) {
            join(blocks, blocks.size() - 2U);
        }
    }
    return blocks;
}

// Fills the ECU's lists in order. nullopt when there are not enough of them.
[[nodiscard]] std::optional<MemoryPlan> fill_lists(
    const std::vector<Block>& blocks,
    std::span<const MemoryVariable> variables) {
    MemoryPlan plan;
    plan.places.resize(variables.size());
    for (const Block& block : blocks) {
        const auto bytes = static_cast<std::uint8_t>(block.end - block.begin);
        const bool full = plan.lists.empty() ||
            plan.lists.back().segments.size() >= kMemoryListSegments.at(plan.lists.size() - 1U) ||
            plan.lists.back().bytes + bytes > kMaxMemoryListBytes;
        if (full) {
            if (plan.lists.size() == kMemoryListSegments.size()) {
                return std::nullopt;
            }
            MemoryList next;
            next.id = static_cast<std::uint8_t>(kFirstMemoryList + plan.lists.size());
            plan.lists.push_back(std::move(next));
        }
        MemoryList& list = plan.lists.back();
        for (const std::size_t i : block.variables) {
            const MemoryVariable& v = variables[i];
            list.values.push_back(MemoryList::Value{v, list.bytes + (v.address - block.begin)});
            plan.places.at(i) = {list.id, static_cast<std::uint8_t>(list.values.size())};
        }
        list.segments.push_back(MemorySegment{block.begin, bytes});
        list.bytes += bytes;
    }
    return plan;
}

[[nodiscard]] std::size_t cost_of(const MemoryPlan& plan) {
    std::size_t out = 0U;
    for (const MemoryList& list : plan.lists) {
        out += kRequestCost + list.bytes / 7U;
    }
    return out;
}

} // namespace

const MemoryVariable* MemoryTable::find(std::string_view name) const noexcept {
    const auto it = std::find_if(variables.begin(), variables.end(), [&](const MemoryVariable& v) {
        return v.name == name;
    });
    return it == variables.end() ? nullptr : &*it;
}

Result<MemoryPlan> plan_memory(std::span<const MemoryVariable> variables) {
    for (const MemoryVariable& v : variables) {
        if ((v.bytes != 1U && v.bytes != 2U && v.bytes != 4U) || v.address > 0xFFFFFFU - v.bytes) {
            return Error::invalid_input("\"" + v.name + "\" has no usable memory address.");
        }
    }
    // Reading the gap between two blocks along costs time, but fewer segments can save a request.
    // Close the gaps one by one, the smallest first, and keep the fastest plan on the way.
    std::vector<Block> blocks = make_blocks(variables);
    std::optional<MemoryPlan> best = fill_lists(blocks, variables);
    while ((!best.has_value() || best->lists.size() > 1U) && join_nearest(blocks)) {
        auto plan = fill_lists(blocks, variables);
        if (plan.has_value() && (!best.has_value() || cost_of(*plan) < cost_of(*best))) {
            best = std::move(plan);
        }
    }
    if (!best.has_value()) {
        return Error::invalid_input("Too many RAM values at once. Remove some of them.");
    }
    return std::move(*best);
}

Bytes memory_clear_request(std::uint8_t list) {
    return {kDefineList, list, kClearList};
}

Bytes memory_define_request(const MemoryList& list) {
    Bytes out = {kDefineList, list.id};
    std::size_t position = 1U;
    for (const MemorySegment& s : list.segments) {
        out.push_back(kByAddress);
        out.push_back(static_cast<std::uint8_t>(position));
        out.push_back(s.bytes);
        out.push_back(static_cast<std::uint8_t>((s.address >> 16U) & 0xFFU));
        out.push_back(static_cast<std::uint8_t>((s.address >> 8U) & 0xFFU));
        out.push_back(static_cast<std::uint8_t>(s.address & 0xFFU));
        position += s.bytes;
    }
    return out;
}

MeasuringField decode_memory(const MemoryVariable& variable, std::span<const std::uint8_t> raw) {
    std::uint32_t bits = 0U;
    for (const std::uint8_t b : raw) {
        bits = (bits << 8U) | b;
    }
    MeasuringField out;
    out.known = true;
    out.unit = variable.unit;
    out.decimals = variable.decimals;
    if (raw.size() != variable.bytes || (variable.invalid.has_value() && bits == *variable.invalid)) {
        out.text = std::string{};
        return out;
    }
    double number = static_cast<double>(bits);
    if (variable.is_signed) {
        const double range = static_cast<double>(std::uint64_t{1U} << (8U * variable.bytes));
        if (number >= range / 2.0) {
            number -= range;
        }
    }
    out.value = number * variable.scale + variable.offset;
    return out;
}

} // namespace med9::diag
