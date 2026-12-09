#include "fault_codes_dialog.hpp"
#include "ui_theme.hpp"

#include <QClipboard>
#include <QDateTime>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QMessageBox>

#include <cstddef>

namespace med9::ui {

namespace {

constexpr int kFaultColumns = 4;

bool faults_equal(const std::vector<FaultEntry>& a, const std::vector<FaultEntry>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].code != b[i].code || a[i].status != b[i].status || a[i].sae_code != b[i].sae_code ||
            a[i].vag_code != b[i].vag_code || a[i].status_bits != b[i].status_bits ||
            a[i].description != b[i].description) {
            return false;
        }
    }
    return true;
}

bool freeze_equal(const FreezeFrameSnapshot& a, const FreezeFrameSnapshot& b) {
    return a.available == b.available && a.dtc_code == b.dtc_code && a.lines == b.lines;
}

std::uint64_t latest_log_seq(const Snapshot& snap) noexcept {
    return snap.log.empty() ? 0U : snap.log.back().seq;
}

} // namespace

FaultTableModel::FaultTableModel(QObject* parent)
    : QAbstractTableModel(parent) {}

int FaultTableModel::rowCount(const QModelIndex& parent) const {
    if (parent.isValid()) {
        return 0;
    }
    return static_cast<int>(faults_.size());
}

int FaultTableModel::columnCount(const QModelIndex& parent) const {
    if (parent.isValid()) {
        return 0;
    }
    return kFaultColumns;
}

QVariant FaultTableModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() < 0) {
        return {};
    }
    const auto row_idx = static_cast<std::size_t>(index.row());
    if (row_idx >= faults_.size()) {
        return {};
    }
    const FaultEntry& f = faults_[row_idx];
    if (role == Qt::DisplayRole) {
        switch (index.column()) {
        case 0:
            return to_qstring(display_or_dash(f.sae_code));
        case 1:
            return to_qstring(display_or_dash(f.vag_code));
        case 2:
            return to_qstring(display_or_dash(f.status_bits));
        case 3:
            return to_qstring(display_or_dash(f.description));
        default:
            return {};
        }
    }
    if (role == Qt::FontRole && index.column() < 3) {
        return monospace_font();
    }
    if (role == Qt::TextAlignmentRole) {
        if (index.column() < 3) {
            return static_cast<int>(Qt::AlignCenter);
        }
        return static_cast<int>(Qt::AlignLeft | Qt::AlignVCenter);
    }
    return {};
}

QVariant FaultTableModel::headerData(int section, Qt::Orientation orientation, int role) const {
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole) {
        return {};
    }
    switch (section) {
    case 0:
        return QStringLiteral("SAE Code");
    case 1:
        return QStringLiteral("VAG Code");
    case 2:
        return QStringLiteral("Status Bits");
    case 3:
        return QStringLiteral("Description");
    default:
        return {};
    }
}

void FaultTableModel::set_faults(const std::vector<FaultEntry>& faults) {
    if (faults_equal(faults_, faults)) {
        return;
    }
    beginResetModel();
    faults_ = faults;
    endResetModel();
}

FaultCodesDialog::FaultCodesDialog(Engine& engine, QWidget* parent)
    : QDialog(parent),
      engine_(engine),
      model_(nullptr),
      root_layout_(this),
      action_bar_(this),
      action_layout_(&action_bar_),
      read_btn_(QStringLiteral("Read Codes"), &action_bar_),
      freeze_btn_(QStringLiteral("Freeze Frame"), &action_bar_),
      clear_btn_(QStringLiteral("Clear Codes"), &action_bar_),
      copy_btn_(QStringLiteral("Copy"), &action_bar_),
      save_btn_(QStringLiteral("Save..."), &action_bar_),
      table_(this),
      freeze_group_(QStringLiteral("Freeze Frame"), this),
      freeze_layout_(&freeze_group_),
      freeze_view_(&freeze_group_),
      status_label_(QStringLiteral("Click Read Codes to scan the ECU for stored fault codes."), this) {
    setWindowTitle(QStringLiteral("Fault Codes \u2014 MED9.1 Flasher"));
    resize(800, 560);

    root_layout_.setContentsMargins(12, 12, 12, 12);
    root_layout_.setSpacing(8);

    action_layout_.setContentsMargins(0, 0, 0, 0);
    action_layout_.setSpacing(8);
    action_layout_.addWidget(&read_btn_);
    action_layout_.addWidget(&freeze_btn_);
    action_layout_.addWidget(&clear_btn_);
    action_layout_.addStretch(1);
    action_layout_.addWidget(&copy_btn_);
    action_layout_.addWidget(&save_btn_);

    table_.setModel(&model_);
    table_.setAlternatingRowColors(true);
    table_.setSelectionBehavior(QAbstractItemView::SelectRows);
    table_.setSelectionMode(QAbstractItemView::SingleSelection);
    table_.setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_.verticalHeader()->setVisible(false);
    table_.verticalHeader()->setDefaultSectionSize(24);
    table_.horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table_.horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table_.horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    table_.horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);

    freeze_layout_.setContentsMargins(8, 8, 8, 8);
    freeze_view_.setReadOnly(true);
    freeze_view_.setFont(monospace_font());
    freeze_view_.setPlaceholderText(
        QStringLiteral("Select a fault code and click Freeze Frame (or double-click a row) to read freeze frame data."));
    freeze_view_.setMinimumHeight(140);
    freeze_layout_.addWidget(&freeze_view_);

    status_label_.setWordWrap(true);

    root_layout_.addWidget(&action_bar_);
    root_layout_.addWidget(&table_, 2);
    root_layout_.addWidget(&freeze_group_, 1);
    root_layout_.addWidget(&status_label_);

    QObject::connect(&read_btn_, &QPushButton::clicked, this, [this] { on_read_codes(); });
    QObject::connect(&freeze_btn_, &QPushButton::clicked, this, [this] { on_read_freeze_frame(); });
    QObject::connect(&clear_btn_, &QPushButton::clicked, this, [this] { on_clear_codes(); });
    QObject::connect(&copy_btn_, &QPushButton::clicked, this, [this] { on_copy_report(); });
    QObject::connect(&save_btn_, &QPushButton::clicked, this, [this] { on_save_report(); });
    QObject::connect(&table_, &QTableView::doubleClicked, this, [this](const QModelIndex&) {
        on_read_freeze_frame();
    });
    if (table_.selectionModel() != nullptr) {
        QObject::connect(
            table_.selectionModel(),
            &QItemSelectionModel::selectionChanged,
            this,
            [this](const QItemSelection&, const QItemSelection&) { update_action_buttons(); });
    }
}

void FaultCodesDialog::open_and_sync(const Snapshot& snap) {
    apply_snapshot(snap);
    show();
    raise();
    activateWindow();
    if (!snap.has_identity && snap.gates.can_identify) {
        identify_pending_ = true;
        identify_posted_log_seq_ = latest_log_seq(snap);
        local_notice_ = "Identifying ECU (read-only)...";
        local_notice_tone_ = Tone::Neutral;
        apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
        engine_.post(CmdIdentify{});
    }
}

void FaultCodesDialog::apply_snapshot(const Snapshot& snap) {
    const bool was_identifying = (last_activity_ == Activity::Identifying);
    const bool identity_arrived = snap.has_identity && !has_identity_;
    const bool error_changed = !snap.last_error.empty() && snap.last_error != last_error_;
    const std::uint64_t latest_seq = latest_log_seq(snap);

    if (command_pending_) {
        if (snap.activity != Activity::Idle || latest_seq > command_posted_log_seq_) {
            command_pending_ = false;
        }
    }

    const bool fault_op_active =
        snap.activity == Activity::ReadingFaults ||
        snap.activity == Activity::ReadingFreezeFrame ||
        snap.activity == Activity::ClearingFaults;
    const bool identify_finished =
        (was_identifying && snap.activity == Activity::Idle) ||
        identity_arrived ||
        (identify_pending_ && snap.activity == Activity::Idle &&
         (snap.has_identity || !snap.last_error.empty() || latest_seq > identify_posted_log_seq_));
    if (identify_finished) {
        identify_pending_ = false;
    } else if (was_identifying && snap.activity != Activity::Identifying) {
        identify_pending_ = false;
    }

    if (fault_op_active || identify_finished || !snap.faults_reread_ok || error_changed ||
        (!snap.last_error.empty() && local_notice_tone_ != Tone::Error)) {
        local_notice_.clear();
    }

    last_activity_ = snap.activity;
    can_faults_ = snap.gates.can_faults;
    has_identity_ = snap.has_identity;
    faults_reread_ok_ = snap.faults_reread_ok;
    last_identity_ = snap.identity;
    last_error_ = snap.last_error;

    model_.set_faults(snap.faults);

    if (!freeze_equal(last_freeze_, snap.freeze_frame)) {
        last_freeze_ = snap.freeze_frame;
        if (snap.freeze_frame.available && !snap.freeze_frame.lines.empty()) {
            std::string joined;
            for (std::size_t i = 0; i < snap.freeze_frame.lines.size(); ++i) {
                if (i > 0) {
                    joined.push_back('\n');
                }
                joined += snap.freeze_frame.lines[i];
            }
            freeze_view_.setPlainText(to_qstring(joined));
        } else {
            freeze_view_.clear();
        }
    }

    if (!local_notice_.empty() && snap.faults_reread_ok) {
        apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
    } else {
        apply_styled_label(status_label_, format_fault_status(snap, snap.has_read_faults));
    }
    update_action_buttons();
}

void FaultCodesDialog::on_read_codes() {
    if (!can_faults_ || clear_confirm_open_ || save_dialog_open_ || command_pending_) {
        return;
    }
    const Snapshot live_snap = engine_.snapshot();
    if (!live_snap.gates.can_faults) {
        return;
    }
    command_posted_log_seq_ = latest_log_seq(live_snap);
    command_pending_ = true;
    local_notice_.clear();
    update_action_buttons();
    engine_.post(CmdReadFaults{});
}

void FaultCodesDialog::on_read_freeze_frame() {
    if (!can_faults_ || clear_confirm_open_ || save_dialog_open_ || command_pending_) {
        return;
    }
    std::uint16_t code = 0;
    if (!selected_dtc_code(code)) {
        local_notice_ = "Select a fault code first.";
        local_notice_tone_ = Tone::Neutral;
        if (faults_reread_ok_) {
            apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
        }
        return;
    }
    const Snapshot live_snap = engine_.snapshot();
    if (!live_snap.gates.can_faults) {
        return;
    }
    command_posted_log_seq_ = latest_log_seq(live_snap);
    command_pending_ = true;
    local_notice_.clear();
    update_action_buttons();
    engine_.post(CmdReadFreezeFrame{code});
}

void FaultCodesDialog::on_clear_codes() {
    if (!can_faults_ || clear_confirm_open_ || save_dialog_open_ || command_pending_) {
        return;
    }
    const std::vector<FaultEntry> faults_before = model_.faults();
    clear_confirm_open_ = true;
    update_action_buttons();

    QMessageBox confirm(this);
    confirm.setIcon(QMessageBox::Warning);
    confirm.setWindowTitle(QStringLiteral("Clear Fault Codes"));
    confirm.setText(QStringLiteral("Clear all stored fault codes from the ECU?"));
    confirm.setInformativeText(
        QStringLiteral("This clears fault memory only (calibration and OS are untouched) "
                       "and immediately re-reads stored faults from the ECU."));
    confirm.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
    confirm.setDefaultButton(QMessageBox::No);
    const int answer = confirm.exec();

    clear_confirm_open_ = false;
    if (answer != QMessageBox::Yes) {
        update_action_buttons();
        return;
    }

    const Snapshot live_snap = engine_.snapshot();
    if (!isVisible() || !can_faults_ || !live_snap.gates.can_faults) {
        if (isVisible() && faults_reread_ok_) {
            local_notice_ = "Clear cancelled: ECU state changed while confirming.";
            local_notice_tone_ = Tone::Warning;
            apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
        }
        update_action_buttons();
        return;
    }
    if (!faults_equal(faults_before, live_snap.faults)) {
        if (faults_reread_ok_) {
            local_notice_ =
                "Fault list changed while confirming \xE2\x80\x94 review updated codes before clearing.";
            local_notice_tone_ = Tone::Warning;
            apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
        }
        update_action_buttons();
        return;
    }

    command_posted_log_seq_ = latest_log_seq(live_snap);
    command_pending_ = true;
    local_notice_.clear();
    update_action_buttons();
    engine_.post(CmdClearFaults{});
}

void FaultCodesDialog::on_copy_report() {
    if (model_.faults().empty() || !faults_reread_ok_) {
        return;
    }
    const std::string report =
        format_fault_report(model_.faults(), last_freeze_, last_identity_, has_identity_);
    QClipboard* clip = QGuiApplication::clipboard();
    if (clip != nullptr) {
        clip->setText(to_qstring(report));
        if (faults_reread_ok_) {
            local_notice_ = "Fault report copied to clipboard.";
            local_notice_tone_ = Tone::Ok;
            apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
        }
    }
}

void FaultCodesDialog::on_save_report() {
    if (!can_faults_ || !faults_reread_ok_ || model_.faults().empty() ||
        save_dialog_open_ || clear_confirm_open_ || command_pending_) {
        return;
    }
    // Capture the formatted report before the modal file dialog event loop can alter state.
    const std::string report =
        format_fault_report(model_.faults(), last_freeze_, last_identity_, has_identity_);

    save_dialog_open_ = true;
    update_action_buttons();

    const QString default_name = QStringLiteral("MED9_FaultCodes_%1.txt")
        .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));
    const QString path = QFileDialog::getSaveFileName(
        this,
        QStringLiteral("Save Fault Codes Report"),
        default_name,
        QStringLiteral("Text Files (*.txt);;All Files (*.*)"));

    save_dialog_open_ = false;
    update_action_buttons();
    if (path.isEmpty()) {
        return;
    }

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        if (faults_reread_ok_) {
            local_notice_ = "Could not open file for writing: " + file.errorString().toStdString();
            local_notice_tone_ = Tone::Error;
            apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
        }
        return;
    }
    const QByteArray bytes = QByteArray::fromStdString(report);
    if (file.write(bytes) != bytes.size()) {
        if (faults_reread_ok_) {
            local_notice_ = "Failed writing fault report: " + file.errorString().toStdString();
            local_notice_tone_ = Tone::Error;
            apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
        }
        return;
    }
    if (faults_reread_ok_) {
        local_notice_ = "Saved " + QFileInfo(path).fileName().toStdString();
        local_notice_tone_ = Tone::Ok;
        apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
    }
}

bool FaultCodesDialog::selected_dtc_code(std::uint16_t& out_code) const {
    const QItemSelectionModel* sel = table_.selectionModel();
    if (sel == nullptr) {
        return false;
    }
    const QModelIndexList rows = sel->selectedRows();
    if (rows.isEmpty() || !rows.front().isValid() || rows.front().row() < 0) {
        return false;
    }
    const auto idx = static_cast<std::size_t>(rows.front().row());
    if (idx >= model_.faults().size()) {
        return false;
    }
    out_code = model_.faults()[idx].code;
    return true;
}

void FaultCodesDialog::update_action_buttons() {
    const bool enabled =
        can_faults_ && !clear_confirm_open_ && !save_dialog_open_ && !command_pending_;
    std::uint16_t unused_code = 0;
    const bool has_selection = selected_dtc_code(unused_code);
    const bool has_faults = !model_.faults().empty();

    read_btn_.setEnabled(enabled);
    freeze_btn_.setEnabled(enabled && has_selection);
    clear_btn_.setEnabled(enabled);
    copy_btn_.setEnabled(has_faults && faults_reread_ok_);
    save_btn_.setEnabled(has_faults && enabled && faults_reread_ok_);
}

} // namespace med9::ui
