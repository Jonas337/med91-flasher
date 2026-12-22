#include "limit_dialog.hpp"
#include "ui_theme.hpp"

#include <QPushButton>
#include <QString>

#include <array>
#include <optional>
#include <string>

namespace med9::ui {

LimitDialog::LimitDialog(const MeasuringItem& item, const Limit& current, QWidget* parent)
    : QDialog(parent),
      limit_(current),
      layout_(this),
      side_combo_(this),
      yellow_edit_(this),
      orange_edit_(this),
      red_edit_(this),
      hint_label_(this),
      buttons_(QDialogButtonBox::Ok | QDialogButtonBox::Cancel | QDialogButtonBox::Reset, this) {
    setWindowTitle(QStringLiteral("Limits \u2014 %1").arg(to_qstring(item.name)));
    setMinimumWidth(380);

    side_combo_.addItem(QStringLiteral("rises to or above"));
    side_combo_.addItem(QStringLiteral("falls to or below"));
    side_combo_.setCurrentIndex(current.side == LimitSide::Above ? 0 : 1);
    auto* name = new QLabel(QStringLiteral("<b>%1</b>").arg(to_qstring(item.name).toHtmlEscaped()), this);
    layout_.addRow(name);
    layout_.addRow(QStringLiteral("Alert when the value"), &side_combo_);

    struct Entry {
        QLineEdit* edit;
        const std::optional<double>* value;
        QString text;
        AlertLevel level;
    };
    const std::array<Entry, 3> entries = {{
        {&yellow_edit_, &current.yellow, QStringLiteral("Yellow"), AlertLevel::Yellow},
        {&orange_edit_, &current.orange, QStringLiteral("Orange"), AlertLevel::Orange},
        {&red_edit_, &current.red, QStringLiteral("Flashing red"), AlertLevel::Red},
    }};
    for (const Entry& e : entries) {
        if (e.value->has_value()) {
            e.edit->setText(to_qstring(format_number(**e.value)));
        }
        const std::string unit = display_or_dash(item.unit);
        e.edit->setPlaceholderText(
            item.unit.empty() ? QStringLiteral("off") : QStringLiteral("off (%1)").arg(to_qstring(unit)));
        auto* label = new QLabel(e.text, this);
        label->setStyleSheet(alert_style(e.level, true) + QStringLiteral("padding: 3px 8px; border-radius: 3px;"));
        layout_.addRow(label, e.edit);
    }

    hint_label_.setWordWrap(true);
    apply_styled_label(hint_label_, {"Leave a field empty to skip that step.", Tone::Neutral});
    layout_.addRow(&hint_label_);

    buttons_.button(QDialogButtonBox::Reset)->setText(QStringLiteral("Clear All"));
    layout_.addRow(&buttons_);
    QObject::connect(&buttons_, &QDialogButtonBox::accepted, this, [this] { accept(); });
    QObject::connect(&buttons_, &QDialogButtonBox::rejected, this, [this] { reject(); });
    QObject::connect(buttons_.button(QDialogButtonBox::Reset), &QPushButton::clicked, this, [this] {
        for (QLineEdit* edit : {&yellow_edit_, &orange_edit_, &red_edit_}) {
            edit->clear();
        }
    });
}

void LimitDialog::accept() {
    Limit next;
    next.side = side_combo_.currentIndex() == 0 ? LimitSide::Above : LimitSide::Below;
    for (const auto& [edit, value] : {std::pair{&yellow_edit_, &next.yellow}, std::pair{&orange_edit_, &next.orange},
                                      std::pair{&red_edit_, &next.red}}) {
        const std::string text = edit->text().trimmed().toStdString();
        if (text.empty()) {
            continue;
        }
        *value = parse_number(text);
        if (!value->has_value()) {
            apply_styled_label(hint_label_, {"\"" + text + "\" is not a number.", Tone::Error});
            edit->setFocus();
            return;
        }
    }
    const std::string problem = check_limit(next);
    if (!problem.empty()) {
        apply_styled_label(hint_label_, {problem, Tone::Error});
        return;
    }
    limit_ = next;
    QDialog::accept();
}

} // namespace med9::ui
