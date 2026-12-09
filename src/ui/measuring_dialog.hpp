#pragma once

#include "engine.hpp"
#include "ui_format.hpp"

#include <QAbstractListModel>
#include <QAbstractTableModel>
#include <QCheckBox>
#include <QCloseEvent>
#include <QDialog>
#include <QElapsedTimer>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QPushButton>
#include <QShortcut>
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

    [[nodiscard]] const std::vector<MeasuringRow>& rows() const noexcept { return rows_; }

private:
    std::vector<MeasuringRow> rows_;
};

class MeasuringDialog final : public QDialog {
public:
    explicit MeasuringDialog(Engine& engine, QWidget* parent = nullptr);

    void open_and_sync(const Snapshot& snap);
    void apply_snapshot(const Snapshot& snap);

protected:
    void reject() override;
    void closeEvent(QCloseEvent* event) override;

private:
    void stop_measuring_if_active();
    void refresh_available_list();
    void remap_watched_for_catalog();
    void on_available_activated(const QModelIndex& index);
    void on_remove_selected();
    void on_toggle_csv();
    void on_start_stop();
    void on_copy_values();
    void update_controls_state();

    Engine& engine_;
    bool is_measuring_ = false;
    bool start_pending_ = false;
    bool stop_pending_ = false;
    bool identify_pending_ = false;
    bool can_measure_ = false;
    bool last_has_identity_ = false;
    Activity last_activity_ = Activity::Idle;
    std::string last_error_;
    std::uint64_t start_posted_log_seq_ = 0U;
    std::uint64_t identify_posted_log_seq_ = 0U;
    std::string csv_path_;
    std::string local_notice_;
    Tone local_notice_tone_ = Tone::Neutral;

    std::vector<MeasuringItem> all_available_;
    std::vector<MeasuringItem> watched_items_;
    std::vector<MeasuringRow> watched_rows_;

    QElapsedTimer rate_timer_;
    std::uint64_t last_sample_count_ = 0U;
    std::uint64_t rate_samples_ = 0U;
    double last_rate_hz_ = 0.0;

    // Models declared before views so views unbind before models are destroyed.
    AvailableMeasurementsModel available_model_;
    MeasuringTableModel watch_model_;

    // Root layout declared before child containers so children detach cleanly on destruction.
    QVBoxLayout root_layout_;

    // Top bar: search box + live sample rate readout.
    QWidget top_bar_;
    QHBoxLayout top_layout_;
    QLabel search_label_;
    QLineEdit search_edit_;
    QFrame rate_card_;
    QHBoxLayout rate_layout_;
    QLabel rate_title_label_;
    QLabel rate_value_label_;
    QLabel rate_unit_label_;

    // Split panes: Available list on the left, Watching live table on the right.
    QWidget panes_bar_;
    QHBoxLayout panes_layout_;
    QWidget left_pane_;
    QVBoxLayout left_layout_;
    QLabel available_header_;
    QListView available_list_;
    QWidget right_pane_;
    QVBoxLayout right_layout_;
    QLabel watch_header_;
    QTableView watch_table_;
    QShortcut delete_shortcut_;

    // Footer controls bar.
    QWidget controls_bar_;
    QHBoxLayout controls_layout_;
    QPushButton start_stop_btn_;
    QPushButton csv_btn_;
    QPushButton copy_btn_;
    QPushButton remove_btn_;
    QCheckBox turbo_check_;

    // Status bar.
    QWidget status_bar_;
    QHBoxLayout status_layout_;
    QLabel status_label_;
    QLabel meta_label_;
};

} // namespace med9::ui
