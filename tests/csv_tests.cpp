#include "catalog.hpp"
#include "csv.hpp"
#include "ecuxplot.hpp"

#include <doctest/doctest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace med9::diag;

namespace {

std::string read_all(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("csv_escape follows RFC-4180 quoting rules") {
    CHECK(csv_escape("760") == "760");
    CHECK(csv_escape("-8.4") == "-8.4");
    CHECK(csv_escape("a,b") == "\"a,b\"");
    CHECK(csv_escape("say \"ok\"") == "\"say \"\"ok\"\"\"");
    CHECK(csv_escape("line1\nline2") == "\"line1\nline2\"");
}

TEST_CASE("Diagnostic CSV builds catalog-backed columns, formats samples, and writes clean CRLF output") {
    const auto cat_res = DiagCatalog::load(std::filesystem::path{MED9_SOURCE_DIR "/data"});
    REQUIRE(cat_res.ok());
    const DiagCatalog& cat = cat_res.value();

    // Sample 1: Group 1 (RPM, Coolant Temp, Lambda %, Bitfield) + Group 2 (status 0x25 = Enabled)
    MeasuringGroup g1;
    g1.group = 1U;
    g1.fields = {
        decode_field(0x01U, 0xc8U, 0x13U), // 760 /min
        decode_field(0x05U, 0x0aU, 0xb7U), // (183-100)*10*0.1 = 83.0 °C
        decode_field(0x14U, 0x32U, 0x80U), // 0.0 %
        decode_field(0x10U, 0xffU, 0x37U), // 00110111
    };

    MeasuringGroup g2;
    g2.group = 2U;
    g2.fields = {
        decode_field(0x25U, 0x00U, 0x67U), // Enabled
    };

    const std::vector<MeasuringGroup> sample1 = {g1, g2};
    const auto cols = build_csv_columns(sample1, &cat, EngineFamily::Cdl);
    REQUIRE(cols.size() == 5U);
    CHECK(cols.at(0U).name == "Engine Speed (G28)");
    CHECK(cols.at(0U).unit == "/min");
    CHECK(cols.at(1U).name == "Coolant Temperature (G62)");
    CHECK(cols.at(1U).unit == "°C");
    CHECK(cols.at(4U).group == 2U);
    CHECK(cols.at(4U).field == 1U);

    const std::string header = format_csv_header(cols);
    CHECK(header.find("Time (s),Engine Speed (G28) (/min),Coolant Temperature (G62) (°C)") == 0U);
    CHECK(header.ends_with("\r\n"));

    // Resolve units for an explicit subset of watched measurements (only 2 of the 5 fields):
    const std::vector<CsvColumn> watched_req = {
        {1U, 1U, "Engine Speed (G28)", ""},
        {2U, 1U, "Misfire Recognition", ""},
    };
    const auto watched_cols = resolve_csv_columns(watched_req, sample1);
    REQUIRE(watched_cols.size() == 2U);
    CHECK(watched_cols.at(0U).unit == "/min");
    CHECK(format_csv_header(watched_cols) == "Time (s),Engine Speed (G28) (/min),Misfire Recognition\r\n");
    const auto watched_vals = format_csv_values(watched_cols, sample1, &cat);
    REQUIRE(watched_vals.size() == 2U);
    CHECK(watched_vals.at(0U) == "760");
    CHECK(watched_vals.at(1U) == "Enabled");

    // Write 2 rows (second sample missing group 2 -> blank cell):
    const auto csv_path = std::filesystem::temp_directory_path() / "med9_diag_csv_test.csv";
    std::error_code ec;
    std::filesystem::remove(csv_path, ec);

    {
        auto writer_res = DiagnosticCsvWriter::open(csv_path, cols);
        REQUIRE(writer_res.ok());
        auto writer = std::move(writer_res).value();

        REQUIRE(writer.write_sample(0.0, sample1, &cat).ok());
        const std::vector<MeasuringGroup> sample2 = {g1}; // group 2 missed in this poll
        REQUIRE(writer.write_sample(0.048, sample2, &cat).ok());
        REQUIRE(writer.flush().ok());
        CHECK(writer.rows_written() == 2U);

        // Column count mismatch must fail with InvalidInput:
        const std::vector<std::string> wrong_width = {"only_one"};
        const auto bad = writer.write_row(0.1, wrong_width);
        REQUIRE(!bad.ok());
        CHECK(bad.error().kind == med9::ErrorKind::InvalidInput);
    }

    const std::string content = read_all(csv_path);
    std::filesystem::remove(csv_path, ec);

    const std::string expected_row1 = "0.000,760,83.0,0.0,00110111,Enabled\r\n";
    const std::string expected_row2 = "0.048,760,83.0,0.0,00110111,\r\n";
    CHECK(content == header + expected_row1 + expected_row2);
}

TEST_CASE("DiagnosticCsvWriter rejects empty column list") {
    const auto csv_path = std::filesystem::temp_directory_path() / "med9_diag_csv_empty.csv";
    const std::vector<CsvColumn> empty_cols;
    const auto res = DiagnosticCsvWriter::open(csv_path, empty_cols);
    REQUIRE(!res.ok());
    CHECK(res.error().kind == med9::ErrorKind::InvalidInput);
}

TEST_CASE("DiagnosticCsvWriter::open returns ErrorKind::Io without throwing on non-ANSI Unicode paths") {
    const std::filesystem::path missing_unicode_dir =
        std::filesystem::temp_directory_path() /
        std::filesystem::path(std::u8string{u8"med9_missing_\u65E5\u672C\u8A9E_\u05E9\u05DC\u05D5\u05DD"});
    const auto csv_path = missing_unicode_dir / "out.csv";
    const std::vector<CsvColumn> cols = {{1U, 1U, "Engine Speed", "/min"}};

    const auto res = DiagnosticCsvWriter::open(csv_path, cols);
    REQUIRE(!res.ok());
    CHECK(res.error().kind == med9::ErrorKind::Io);
    CHECK(res.error().message.find("out.csv") != std::string::npos);
}

namespace {

struct TempLogDir {
    std::filesystem::path path = std::filesystem::temp_directory_path() / "med9_runs_test";
    TempLogDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path);
    }
    ~TempLogDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    TempLogDir(const TempLogDir&) = delete;
    TempLogDir& operator=(const TempLogDir&) = delete;

    void touch(const char* name) const { std::ofstream(path / name) << "x"; }
    [[nodiscard]] std::string next(const char* base) const {
        return next_run_path(path / base).filename().string();
    }
};

} // namespace

TEST_CASE("next_run_path numbers runs upwards and never returns an existing file") {
    const TempLogDir dir;
    CHECK(dir.next("log.csv") == "log.csv");
    dir.touch("log.csv");
    CHECK(dir.next("log.csv") == "log_2.csv");
    dir.touch("log_2.csv");
    CHECK(dir.next("log.csv") == "log_3.csv");
    dir.touch("log_10.csv");
    CHECK(dir.next("log.csv") == "log_11.csv"); // continues after the highest, not in the gap
    for (const char* other : {"log_12.txt", "log_abc.csv", "log_013.csv", "log_99_2.csv", "mylog_50.csv", "log_.csv", "log_-20.csv"}) {
        dir.touch(other);
    }
    CHECK(dir.next("log.csv") == "log_11.csv");
    dir.touch("LOG_11.CSV"); // the same name to Windows
    CHECK(dir.next("log.csv") == "log_12.csv");
    CHECK(dir.next("log_2.csv") == "log_2_2.csv"); // the given name is taken as it is
    CHECK(dir.next("golf 2026.csv") == "golf 2026.csv");
    CHECK(next_run_path(dir.path / "missing" / "log.csv").filename() == "log.csv");
}

TEST_CASE("ECUxPlot columns get the names and units ECUxPlot uses") {
    const auto col = [](const char* name, const char* unit) { return to_ecux_column(CsvColumn{1U, 1U, name, unit}); };
    CHECK(col("Engine Speed (G28)", "/min") == EcuxColumn{"Engine_Speed_G28_min", "rpm", "RPM"});
    CHECK(col("Boost Pressure (actual)", "mbar") == EcuxColumn{"Boost_Pressure_actual_mbar", "mbar", "BoostPressureActual"});
    CHECK(col("Boost Pressure (specified)", "") == EcuxColumn{"Boost_Pressure_specified", "", "BoostPressureDesired"});
    CHECK(col("Lambda Control Bank 1 (actual)", "") == EcuxColumn{"Lambda_Control_Bank_1_actual", "lambda", "AirFuelRatioCurrent"});
    CHECK(col("Coolant Temperature (G62)", "\xC2\xB0" "C") == EcuxColumn{"Coolant_Temperature_G62_C", "degC", "CoolantTemperature"});
    CHECK(col("Misfire counter, cyl. 1", "") == EcuxColumn{"Misfire_counter_cyl_1", "", "MisfireCounterCyl1"});

    CHECK(to_ecux_number(" -3.0 ") == "-3.0");
    CHECK(to_ecux_number("No Torq Red") == "0");
    CHECK(to_ecux_number("Torq. Reduc.") == "1");
    for (const char* text : {"", " ", "Enabled", "TNF 001 002", "-", ".", "1.2.3", "1e5x"}) {
        CHECK(to_ecux_number(text).empty());
    }
}

TEST_CASE("ECUxPlot log: numbers only, no empty columns or repeated names, and it needs engine speed") {
    const TempLogDir dir;
    const auto path = dir.path / "pull.csv";
    const std::vector<CsvColumn> cols = {
        {2U, 1U, "Cruise Status", ""},
        {1U, 1U, "Engine Speed (G28)", "/min"},
        {1U, 2U, "Coolant Temperature (G62)", "\xC2\xB0" "C"},
        {3U, 1U, "Engine Speed (G28)", "/min"},
        {4U, 1U, "Transmission Status", ""},
        {5U, 1U, "Cam Adjustment", "spec."},
        {5U, 2U, "Cam Adjustment", "act."},
    };
    auto opened = DiagnosticCsvWriter::open(path, cols, CsvFormat::EcuxPlot);
    REQUIRE(opened.ok());
    auto writer = std::move(opened).value();
    const auto row = [&](double t, std::vector<std::string> cells) { REQUIRE(writer.write_row(t, cells).ok()); };
    row(0.0, {"Enabled", "760", "83.0", "761", "No Torq Red", "1.0", "2.0"});
    row(0.05, {"Enabled", "", "83.0", "761", "No Torq Red", "1.0", "2.0"}); // no engine speed: not usable
    row(0.1, {"Enabled", "6200", "", "6201", "Torq. Reduc.", "1.5", "2.5"});
    CHECK(writer.rows_written() == 2U);

    // Before the end the file is already complete, only with the empty column still in it.
    REQUIRE(writer.flush().ok());
    CHECK(read_all(path).find("CruiseStatus") != std::string::npos);

    REQUIRE(writer.finish().ok());
    CHECK(read_all(path) ==
          "MED9.1 Flasher log for ECUxPlot (ME7-Logger layout)\n"
          "Log file: pull.csv\n"
          "\n"
          "TimeStamp,Engine_Speed_G28_min,Coolant_Temperature_G62_C,Engine_Speed_G28_min,Transmission_Status,"
          "Cam_Adjustment_spec,Cam_Adjustment_act\n"
          "sec.ms,rpm,degC,rpm,,spec.,act.\n"
          "TIME,RPM,CoolantTemperature,EngineSpeedG28Min,TorqueReductionActive,CamAdjustment,CamAdjustmentAct\n"
          "0.000,760,83.0,761,0,1.0,2.0\n"
          "0.100,6200,,6201,1,1.5,2.5\n");
    CHECK_FALSE(std::filesystem::exists(dir.path / "pull.csv.tmp"));

    const std::vector<CsvColumn> no_rpm = {{1U, 2U, "Coolant Temperature (G62)", ""}};
    const auto refused = DiagnosticCsvWriter::open(dir.path / "none.csv", no_rpm, CsvFormat::EcuxPlot);
    REQUIRE_FALSE(refused.ok());
    CHECK(refused.error().message.find("Engine Speed") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(dir.path / "none.csv"));
}
