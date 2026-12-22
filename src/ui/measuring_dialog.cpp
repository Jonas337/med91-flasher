#include "measuring_dialog.hpp"
#include "limit_dialog.hpp"
#include "ui_theme.hpp"

#include <QBrush>
#include <QClipboard>
#include <QDateTime>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHeaderView>
#include <QInputDialog>
#include <QItemSelectionModel>
#include <QKeySequence>
#include <QMessageBox>
#include <QSignalBlocker>
#include <QStringList>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdio>

namespace med9::ui {

namespace {

constexpr int kWatchColumns = 3;
constexpr int kLimitsColumn = 2;
constexpr qint64 kFlashHalfPeriodMs = 250;
constexpr qint64 kRecordPendingMaxMs = 5000;

const QString kPresetKey = QStringLiteral("live/preset");
const QString kSourceKey = QStringLiteral("live/source");
const QString kLogDirKey = QStringLiteral("live/log_dir");
const QString kFormatKey = QStringLiteral("live/log_format");

bool items_equal(const std::vector<MeasuringItem>& a, const std::vector<MeasuringItem>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].group != b[i].group || a[i].field != b[i].field ||
            a[i].name != b[i].name || a[i].unit != b[i].unit || a[i].spec != b[i].spec) {
            return false;
        }
    }
    return true;
}

bool rows_same_shape(const std::vector<MeasuringRow>& a, const std::vector<MeasuringRow>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].group != b[i].group || a[i].field != b[i].field || a[i].name != b[i].name) {
            return false;
        }
    }
    return true;
}

bool rows_equal(const std::vector<MeasuringRow>& a, const std::vector<MeasuringRow>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].group != b[i].group || a[i].field != b[i].field || a[i].name != b[i].name ||
            a[i].value_text != b[i].value_text || a[i].unit != b[i].unit || a[i].spec != b[i].spec) {
            return false;
        }
    }
    return true;
}

// False for a moment after switching presets, while the old list is still being polled.
bool rows_match_items(const std::vector<MeasuringRow>& rows, const std::vector<WatchItem>& items) {
    return std::equal(
        rows.begin(), rows.end(), items.begin(), items.end(), [](const MeasuringRow& row, const WatchItem& w) {
            return row.group == w.item.group && row.field == w.item.field && row.name == w.item.name;
        });
}

std::string join_names(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& name : names) {
        out += (out.empty() ? "" : ", ") + name;
    }
    return out;
}

MeasuringRow make_empty_row(const MeasuringItem& item) {
    MeasuringRow row;
    row.group = item.group;
    row.field = item.field;
    row.name = item.name;
    row.unit = item.unit;
    row.spec = item.spec;
    return row;
}

} // namespace

AvailableMeasurementsModel::AvailableMeasurementsModel(QObject* parent)
    : QAbstractListModel(parent) {}

int AvailableMeasurementsModel::rowCount(const QModelIndex& parent) const {
    if (parent.isValid()) {
        return 0;
    }
    return static_cast<int>(items_.size());
}

QVariant AvailableMeasurementsModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() < 0) {
        return {};
    }
    const auto row_idx = static_cast<std::size_t>(index.row());
    if (row_idx >= items_.size()) {
        return {};
    }
    const MeasuringItem& item = items_[row_idx];
    if (role == Qt::DisplayRole) {
        return to_qstring(item.name);
    }
    if (role == Qt::ToolTipRole && !item.spec.empty()) {
        return to_qstring(item.spec);
    }
    return {};
}

void AvailableMeasurementsModel::set_items(std::vector<MeasuringItem> items) {
    if (items_equal(items_, items)) {
        return;
    }
    beginResetModel();
    items_ = std::move(items);
    endResetModel();
}

const MeasuringItem* AvailableMeasurementsModel::item_at(int row) const noexcept {
    if (row < 0) {
        return nullptr;
    }
    const auto idx = static_cast<std::size_t>(row);
    if (idx >= items_.size()) {
        return nullptr;
    }
    return &items_[idx];
}

void AlertDelegate::initStyleOption(QStyleOptionViewItem* option, const QModelIndex& index) const {
    QStyledItemDelegate::initStyleOption(option, index);
    if (index.data(Qt::BackgroundRole).isValid()) {
        option->state &= ~QStyle::State_Selected;
    }
}

MeasuringTableModel::MeasuringTableModel(QObject* parent)
    : QAbstractTableModel(parent) {}

int MeasuringTableModel::rowCount(const QModelIndex& parent) const {
    if (parent.isValid()) {
        return 0;
    }
    return static_cast<int>(rows_.size());
}

int MeasuringTableModel::columnCount(const QModelIndex& parent) const {
    if (parent.isValid()) {
        return 0;
    }
    return kWatchColumns;
}

QVariant MeasuringTableModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() < 0) {
        return {};
    }
    const auto row_idx = static_cast<std::size_t>(index.row());
    if (row_idx >= rows_.size()) {
        return {};
    }
    const MeasuringRow& row = rows_[row_idx];
    if (role == Qt::DisplayRole) {
        switch (index.column()) {
        case 0:
            return to_qstring(display_or_dash(row.name));
        case 1:
            return to_qstring(format_measuring_value(row.value_text, row.unit));
        case kLimitsColumn:
            return row_idx < limits_.size() ? to_qstring(limits_[row_idx]) : QString();
        default:
            return {};
        }
    }
    const AlertLevel alert = row_idx < alerts_.size() ? alerts_[row_idx] : AlertLevel::None;
    if (alert != AlertLevel::None && role == Qt::BackgroundRole) {
        return QBrush(alert_background(alert, flash_on_)); // Item views want a brush, not a colour.
    }
    if (alert != AlertLevel::None && role == Qt::ForegroundRole) {
        return QBrush(alert_foreground(alert));
    }
    if (role == Qt::ToolTipRole && !row.spec.empty()) {
        return to_qstring(row.spec);
    }
    if (role == Qt::TextAlignmentRole) {
        if (index.column() == 1) {
            return static_cast<int>(Qt::AlignRight | Qt::AlignVCenter);
        }
        return static_cast<int>(Qt::AlignLeft | Qt::AlignVCenter);
    }
    if (role == Qt::FontRole && index.column() == 1) {
        QFont font = monospace_font();
        font.setPointSize(12);
        font.setBold(alert != AlertLevel::None);
        return font;
    }
    return {};
}

QVariant MeasuringTableModel::headerData(
    int section,
    Qt::Orientation orientation,
    int role) const {
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole) {
        return {};
    }
    switch (section) {
    case 0:
        return QStringLiteral("Measurement");
    case 1:
        return QStringLiteral("Value");
    case kLimitsColumn:
        return QStringLiteral("Limits");
    default:
        return {};
    }
}

bool MeasuringTableModel::set_rows(const std::vector<MeasuringRow>& rows) {
    if (rows_equal(rows_, rows)) {
        return false;
    }
    if (rows_same_shape(rows_, rows) && !rows.empty()) {
        rows_ = rows;
        emit dataChanged(
            index(0, 0),
            index(static_cast<int>(rows_.size()) - 1, kWatchColumns - 1),
            {Qt::DisplayRole});
        return true;
    }
    beginResetModel();
    rows_ = rows;
    endResetModel();
    return true;
}

void MeasuringTableModel::set_limits(const std::vector<WatchItem>& items) {
    std::vector<std::string> next;
    next.reserve(items.size());
    for (const WatchItem& w : items) {
        next.push_back(format_limit(w.limit));
    }
    if (next == limits_) {
        return;
    }
    limits_ = std::move(next);
    if (!rows_.empty()) {
        emit dataChanged(index(0, kLimitsColumn), index(static_cast<int>(rows_.size()) - 1, kLimitsColumn));
    }
}

void MeasuringTableModel::set_alerts(std::vector<AlertLevel> levels, bool flash_on) {
    const bool any_red = std::find(levels.begin(), levels.end(), AlertLevel::Red) != levels.end();
    if (levels == alerts_ && (!any_red || flash_on == flash_on_)) {
        return;
    }
    alerts_ = std::move(levels);
    flash_on_ = flash_on;
    if (!rows_.empty()) {
        emit dataChanged(
            index(0, 0),
            index(static_cast<int>(rows_.size()) - 1, kWatchColumns - 1),
            {Qt::BackgroundRole, Qt::ForegroundRole, Qt::FontRole});
    }
}

MeasuringDialog::MeasuringDialog(Engine& engine, QWidget* parent)
    : QDialog(parent),
      engine_(engine),
      presets_(config_dir() + QStringLiteral("/presets.json")),
      available_model_(nullptr),
      watch_model_(nullptr),
      root_layout_(this),
      top_bar_(this),
      top_layout_(&top_bar_),
      search_label_(QStringLiteral("Search:"), &top_bar_),
      search_edit_(&top_bar_),
      blocks_card_(&top_bar_),
      blocks_layout_(&blocks_card_),
      blocks_title_label_(QStringLiteral("Measuring Blocks:"), &blocks_card_),
      blocks_value_label_(QStringLiteral("0"), &blocks_card_),
      rate_card_(&top_bar_),
      rate_layout_(&rate_card_),
      rate_title_label_(QStringLiteral("Sample Rate:"), &rate_card_),
      rate_value_label_(QStringLiteral("\u2014"), &rate_card_),
      rate_unit_label_(QStringLiteral("Hz"), &rate_card_),
      alert_banner_(this),
      panes_bar_(this),
      panes_layout_(&panes_bar_),
      left_pane_(&panes_bar_),
      left_layout_(&left_pane_),
      source_bar_(&left_pane_),
      source_layout_(&source_bar_),
      blocks_source_btn_(QStringLiteral("Measuring Blocks"), &source_bar_),
      memory_source_btn_(QStringLiteral("RAM"), &source_bar_),
      available_header_(QStringLiteral("Available \u2014 double-click to watch"), &left_pane_),
      available_list_(&left_pane_),
      right_pane_(&panes_bar_),
      right_layout_(&right_pane_),
      watch_header_(QStringLiteral("Watching (live)"), &right_pane_),
      preset_bar_(&right_pane_),
      preset_layout_(&preset_bar_),
      preset_label_(QStringLiteral("Preset:"), &preset_bar_),
      preset_combo_(&preset_bar_),
      preset_save_btn_(QStringLiteral("Save"), &preset_bar_),
      preset_save_as_btn_(QStringLiteral("Save As..."), &preset_bar_),
      preset_delete_btn_(QStringLiteral("Delete"), &preset_bar_),
      watch_table_(&right_pane_),
      delete_shortcut_(QKeySequence::Delete, &watch_table_),
      record_bar_(this),
      record_layout_(&record_bar_),
      start_stop_btn_(QStringLiteral("Start"), &record_bar_),
      record_btn_(&record_bar_),
      log_file_btn_(&record_bar_),
      format_label_(QStringLiteral("Format:"), &record_bar_),
      format_combo_(&record_bar_),
      turbo_check_(QStringLiteral("Turbo"), &record_bar_),
      list_bar_(&right_pane_),
      list_layout_(&list_bar_),
      limits_btn_(QStringLiteral("Limits..."), &list_bar_),
      remove_btn_(QStringLiteral("Remove Selected"), &list_bar_),
      copy_btn_(QStringLiteral("Copy"), &list_bar_),
      status_bar_(this),
      status_layout_(&status_bar_),
      status_label_(QStringLiteral("Double-click a measurement on the left to watch it live."), &status_bar_),
      meta_label_(&status_bar_) {
    setWindowTitle(QStringLiteral("Live Data \u2014 MED9.1 Flasher"));
    resize(960, 620);
    setMinimumSize(760, 480);

    root_layout_.setContentsMargins(12, 12, 12, 12);
    root_layout_.setSpacing(10);

    // Top bar: Search input + Sample Rate card.
    top_layout_.setContentsMargins(0, 0, 0, 0);
    top_layout_.setSpacing(8);
    search_edit_.setPlaceholderText(QStringLiteral("Filter measurements by name..."));
    search_edit_.setClearButtonEnabled(true);

    rate_card_.setFrameShape(QFrame::StyledPanel);
    rate_card_.setToolTip(
        QStringLiteral("Measured live ECU sample rate (reads per second). Higher is faster."));
    rate_layout_.setContentsMargins(10, 4, 10, 4);
    rate_layout_.setSpacing(6);
    QFont rate_font = monospace_font();
    rate_font.setPointSize(11);
    rate_font.setBold(true);
    rate_value_label_.setFont(rate_font);
    rate_value_label_.setMinimumWidth(44);
    rate_value_label_.setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    blocks_card_.setFrameShape(QFrame::StyledPanel);
    blocks_layout_.setContentsMargins(10, 4, 10, 4);
    blocks_layout_.setSpacing(6);
    blocks_value_label_.setFont(rate_font);
    blocks_value_label_.setMinimumWidth(24);
    blocks_value_label_.setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    blocks_layout_.addWidget(&blocks_title_label_);
    blocks_layout_.addWidget(&blocks_value_label_);
    rate_layout_.addWidget(&rate_title_label_);
    rate_layout_.addWidget(&rate_value_label_);
    rate_layout_.addWidget(&rate_unit_label_);

    top_layout_.addWidget(&search_label_);
    top_layout_.addWidget(&search_edit_, 1);
    top_layout_.addSpacing(8);
    top_layout_.addWidget(&blocks_card_);
    top_layout_.addWidget(&rate_card_);

    // Limit banner.
    QFont banner_font = alert_banner_.font();
    banner_font.setPointSize(18);
    banner_font.setBold(true);
    alert_banner_.setFont(banner_font);
    alert_banner_.setAlignment(Qt::AlignCenter);
    alert_banner_.setMinimumHeight(52);
    alert_banner_.setVisible(false);

    // Split panes.
    panes_layout_.setContentsMargins(0, 0, 0, 0);
    panes_layout_.setSpacing(12);

    left_layout_.setContentsMargins(0, 0, 0, 0);
    left_layout_.setSpacing(5);
    available_list_.setModel(&available_model_);
    available_list_.setUniformItemSizes(true);
    available_list_.setSelectionMode(QAbstractItemView::SingleSelection);
    available_list_.setEditTriggers(QAbstractItemView::NoEditTriggers);
    source_layout_.setContentsMargins(0, 0, 0, 0);
    source_layout_.setSpacing(0);
    for (QPushButton* btn : {&blocks_source_btn_, &memory_source_btn_}) {
        btn->setCheckable(true);
        btn->setStyleSheet(QStringLiteral("QPushButton:checked { font-weight: 600; color: white; background-color: #2F6FB0; }"));
        source_layout_.addWidget(btn, 1);
    }
    blocks_source_btn_.setToolTip(QStringLiteral("Read the ECU's measuring blocks. Works with every ECU."));
    memory_source_btn_.setToolTip(QStringLiteral(
        "Read values straight from the ECU's memory: many values with one request, in finer steps.\n"
        "Only for ECU software whose addresses are known."));
    left_layout_.addWidget(&source_bar_);
    left_layout_.addWidget(&available_header_);
    left_layout_.addWidget(&available_list_, 1);

    right_layout_.setContentsMargins(0, 0, 0, 0);
    right_layout_.setSpacing(5);
    watch_table_.setModel(&watch_model_);
    watch_table_.setItemDelegate(&alert_delegate_);
    watch_table_.setAlternatingRowColors(true);
    watch_table_.setSelectionBehavior(QAbstractItemView::SelectRows);
    watch_table_.setSelectionMode(QAbstractItemView::ExtendedSelection);
    watch_table_.setEditTriggers(QAbstractItemView::NoEditTriggers);
    watch_table_.verticalHeader()->setVisible(false);
    watch_table_.verticalHeader()->setDefaultSectionSize(28);
    watch_table_.horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    watch_table_.horizontalHeader()->setSectionResizeMode(1, QHeaderView::Interactive);
    watch_table_.horizontalHeader()->setSectionResizeMode(kLimitsColumn, QHeaderView::ResizeToContents);
    watch_table_.setColumnWidth(1, 130);
    delete_shortcut_.setContext(Qt::WidgetShortcut);
    preset_layout_.setContentsMargins(0, 0, 0, 0);
    preset_layout_.setSpacing(6);
    preset_combo_.setToolTip(
        QStringLiteral("Switch to another list of measurements and limits. Works while live data is running."));
    preset_layout_.addWidget(&preset_label_);
    preset_layout_.addWidget(&preset_combo_, 1);
    preset_layout_.addWidget(&preset_save_btn_);
    preset_layout_.addWidget(&preset_save_as_btn_);
    preset_layout_.addWidget(&preset_delete_btn_);
    list_layout_.setContentsMargins(0, 0, 0, 0);
    list_layout_.setSpacing(6);
    limits_btn_.setToolTip(
        QStringLiteral("Set when the selected measurement turns yellow, orange, and flashing red: too low, "
                       "too high, or both. Double-clicking a row does the same."));
    preset_save_btn_.setToolTip(QStringLiteral("Save the measurements and their limits in this preset."));
    preset_save_as_btn_.setToolTip(QStringLiteral("Save the measurements and their limits as a new preset."));
    copy_btn_.setToolTip(QStringLiteral("Copy watched values to the clipboard (tab-separated)."));
    list_layout_.addWidget(&limits_btn_);
    list_layout_.addWidget(&remove_btn_);
    list_layout_.addWidget(&copy_btn_);
    list_layout_.addStretch(1);
    right_layout_.addWidget(&watch_header_);
    right_layout_.addWidget(&preset_bar_);
    right_layout_.addWidget(&watch_table_, 1);
    right_layout_.addWidget(&list_bar_);

    panes_layout_.addWidget(&left_pane_, 10);
    panes_layout_.addWidget(&right_pane_, 14);

    // Live data and recording.
    record_layout_.setContentsMargins(0, 0, 0, 0);
    record_layout_.setSpacing(8);
    start_stop_btn_.setMinimumWidth(88);
    start_stop_btn_.setStyleSheet(QStringLiteral("QPushButton { font-weight: 600; }"));
    record_btn_.setMinimumWidth(130);
    record_btn_.setToolTip(
        QStringLiteral("Record a run. Each press starts the next file: log.csv, log_2.csv, log_3.csv, ...\n"
                       "Existing files are never overwritten."));
    log_file_btn_.setToolTip(QStringLiteral("Choose the name and folder for the recordings."));
    format_combo_.addItem(QStringLiteral("Original"));
    format_combo_.addItem(QStringLiteral("ECUxPlot"));
    format_combo_.setToolTip(
        QStringLiteral("Original: the layout of earlier versions.\n"
                       "ECUxPlot: opens in ECUxPlot without converting. Needs Engine Speed (G28) in the list."));
    turbo_check_.setChecked(true);
    turbo_check_.setToolTip(
        QStringLiteral("Request faster ECU reply timing (KWP2000 0x83). "
                       "Falls back to standard speed if the ECU declines."));
    record_layout_.addWidget(&start_stop_btn_);
    record_layout_.addWidget(&record_btn_);
    record_layout_.addWidget(&log_file_btn_);
    record_layout_.addSpacing(6);
    record_layout_.addWidget(&format_label_);
    record_layout_.addWidget(&format_combo_);
    record_layout_.addStretch(1);
    record_layout_.addWidget(&turbo_check_);

    // Status bar.
    status_layout_.setContentsMargins(0, 0, 0, 0);
    status_layout_.setSpacing(12);
    status_label_.setWordWrap(true);
    meta_label_.setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    status_layout_.addWidget(&status_label_, 1);
    status_layout_.addWidget(&meta_label_);

    root_layout_.addWidget(&top_bar_);
    root_layout_.addWidget(&alert_banner_);
    root_layout_.addWidget(&panes_bar_, 1);
    root_layout_.addWidget(&record_bar_);
    root_layout_.addWidget(&status_bar_);

    QObject::connect(&search_edit_, &QLineEdit::textChanged, this, [this](const QString&) {
        refresh_available_list();
    });
    QObject::connect(&available_list_, &QListView::activated, this, [this](const QModelIndex& idx) {
        on_available_activated(idx);
    });
    QObject::connect(&start_stop_btn_, &QPushButton::clicked, this, [this] { on_start_stop(); });
    QObject::connect(&record_btn_, &QPushButton::clicked, this, [this] { on_record(); });
    QObject::connect(&log_file_btn_, &QPushButton::clicked, this, [this] { choose_log_file(); });
    QObject::connect(&format_combo_, &QComboBox::activated, this, [](int index) {
        open_settings().setValue(kFormatKey, index);
    });
    QObject::connect(&blocks_source_btn_, &QPushButton::clicked, this, [this] {
        on_source_clicked(LiveSource::MeasuringBlocks);
    });
    QObject::connect(&memory_source_btn_, &QPushButton::clicked, this, [this] { on_source_clicked(LiveSource::Memory); });
    QObject::connect(&preset_combo_, &QComboBox::activated, this, [this](int index) { on_preset_chosen(index); });
    QObject::connect(&preset_save_btn_, &QPushButton::clicked, this, [this] { on_save_preset(); });
    QObject::connect(&preset_save_as_btn_, &QPushButton::clicked, this, [this] { on_save_preset_as(); });
    QObject::connect(&preset_delete_btn_, &QPushButton::clicked, this, [this] { on_delete_preset(); });
    QObject::connect(&limits_btn_, &QPushButton::clicked, this, [this] {
        edit_limit(watch_table_.currentIndex().isValid() ? watch_table_.currentIndex().row() : 0);
    });
    QObject::connect(&watch_table_, &QTableView::doubleClicked, this, [this](const QModelIndex& idx) {
        edit_limit(idx.row());
    });
    QObject::connect(&copy_btn_, &QPushButton::clicked, this, [this] { on_copy_values(); });
    QObject::connect(&remove_btn_, &QPushButton::clicked, this, [this] { on_remove_selected(); });
    QObject::connect(&delete_shortcut_, &QShortcut::activated, this, [this] { on_remove_selected(); });

    // Enter in the search box must not press a button.
    for (QPushButton* btn : findChildren<QPushButton*>()) {
        btn->setAutoDefault(false);
    }

    alert_clock_.start();
    const QSettings settings = open_settings();
    format_combo_.setCurrentIndex(settings.value(kFormatKey, 0).toInt() == 1 ? 1 : 0);
    set_log_path({});
    const QString problem = presets_.load();
    if (!problem.isEmpty()) {
        show_notice(problem.toStdString(), Tone::Warning);
    }
    use_source(settings.value(kSourceKey).toString() == QStringLiteral("ram") ? LiveSource::Memory : LiveSource::MeasuringBlocks);
    apply_preset(settings.value(kPresetKey).toString().toStdString());
}

const std::vector<MeasuringItem>& MeasuringDialog::available_items() const noexcept {
    return source_ == LiveSource::Memory ? memory_available_ : all_available_;
}

void MeasuringDialog::show_source() {
    const bool memory = source_ == LiveSource::Memory;
    blocks_source_btn_.setChecked(!memory);
    memory_source_btn_.setChecked(memory);
    blocks_title_label_.setText(memory ? QStringLiteral("RAM Requests:") : QStringLiteral("Measuring Blocks:"));
    refresh_available_list();
}

void MeasuringDialog::use_source(LiveSource source) {
    if (source != source_) {
        SavedList leaving{std::move(watched_items_), std::move(active_preset_), preset_modified_};
        source_ = source;
        watched_items_ = std::move(other_list_.items);
        active_preset_ = std::move(other_list_.preset);
        preset_modified_ = other_list_.modified;
        other_list_ = std::move(leaving);
        open_settings().setValue(
            kSourceKey, source_ == LiveSource::Memory ? QStringLiteral("ram") : QStringLiteral("blocks"));
    }
    show_source();
}

void MeasuringDialog::restart_with_new_list(bool restart) {
    if (is_measuring_ || start_pending_) {
        // The ECU is polled for a fixed list, so changing it means a quick stop and start.
        const bool was_live = !stop_pending_;
        stop_measuring_if_active();
        restart_after_stop_ = was_live && restart;
    }
}

void MeasuringDialog::on_source_clicked(LiveSource source) {
    if (source == source_ || recording_) {
        show_source();
        return;
    }
    use_source(source);
    std::string carried;
    if (watched_items_.empty() && !other_list_.items.empty() && !available_items().empty()) {
        // First visit: start with the same measurements and limits.
        ResolvedPreset same = resolve_preset(Preset{{}, other_list_.items, source_}, available_items());
        carried = "Took over " + std::to_string(same.items.size()) + " of " +
            std::to_string(other_list_.items.size()) + " measurements with their limits.";
        watched_items_ = std::move(same.items);
        preset_modified_ = false;
    }
    restart_with_new_list(!watched_items_.empty());
    watch_items_changed(preset_modified_);
    remap_watched_for_catalog(); // The ECU may have been identified since this list was left.
    open_settings().setValue(kPresetKey, to_qstring(active_preset_));
    if (source_ == LiveSource::Memory && memory_available_.empty()) {
        show_notice(memory_note_.empty() ? std::string{"No RAM addresses are known for this ECU."} : memory_note_, Tone::Warning);
    } else if (!carried.empty()) {
        show_notice(std::move(carried), Tone::Neutral);
    }
}

void MeasuringDialog::show_notice(std::string text, Tone tone) {
    local_notice_ = std::move(text);
    local_notice_tone_ = tone;
    apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
}

void MeasuringDialog::open_and_sync(const Snapshot& snap) {
    apply_snapshot(snap);
    show();
    raise();
    activateWindow();
    search_edit_.setFocus();
    if (!snap.has_identity && snap.gates.can_identify) {
        identify_pending_ = true;
        identify_posted_cmd_seq_ = snap.completed_cmd_seq;
        show_notice("Identifying ECU (read-only) to match measurement labels...", Tone::Neutral);
        engine_.post(CmdIdentify{});
    }
}

void MeasuringDialog::apply_snapshot(const Snapshot& snap) {
    const bool was_measuring = is_measuring_;
    const bool was_identifying = (last_activity_ == Activity::Identifying);
    const bool identity_arrived = snap.has_identity && !last_has_identity_;
    const bool error_changed = !snap.last_error.empty() && snap.last_error != last_error_;

    is_measuring_ = (snap.activity == Activity::Measuring);
    can_measure_ = snap.gates.can_measure;

    if (start_pending_) {
        if (snap.activity != Activity::Idle || snap.completed_cmd_seq > start_posted_cmd_seq_) {
            start_pending_ = false;
        }
    }
    if (!is_measuring_ && !start_pending_) {
        stop_pending_ = false;
    }

    recording_ = snap.csv_recording_active;
    if (record_pending_ != RecordPending::None) {
        const qint64 waited = record_pending_timer_.elapsed();
        const bool live = is_measuring_ || start_pending_;
        const bool settled = record_pending_ == RecordPending::Starting
            ? (recording_ || !live || (waited > 300 && !snap.last_error.empty()))
            : (!recording_ || !live);
        if (settled || waited > kRecordPendingMaxMs) {
            record_pending_ = RecordPending::None;
        }
    }

    if (is_measuring_ && !was_measuring) {
        rate_timer_.restart();
        last_sample_count_ = snap.measuring_samples;
        rate_samples_ = 0U;
        last_rate_hz_ = 0.0;
        rate_value_label_.setText(QStringLiteral("\u2014"));
        local_notice_.clear();
    } else if (!is_measuring_ && was_measuring) {
        last_rate_hz_ = 0.0;
        rate_samples_ = 0U;
        rate_value_label_.setText(QStringLiteral("\u2014"));
        local_notice_.clear();
    }

    const bool identify_finished =
        (was_identifying && snap.activity == Activity::Idle) ||
        identity_arrived ||
        (identify_pending_ && snap.activity == Activity::Idle &&
         snap.completed_cmd_seq > identify_posted_cmd_seq_);
    if (identify_finished) {
        identify_pending_ = false;
        local_notice_.clear();
    } else if (identify_pending_ && snap.activity != Activity::Idle) {
        identify_pending_ = false;
    }
    if (error_changed) {
        local_notice_.clear();
    }

    last_activity_ = snap.activity;
    last_has_identity_ = snap.has_identity;
    last_error_ = snap.last_error;

    memory_note_ = snap.memory_note;
    const bool blocks_changed = !items_equal(all_available_, snap.available_measurements);
    const bool memory_changed = !items_equal(memory_available_, snap.available_memory);
    if (blocks_changed || memory_changed) {
        all_available_ = snap.available_measurements;
        memory_available_ = snap.available_memory;
        refresh_available_list();
        const bool list_changed = source_ == LiveSource::Memory ? memory_changed : blocks_changed;
        if (list_changed && !is_measuring_ && !start_pending_) {
            remap_watched_for_catalog();
        }
    }

    if (is_measuring_) {
        if (rows_match_items(snap.measuring_rows, watched_items_)) {
            watched_rows_ = snap.measuring_rows;
            watch_model_.set_rows(watched_rows_);
        }
        if (snap.measuring_samples > last_sample_count_) {
            rate_samples_ += (snap.measuring_samples - last_sample_count_);
            last_sample_count_ = snap.measuring_samples;
        }
        const qint64 elapsed_ms = rate_timer_.elapsed();
        if (elapsed_ms >= 1000) {
            last_rate_hz_ = static_cast<double>(rate_samples_) * 1000.0 /
                static_cast<double>(elapsed_ms);
            std::array<char, 24> buf{};
            std::snprintf(buf.data(), buf.size(), "%.1f", last_rate_hz_);
            rate_value_label_.setText(QString::fromLatin1(buf.data()));
            rate_timer_.restart();
            rate_samples_ = 0U;
        }
    }

    if (restart_after_stop_ && !is_measuring_ && !start_pending_ && !stop_pending_ && can_measure_) {
        restart_after_stop_ = false;
        start_live_data(false);
    }
    update_alerts();
    update_controls_state();

    if (!local_notice_.empty()) {
        apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
    } else if (is_measuring_) {
        if (!snap.last_error.empty()) {
            apply_styled_label(
                status_label_,
                {"Live data \xE2\x80\x94 CSV error: " + snap.last_error, Tone::Error});
        } else if (snap.csv_recording_active) {
            const QString file = QFileInfo(to_qstring(snap.csv_file)).fileName();
            apply_styled_label(
                status_label_,
                {"Recording " + file.toStdString() + " \xE2\x80\x94 " + std::to_string(snap.csv_rows_written) + " rows",
                 Tone::Ok});
        } else {
            apply_styled_label(status_label_, {"Streaming live data", Tone::Ok});
        }
    } else if (start_pending_) {
        apply_styled_label(status_label_, {"Starting live data...", Tone::Neutral});
    } else if (!snap.last_error.empty() && snap.activity == Activity::Idle) {
        apply_styled_label(status_label_, {snap.last_error, Tone::Error});
    } else if (!snap.status_text.empty()) {
        apply_styled_label(status_label_, {snap.status_text, Tone::Neutral});
    } else if (watched_items_.empty()) {
        apply_styled_label(
            status_label_,
            {"Double-click a measurement on the left to watch it live.", Tone::Neutral});
    } else {
        apply_styled_label(status_label_, {"Ready. Click Start to stream live values.", Tone::Neutral});
    }

    std::string meta;
    if (!snap.engine_family.empty()) {
        std::string upper = snap.engine_family;
        std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) {
            return static_cast<char>(std::toupper(c));
        });
        meta += "Catalog: " + upper;
    }
    if (is_measuring_ || snap.fast_timing_active) {
        if (!meta.empty()) {
            meta += "  |  ";
        }
        meta += snap.fast_timing_active ? "Turbo: On" : "Turbo: Off";
    }
    if (!snap.csv_recording_active && !snap.csv_file.empty() && snap.csv_rows_written > 0U) {
        if (!meta.empty()) {
            meta += "  |  ";
        }
        meta += "Last recording: " + QFileInfo(to_qstring(snap.csv_file)).fileName().toStdString() + ", " +
            std::to_string(snap.csv_rows_written) + " rows";
    }
    meta_label_.setText(to_qstring(meta));
}

void MeasuringDialog::reject() {
    stop_measuring_if_active();
    QDialog::reject();
}

void MeasuringDialog::closeEvent(QCloseEvent* event) {
    stop_measuring_if_active();
    QDialog::closeEvent(event);
}

void MeasuringDialog::stop_measuring_if_active() {
    restart_after_stop_ = false;
    if ((is_measuring_ || start_pending_) && !stop_pending_) {
        start_pending_ = false;
        stop_pending_ = true;
        engine_.post(CmdStopMeasuring{});
        update_controls_state();
    }
}

void MeasuringDialog::refresh_available_list() {
    const std::string query = search_edit_.text().toStdString();
    available_model_.set_items(filter_measurements(available_items(), query));
}

void MeasuringDialog::remap_watched_for_catalog() {
    if (available_items().empty()) {
        return;
    }
    if (!active_preset_.empty() && !preset_modified_) {
        apply_preset(active_preset_); // Also brings back what the previous catalog did not have.
        return;
    }
    // A list put together by hand: move each measurement to its place on this ECU.
    ResolvedPreset resolved = resolve_preset(Preset{{}, watched_items_, source_}, available_items());
    if (!resolved.missing.empty()) {
        show_notice("Not available on this ECU: " + join_names(resolved.missing), Tone::Warning);
    }
    watched_items_ = std::move(resolved.items);
    show_rows_for_items();
}

void MeasuringDialog::on_available_activated(const QModelIndex& index) {
    if (is_measuring_ || start_pending_) {
        show_notice("Stop live data before adding or removing measurements.", Tone::Neutral);
        return;
    }
    const MeasuringItem* item = available_model_.item_at(index.row());
    if (item == nullptr) {
        return;
    }
    const bool already_watched = std::any_of(
        watched_items_.begin(),
        watched_items_.end(),
        [item](const WatchItem& w) {
            return (w.item.group == item->group && w.item.field == item->field) ||
                ascii_iequals(w.item.name, item->name);
        });
    if (already_watched) {
        return;
    }
    watched_items_.push_back(WatchItem{*item, {}});
    local_notice_.clear();
    watch_items_changed(true);
}

void MeasuringDialog::on_remove_selected() {
    if (is_measuring_ || start_pending_ || watched_items_.empty()) {
        return;
    }
    const QItemSelectionModel* sel = watch_table_.selectionModel();
    if (sel == nullptr) {
        return;
    }
    QModelIndexList selected = sel->selectedRows();
    if (selected.isEmpty()) {
        return;
    }
    std::vector<int> rows;
    rows.reserve(static_cast<std::size_t>(selected.size()));
    for (const QModelIndex& idx : selected) {
        rows.push_back(idx.row());
    }
    std::sort(rows.begin(), rows.end(), std::greater<int>());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    for (const int r : rows) {
        if (r >= 0) {
            const auto ur = static_cast<std::size_t>(r);
            if (ur < watched_items_.size()) {
                watched_items_.erase(watched_items_.begin() + r);
            }
        }
    }
    local_notice_.clear();
    watch_items_changed(true);
}

void MeasuringDialog::set_log_path(const QString& path) {
    csv_path_ = path.toStdString();
    log_file_btn_.setText(
        path.isEmpty() ? QStringLiteral("Log File...")
                       : QStringLiteral("Log File: %1").arg(QFileInfo(path).fileName()));
}

bool MeasuringDialog::choose_log_file() {
    QSettings settings = open_settings();
    const QString dir = settings.value(kLogDirKey).toString();
    const QString suggestion = csv_path_.empty() ? QStringLiteral("log.csv") : QFileInfo(to_qstring(csv_path_)).fileName();
    // No overwrite question: a recording always goes to the next free number.
    QString path = QFileDialog::getSaveFileName(
        this,
        QStringLiteral("Name of the Recordings"),
        dir.isEmpty() ? suggestion : dir + QStringLiteral("/") + suggestion,
        QStringLiteral("CSV Files (*.csv)"),
        nullptr,
        QFileDialog::DontConfirmOverwrite);
    if (path.isEmpty()) {
        return false;
    }
    if (QFileInfo(path).suffix().compare(QStringLiteral("csv"), Qt::CaseInsensitive) != 0) {
        path += QStringLiteral(".csv");
    }
    settings.setValue(kLogDirKey, QFileInfo(path).absolutePath());
    set_log_path(path);
    show_notice("Press Record to log the next run.", Tone::Neutral);
    return true;
}

void MeasuringDialog::on_record() {
    if (record_pending_ != RecordPending::None) {
        return;
    }
    if (recording_) {
        record_pending_ = RecordPending::Stopping;
        record_pending_timer_.start();
        engine_.post(CmdStopRecording{});
        update_controls_state();
        return;
    }
    if (watched_items_.empty()) {
        show_notice("Double-click at least one measurement on the left first.", Tone::Warning);
        return;
    }
    if (format_combo_.currentIndex() == 1 && !has_engine_speed(watched_items_)) {
        show_notice(
            "ECUxPlot needs engine speed. Add \"Engine Speed (G28)\" to the list, or choose the original format.",
            Tone::Error);
        return;
    }
    if (csv_path_.empty() && !choose_log_file()) {
        return;
    }
    local_notice_.clear();
    if (!is_measuring_) {
        start_live_data(true);
        return;
    }
    record_pending_ = RecordPending::Starting;
    record_pending_timer_.start();
    engine_.post(CmdStartRecording{
        csv_path_, format_combo_.currentIndex() == 1 ? LogFormat::EcuxPlot : LogFormat::Original});
    update_controls_state();
}

void MeasuringDialog::on_start_stop() {
    if (is_measuring_ || start_pending_) {
        if (!stop_pending_) {
            stop_measuring_if_active();
            show_notice("Stopping live data...", Tone::Neutral);
        }
        return;
    }
    start_live_data(false);
}

void MeasuringDialog::start_live_data(bool record) {
    const Snapshot live_snap = engine_.snapshot();
    if (start_pending_ || !can_measure_ || !live_snap.gates.can_measure) {
        return;
    }
    if (watched_items_.empty()) {
        show_notice("Double-click at least one measurement on the left first.", Tone::Warning);
        return;
    }

    show_rows_for_items();
    start_pending_ = true;
    stop_pending_ = false;
    start_posted_cmd_seq_ = live_snap.completed_cmd_seq;
    local_notice_.clear();
    apply_styled_label(status_label_, {"Starting live data...", Tone::Neutral});

    CmdStartMeasuring cmd;
    cmd.source = source_;
    cmd.fast_timing = turbo_check_.isChecked();
    for (const WatchItem& w : watched_items_) {
        cmd.items.push_back(w.item);
    }
    if (record) {
        cmd.csv_path = csv_path_;
        cmd.csv_numbered = true;
        cmd.csv_format = format_combo_.currentIndex() == 1 ? LogFormat::EcuxPlot : LogFormat::Original;
        record_pending_ = RecordPending::Starting;
        record_pending_timer_.start();
    }
    update_controls_state();
    engine_.post(std::move(cmd));
}

void MeasuringDialog::show_rows_for_items() {
    watched_rows_.clear();
    watched_rows_.reserve(watched_items_.size());
    for (const WatchItem& w : watched_items_) {
        watched_rows_.push_back(make_empty_row(w.item));
    }
    watch_model_.set_rows(watched_rows_);
    watch_model_.set_limits(watched_items_);
    show_block_count();
    alerts_.clear();
    update_alerts();
}

void MeasuringDialog::show_block_count() {
    if (source_ == LiveSource::Memory) {
        std::vector<MeasuringItem> items;
        items.reserve(watched_items_.size());
        for (const WatchItem& w : watched_items_) {
            items.push_back(w.item);
        }
        const std::size_t requests = engine_.count_memory_requests(items);
        blocks_value_label_.setText(
            memory_available_.empty()            ? QStringLiteral("\u2014")
                : !items.empty() && requests == 0U ? QStringLiteral("too many")
                                                   : QString::number(requests));
        blocks_card_.setToolTip(QStringLiteral(
            "Requests for one sample of all %1 RAM values. One request reads up to 20 places in memory,\n"
            "and neighbours count as one. Every further request slows the sample rate, like a\n"
            "measuring block does.").arg(items.size()));
        return;
    }
    const std::vector<int> blocks = measuring_blocks(watched_items_);
    blocks_value_label_.setText(QString::number(blocks.size()));
    QString text = QStringLiteral(
        "Measuring blocks the ECU is asked for in every sample. Each one is a request of its own, so two\n"
        "blocks halve the sample rate and three bring it down to a third. Values from the same block cost\n"
        "nothing extra.");
    if (!blocks.empty()) {
        QStringList numbers;
        for (const int block : blocks) {
            numbers.append(QString::number(block));
        }
        text += QStringLiteral("\n\nActive: %1").arg(numbers.join(QStringLiteral(", ")));
    }
    blocks_card_.setToolTip(text);
}

void MeasuringDialog::watch_items_changed(bool modified) {
    preset_modified_ = modified;
    show_rows_for_items();
    refresh_preset_combo();
    update_controls_state();
}

void MeasuringDialog::refresh_preset_combo() {
    const QSignalBlocker blocker(preset_combo_);
    preset_combo_.clear();
    preset_combo_.addItem(QStringLiteral("(no preset)"));
    int current = 0;
    for (const Preset& preset : presets_.presets()) {
        const bool active = preset.name == active_preset_;
        const QString name = to_qstring(preset.name);
        // The item data stays the plain name.
        preset_combo_.addItem(
            name + (preset.source == LiveSource::Memory ? QStringLiteral(" \u2013 RAM") : QString()) +
                (active && preset_modified_ ? QStringLiteral(" (changed)") : QString()),
            name);
        if (active) {
            current = preset_combo_.count() - 1;
        }
    }
    preset_combo_.setCurrentIndex(current);
}

MeasuringDialog::Answer MeasuringDialog::ask_about_changes(const std::string& preset) {
    QMessageBox box(this);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle(QStringLiteral("Preset Changed"));
    box.setText(QStringLiteral("Save the changes to \"%1\"?").arg(to_qstring(preset)));
    box.setStandardButtons(QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);
    const int answer = box.exec();
    return answer == QMessageBox::Save ? Answer::Save : answer == QMessageBox::Discard ? Answer::Discard : Answer::Stay;
}

bool MeasuringDialog::settle_current_list() {
    if (active_preset_.empty() || !preset_modified_) {
        return true;
    }
    switch (ask_about_changes(active_preset_)) {
    case Answer::Save:
        return save_preset_as(active_preset_);
    case Answer::Discard:
        apply_preset(active_preset_);
        return true;
    case Answer::Stay:
        break;
    }
    return false;
}

bool MeasuringDialog::settle_unsaved_changes() {
    if (!active_preset_.empty() && preset_modified_) {
        const Answer answer = ask_about_changes(active_preset_);
        if (answer == Answer::Stay || (answer == Answer::Save && !save_preset_as(active_preset_))) {
            return false;
        }
    }
    if (!other_list_.preset.empty() && other_list_.modified) {
        const Answer answer = ask_about_changes(other_list_.preset);
        if (answer == Answer::Stay) {
            return false;
        }
        if (answer == Answer::Save) {
            const LiveSource other =
                source_ == LiveSource::Memory ? LiveSource::MeasuringBlocks : LiveSource::Memory;
            const QString error = presets_.put(Preset{other_list_.preset, other_list_.items, other});
            if (!error.isEmpty()) {
                show_notice(error.toStdString(), Tone::Error);
                return false;
            }
            other_list_.modified = false;
        }
    }
    return true;
}

void MeasuringDialog::on_preset_chosen(int index) {
    const std::string name = preset_combo_.itemData(index).toString().toStdString();
    if ((name == active_preset_ && !preset_modified_) || recording_ || !settle_current_list()) {
        refresh_preset_combo();
        return;
    }
    restart_with_new_list(!name.empty());
    apply_preset(name);
    open_settings().setValue(kPresetKey, to_qstring(active_preset_));
}

void MeasuringDialog::apply_preset(const std::string& name) {
    const Preset* preset = name.empty() ? nullptr : presets_.find(name);
    if (preset != nullptr) {
        use_source(preset->source);
    }
    active_preset_ = preset != nullptr ? preset->name : std::string{};
    if (preset != nullptr) {
        ResolvedPreset resolved = resolve_preset(*preset, available_items());
        watched_items_ = std::move(resolved.items);
        if (!resolved.missing.empty()) {
            show_notice("Not available on this ECU: " + join_names(resolved.missing), Tone::Warning);
        }
    } else if (!name.empty() || !watched_items_.empty()) {
        watched_items_.clear();
    }
    watch_items_changed(false);
}

bool MeasuringDialog::save_preset_as(std::string name) {
    const QString error = presets_.put(Preset{name, watched_items_, source_});
    if (!error.isEmpty()) {
        show_notice(error.toStdString(), Tone::Error);
        return false;
    }
    const Preset* saved = presets_.find(name);
    active_preset_ = saved != nullptr ? saved->name : std::string{};
    preset_modified_ = false;
    if (ascii_iequals(other_list_.preset, active_preset_)) {
        other_list_.preset.clear(); // Its name now belongs to this list.
        other_list_.modified = false;
    }
    open_settings().setValue(kPresetKey, to_qstring(active_preset_));
    refresh_preset_combo();
    update_controls_state();
    show_notice("Preset \"" + active_preset_ + "\" saved.", Tone::Ok);
    return true;
}

void MeasuringDialog::on_save_preset() {
    if (active_preset_.empty()) {
        on_save_preset_as();
        return;
    }
    static_cast<void>(save_preset_as(active_preset_));
}

void MeasuringDialog::on_save_preset_as() {
    bool accepted = false;
    const QString name = QInputDialog::getText(
        this,
        QStringLiteral("Save Preset"),
        QStringLiteral("Name for this list of measurements and limits:"),
        QLineEdit::Normal,
        to_qstring(active_preset_),
        &accepted).trimmed();
    if (!accepted || name.isEmpty()) {
        return;
    }
    const Preset* existing = presets_.find(name.toStdString());
    if (existing != nullptr && existing->name != active_preset_) {
        const auto answer = QMessageBox::question(
            this,
            QStringLiteral("Replace Preset"),
            QStringLiteral("A preset named \"%1\" exists. Replace it?").arg(to_qstring(existing->name)));
        if (answer != QMessageBox::Yes) {
            return;
        }
    }
    static_cast<void>(save_preset_as(name.toStdString()));
}

void MeasuringDialog::on_delete_preset() {
    if (active_preset_.empty()) {
        return;
    }
    const auto answer = QMessageBox::question(
        this,
        QStringLiteral("Delete Preset"),
        QStringLiteral("Delete the preset \"%1\"? The list on screen stays.").arg(to_qstring(active_preset_)));
    if (answer != QMessageBox::Yes) {
        return;
    }
    const QString error = presets_.remove(active_preset_);
    if (!error.isEmpty()) {
        show_notice(error.toStdString(), Tone::Error);
        return;
    }
    active_preset_.clear();
    preset_modified_ = false;
    open_settings().remove(kPresetKey);
    refresh_preset_combo();
    update_controls_state();
}

void MeasuringDialog::edit_limit(int row) {
    if (row < 0 || static_cast<std::size_t>(row) >= watched_items_.size()) {
        return;
    }
    const auto idx = static_cast<std::size_t>(row);
    const MeasuringItem item = watched_items_[idx].item;
    LimitDialog dialog(item, watched_items_[idx].limit, this);
    // Live data goes on behind the dialog, but the list cannot change while it is open.
    if (dialog.exec() != QDialog::Accepted || idx >= watched_items_.size() || watched_items_[idx].item.name != item.name ||
        dialog.limit() == watched_items_[idx].limit) {
        return;
    }
    watched_items_[idx].limit = dialog.limit();
    preset_modified_ = true;
    watch_model_.set_limits(watched_items_);
    refresh_preset_combo();
    show_notice(
        active_preset_.empty() ? std::string{"Limits set. \"Save As...\" keeps them together with this list as a preset."}
                               : "Limits set. \"Save\" keeps them in the preset \"" + active_preset_ + "\".",
        Tone::Neutral);
    update_alerts();
    update_controls_state();
}

void MeasuringDialog::update_alerts() {
    const bool any_limit = std::any_of(watched_items_.begin(), watched_items_.end(), [](const WatchItem& w) {
        return w.limit.is_set();
    });
    alert_banner_.setVisible(any_limit);
    const qint64 now = alert_clock_.elapsed();
    if (is_measuring_) {
        alerts_.update(watched_items_, watched_rows_, now);
    } else {
        alerts_.clear();
    }
    const bool flash_on = (now / kFlashHalfPeriodMs) % 2 == 0;
    std::vector<AlertLevel> levels;
    levels.reserve(watched_items_.size());
    for (std::size_t i = 0; i < watched_items_.size(); ++i) {
        levels.push_back(alerts_.level(i));
    }
    watch_model_.set_alerts(std::move(levels), flash_on);
    if (!any_limit) {
        return;
    }
    const AlertBanner banner = format_alert_banner(watched_items_, watched_rows_, alerts_, is_measuring_);
    alert_banner_.setText(to_qstring(banner.text));
    const QString style = is_measuring_
        ? alert_style(banner.level, flash_on)
        : QStringLiteral("color: #5A6472; background-color: #E9ECEF; ");
    if (alert_banner_.styleSheet() != style) {
        alert_banner_.setStyleSheet(style);
    }
}

void MeasuringDialog::on_copy_values() {
    if (watch_model_.rows().empty()) {
        return;
    }
    QClipboard* clip = QGuiApplication::clipboard();
    if (clip != nullptr) {
        clip->setText(to_qstring(format_measuring_tsv(watch_model_.rows())));
        show_notice("Copied " + std::to_string(watch_model_.rows().size()) + " value(s) to clipboard.", Tone::Ok);
    }
}

void MeasuringDialog::update_controls_state() {
    const bool active = is_measuring_ || start_pending_;
    start_stop_btn_.setText(active ? QStringLiteral("Stop") : QStringLiteral("Start"));
    start_stop_btn_.setEnabled(!stop_pending_ && (active || can_measure_));

    const bool record_busy = record_pending_ != RecordPending::None;
    const bool show_stop = recording_ && record_pending_ != RecordPending::Starting;
    record_btn_.setText(
        record_pending_ == RecordPending::Starting       ? QStringLiteral("Starting...")
            : record_pending_ == RecordPending::Stopping ? QStringLiteral("Stopping...")
            : show_stop                                  ? QStringLiteral("\u25A0 Stop Recording")
                                                         : QStringLiteral("\u25CF Record"));
    const QString record_style = show_stop
        ? QStringLiteral("QPushButton { color: white; background-color: #B02A37; font-weight: 600; }")
        : QStringLiteral("QPushButton { font-weight: 600; } QPushButton:enabled { color: #B02A37; }");
    if (record_btn_.styleSheet() != record_style) {
        record_btn_.setStyleSheet(record_style);
    }
    record_btn_.setEnabled(!record_busy && !stop_pending_ && !start_pending_ && (is_measuring_ || can_measure_));
    log_file_btn_.setEnabled(!recording_ && !record_busy);
    format_combo_.setEnabled(!recording_ && !record_busy);
    turbo_check_.setEnabled(!active);

    preset_combo_.setEnabled(!recording_ && !record_busy);
    source_bar_.setEnabled(!recording_ && !record_busy);
    preset_save_btn_.setEnabled(!watched_items_.empty() && (preset_modified_ || active_preset_.empty()));
    preset_save_as_btn_.setEnabled(!watched_items_.empty());
    preset_delete_btn_.setEnabled(!active_preset_.empty());
    limits_btn_.setEnabled(!watched_items_.empty());
    copy_btn_.setEnabled(!watch_model_.rows().empty());
    remove_btn_.setEnabled(!active && !watched_items_.empty());
}

} // namespace med9::ui
