#pragma once

#include "live_logic.hpp"

#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QWidget>

namespace med9::ui {

// Edits the thresholds of one measurement.
class LimitDialog final : public QDialog {
public:
    LimitDialog(const MeasuringItem& item, const Limit& current, QWidget* parent = nullptr);

    [[nodiscard]] const Limit& limit() const noexcept { return limit_; }

protected:
    void accept() override;

private:
    Limit limit_;

    QFormLayout layout_;
    QComboBox side_combo_;
    QLineEdit yellow_edit_;
    QLineEdit orange_edit_;
    QLineEdit red_edit_;
    QLabel hint_label_;
    QDialogButtonBox buttons_;
};

} // namespace med9::ui
