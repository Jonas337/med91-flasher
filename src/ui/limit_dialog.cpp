#include "limit_dialog.hpp"
#include "ui_theme.hpp"

#include <QPushButton>
#include <QString>

#include <array>
#include <cstddef>
#include <optional>
#include <string>

namespace med9::ui {
namespace {

std::array<std::optional<double>*, 3> steps_of(Bound& bound) {
    return {&bound.yellow, &bound.orange, &bound.red};
}

} // namespace

LimitDialog::LimitDialog(const MeasuringItem& item, const Limit& current, QWidget* parent)
    : QDialog(parent),
      limit_(current),
      layout_(this),
      hint_label_(this),
      buttons_(QDialogButtonBox::Ok | QDialogButtonBox::Cancel | QDialogButtonBox::Reset, this) {
    setWindowTitle(QStringLiteral("Limits \u2014 %1").arg(to_qstring(item.name)));
    setMinimumWidth(440);

    auto* name = new QLabel(QStringLiteral("<b>%1</b>").arg(to_qstring(item.name).toHtmlEscaped()), this);
    layout_.addWidget(name, 0, 0, 1, 3);
    layout_.addWidget(new QLabel(QStringLiteral("Too low: falls to"), this), 1, 1);
    layout_.addWidget(new QLabel(QStringLiteral("Too high: rises to"), this), 1, 2);
    layout_.setColumnStretch(1, 1);
    layout_.setColumnStretch(2, 1);

    const std::array<QString, 3> names = {
        QStringLiteral("Yellow"), QStringLiteral("Orange"), QStringLiteral("Flashing red")};
    const std::array<AlertLevel, 3> levels = {AlertLevel::Yellow, AlertLevel::Orange, AlertLevel::Red};
    const auto lower = steps_of(limit_.lower);
    const auto upper = steps_of(limit_.upper);
    const QString placeholder = item.unit.empty()
        ? QStringLiteral("off")
        : QStringLiteral("off (%1)").arg(to_qstring(display_or_dash(item.unit)));
    for (std::size_t i = 0; i < names.size(); ++i) {
        const int row = static_cast<int>(i) + 2;
        auto* label = new QLabel(names.at(i), this);
        label->setStyleSheet(alert_style(levels.at(i), true) + QStringLiteral("padding: 3px 8px; border-radius: 3px;"));
        layout_.addWidget(label, row, 0);
        const auto place = [&](QLineEdit& edit, const std::optional<double>& value, int column) {
            edit.setPlaceholderText(placeholder);
            if (value.has_value()) {
                edit.setText(to_qstring(format_number(*value)));
            }
            layout_.addWidget(&edit, row, column);
        };
        place(lower_edits_.at(i), *lower.at(i), 1);
        place(upper_edits_.at(i), *upper.at(i), 2);
    }

    hint_label_.setWordWrap(true);
    apply_styled_label(hint_label_, {"Use one side or both. An empty field is off.", Tone::Neutral});
    layout_.addWidget(&hint_label_, 5, 0, 1, 3);

    buttons_.button(QDialogButtonBox::Reset)->setText(QStringLiteral("Clear All"));
    layout_.addWidget(&buttons_, 6, 0, 1, 3);
    QObject::connect(&buttons_, &QDialogButtonBox::accepted, this, [this] { accept(); });
    QObject::connect(&buttons_, &QDialogButtonBox::rejected, this, [this] { reject(); });
    QObject::connect(buttons_.button(QDialogButtonBox::Reset), &QPushButton::clicked, this, [this] {
        for (std::size_t i = 0; i < lower_edits_.size(); ++i) {
            lower_edits_.at(i).clear();
            upper_edits_.at(i).clear();
        }
    });
}

void LimitDialog::accept() {
    Limit next;
    const auto read = [this](std::array<QLineEdit, 3>& edits, Bound& bound) {
        const auto steps = steps_of(bound);
        for (std::size_t i = 0; i < edits.size(); ++i) {
            const std::string text = edits.at(i).text().trimmed().toStdString();
            if (text.empty()) {
                continue;
            }
            *steps.at(i) = parse_number(text);
            if (!steps.at(i)->has_value()) {
                apply_styled_label(hint_label_, {"\"" + text + "\" is not a number.", Tone::Error});
                edits.at(i).setFocus();
                return false;
            }
        }
        return true;
    };
    if (!read(lower_edits_, next.lower) || !read(upper_edits_, next.upper)) {
        return;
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
