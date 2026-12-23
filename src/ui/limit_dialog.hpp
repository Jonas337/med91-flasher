#pragma once

#include "live_logic.hpp"

#include <QDialog>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QWidget>

#include <array>

namespace med9::ui {

// Edits the lower and upper thresholds of one measurement.
class LimitDialog final : public QDialog {
public:
    LimitDialog(const MeasuringItem& item, const Limit& current, QWidget* parent = nullptr);

    [[nodiscard]] const Limit& limit() const noexcept { return limit_; }

protected:
    void accept() override;

private:
    Limit limit_;

    QGridLayout layout_;
    // Yellow, orange, red.
    std::array<QLineEdit, 3> lower_edits_;
    std::array<QLineEdit, 3> upper_edits_;
    QLabel hint_label_;
    QDialogButtonBox buttons_;
};

} // namespace med9::ui
