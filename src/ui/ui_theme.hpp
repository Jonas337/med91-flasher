#pragma once

#include "live_logic.hpp"
#include "ui_format.hpp"

#include <QColor>
#include <QFont>
#include <QLabel>
#include <QString>

#include <string>
#include <string_view>

namespace med9::ui {

inline QString to_qstring(std::string_view sv) {
    return QString::fromUtf8(sv.data(), static_cast<int>(sv.size()));
}

inline QString tone_color_hex(Tone tone) {
    switch (tone) {
    case Tone::Neutral:
        return QStringLiteral("#222831");
    case Tone::Ok:
        return QStringLiteral("#157347");
    case Tone::Warning:
        return QStringLiteral("#9A5B00");
    case Tone::Error:
        return QStringLiteral("#B02A37");
    }
    return QStringLiteral("#222831");
}

inline void apply_styled_label(QLabel& label, const StyledText& st, bool bold = false) {
    label.setText(to_qstring(st.text));
    const QString weight = bold ? QStringLiteral("font-weight: 600;") : QStringLiteral("");
    label.setStyleSheet(QStringLiteral("color: %1; %2").arg(tone_color_hex(st.tone), weight));
}

// Limit colours. `flash_on` alternates while red.
inline QColor alert_background(AlertLevel level, bool flash_on) {
    switch (level) {
    case AlertLevel::None:
        return QColor(0xDF, 0xF3, 0xE4);
    case AlertLevel::Yellow:
        return QColor(0xFF, 0xE1, 0x4D);
    case AlertLevel::Orange:
        return QColor(0xFF, 0x8C, 0x1A);
    case AlertLevel::Red:
        return flash_on ? QColor(0xD9, 0x04, 0x29) : QColor(0x4A, 0x04, 0x10);
    }
    return {};
}

inline QColor alert_foreground(AlertLevel level) {
    return level == AlertLevel::Red ? QColor(Qt::white) : QColor(0x1B, 0x1B, 0x1B);
}

inline QString alert_style(AlertLevel level, bool flash_on) {
    return QStringLiteral("color: %1; background-color: %2; font-weight: 600; ")
        .arg(alert_foreground(level).name(), alert_background(level, flash_on).name());
}

inline QFont monospace_font() {
    QFont font(QStringLiteral("Consolas"));
    font.setStyleHint(QFont::Monospace);
    font.setPointSize(9);
    return font;
}

} // namespace med9::ui
