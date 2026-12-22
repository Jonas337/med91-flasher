#include "csv.hpp"
#include "ecuxplot.hpp"

#include <algorithm>
#include <charconv>
#include <sstream>
#include <system_error>
#include <utility>

namespace med9::diag {

namespace {

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const std::u8string u8 = path.u8string();
    std::string out;
    out.reserve(u8.size());
    for (const char8_t ch : u8) {
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

[[nodiscard]] std::string to_lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    });
    return text;
}

} // namespace

std::string csv_escape(std::string_view cell) {
    const bool needs_quotes = cell.find_first_of(",\"\r\n") != std::string_view::npos;
    if (!needs_quotes) {
        return std::string{cell};
    }
    std::string out;
    out.reserve(cell.size() + 4U);
    out.push_back('"');
    for (const char ch : cell) {
        if (ch == '"') {
            out.push_back('"');
        }
        out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

std::string format_csv_column_header(const CsvColumn& col) {
    std::string header = col.name.empty() ? std::string{"Value"} : col.name;
    if (!col.unit.empty()) {
        header.append(" (");
        header.append(col.unit);
        header.push_back(')');
    }
    return header;
}

std::string format_csv_header(std::span<const CsvColumn> columns) {
    std::string line = "Time (s)";
    for (const CsvColumn& col : columns) {
        line.push_back(',');
        line.append(csv_escape(format_csv_column_header(col)));
    }
    line.append("\r\n");
    return line;
}

std::string format_csv_row(double elapsed_sec, std::span<const std::string> values) {
    std::string line = format_fixed(elapsed_sec, 3U);
    for (const std::string& cell : values) {
        line.push_back(',');
        line.append(csv_escape(cell));
    }
    line.append("\r\n");
    return line;
}

std::vector<CsvColumn> build_csv_columns(
    std::span<const MeasuringGroup> sample,
    const DiagCatalog* catalog,
    std::optional<EngineFamily> family) {
    std::vector<CsvColumn> cols;
    for (const MeasuringGroup& grp : sample) {
        for (std::size_t idx = 0U; idx < grp.fields.size(); ++idx) {
            const auto field_num = static_cast<std::uint8_t>(idx + 1U);
            const MeasuringField& field = grp.fields.at(idx);

            CsvColumn col;
            col.group = grp.group;
            col.field = field_num;

            if (catalog != nullptr && family.has_value()) {
                if (const auto label = catalog->measuring_label(*family, grp.group, field_num);
                    label.has_value()) {
                    col.name = label->name;
                    col.unit = label->unit;
                }
            }
            if (col.name.empty()) {
                col.name = std::string{default_label(field.raw_type)};
            }
            if (col.unit.empty()) {
                col.unit = std::string{display_unit(field)};
            }
            cols.push_back(std::move(col));
        }
    }
    return cols;
}

std::vector<CsvColumn> resolve_csv_columns(
    std::span<const CsvColumn> requested,
    std::span<const MeasuringGroup> sample) {
    std::vector<CsvColumn> cols;
    cols.reserve(requested.size());
    for (const CsvColumn& req : requested) {
        CsvColumn col = req;
        if (col.field >= 1U) {
            const std::size_t field_idx = static_cast<std::size_t>(col.field) - 1U;
            for (const MeasuringGroup& grp : sample) {
                if (grp.group == col.group && field_idx < grp.fields.size()) {
                    const MeasuringField& field = grp.fields.at(field_idx);
                    if (col.name.empty()) {
                        col.name = std::string{default_label(field.raw_type)};
                    }
                    if (col.unit.empty()) {
                        col.unit = std::string{display_unit(field)};
                    }
                    break;
                }
            }
        }
        cols.push_back(std::move(col));
    }
    return cols;
}

std::vector<std::string> format_csv_values(
    std::span<const CsvColumn> columns,
    std::span<const MeasuringGroup> sample,
    const DiagCatalog* catalog) {
    std::vector<std::string> values;
    values.reserve(columns.size());

    for (const CsvColumn& col : columns) {
        std::string cell;
        if (col.field >= 1U) {
            const std::size_t field_idx = static_cast<std::size_t>(col.field) - 1U;
            for (const MeasuringGroup& grp : sample) {
                if (grp.group == col.group) {
                    if (field_idx < grp.fields.size()) {
                        cell = format_field_value(grp.fields.at(field_idx), catalog);
                    }
                    break;
                }
            }
        }
        values.push_back(std::move(cell));
    }

    return values;
}

std::filesystem::path next_run_path(const std::filesystem::path& base) {
    const std::string stem = to_lower(path_to_utf8(base.stem()));
    const std::string ext = to_lower(path_to_utf8(base.extension()));
    std::uint32_t last = 0U;
    std::error_code ec;
    const std::filesystem::path dir = base.has_parent_path() ? base.parent_path() : std::filesystem::path{"."};
    for (std::filesystem::directory_iterator it{dir, ec}, end; !ec && it != end; it.increment(ec)) {
        // Windows file names ignore case.
        const std::string name = to_lower(path_to_utf8(it->path().filename()));
        if (name == stem + ext) {
            last = std::max(last, 1U);
        } else if (name.size() > stem.size() + 1U + ext.size() && name.starts_with(stem + "_") && name.ends_with(ext)) {
            const char* first = name.data() + stem.size() + 1U;
            const char* stop = name.data() + name.size() - ext.size();
            std::uint32_t n = 0U;
            const auto parsed = std::from_chars(first, stop, n);
            if (parsed.ec == std::errc{} && parsed.ptr == stop && *first != '0' && n < 1'000'000U) {
                last = std::max(last, n);
            }
        }
    }
    if (last == 0U) {
        return base;
    }
    std::filesystem::path name = base.stem();
    name += "_" + std::to_string(last + 1U);
    name += base.extension();
    return base.parent_path() / name;
}

Result<DiagnosticCsvWriter> DiagnosticCsvWriter::open(
    const std::filesystem::path& path,
    std::span<const CsvColumn> columns,
    CsvFormat format) {
    if (columns.empty()) {
        return Error::invalid_input("Cannot open diagnostic CSV with zero columns");
    }
    DiagnosticCsvWriter out{std::ofstream{}, std::vector<CsvColumn>(columns.begin(), columns.end())};
    out.format_ = format;
    out.path_ = path;
    std::string header;
    if (format == CsvFormat::EcuxPlot) {
        std::vector<EcuxColumn> all;
        for (const CsvColumn& col : columns) {
            all.push_back(to_ecux_column(col));
        }
        const auto rpm = std::find_if(all.begin(), all.end(), [](const EcuxColumn& c) { return c.name == kEcuxRpm; });
        if (rpm == all.end()) {
            return Error::invalid_input("An ECUxPlot log needs Engine Speed (G28). Add it to the watched measurements.");
        }
        out.ecux_rpm_ = static_cast<std::size_t>(rpm - all.begin());
        out.ecux_has_data_.assign(all.size(), false);
        header = format_ecux_header(path_to_utf8(path.filename()), all);
    } else {
        header = format_csv_header(columns);
    }
    out.stream_.open(path, std::ios::binary | std::ios::trunc);
    if (!out.stream_) {
        return Error::io("Unable to create diagnostic CSV file: " + path_to_utf8(path));
    }
    out.stream_.write(header.data(), static_cast<std::streamsize>(header.size()));
    out.stream_.flush();
    if (!out.stream_.good()) {
        return Error::io("Failed writing header to diagnostic CSV file: " + path_to_utf8(path));
    }
    return out;
}

Done DiagnosticCsvWriter::write_row(double elapsed_sec, std::span<const std::string> values) {
    if (values.size() != columns_.size()) {
        return Error::invalid_input(
            "CSV row column count mismatch: expected " + std::to_string(columns_.size()) +
            ", got " + std::to_string(values.size()));
    }
    std::string row;
    if (format_ == CsvFormat::EcuxPlot) {
        if (to_ecux_number(values[ecux_rpm_]).empty()) {
            return ok(); // ECUxPlot cannot place a row without engine speed.
        }
        row = format_fixed(elapsed_sec, 3U);
        for (std::size_t i = 0U; i < values.size(); ++i) {
            const std::string number = to_ecux_number(values[i]);
            ecux_has_data_.at(i) = ecux_has_data_.at(i) || !number.empty();
            row.append("," + number);
        }
        row.push_back('\n');
    } else {
        row = format_csv_row(elapsed_sec, values);
    }
    stream_.write(row.data(), static_cast<std::streamsize>(row.size()));
    if (!stream_.good()) {
        return Error::io("Failed writing row to diagnostic CSV file");
    }
    ++rows_written_;
    return ok();
}

Done DiagnosticCsvWriter::write_sample(
    double elapsed_sec,
    std::span<const MeasuringGroup> sample,
    const DiagCatalog* catalog) {
    const auto values = format_csv_values(columns_, sample, catalog);
    return write_row(elapsed_sec, values);
}

Done DiagnosticCsvWriter::flush() {
    stream_.flush();
    if (!stream_.good()) {
        return Error::io("Failed flushing diagnostic CSV file");
    }
    return ok();
}

Done DiagnosticCsvWriter::finish() {
    MED9_TRY_DONE(flush());
    stream_.close();
    if (format_ != CsvFormat::EcuxPlot || rows_written_ == 0U) {
        return ok();
    }

    // ECUxPlot finds columns by name: empty ones and repeats only get in its way.
    std::vector<EcuxColumn> kept;
    std::vector<bool> keep(columns_.size(), false);
    const auto taken = [&](const std::string& name) {
        return name == "TIME" ||
               std::any_of(kept.begin(), kept.end(), [&](const EcuxColumn& k) { return k.name == name; });
    };
    bool changed = false;
    for (std::size_t i = 0U; i < columns_.size(); ++i) {
        EcuxColumn col = to_ecux_column(columns_.at(i));
        if (ecux_has_data_.at(i) && taken(col.name)) {
            // "... (spec.)" and "... (act.)" shorten to one name; the second keeps its full one.
            col.name = ecux_full_name(columns_.at(i));
            changed = true;
        }
        keep.at(i) = ecux_has_data_.at(i) && !taken(col.name);
        if (keep.at(i)) {
            kept.push_back(std::move(col));
        } else {
            changed = true;
        }
    }
    if (!changed) {
        return ok();
    }

    std::ifstream in(path_, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    const std::string content = text.str();
    // The data rows are the last rows_written_ lines, and hold only numbers and commas.
    std::vector<std::string_view> lines;
    for (std::size_t at = 0U; at < content.size();) {
        const std::size_t end = std::min(content.find('\n', at), content.size());
        lines.push_back(std::string_view{content}.substr(at, end - at));
        at = end + 1U;
    }
    if (!in || lines.size() < rows_written_) {
        return Error::io("Could not reread " + path_to_utf8(path_) + " to drop its empty columns");
    }

    std::string out = format_ecux_header(path_to_utf8(path_.filename()), kept);
    for (const std::string_view line : std::span{lines}.last(rows_written_)) {
        std::size_t column = 0U; // 0 is TIME
        for (std::size_t at = 0U; at <= line.size(); ++column) {
            const std::size_t end = std::min(line.find(',', at), line.size());
            if (column == 0U || keep.at(column - 1U)) {
                out.append(column == 0U ? "" : ",").append(line.substr(at, end - at));
            }
            at = end + 1U;
        }
        out.push_back('\n');
    }

    std::filesystem::path temp = path_;
    temp += ".tmp";
    {
        std::ofstream file(temp, std::ios::binary | std::ios::trunc);
        file.write(out.data(), static_cast<std::streamsize>(out.size()));
        file.flush();
        if (!file.good()) {
            return Error::io("Could not rewrite " + path_to_utf8(path_) + " without its empty columns");
        }
    }
    in.close();
    std::error_code ec;
    std::filesystem::rename(temp, path_, ec);
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        return Error::io("Could not replace " + path_to_utf8(path_) + ": " + ec.message());
    }
    return ok();
}

} // namespace med9::diag
