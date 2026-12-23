#include "catalog.hpp"
#include "diag.hpp"
#include "memory.hpp"
#include "sim/firmware_ecu.hpp"
#include "sim/frame_tap.hpp"
#include "sim/virtual_clock.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using namespace med9;
using namespace med9::diag;
using namespace med9::test;

namespace {

const std::filesystem::path kDataDir{MED9_SOURCE_DIR "/data"};

MemoryVariable variable(std::string name, std::uint32_t address, std::uint8_t bytes) {
    MemoryVariable out;
    out.name = std::move(name);
    out.address = address;
    out.bytes = bytes;
    return out;
}

// An ECU running the software of `table`.
Bytes program_of(const MemoryTable& table) {
    Bytes flash(2U * 1024U * 1024U, 0x00U);
    std::copy(table.check_text.begin(), table.check_text.end(), flash.begin() + table.check_address);
    return flash;
}

MemoryTable make_table() {
    MemoryTable table;
    table.software = "1037000000";
    table.check_address = 0x010000U;
    table.check_text = "1037000000";
    table.variables = {variable("rpm", 0x7F1000U, 2U), variable("temp", 0x801005U, 1U), variable("load", 0x7F1002U, 2U)};
    table.variables[0].scale = 0.25;
    table.variables[1].offset = -60.0;
    table.variables[1].invalid = 255U;
    return table;
}

std::size_t count_frames(const std::vector<Bytes>& frames, const Bytes& start) {
    return static_cast<std::size_t>(std::count_if(frames.begin(), frames.end(), [&](const Bytes& f) {
        return f.size() >= start.size() && std::equal(start.begin(), start.end(), f.begin());
    }));
}

} // namespace

TEST_CASE("RAM values are planned into one request, neighbours together") {
    const std::vector<MemoryVariable> vars = {
        variable("a", 0x7F1000U, 2U), variable("b", 0x801005U, 1U), variable("c", 0x7F1002U, 2U)};
    const auto plan = plan_memory(vars);
    REQUIRE(plan.ok());
    REQUIRE(plan.value().lists.size() == 1U);
    const MemoryList& list = plan.value().lists.front();
    CHECK(list.segments == std::vector<MemorySegment>{{0x7F1000U, 4U}, {0x801005U, 1U}});
    CHECK(list.bytes == 5U);
    CHECK(memory_clear_request(list.id) == Bytes{0x2CU, 0xF0U, 0x04U});
    CHECK(memory_define_request(list) ==
          Bytes{0x2CU, 0xF0U, 0x03U, 0x01U, 0x04U, 0x7FU, 0x10U, 0x00U, 0x03U, 0x05U, 0x01U, 0x80U, 0x10U, 0x05U});

    // Places follow the order of the request, not of the addresses.
    const auto& places = plan.value().places;
    REQUIRE(places.size() == 3U);
    CHECK(list.values.at(places[0].field - 1U).variable.name == "a");
    CHECK(list.values.at(places[1].field - 1U).variable.name == "b");
    CHECK(list.values.at(places[2].field - 1U).variable.name == "c");
    CHECK(list.values.at(places[2].field - 1U).offset == 2U);

    CHECK(plan_memory({}).value().lists.empty());
    CHECK(!plan_memory(std::vector<MemoryVariable>{variable("odd", 0x7F1000U, 3U)}).ok());
}

TEST_CASE("RAM values beyond 20 places share segments over gaps where that saves a request") {
    std::vector<MemoryVariable> near_ones;
    std::vector<MemoryVariable> far_ones;
    for (std::uint32_t i = 0U; i < 25U; ++i) {
        near_ones.push_back(variable("n" + std::to_string(i), 0x7F2000U + i * 6U, 2U));
        far_ones.push_back(variable("f" + std::to_string(i), 0x7F2000U + i * 0x100U, 2U));
    }
    const auto near_plan = plan_memory(near_ones);
    REQUIRE(near_plan.ok());
    CHECK(near_plan.value().lists.size() == 1U);
    CHECK(near_plan.value().lists.front().segments.size() == 20U);

    const auto far_plan = plan_memory(far_ones);
    REQUIRE(far_plan.ok());
    REQUIRE(far_plan.value().lists.size() == 3U); // 20 + 3 + 2
    CHECK(far_plan.value().lists.at(1U).id == 0xF1U);
    CHECK(far_plan.value().lists.at(1U).segments.size() == 3U);

    for (std::uint32_t i = 25U; i < 48U; ++i) {
        far_ones.push_back(variable("f" + std::to_string(i), 0x7F2000U + i * 0x100U, 2U));
    }
    const auto too_many = plan_memory(far_ones);
    REQUIRE(!too_many.ok());
    CHECK(too_many.error().message.find("Too many") != std::string::npos);
}

TEST_CASE("RAM values decode with sign, scale, offset, and a value for no signal") {
    MemoryVariable v = variable("x", 0x7F1000U, 2U);
    v.scale = 0.25;
    v.decimals = 1U;
    v.unit = "/min";
    const MeasuringField rpm = decode_memory(v, Bytes{0x5DU, 0xC2U});
    CHECK(rpm.value == 6000.5);
    CHECK(rpm.unit == "/min");
    CHECK(format_field_value(rpm) == "6000.5");
    v.is_signed = true;
    CHECK(decode_memory(v, Bytes{0xFFU, 0xFCU}).value == -1.0);
    CHECK(decode_memory(v, Bytes{0x80U, 0x00U}).value == -8192.0);

    MemoryVariable wide = variable("w", 0x7F1000U, 4U);
    CHECK(decode_memory(wide, Bytes{0x80U, 0x00U, 0x00U, 0x01U}).value == 2147483649.0);
    wide.is_signed = true;
    CHECK(decode_memory(wide, Bytes{0xFFU, 0xFFU, 0xFFU, 0xFEU}).value == -2.0);

    MemoryVariable temp = variable("t", 0x801005U, 1U);
    temp.offset = -60.0;
    temp.invalid = 255U;
    CHECK(decode_memory(temp, Bytes{160U}).value == 100.0);
    const MeasuringField none = decode_memory(temp, Bytes{255U});
    CHECK(none.value != none.value);
    CHECK(format_field_value(none).empty());
}

TEST_CASE("DiagSession defines RAM lists once, reads them, and defines them again on a new channel") {
    const MemoryTable table = make_table();
    FirmwareEcu ecu(Bytes{}, 1U, program_of(table));
    ecu.ram = {{0x7F1000U, 0x5DU}, {0x7F1001U, 0xC0U}, {0x7F1002U, 0x01U}, {0x7F1003U, 0x02U}, {0x801005U, 150U}};
    FrameTap tap(ecu);
    VirtualClock clock;
    DiagSession diag(tap, clock);
    REQUIRE(diag.reconnect("init").ok());
    REQUIRE(diag.check_memory_table(table).ok());

    const auto plan = plan_memory(table.variables);
    REQUIRE(plan.ok());
    const auto read = [&] {
        const auto sample = diag.read_memory(plan.value());
        REQUIRE(sample.ok());
        REQUIRE(sample.value().size() == 1U);
        std::vector<double> out;
        for (const auto& place : plan.value().places) {
            CHECK(sample.value().front().group == place.list);
            out.push_back(sample.value().front().fields.at(place.field - 1U).value);
        }
        return out;
    };
    tap.sent.clear();
    CHECK(read() == std::vector<double>{6000.0, 90.0, 258.0});
    CHECK(read() == std::vector<double>{6000.0, 90.0, 258.0});
    CHECK(read() == std::vector<double>{6000.0, 90.0, 258.0});
    CHECK(count_frames(tap.sent, {0x2CU}) == 2U); // clear + define
    CHECK(count_frames(tap.sent, {0x21U, 0xF0U}) == 3U);

    ecu.kill_channel();
    ecu.memory_lists.clear();
    CHECK(read() == std::vector<double>{6000.0, 90.0, 258.0});
    CHECK(count_frames(tap.sent, {0x2CU}) == 4U);
    CHECK(diag.channel_generation() == 2U);

    // The ECU dropped the lists, but the channel is alive: no reconnect needed.
    ecu.memory_lists.clear();
    CHECK(read() == std::vector<double>{6000.0, 90.0, 258.0});
    CHECK(diag.channel_generation() == 2U);

    // Only reading services: no session change, no security access.
    CHECK(count_frames(tap.sent, {0x10U}) == 0U);
    CHECK(count_frames(tap.sent, {0x27U}) == 0U);
}

TEST_CASE("DiagSession refuses RAM addresses of another software, and reports an ECU that refuses") {
    const MemoryTable table = make_table();
    FirmwareEcu other; // no such number in its program
    VirtualClock clock;
    DiagSession diag(other, clock);
    REQUIRE(diag.reconnect("init").ok());
    const Done wrong = diag.check_memory_table(table);
    REQUIRE(!wrong.ok());
    CHECK(wrong.error().message.find("does not run software 1037000000") != std::string::npos);

    FirmwareEcu locked(Bytes{}, 1U, program_of(table));
    locked.memory_define_nrc = 0x11U;
    DiagSession locked_diag(locked, clock);
    REQUIRE(locked_diag.reconnect("init").ok());
    const Done refused = locked_diag.check_memory_table(table);
    REQUIRE(!refused.ok());
    CHECK(refused.error().message.find("refused to read RAM") != std::string::npos);
    const auto sample = locked_diag.read_memory(plan_memory(table.variables).value());
    REQUIRE(!sample.ok()); // ends live data instead of asking forever
    CHECK(locked.channel_generation == 1U);
}

TEST_CASE("RAM values spread over the whole memory come back from their own addresses") {
    // 90 values in clusters, as in a real program, more than the ECU has segments.
    MemoryTable table = make_table();
    table.variables.clear();
    FirmwareEcu ecu(Bytes{}, 1U, program_of(table));
    std::uint8_t next = 1U;
    for (std::uint32_t i = 0U; i < 90U; ++i) {
        MemoryVariable v = variable("v" + std::to_string(i), 0x7F1000U + (i / 6U) * 0x500U + (i % 6U) * 0x17U,
                                    static_cast<std::uint8_t>(1U << (i % 3U)));
        v.is_signed = i % 2U == 0U;
        v.scale = 0.5;
        v.decimals = 1U;
        for (std::uint32_t k = 0U; k < v.bytes; ++k) {
            ecu.ram[v.address + k] = next;
            next = static_cast<std::uint8_t>(next * 5U + 3U);
        }
        table.variables.push_back(v);
    }
    VirtualClock clock;
    DiagSession diag(ecu, clock);
    REQUIRE(diag.reconnect("init").ok());
    const auto check = [&](std::span<const MemoryVariable> variables, std::size_t max_requests) {
        const auto plan = plan_memory(variables);
        REQUIRE(plan.ok());
        CHECK(plan.value().lists.size() <= max_requests);
        for (const MemoryList& list : plan.value().lists) {
            CHECK(memory_define_request(list).size() <= 254U);
            CHECK(list.bytes <= kMaxMemoryListBytes);
        }
        diag.forget_memory_lists();
        const auto sample = diag.read_memory(plan.value());
        REQUIRE(sample.ok());
        REQUIRE(sample.value().size() == plan.value().lists.size());
        for (std::size_t i = 0U; i < variables.size(); ++i) {
            const MemoryVariable& v = variables[i];
            Bytes raw;
            for (std::uint32_t k = 0U; k < v.bytes; ++k) {
                raw.push_back(ecu.ram.at(v.address + k));
            }
            const MemoryPlan::Place place = plan.value().places.at(i);
            const auto& field = sample.value().at(place.list - kFirstMemoryList).fields.at(place.field - 1U);
            CAPTURE(v.name);
            CHECK(format_field_value(field) == format_field_value(decode_memory(v, raw)));
        }
    };
    const std::span<const MemoryVariable> all{table.variables};
    check(all.first(20U), 1U); // Up to 20 values are always one request.
    check(all.subspan(35U, 20U), 1U);
    check(all, 10U);
}

TEST_CASE("The shipped RAM addresses load, and all values of a table fit the ECU's lists") {
    const auto catalog = DiagCatalog::load(kDataDir);
    REQUIRE(catalog.ok());
    CHECK(catalog.value().memory_error().empty());
    REQUIRE(!catalog.value().memory_tables().empty());
    for (const MemoryTable& table : catalog.value().memory_tables()) {
        CHECK(catalog.value().memory_table("", table.software) == &table);
        CHECK(!table.variables.empty());
        CHECK(plan_memory(table.variables).ok());
    }
    const MemoryTable* a3 = catalog.value().memory_table("8P0907115P", "");
    REQUIRE(a3 != nullptr);
    CHECK(decode_memory(*a3->find("Engine Speed (G28)"), Bytes{0x5DU, 0xC0U}).value == 6000.0);
    CHECK(decode_memory(*a3->find("Oil Temperature"), Bytes{155U}).value == 95.0);
    CHECK(decode_memory(*a3->find("Rail Pressure (actual)"), Bytes{0x55U, 0xF0U}).value == doctest::Approx(110.0));
    CHECK(decode_memory(*a3->find("Timing Retardation Cylinder 2"), Bytes{0xFCU}).value == -3.0);
}

TEST_CASE("A broken RAM table keeps the measuring block labels") {
    const auto dir = std::filesystem::temp_directory_path() / "med9_memory_table_test";
    std::filesystem::remove_all(dir);
    std::filesystem::copy(kDataDir, dir);
    const auto load_with = [&](const std::string& text) {
        std::ofstream(dir / "memory_variables.json", std::ios::binary) << text;
        return DiagCatalog::load(dir);
    };
    const std::string head = R"({"tables":[{"software":"1","part_numbers":["A"],"check":{"address":"0x10","text":"1"},"variables":[)";
    const std::string good = R"({"name":"a","address":"0x7F1000","bytes":2,"scale":0.25})";
    const auto fine = load_with(head + good + "]}]}");
    REQUIRE(fine.ok());
    CHECK(fine.value().memory_table("A", "") != nullptr);
    CHECK(fine.value().memory_table("", "1") != nullptr);
    CHECK(fine.value().memory_table("B", "2") == nullptr);
    for (const std::string& bad : {
             std::string("not json"), std::string("{}"), head + good + "," + good + "]}]}",
             head + R"({"name":"a","address":"7F1000","bytes":2,"scale":1}]}]})",
             head + R"({"name":"a","address":"0x7F1000","bytes":3,"scale":1}]}]})",
             head + R"({"name":"a","address":"0x7F1000","bytes":"2","scale":1}]}]})"}) {
        const auto catalog = load_with(bad);
        REQUIRE(catalog.ok());
        CHECK(!catalog.value().memory_error().empty());
        CHECK(catalog.value().memory_tables().empty());
        CHECK(catalog.value().measuring_entry_count(EngineFamily::Axx) > 0U);
    }
    std::filesystem::remove_all(dir);
}
