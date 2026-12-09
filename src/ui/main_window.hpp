#pragma once

#include "engine.hpp"
#include "fault_codes_dialog.hpp"
#include "measuring_dialog.hpp"
#include "ui_format.hpp"

#include <QCloseEvent>
#include <QComboBox>
#include <QElapsedTimer>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace med9::ui {

class MainWindow final : public QMainWindow {
public:
    explicit MainWindow(Engine& engine, QWidget* parent = nullptr);

    void clamp_to_work_area();

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    void on_poll_tick();
    void apply_snapshot(const Snapshot& snap);
    void sync_driver_combo(const Snapshot& snap);
    void sync_ecu_identity(const Snapshot& snap);
    void sync_log_drawer(const Snapshot& snap);
    void update_log_toggle_button();

    void on_driver_changed(int index);
    void on_identify();
    void on_write();
    void on_abort();
    void on_open_measuring();
    void on_open_fault_codes();
    void on_toggle_log(bool checked);
    void on_copy_log();

    Engine& engine_;
    bool write_dialog_open_ = false;
    bool flash_posted_pending_ = false;
    bool driver_combo_initialized_ = false;
    bool log_expanded_ = false;
    bool log_has_unseen_warning_ = false;
    std::uint64_t last_seen_log_seq_ = 0U;
    std::vector<DriverInfo> last_drivers_;
    std::string last_selected_dll_;
    std::vector<LogEntry> last_log_;
    QElapsedTimer flash_timer_;
    bool flash_timer_running_ = false;
    bool flash_timer_has_value_ = false;
    double flash_elapsed_sec_ = 0.0;

    // Single 50 ms snapshot timer for the entire UI.
    QTimer poll_timer_;

    // Central widget and root layout (container -> layout -> child containers).
    QWidget central_widget_;
    QVBoxLayout root_layout_;

    // Header card: OpenPort driver selector, presence status, and live voltage.
    QFrame header_card_;
    QVBoxLayout header_layout_;
    QWidget header_top_row_;
    QHBoxLayout header_top_layout_;
    QLabel driver_label_;
    QComboBox driver_combo_;
    QLabel voltage_title_;
    QLabel voltage_value_;
    QLabel driver_presence_label_;

    // ECU Data card (container -> grid layout -> leaf labels).
    QGroupBox ecu_group_;
    QGridLayout ecu_grid_;
    QLabel bosch_hw_lbl_;
    QLabel bosch_hw_val_;
    QLabel bosch_sw_lbl_;
    QLabel bosch_sw_val_;
    QLabel vw_sw_lbl_;
    QLabel vw_sw_val_;
    QLabel part_num_lbl_;
    QLabel part_num_val_;
    QLabel system_lbl_;
    QLabel system_val_;
    QLabel flash_cnt_lbl_;
    QLabel flash_cnt_val_;

    // Primary actions bar.
    QWidget actions_bar_;
    QHBoxLayout actions_layout_;
    QPushButton identify_btn_;
    QPushButton write_btn_;
    QPushButton abort_btn_;
    QPushButton measuring_btn_;
    QPushButton fault_codes_btn_;

    // Progress & status card.
    QFrame status_card_;
    QVBoxLayout status_card_layout_;
    QWidget progress_row_;
    QHBoxLayout progress_row_layout_;
    QProgressBar progress_bar_;
    QLabel elapsed_label_;
    QLabel status_banner_;
    QLabel hint_label_;

    // Collapsible log drawer header + drawer body.
    QWidget log_bar_;
    QHBoxLayout log_bar_layout_;
    QPushButton log_toggle_btn_;
    QPushButton copy_log_btn_;

    QWidget log_drawer_;
    QVBoxLayout log_drawer_layout_;
    QPlainTextEdit log_view_;

    // Modeless diagnostic dialogs (destroyed before central widget / MainWindow).
    MeasuringDialog measuring_dialog_;
    FaultCodesDialog fault_codes_dialog_;
};

} // namespace med9::ui
