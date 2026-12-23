#include "preset_store.hpp"
#include "ui_theme.hpp"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>

#include <algorithm>
#include <optional>
#include <utility>

namespace med9::ui {
namespace {

const QString kMemorySource = QStringLiteral("ram");

QJsonObject bound_to_json(const Bound& bound) {
    QJsonObject out;
    const auto put = [&](const QString& key, const std::optional<double>& v) {
        if (v.has_value()) {
            out[key] = *v;
        }
    };
    put(QStringLiteral("yellow"), bound.yellow);
    put(QStringLiteral("orange"), bound.orange);
    put(QStringLiteral("red"), bound.red);
    return out;
}

Bound bound_from_json(const QJsonObject& json) {
    const auto get = [&](const QString& key) {
        const QJsonValue v = json.value(key);
        return v.isDouble() ? std::optional<double>{v.toDouble()} : std::nullopt;
    };
    Bound out;
    out.yellow = get(QStringLiteral("yellow"));
    out.orange = get(QStringLiteral("orange"));
    out.red = get(QStringLiteral("red"));
    return out;
}

QJsonObject limit_to_json(const Limit& limit) {
    QJsonObject out;
    if (limit.lower.is_set()) {
        out[QStringLiteral("lower")] = bound_to_json(limit.lower);
    }
    if (limit.upper.is_set()) {
        out[QStringLiteral("upper")] = bound_to_json(limit.upper);
    }
    return out;
}

Limit limit_from_json(const QJsonObject& json) {
    Limit out;
    out.lower = bound_from_json(json.value(QStringLiteral("lower")).toObject());
    out.upper = bound_from_json(json.value(QStringLiteral("upper")).toObject());
    // The first version had one side only: {"when": "above" | "below", "yellow": ..., ...}.
    const QString when = json.value(QStringLiteral("when")).toString();
    if (!when.isEmpty()) {
        (when == QStringLiteral("below") ? out.lower : out.upper) = bound_from_json(json);
    }
    return out;
}

QJsonObject preset_to_json(const Preset& preset) {
    QJsonArray items;
    for (const WatchItem& w : preset.items) {
        QJsonObject item;
        item[QStringLiteral("name")] = to_qstring(w.item.name);
        item[QStringLiteral("unit")] = to_qstring(w.item.unit);
        item[QStringLiteral("group")] = w.item.group;
        item[QStringLiteral("field")] = w.item.field;
        if (w.limit.is_set()) {
            item[QStringLiteral("limit")] = limit_to_json(w.limit);
        }
        items.append(item);
    }
    QJsonObject out;
    out[QStringLiteral("name")] = to_qstring(preset.name);
    if (preset.source == LiveSource::Memory) {
        out[QStringLiteral("source")] = kMemorySource;
    }
    out[QStringLiteral("measurements")] = items;
    return out;
}

Preset preset_from_json(const QJsonObject& json) {
    Preset out;
    out.name = json.value(QStringLiteral("name")).toString().toStdString();
    if (json.value(QStringLiteral("source")).toString() == kMemorySource) {
        out.source = LiveSource::Memory;
    }
    const int max_field = out.source == LiveSource::Memory ? 255 : 4;
    for (const QJsonValue& value : json.value(QStringLiteral("measurements")).toArray()) {
        const QJsonObject item = value.toObject();
        WatchItem w;
        w.item.name = item.value(QStringLiteral("name")).toString().toStdString();
        w.item.unit = item.value(QStringLiteral("unit")).toString().toStdString();
        w.item.group = static_cast<std::uint8_t>(std::clamp(item.value(QStringLiteral("group")).toInt(), 0, 255));
        w.item.field = static_cast<std::uint8_t>(std::clamp(item.value(QStringLiteral("field")).toInt(), 0, max_field));
        w.limit = limit_from_json(item.value(QStringLiteral("limit")).toObject());
        if (!w.item.name.empty()) {
            out.items.push_back(std::move(w));
        }
    }
    return out;
}

} // namespace

QString config_dir() {
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    static_cast<void>(QDir().mkpath(dir));
    return dir;
}

QSettings open_settings() {
    return QSettings(config_dir() + QStringLiteral("/settings.ini"), QSettings::IniFormat);
}

PresetStore::PresetStore(QString path) : path_(std::move(path)) {}

QString PresetStore::load() {
    presets_.clear();
    QFile file(path_);
    if (!file.exists()) {
        return {};
    }
    QJsonParseError error{};
    QJsonDocument doc;
    if (file.open(QIODevice::ReadOnly)) {
        doc = QJsonDocument::fromJson(file.readAll(), &error);
        file.close();
    }
    if (!doc.isObject()) {
        const QString aside = path_ + QStringLiteral(".unreadable");
        static_cast<void>(QFile::remove(aside));
        static_cast<void>(QFile::rename(path_, aside));
        return QStringLiteral("The presets file could not be read and was kept as %1.").arg(aside);
    }
    for (const QJsonValue& value : doc.object().value(QStringLiteral("presets")).toArray()) {
        Preset preset = preset_from_json(value.toObject());
        if (!preset.name.empty() && find(preset.name) == nullptr) {
            presets_.push_back(std::move(preset));
        }
    }
    return {};
}

QString PresetStore::put(Preset preset) {
    std::vector<Preset> next = presets_;
    const auto it = std::find_if(next.begin(), next.end(), [&](const Preset& p) {
        return ascii_iequals(p.name, preset.name);
    });
    if (it != next.end()) {
        *it = std::move(preset);
    } else {
        next.push_back(std::move(preset));
    }
    return save(std::move(next));
}

QString PresetStore::remove(const std::string& name) {
    std::vector<Preset> next = presets_;
    next.erase(
        std::remove_if(next.begin(), next.end(), [&](const Preset& p) { return ascii_iequals(p.name, name); }),
        next.end());
    return save(std::move(next));
}

const Preset* PresetStore::find(const std::string& name) const noexcept {
    const auto it = std::find_if(presets_.begin(), presets_.end(), [&](const Preset& p) {
        return ascii_iequals(p.name, name);
    });
    return it == presets_.end() ? nullptr : &*it;
}

QString PresetStore::save(std::vector<Preset> next) {
    QJsonArray list;
    for (const Preset& preset : next) {
        list.append(preset_to_json(preset));
    }
    QJsonObject root;
    root[QStringLiteral("version")] = 1;
    root[QStringLiteral("presets")] = list;
    // QSaveFile replaces the old file only once the new one is complete.
    QSaveFile file(path_);
    if (!file.open(QIODevice::WriteOnly) || file.write(QJsonDocument(root).toJson()) < 0 || !file.commit()) {
        return QStringLiteral("Could not save the presets to %1: %2").arg(path_, file.errorString());
    }
    presets_ = std::move(next);
    return {};
}

} // namespace med9::ui
