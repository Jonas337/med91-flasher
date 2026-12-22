#pragma once

#include "live_logic.hpp"

#include <QSettings>
#include <QString>

#include <string>
#include <vector>

namespace med9::ui {

// Per-user folder for settings.ini and presets.json (created on first use).
[[nodiscard]] QString config_dir();

[[nodiscard]] QSettings open_settings();

// Live Data presets in one JSON file, saved on every change.
class PresetStore {
public:
    explicit PresetStore(QString path);

    // Error text, or empty. A file that cannot be read is moved aside, never overwritten.
    [[nodiscard]] QString load();

    // Adds the preset, or replaces the one of the same name.
    [[nodiscard]] QString put(Preset preset);
    [[nodiscard]] QString remove(const std::string& name);

    [[nodiscard]] const Preset* find(const std::string& name) const noexcept;
    [[nodiscard]] const std::vector<Preset>& presets() const noexcept { return presets_; }

private:
    [[nodiscard]] QString save(std::vector<Preset> next);

    QString path_;
    std::vector<Preset> presets_;
};

} // namespace med9::ui
