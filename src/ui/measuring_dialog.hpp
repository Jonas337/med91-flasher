#pragma once

#include "engine.hpp"
#include "live_logic.hpp"
#include "preset_store.hpp"
#include "ui_format.hpp"

#include <QAbstractListModel>
#include <QAbstractTableModel>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDialog>
#include <QElapsedTimer>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QPushButton>
#include <QShortcut>
#include <QStyledItemDelegate>
#include <QTableView>
#include <QVBoxLayout>
#include <QWidget>

#include <cstdint>
#include <string>
#include <vector>

namespace med9::ui {

class AvailableMeasurementsModel final : public QAbstractListModel {
public:
    explicit AvailableMeasurementsModel(QObject* parent = nullptr);

    [[nodiscard]] int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;

    void set_items(std::vector<MeasuringItem> items);
    [[nodiscard]] const MeasuringItem* item_at(int row) const noexcept;

private:
    std::vector<MeasuringItem> items_;
};

class MeasuringTableModel final : public QAbstractTableModel {
public:
    explicit MeasuringTableModel(QObject* parent = nullptr);

    [[nodiscard]] int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    [[nodiscard]] int columnCount(const QModelIndex& parent = QModelIndex()) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    [[nodiscard]] QVariant headerData(
        int section,
        Qt::Orientation orientation,
        int role = Qt::DisplayRole) const override;

    // Returns true if row contents changed compared to previous snapshot.
    bool set_rows(const std::vector<MeasuringRow>& rows);
    void set_limits(const std::vector<WatchItem>& items);
    // `flash_on` is the current half of the red blink.
    void set_alerts(std::vector<AlertLevel> levels, bool flash_on);

    [[nodiscard]] const std::vector<MeasuringRow>& rows() const noexcept { return rows_; }

private:
    std::vector<MeasuringRow> rows_;
    std::vector<std::string> limits_;
    std::vector<AlertLevel> alerts_;
    bool flash_on_ = false;
};

// Limit colours win over the selection highlight.
class AlertDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

protected:
    void initStyleOption(QStyleOptionViewItem* option, const QModelIndex& index) const override;
};

class MeasuringDialog final : public QDialog {
public:
    explicit MeasuringDialog(Engine& engine, QWidget* parent = nullptr);

    void open_and_sync(const Snapshot& snap);
    void apply_snapshot(const Snapshot& snap);

    // Offers to save changed presets, of both sources. False = the user wants to stay.
    [[nodiscard]] bool settle_unsaved_changes();

protected:
    void reject() override;
    void closeEvent(QCloseEvent* event) override;

private:
    void stop_measuring_if_active();
    void refresh_available_list();
    void remap_watched_for_catalog();
    void on_available_activated(const QModelIndex& index);
    void on_remove_selected();
    void on_start_stop();
    void on_copy_values();
    void update_controls_state();
    void show_notice(std::string text, Tone tone);

    // Recording: every press of Record makes the next file of the series.
    bool choose_log_file();
    void on_record();
    void start_live_data(bool record);
    void set_log_path(const QString& path);

    // Presets and limits.
    void watch_items_changed(bool modified);
    void show_rows_for_items();
    void show_block_count();
    void show_source();
    void on_source_clicked(LiveSource source);
    // Shows the list of the other source, and keeps the present one for when it comes back.
    void use_source(LiveSource source);
    // Live data goes on with the new list by itself.
    void restart_with_new_list(bool restart);
    [[nodiscard]] const std::vector<MeasuringItem>& available_items() const noexcept;
    void refresh_preset_combo();
    void on_preset_chosen(int index);
    void apply_preset(const std::string& name);
    bool save_preset_as(std::string name);
    enum class Answer {
        Save,
        Discard,
        Stay,
    };
    [[nodiscard]] Answer ask_about_changes(const std::string& preset);
    // The same for the list on screen only; discarding brings the saved preset back.
    [[nodiscard]] bool settle_current_list();
    void on_save_preset();
    void on_save_preset_as();
    void on_delete_preset();
    void edit_limit(int row);
    void update_alerts();

    Engine& engine_;
    bool is_measuring_ = false;
    bool start_pending_ = false;
    bool stop_pending_ = false;
    bool identify_pending_ = false;
    bool can_measure_ = false;
    bool last_has_identity_ = false;
    Activity last_activity_ = Activity::Idle;
    std::string last_error_;
    std::uint64_t start_posted_cmd_seq_ = 0U;
    std::uint64_t identify_posted_cmd_seq_ = 0U;
    // Recording state between a click and the snapshot that confirms it.
    enum class RecordPending {
        None,
        Starting,
        Stopping,
    };
    RecordPending record_pending_ = RecordPending::None;
    QElapsedTimer record_pending_timer_;
    bool recording_ = false;
    std::string csv_path_; // Base name of the series; files are numbered from it.

    PresetStore presets_;
    std::string active_preset_; // Empty = the list was put together by hand.
    bool preset_modified_ = false;
    bool restart_after_stop_ = false;
    AlertTracker alerts_;
    QElapsedTimer alert_clock_;

    std::string local_notice_;
    Tone local_notice_tone_ = Tone::Neutral;

    // What the other source showed when it was left.
    struct SavedList {
        std::vector<WatchItem> items;
        std::string preset;
        bool modified = false;
    };
    LiveSource source_ = LiveSource::MeasuringBlocks;
    SavedList other_list_;

    std::vector<MeasuringItem> all_available_;
    std::vector<MeasuringItem> memory_available_;
    std::string memory_note_;
    std::vector<WatchItem> watched_items_;
    std::vector<MeasuringRow> watched_rows_;

    QElapsedTimer rate_timer_;
    std::uint64_t last_sample_count_ = 0U;
    std::uint64_t rate_samples_ = 0U;
    double last_rate_hz_ = 0.0;

    // Models declared before views so views unbind before models are destroyed.
    AvailableMeasurementsModel available_model_;
    MeasuringTableModel watch_model_;
    AlertDelegate alert_delegate_;

    // Root layout declared before child containers so children detach cleanly on destruction.
    QVBoxLayout root_layout_;

    // Top bar: search box + live sample rate readout.
    QWidget top_bar_;
    QHBoxLayout top_layout_;
    QLabel search_label_;
    QLineEdit search_edit_;
    QFrame blocks_card_;
    QHBoxLayout blocks_layout_;
    QLabel blocks_title_label_;
    QLabel blocks_value_label_;
    QFrame rate_card_;
    QHBoxLayout rate_layout_;
    QLabel rate_title_label_;
    QLabel rate_value_label_;
    QLabel rate_unit_label_;

    // Limit banner, readable from across the car.
    QLabel alert_banner_;

    // Split panes: Available list on the left, Watching live table on the right.
    QWidget panes_bar_;
    QHBoxLayout panes_layout_;
    QWidget left_pane_;
    QVBoxLayout left_layout_;
    QWidget source_bar_;
    QHBoxLayout source_layout_;
    QPushButton blocks_source_btn_;
    QPushButton memory_source_btn_;
    QLabel available_header_;
    QListView available_list_;
    QWidget right_pane_;
    QVBoxLayout right_layout_;
    QLabel watch_header_;
    QWidget preset_bar_;
    QHBoxLayout preset_layout_;
    QLabel preset_label_;
    QComboBox preset_combo_;
    QPushButton preset_save_btn_;
    QPushButton preset_save_as_btn_;
    QPushButton preset_delete_btn_;
    QTableView watch_table_;
    QShortcut delete_shortcut_;

    // Live data and recording.
    QWidget record_bar_;
    QHBoxLayout record_layout_;
    QPushButton start_stop_btn_;
    QPushButton record_btn_;
    QPushButton log_file_btn_;
    QLabel format_label_;
    QComboBox format_combo_;
    QCheckBox turbo_check_;

    // Actions on the watched list.
    QWidget list_bar_;
    QHBoxLayout list_layout_;
    QPushButton limits_btn_;
    QPushButton remove_btn_;
    QPushButton copy_btn_;

    // Status bar.
    QWidget status_bar_;
    QHBoxLayout status_layout_;
    QLabel status_label_;
    QLabel meta_label_;
};

} // namespace med9::ui
