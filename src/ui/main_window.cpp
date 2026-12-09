#include "main_window.hpp"
#include "ui_theme.hpp"

#include <QClipboard>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QMessageBox>
#include <QRect>
#include <QScreen>
#include <QScrollBar>
#include <QSignalBlocker>

#include <algorithm>
#include <cmath>

namespace med9::ui {

namespace {

constexpr int kPollIntervalMs = 50;
constexpr int kProgressMax = 1000;

bool drivers_equal(const std::vector<DriverInfo>& a, const std::vector<DriverInfo>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].name != b[i].name || a[i].dll_path != b[i].dll_path) {
            return false;
        }
    }
    return true;
}

bool logs_equal(const std::vector<LogEntry>& a, const std::vector<LogEntry>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].seq != b[i].seq || a[i].level != b[i].level || a[i].text != b[i].text ||
            std::fabs(a[i].timestamp_sec - b[i].timestamp_sec) > 1e-6) {
            return false;
        }
    }
    return true;
}

bool has_new_warning_since_seq(
    const std::vector<LogEntry>& curr,
    std::uint64_t last_seen_seq) {
    for (const auto& entry : curr) {
        if (entry.seq > last_seen_seq &&
            (entry.level == LogLevel::Warning || entry.level == LogLevel::Error)) {
            return true;
        }
    }
    return false;
}

} // namespace

MainWindow::MainWindow(Engine& engine, QWidget* parent)
    : QMainWindow(parent),
      engine_(engine),
      poll_timer_(this),
      central_widget_(this),
      root_layout_(&central_widget_),
      header_card_(&central_widget_),
      header_layout_(&header_card_),
      header_top_row_(&header_card_),
      header_top_layout_(&header_top_row_),
      driver_label_(QStringLiteral("Interface:"), &header_top_row_),
      driver_combo_(&header_top_row_),
      voltage_title_(QStringLiteral("OBD Voltage:"), &header_top_row_),
      voltage_value_(QStringLiteral("\u2014"), &header_top_row_),
      driver_presence_label_(QStringLiteral("Checking J2534 driver..."), &header_card_),
      ecu_group_(QStringLiteral("ECU Data"), &central_widget_),
      ecu_grid_(&ecu_group_),
      bosch_hw_lbl_(QStringLiteral("Bosch HW:"), &ecu_group_),
      bosch_hw_val_(QStringLiteral("\u2014"), &ecu_group_),
      bosch_sw_lbl_(QStringLiteral("Bosch SW:"), &ecu_group_),
      bosch_sw_val_(QStringLiteral("\u2014"), &ecu_group_),
      vw_sw_lbl_(QStringLiteral("VW SW:"), &ecu_group_),
      vw_sw_val_(QStringLiteral("\u2014"), &ecu_group_),
      part_num_lbl_(QStringLiteral("Part Number:"), &ecu_group_),
      part_num_val_(QStringLiteral("\u2014"), &ecu_group_),
      system_lbl_(QStringLiteral("System:"), &ecu_group_),
      system_val_(QStringLiteral("\u2014"), &ecu_group_),
      flash_cnt_lbl_(QStringLiteral("Flash Counter:"), &ecu_group_),
      flash_cnt_val_(QStringLiteral("\u2014"), &ecu_group_),
      actions_bar_(&central_widget_),
      actions_layout_(&actions_bar_),
      identify_btn_(QStringLiteral("Identify"), &actions_bar_),
      write_btn_(QStringLiteral("Write"), &actions_bar_),
      abort_btn_(QStringLiteral("Abort"), &actions_bar_),
      measuring_btn_(QStringLiteral("Live Data"), &actions_bar_),
      fault_codes_btn_(QStringLiteral("Fault Codes"), &actions_bar_),
      status_card_(&central_widget_),
      status_card_layout_(&status_card_),
      progress_row_(&status_card_),
      progress_row_layout_(&progress_row_),
      progress_bar_(&progress_row_),
      elapsed_label_(&progress_row_),
      status_banner_(
          QStringLiteral("Ready. Click Identify to check the ECU link, or Write to select a 2 MB calibration file."),
          &status_card_),
      hint_label_(
          QStringLiteral("Keep the battery on a charger during Write. Checksums are corrected automatically."),
          &status_card_),
      log_bar_(&central_widget_),
      log_bar_layout_(&log_bar_),
      log_toggle_btn_(QStringLiteral("Show Log"), &log_bar_),
      copy_log_btn_(QStringLiteral("Copy Log"), &log_bar_),
      log_drawer_(&central_widget_),
      log_drawer_layout_(&log_drawer_),
      log_view_(&log_drawer_),
      measuring_dialog_(engine_, this),
      fault_codes_dialog_(engine_, this) {
    setWindowTitle(QStringLiteral("MED9.1 Flasher"));
    resize(780, 500);
    setCentralWidget(&central_widget_);

    root_layout_.setContentsMargins(14, 14, 14, 14);
    root_layout_.setSpacing(10);

    // Header card
    header_card_.setFrameShape(QFrame::StyledPanel);
    header_layout_.setContentsMargins(10, 10, 10, 10);
    header_layout_.setSpacing(6);
    header_top_layout_.setContentsMargins(0, 0, 0, 0);
    header_top_layout_.setSpacing(8);
    driver_combo_.setMinimumWidth(220);
    voltage_value_.setFont(monospace_font());
    voltage_value_.setMinimumWidth(90);
    voltage_value_.setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    header_top_layout_.addWidget(&driver_label_);
    header_top_layout_.addWidget(&driver_combo_, 1);
    header_top_layout_.addSpacing(16);
    header_top_layout_.addWidget(&voltage_title_);
    header_top_layout_.addWidget(&voltage_value_);
    driver_presence_label_.setWordWrap(true);
    header_layout_.addWidget(&header_top_row_);
    header_layout_.addWidget(&driver_presence_label_);

    // ECU Data card
    ecu_grid_.setContentsMargins(10, 10, 10, 10);
    ecu_grid_.setHorizontalSpacing(14);
    ecu_grid_.setVerticalSpacing(6);
    const QFont mono = monospace_font();
    for (QLabel* val : {&bosch_hw_val_, &bosch_sw_val_, &vw_sw_val_, &part_num_val_, &system_val_, &flash_cnt_val_}) {
        val->setFont(mono);
        val->setTextInteractionFlags(Qt::TextSelectableByMouse);
    }
    ecu_grid_.addWidget(&bosch_hw_lbl_, 0, 0);
    ecu_grid_.addWidget(&bosch_hw_val_, 0, 1);
    ecu_grid_.addWidget(&part_num_lbl_, 0, 2);
    ecu_grid_.addWidget(&part_num_val_, 0, 3);
    ecu_grid_.addWidget(&bosch_sw_lbl_, 1, 0);
    ecu_grid_.addWidget(&bosch_sw_val_, 1, 1);
    ecu_grid_.addWidget(&system_lbl_, 1, 2);
    ecu_grid_.addWidget(&system_val_, 1, 3);
    ecu_grid_.addWidget(&vw_sw_lbl_, 2, 0);
    ecu_grid_.addWidget(&vw_sw_val_, 2, 1);
    ecu_grid_.addWidget(&flash_cnt_lbl_, 2, 2);
    ecu_grid_.addWidget(&flash_cnt_val_, 2, 3);
    ecu_grid_.setColumnStretch(1, 1);
    ecu_grid_.setColumnStretch(3, 1);

    // Primary buttons bar
    actions_layout_.setContentsMargins(0, 0, 0, 0);
    actions_layout_.setSpacing(8);
    for (QPushButton* btn : {&identify_btn_, &write_btn_, &abort_btn_, &measuring_btn_, &fault_codes_btn_}) {
        btn->setMinimumHeight(34);
    }
    write_btn_.setStyleSheet(QStringLiteral("QPushButton { font-weight: 600; }"));
    abort_btn_.setStyleSheet(
        QStringLiteral("QPushButton:enabled { color: #FFFFFF; background-color: #B02A37; font-weight: 600; }"));
    actions_layout_.addWidget(&identify_btn_, 1);
    actions_layout_.addWidget(&write_btn_, 1);
    actions_layout_.addWidget(&abort_btn_, 1);
    actions_layout_.addSpacing(10);
    actions_layout_.addWidget(&measuring_btn_, 1);
    actions_layout_.addWidget(&fault_codes_btn_, 1);

    // Progress & status card
    status_card_.setFrameShape(QFrame::StyledPanel);
    status_card_layout_.setContentsMargins(10, 10, 10, 10);
    status_card_layout_.setSpacing(6);
    progress_row_layout_.setContentsMargins(0, 0, 0, 0);
    progress_row_layout_.setSpacing(10);
    progress_bar_.setRange(0, kProgressMax);
    progress_bar_.setValue(0);
    progress_bar_.setTextVisible(true);
    elapsed_label_.setFont(mono);
    elapsed_label_.setMinimumWidth(105);
    elapsed_label_.setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    progress_row_layout_.addWidget(&progress_bar_, 1);
    progress_row_layout_.addWidget(&elapsed_label_);
    status_banner_.setWordWrap(true);
    hint_label_.setWordWrap(true);
    status_card_layout_.addWidget(&progress_row_);
    status_card_layout_.addWidget(&status_banner_);
    status_card_layout_.addWidget(&hint_label_);

    // Collapsible log drawer
    log_bar_layout_.setContentsMargins(0, 0, 0, 0);
    log_bar_layout_.setSpacing(8);
    log_toggle_btn_.setCheckable(true);
    log_toggle_btn_.setChecked(false);
    copy_log_btn_.setVisible(false);
    log_bar_layout_.addWidget(&log_toggle_btn_);
    log_bar_layout_.addWidget(&copy_log_btn_);
    log_bar_layout_.addStretch(1);

    log_drawer_layout_.setContentsMargins(0, 0, 0, 0);
    log_view_.setReadOnly(true);
    log_view_.setFont(mono);
    log_view_.setMinimumHeight(160);
    log_drawer_layout_.addWidget(&log_view_);
    log_drawer_.setVisible(false);

    root_layout_.addWidget(&header_card_);
    root_layout_.addWidget(&ecu_group_);
    root_layout_.addWidget(&actions_bar_);
    root_layout_.addWidget(&status_card_);
    root_layout_.addWidget(&log_bar_);
    root_layout_.addWidget(&log_drawer_, 1);

    // Wire signals
    QObject::connect(
        &driver_combo_,
        QOverload<int>::of(&QComboBox::currentIndexChanged),
        this,
        [this](int idx) { on_driver_changed(idx); });
    QObject::connect(&identify_btn_, &QPushButton::clicked, this, [this] { on_identify(); });
    QObject::connect(&write_btn_, &QPushButton::clicked, this, [this] { on_write(); });
    QObject::connect(&abort_btn_, &QPushButton::clicked, this, [this] { on_abort(); });
    QObject::connect(&measuring_btn_, &QPushButton::clicked, this, [this] { on_open_measuring(); });
    QObject::connect(&fault_codes_btn_, &QPushButton::clicked, this, [this] { on_open_fault_codes(); });
    QObject::connect(&log_toggle_btn_, &QPushButton::toggled, this, [this](bool on) { on_toggle_log(on); });
    QObject::connect(&copy_log_btn_, &QPushButton::clicked, this, [this] { on_copy_log(); });

    QObject::connect(&poll_timer_, &QTimer::timeout, this, [this] { on_poll_tick(); });
    poll_timer_.setInterval(kPollIntervalMs);
    on_poll_tick();
    poll_timer_.start();
}

void MainWindow::clamp_to_work_area() {
    const QScreen* screen = QGuiApplication::primaryScreen();
    if (screen == nullptr) {
        return;
    }
    const QRect avail = screen->availableGeometry();
    const int target_w = std::min(width(), avail.width());
    const int target_h = std::min(height(), avail.height());
    resize(target_w, target_h);
    const int x = avail.left() + std::max(0, (avail.width() - target_w) / 2);
    const int y = avail.top() + std::max(0, (avail.height() - target_h) / 2);
    move(x, y);
}

void MainWindow::closeEvent(QCloseEvent* event) {
    const Snapshot live_snap = engine_.snapshot();
    // Treat a just-confirmed flash as active before the worker transitions out of PreparingFlash.
    const bool write_in_progress =
        live_snap.activity == Activity::Writing ||
        (flash_posted_pending_ && live_snap.activity == Activity::PreparingFlash);
    if (write_in_progress) {
        QMessageBox confirm(this);
        confirm.setIcon(QMessageBox::Warning);
        confirm.setWindowTitle(QStringLiteral("Write In Progress"));
        confirm.setText(QStringLiteral("A calibration write is currently running."));
        confirm.setInformativeText(
            QStringLiteral("Closing now will request an abort at the next frame boundary. "
                           "Calibration-only writes are recoverable by re-running Write. Close anyway?"));
        confirm.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
        confirm.setDefaultButton(QMessageBox::No);
        if (confirm.exec() != QMessageBox::Yes) {
            event->ignore();
            return;
        }
        engine_.abort();
    } else if (live_snap.activity == Activity::Measuring) {
        engine_.post(CmdStopMeasuring{});
    }

    poll_timer_.stop();
    measuring_dialog_.close();
    fault_codes_dialog_.close();
    QMainWindow::closeEvent(event);
}

void MainWindow::on_poll_tick() {
    const Snapshot snap = engine_.snapshot();
    apply_snapshot(snap);
    measuring_dialog_.apply_snapshot(snap);
    fault_codes_dialog_.apply_snapshot(snap);
}

void MainWindow::apply_snapshot(const Snapshot& snap) {
    // Track flash stopwatch strictly while Activity::Writing is active.
    if (snap.activity == Activity::Writing) {
        if (!flash_timer_running_) {
            flash_timer_.restart();
            flash_timer_running_ = true;
            flash_timer_has_value_ = true;
        }
        flash_elapsed_sec_ = static_cast<double>(flash_timer_.elapsed()) / 1000.0;
    } else if (flash_timer_running_) {
        flash_elapsed_sec_ = static_cast<double>(flash_timer_.elapsed()) / 1000.0;
        flash_timer_running_ = false;
    }
    if (snap.activity != Activity::PreparingFlash) {
        flash_posted_pending_ = false;
    }

    sync_driver_combo(snap);
    apply_styled_label(driver_presence_label_, format_driver_presence(snap));
    apply_styled_label(voltage_value_, format_voltage(snap.voltage), true);
    apply_styled_label(hint_label_, format_write_hint(snap.voltage));
    sync_ecu_identity(snap);

    // Mirror derived UiGates directly onto controls.
    const bool modal_blocked = write_dialog_open_;
    driver_combo_.setEnabled(snap.gates.can_change_driver && !modal_blocked && !snap.drivers.empty());
    identify_btn_.setEnabled(snap.gates.can_identify && !modal_blocked);
    write_btn_.setEnabled(snap.gates.can_write && !modal_blocked);
    abort_btn_.setEnabled(snap.gates.can_abort);
    measuring_btn_.setEnabled(
        (snap.gates.can_measure || snap.activity == Activity::Measuring) && !modal_blocked);
    fault_codes_btn_.setEnabled(snap.gates.can_faults && !modal_blocked);

    // Progress bar + elapsed clock + honest status/result banner.
    const double clamped_progress =
        (std::isfinite(snap.progress) ? std::clamp(snap.progress, 0.0, 1.0) : 0.0);
    progress_bar_.setValue(static_cast<int>(std::lround(clamped_progress * static_cast<double>(kProgressMax))));
    if (flash_timer_has_value_) {
        elapsed_label_.setText(to_qstring(format_elapsed(flash_elapsed_sec_, !flash_timer_running_)));
    } else {
        elapsed_label_.clear();
    }
    apply_styled_label(status_banner_, format_status_banner(snap), true);

    sync_log_drawer(snap);
}

void MainWindow::sync_driver_combo(const Snapshot& snap) {
    const bool list_changed =
        !driver_combo_initialized_ || !drivers_equal(last_drivers_, snap.drivers);
    if (list_changed) {
        driver_combo_initialized_ = true;
        last_drivers_ = snap.drivers;
        last_selected_dll_ = snap.selected_driver_dll;

        const QSignalBlocker blocker(driver_combo_);
        driver_combo_.clear();
        if (snap.drivers.empty()) {
            driver_combo_.addItem(QStringLiteral("No OpenPort 2.0 driver found"), QString());
            return;
        }

        int selected_idx = 0;
        for (std::size_t i = 0; i < snap.drivers.size(); ++i) {
            const DriverInfo& drv = snap.drivers[i];
            const QString display = to_qstring(clean_driver_name(drv.name));
            const QString dll = to_qstring(drv.dll_path);
            driver_combo_.addItem(display.isEmpty() ? dll : display, dll);
            if (drv.dll_path == snap.selected_driver_dll) {
                selected_idx = static_cast<int>(i);
            }
        }
        driver_combo_.setCurrentIndex(selected_idx);
        return;
    }

    if (snap.drivers.empty()) {
        last_selected_dll_ = snap.selected_driver_dll;
        return;
    }

    const std::string current_combo_dll = driver_combo_.currentData().toString().toStdString();
    if (last_selected_dll_ == snap.selected_driver_dll &&
        current_combo_dll == snap.selected_driver_dll) {
        return;
    }
    last_selected_dll_ = snap.selected_driver_dll;

    int target_idx = -1;
    for (int i = 0; i < driver_combo_.count(); ++i) {
        if (driver_combo_.itemData(i).toString().toStdString() == snap.selected_driver_dll) {
            target_idx = i;
            break;
        }
    }
    if (target_idx >= 0 && driver_combo_.currentIndex() != target_idx) {
        const QSignalBlocker blocker(driver_combo_);
        driver_combo_.setCurrentIndex(target_idx);
    }
}

void MainWindow::sync_ecu_identity(const Snapshot& snap) {
    if (!snap.has_identity) {
        const QString dash = QStringLiteral("\u2014");
        bosch_hw_val_.setText(dash);
        bosch_sw_val_.setText(dash);
        vw_sw_val_.setText(dash);
        part_num_val_.setText(dash);
        system_val_.setText(dash);
        flash_cnt_val_.setText(dash);
        ecu_group_.setTitle(QStringLiteral("ECU Data"));
        return;
    }
    bosch_hw_val_.setText(to_qstring(display_or_dash(snap.identity.bosch_hw)));
    bosch_sw_val_.setText(to_qstring(display_or_dash(snap.identity.bosch_sw)));
    vw_sw_val_.setText(to_qstring(display_or_dash(snap.identity.vw_sw)));
    part_num_val_.setText(to_qstring(display_or_dash(snap.identity.part_number)));
    system_val_.setText(to_qstring(display_or_dash(snap.identity.system_name)));
    flash_cnt_val_.setText(to_qstring(display_or_dash(snap.identity.flash_counter)));
    if (!snap.engine_family.empty()) {
        ecu_group_.setTitle(
            QStringLiteral("ECU Data (%1)").arg(to_qstring(snap.engine_family).toUpper()));
    } else {
        ecu_group_.setTitle(QStringLiteral("ECU Data"));
    }
}

void MainWindow::sync_log_drawer(const Snapshot& snap) {
    if (logs_equal(last_log_, snap.log)) {
        return;
    }
    if (!log_expanded_ && has_new_warning_since_seq(snap.log, last_seen_log_seq_)) {
        log_has_unseen_warning_ = true;
    }
    for (const auto& entry : snap.log) {
        if (entry.seq > last_seen_log_seq_) {
            last_seen_log_seq_ = entry.seq;
        }
    }
    last_log_ = snap.log;

    std::string full_text;
    for (std::size_t i = 0; i < snap.log.size(); ++i) {
        if (i > 0) {
            full_text.push_back('\n');
        }
        full_text += format_log_entry(snap.log[i]);
    }
    log_view_.setPlainText(to_qstring(full_text));
    if (QScrollBar* sb = log_view_.verticalScrollBar(); sb != nullptr) {
        sb->setValue(sb->maximum());
    }
    update_log_toggle_button();
}

void MainWindow::update_log_toggle_button() {
    const QString count_str = QString::number(last_log_.size());
    if (log_expanded_) {
        log_toggle_btn_.setText(QStringLiteral("Hide Log (%1)").arg(count_str));
        log_toggle_btn_.setStyleSheet(QString());
        return;
    }
    if (log_has_unseen_warning_) {
        log_toggle_btn_.setText(QStringLiteral("Show Log (%1 \u2014 Warnings)").arg(count_str));
        log_toggle_btn_.setStyleSheet(
            QStringLiteral("QPushButton { background-color: #FFF3CD; color: #9A5B00; "
                           "border: 1px solid #D97706; font-weight: 600; padding: 3px 10px; }"));
    } else {
        log_toggle_btn_.setText(QStringLiteral("Show Log (%1)").arg(count_str));
        log_toggle_btn_.setStyleSheet(QString());
    }
}

void MainWindow::on_driver_changed(int index) {
    if (index < 0) {
        return;
    }
    const QString dll = driver_combo_.itemData(index).toString();
    if (dll.isEmpty()) {
        return;
    }
    engine_.post(CmdSelectDriver{dll.toStdString()});
}

void MainWindow::on_identify() {
    engine_.post(CmdConnectSecurity{});
}

void MainWindow::on_write() {
    if (write_dialog_open_ || !engine_.snapshot().gates.can_write) {
        return;
    }
    write_dialog_open_ = true;
    on_poll_tick();

    const QString path = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Select MED9.1 Calibration Binary (2 MB)"),
        QString(),
        QStringLiteral("ECU Binary (*.bin);;All Files (*.*)"));
    if (path.isEmpty()) {
        write_dialog_open_ = false;
        on_poll_tick();
        return;
    }

    // Re-check write gate after the modal file picker in case OBD power or activity changed.
    const Snapshot post_browse = engine_.snapshot();
    if (!post_browse.gates.can_write) {
        QMessageBox warn_box(this);
        warn_box.setIcon(QMessageBox::Warning);
        warn_box.setWindowTitle(QStringLiteral("Write Unavailable"));
        warn_box.setText(QStringLiteral("Calibration write is no longer available."));
        const QString reason = (post_browse.activity != Activity::Idle)
            ? QStringLiteral("Another ECU operation is currently active.")
            : to_qstring(format_write_hint(post_browse.voltage).text);
        warn_box.setInformativeText(reason);
        warn_box.setStandardButtons(QMessageBox::Ok);
        static_cast<void>(warn_box.exec());
        write_dialog_open_ = false;
        on_poll_tick();
        return;
    }

    const ImageCheck check = engine_.prepare_cal(path.toStdString());
    if (!check.ok) {
        QMessageBox err_box(this);
        err_box.setIcon(QMessageBox::Critical);
        err_box.setWindowTitle(QStringLiteral("Calibration File Rejected"));
        err_box.setText(QStringLiteral("The selected file cannot be written."));
        err_box.setInformativeText(to_qstring(check.reject_reason));
        err_box.setStandardButtons(QMessageBox::Ok);
        static_cast<void>(err_box.exec());
        write_dialog_open_ = false;
        on_poll_tick();
        return;
    }

    // Refresh immediately so UI reflects Activity::PreparingFlash while confirm dialog is open.
    on_poll_tick();

    const std::string filename = QFileInfo(path).fileName().toStdString();
    QMessageBox confirm(this);
    confirm.setIcon(QMessageBox::Warning);
    confirm.setWindowTitle(QStringLiteral("Confirm Calibration Write"));
    confirm.setText(to_qstring(format_write_confirm(filename, check)));
    confirm.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
    confirm.setDefaultButton(QMessageBox::No);
    const int answer = confirm.exec();

    write_dialog_open_ = false;
    if (answer == QMessageBox::Yes) {
        flash_posted_pending_ = true;
        engine_.post(CmdFlashCal{check.ticket_id, "FLASH"});
    } else {
        engine_.post(CmdCancelFlash{check.ticket_id});
    }
    on_poll_tick();
}

void MainWindow::on_abort() {
    abort_btn_.setEnabled(false);
    engine_.abort();
}

void MainWindow::on_open_measuring() {
    measuring_dialog_.open_and_sync(engine_.snapshot());
}

void MainWindow::on_open_fault_codes() {
    fault_codes_dialog_.open_and_sync(engine_.snapshot());
}

void MainWindow::on_toggle_log(bool checked) {
    log_expanded_ = checked;
    if (log_expanded_) {
        log_has_unseen_warning_ = false;
    }
    log_drawer_.setVisible(log_expanded_);
    copy_log_btn_.setVisible(log_expanded_);
    update_log_toggle_button();
}

void MainWindow::on_copy_log() {
    QClipboard* clip = QGuiApplication::clipboard();
    if (clip != nullptr) {
        clip->setText(log_view_.toPlainText());
    }
}

} // namespace med9::ui
