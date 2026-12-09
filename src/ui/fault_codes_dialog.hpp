#pragma once

#include "engine.hpp"
#include "ui_format.hpp"

#include <QAbstractTableModel>
#include <QDialog>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTableView>
#include <QVBoxLayout>
#include <QWidget>

#include <cstdint>
#include <string>
#include <vector>

namespace med9::ui {

class FaultTableModel final : public QAbstractTableModel {
public:
    explicit FaultTableModel(QObject* parent = nullptr);

    [[nodiscard]] int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    [[nodiscard]] int columnCount(const QModelIndex& parent = QModelIndex()) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    [[nodiscard]] QVariant headerData(
        int section,
        Qt::Orientation orientation,
        int role = Qt::DisplayRole) const override;

    void set_faults(const std::vector<FaultEntry>& faults);

    [[nodiscard]] const std::vector<FaultEntry>& faults() const noexcept { return faults_; }

private:
    std::vector<FaultEntry> faults_;
};

class FaultCodesDialog final : public QDialog {
public:
    explicit FaultCodesDialog(Engine& engine, QWidget* parent = nullptr);

    void open_and_sync(const Snapshot& snap);
    void apply_snapshot(const Snapshot& snap);

private:
    void on_read_codes();
    void on_read_freeze_frame();
    void on_clear_codes();
    void on_copy_report();
    void on_save_report();
    [[nodiscard]] bool selected_dtc_code(std::uint16_t& out_code) const;
    void update_action_buttons();

    Engine& engine_;
    bool can_faults_ = false;
    bool has_identity_ = false;
    bool faults_reread_ok_ = true;
    bool clear_confirm_open_ = false;
    bool save_dialog_open_ = false;
    bool command_pending_ = false;
    bool identify_pending_ = false;
    Activity last_activity_ = Activity::Idle;
    EcuIdentity last_identity_;
    FreezeFrameSnapshot last_freeze_;
    std::string last_error_;
    std::uint64_t command_posted_log_seq_ = 0U;
    std::uint64_t identify_posted_log_seq_ = 0U;
    std::string local_notice_;
    Tone local_notice_tone_ = Tone::Neutral;

    // Model declared before table view so view unbinds before model is destroyed.
    FaultTableModel model_;

    // Root layout declared before child containers.
    QVBoxLayout root_layout_;

    // Action bar (container -> layout -> leaf widgets).
    QWidget action_bar_;
    QHBoxLayout action_layout_;
    QPushButton read_btn_;
    QPushButton freeze_btn_;
    QPushButton clear_btn_;
    QPushButton copy_btn_;
    QPushButton save_btn_;

    // Fault list table.
    QTableView table_;

    // Freeze Frame pane (container -> layout -> leaf widget).
    QGroupBox freeze_group_;
    QVBoxLayout freeze_layout_;
    QPlainTextEdit freeze_view_;

    // Status label.
    QLabel status_label_;
};

} // namespace med9::ui
