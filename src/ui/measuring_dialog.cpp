#include "measuring_dialog.hpp"
#include "ui_theme.hpp"

#include <QClipboard>
#include <QDateTime>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QKeySequence>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdio>

namespace med9::ui {

namespace {

constexpr int kWatchColumns = 2;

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

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) {
            return false;
        }
    }
    return true;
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

std::uint64_t latest_log_seq(const Snapshot& snap) noexcept {
    return snap.log.empty() ? 0U : snap.log.back().seq;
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
        default:
            return {};
        }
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
        return monospace_font();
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

MeasuringDialog::MeasuringDialog(Engine& engine, QWidget* parent)
    : QDialog(parent),
      engine_(engine),
      available_model_(nullptr),
      watch_model_(nullptr),
      root_layout_(this),
      top_bar_(this),
      top_layout_(&top_bar_),
      search_label_(QStringLiteral("Search:"), &top_bar_),
      search_edit_(&top_bar_),
      rate_card_(&top_bar_),
      rate_layout_(&rate_card_),
      rate_title_label_(QStringLiteral("Sample Rate:"), &rate_card_),
      rate_value_label_(QStringLiteral("\u2014"), &rate_card_),
      rate_unit_label_(QStringLiteral("Hz"), &rate_card_),
      panes_bar_(this),
      panes_layout_(&panes_bar_),
      left_pane_(&panes_bar_),
      left_layout_(&left_pane_),
      available_header_(QStringLiteral("Available \u2014 double-click to watch"), &left_pane_),
      available_list_(&left_pane_),
      right_pane_(&panes_bar_),
      right_layout_(&right_pane_),
      watch_header_(QStringLiteral("Watching (live)"), &right_pane_),
      watch_table_(&right_pane_),
      delete_shortcut_(QKeySequence::Delete, &watch_table_),
      controls_bar_(this),
      controls_layout_(&controls_bar_),
      start_stop_btn_(QStringLiteral("Start"), &controls_bar_),
      csv_btn_(QStringLiteral("Log to CSV..."), &controls_bar_),
      copy_btn_(QStringLiteral("Copy"), &controls_bar_),
      remove_btn_(QStringLiteral("Remove Selected"), &controls_bar_),
      turbo_check_(QStringLiteral("Turbo"), &controls_bar_),
      status_bar_(this),
      status_layout_(&status_bar_),
      status_label_(QStringLiteral("Double-click a measurement on the left to watch it live."), &status_bar_),
      meta_label_(&status_bar_) {
    setWindowTitle(QStringLiteral("Live Data \u2014 MED9.1 Flasher"));
    resize(880, 560);
    setMinimumSize(680, 440);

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
    rate_layout_.addWidget(&rate_title_label_);
    rate_layout_.addWidget(&rate_value_label_);
    rate_layout_.addWidget(&rate_unit_label_);

    top_layout_.addWidget(&search_label_);
    top_layout_.addWidget(&search_edit_, 1);
    top_layout_.addSpacing(8);
    top_layout_.addWidget(&rate_card_);

    // Split panes.
    panes_layout_.setContentsMargins(0, 0, 0, 0);
    panes_layout_.setSpacing(12);

    left_layout_.setContentsMargins(0, 0, 0, 0);
    left_layout_.setSpacing(5);
    available_list_.setModel(&available_model_);
    available_list_.setUniformItemSizes(true);
    available_list_.setSelectionMode(QAbstractItemView::SingleSelection);
    available_list_.setEditTriggers(QAbstractItemView::NoEditTriggers);
    left_layout_.addWidget(&available_header_);
    left_layout_.addWidget(&available_list_, 1);

    right_layout_.setContentsMargins(0, 0, 0, 0);
    right_layout_.setSpacing(5);
    watch_table_.setModel(&watch_model_);
    watch_table_.setAlternatingRowColors(true);
    watch_table_.setSelectionBehavior(QAbstractItemView::SelectRows);
    watch_table_.setSelectionMode(QAbstractItemView::ExtendedSelection);
    watch_table_.setEditTriggers(QAbstractItemView::NoEditTriggers);
    watch_table_.verticalHeader()->setVisible(false);
    watch_table_.verticalHeader()->setDefaultSectionSize(24);
    watch_table_.horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    watch_table_.horizontalHeader()->setSectionResizeMode(1, QHeaderView::Interactive);
    watch_table_.setColumnWidth(1, 180);
    delete_shortcut_.setContext(Qt::WidgetShortcut);
    right_layout_.addWidget(&watch_header_);
    right_layout_.addWidget(&watch_table_, 1);

    panes_layout_.addWidget(&left_pane_, 10);
    panes_layout_.addWidget(&right_pane_, 14);

    // Controls bar.
    controls_layout_.setContentsMargins(0, 0, 0, 0);
    controls_layout_.setSpacing(8);
    start_stop_btn_.setMinimumWidth(88);
    start_stop_btn_.setStyleSheet(QStringLiteral("QPushButton { font-weight: 600; }"));
    copy_btn_.setToolTip(QStringLiteral("Copy watched values to the clipboard (tab-separated)."));
    turbo_check_.setChecked(true);
    turbo_check_.setToolTip(
        QStringLiteral("Request faster ECU reply timing (KWP2000 0x83). "
                       "Falls back to standard speed if the ECU declines."));
    controls_layout_.addWidget(&start_stop_btn_);
    controls_layout_.addWidget(&csv_btn_);
    controls_layout_.addWidget(&copy_btn_);
    controls_layout_.addWidget(&remove_btn_);
    controls_layout_.addSpacing(6);
    controls_layout_.addWidget(&turbo_check_);
    controls_layout_.addStretch(1);

    // Status bar.
    status_layout_.setContentsMargins(0, 0, 0, 0);
    status_layout_.setSpacing(12);
    status_label_.setWordWrap(true);
    meta_label_.setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    status_layout_.addWidget(&status_label_, 1);
    status_layout_.addWidget(&meta_label_);

    root_layout_.addWidget(&top_bar_);
    root_layout_.addWidget(&panes_bar_, 1);
    root_layout_.addWidget(&controls_bar_);
    root_layout_.addWidget(&status_bar_);

    QObject::connect(&search_edit_, &QLineEdit::textChanged, this, [this](const QString&) {
        refresh_available_list();
    });
    QObject::connect(&available_list_, &QListView::activated, this, [this](const QModelIndex& idx) {
        on_available_activated(idx);
    });
    QObject::connect(&start_stop_btn_, &QPushButton::clicked, this, [this] { on_start_stop(); });
    QObject::connect(&csv_btn_, &QPushButton::clicked, this, [this] { on_toggle_csv(); });
    QObject::connect(&copy_btn_, &QPushButton::clicked, this, [this] { on_copy_values(); });
    QObject::connect(&remove_btn_, &QPushButton::clicked, this, [this] { on_remove_selected(); });
    QObject::connect(&delete_shortcut_, &QShortcut::activated, this, [this] { on_remove_selected(); });
}

void MeasuringDialog::open_and_sync(const Snapshot& snap) {
    apply_snapshot(snap);
    show();
    raise();
    activateWindow();
    search_edit_.setFocus();
    if (!snap.has_identity && snap.gates.can_identify) {
        identify_pending_ = true;
        identify_posted_log_seq_ = latest_log_seq(snap);
        local_notice_ = "Identifying ECU (read-only) to match measurement labels...";
        local_notice_tone_ = Tone::Neutral;
        apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
        engine_.post(CmdIdentify{});
    }
}

void MeasuringDialog::apply_snapshot(const Snapshot& snap) {
    const bool was_measuring = is_measuring_;
    const bool was_identifying = (last_activity_ == Activity::Identifying);
    const bool identity_arrived = snap.has_identity && !last_has_identity_;
    const bool error_changed = !snap.last_error.empty() && snap.last_error != last_error_;
    const std::uint64_t latest_seq = latest_log_seq(snap);

    is_measuring_ = (snap.activity == Activity::Measuring);
    can_measure_ = snap.gates.can_measure;

    if (start_pending_) {
        if (is_measuring_ || snap.activity != Activity::Idle ||
            !snap.last_error.empty() || latest_seq > start_posted_log_seq_) {
            start_pending_ = false;
        }
    }
    if (!is_measuring_ && !start_pending_) {
        stop_pending_ = false;
    }

    if (!items_equal(all_available_, snap.available_measurements)) {
        all_available_ = snap.available_measurements;
        refresh_available_list();
        if (!is_measuring_ && !start_pending_) {
            remap_watched_for_catalog();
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
         (snap.has_identity || !snap.last_error.empty() || latest_seq > identify_posted_log_seq_));
    if (identify_finished) {
        identify_pending_ = false;
        local_notice_.clear();
    } else if (was_identifying && snap.activity != Activity::Identifying) {
        identify_pending_ = false;
    }
    if (error_changed) {
        local_notice_.clear();
    }

    last_activity_ = snap.activity;
    last_has_identity_ = snap.has_identity;
    last_error_ = snap.last_error;

    if (is_measuring_) {
        if (!snap.measuring_rows.empty()) {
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

    update_controls_state();

    if (!local_notice_.empty()) {
        apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
    } else if (is_measuring_) {
        if (!snap.last_error.empty()) {
            apply_styled_label(
                status_label_,
                {"Live data \xE2\x80\x94 CSV error: " + snap.last_error, Tone::Error});
        } else if (snap.csv_recording_active) {
            apply_styled_label(status_label_, {"Streaming live data (recording CSV)", Tone::Ok});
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
    if (snap.csv_recording_active || snap.csv_rows_written > 0U || (!is_measuring_ && !csv_path_.empty())) {
        if (!meta.empty()) {
            meta += "  |  ";
        }
        meta += "CSV rows: " + std::to_string(snap.csv_rows_written);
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
    if ((is_measuring_ || start_pending_) && !stop_pending_) {
        start_pending_ = false;
        stop_pending_ = true;
        engine_.post(CmdStopMeasuring{});
        update_controls_state();
    }
}

void MeasuringDialog::refresh_available_list() {
    const std::string query = search_edit_.text().toStdString();
    available_model_.set_items(filter_measurements(all_available_, query));
}

void MeasuringDialog::remap_watched_for_catalog() {
    if (watched_items_.empty() || all_available_.empty()) {
        return;
    }
    bool changed = false;
    for (std::size_t i = 0; i < watched_items_.size(); ++i) {
        const auto it = std::find_if(
            all_available_.begin(),
            all_available_.end(),
            [&](const MeasuringItem& cand) { return ascii_iequals(cand.name, watched_items_[i].name); });
        if (it != all_available_.end() &&
            (it->group != watched_items_[i].group || it->field != watched_items_[i].field ||
             it->spec != watched_items_[i].spec)) {
            watched_items_[i] = *it;
            if (i < watched_rows_.size()) {
                watched_rows_[i].group = it->group;
                watched_rows_[i].field = it->field;
                watched_rows_[i].spec = it->spec;
            }
            changed = true;
        }
    }
    if (changed) {
        watch_model_.set_rows(watched_rows_);
    }
}

void MeasuringDialog::on_available_activated(const QModelIndex& index) {
    if (is_measuring_ || start_pending_) {
        local_notice_ = "Stop live data before adding or removing measurements.";
        local_notice_tone_ = Tone::Neutral;
        apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
        return;
    }
    const MeasuringItem* item = available_model_.item_at(index.row());
    if (item == nullptr) {
        return;
    }
    const bool already_watched = std::any_of(
        watched_items_.begin(),
        watched_items_.end(),
        [item](const MeasuringItem& w) {
            return (w.group == item->group && w.field == item->field) ||
                ascii_iequals(w.name, item->name);
        });
    if (already_watched) {
        return;
    }
    watched_items_.push_back(*item);
    watched_rows_.push_back(make_empty_row(*item));
    watch_model_.set_rows(watched_rows_);
    local_notice_.clear();
    update_controls_state();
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
            if (ur < watched_rows_.size()) {
                watched_rows_.erase(watched_rows_.begin() + r);
            }
        }
    }
    watch_model_.set_rows(watched_rows_);
    local_notice_.clear();
    update_controls_state();
}

void MeasuringDialog::on_toggle_csv() {
    if (is_measuring_ || start_pending_) {
        return;
    }
    if (!csv_path_.empty()) {
        csv_path_.clear();
        csv_btn_.setText(QStringLiteral("Log to CSV..."));
        local_notice_ = "CSV recording cleared.";
        local_notice_tone_ = Tone::Neutral;
        apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
        return;
    }

    const QString default_name = QStringLiteral("MED9_LOG_%1.csv")
        .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));
    const QString path = QFileDialog::getSaveFileName(
        this,
        QStringLiteral("Save Diagnostic CSV"),
        default_name,
        QStringLiteral("CSV Files (*.csv);;All Files (*.*)"));
    if (path.isEmpty()) {
        return;
    }
    if (is_measuring_ || start_pending_ || engine_.snapshot().activity == Activity::Measuring) {
        return;
    }
    csv_path_ = path.toStdString();
    const QString base = QFileInfo(path).fileName();
    csv_btn_.setText(QStringLiteral("CSV: %1 (Clear)").arg(base));
    local_notice_ = "CSV output armed: " + base.toStdString();
    local_notice_tone_ = Tone::Neutral;
    apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
}

void MeasuringDialog::on_start_stop() {
    if (is_measuring_ || start_pending_) {
        if (!stop_pending_) {
            start_pending_ = false;
            stop_pending_ = true;
            local_notice_ = "Stopping live data...";
            local_notice_tone_ = Tone::Neutral;
            apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
            update_controls_state();
            engine_.post(CmdStopMeasuring{});
        }
        return;
    }

    const Snapshot live_snap = engine_.snapshot();
    if (!can_measure_ || !live_snap.gates.can_measure) {
        return;
    }

    if (watched_items_.empty()) {
        local_notice_ = "Double-click at least one measurement on the left first.";
        local_notice_tone_ = Tone::Warning;
        apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
        return;
    }

    watched_rows_.clear();
    watched_rows_.reserve(watched_items_.size());
    for (const auto& item : watched_items_) {
        watched_rows_.push_back(make_empty_row(item));
    }
    watch_model_.set_rows(watched_rows_);

    start_pending_ = true;
    stop_pending_ = false;
    start_posted_log_seq_ = latest_log_seq(live_snap);
    local_notice_.clear();
    apply_styled_label(status_label_, {"Starting live data...", Tone::Neutral});
    update_controls_state();

    CmdStartMeasuring cmd;
    cmd.fast_timing = turbo_check_.isChecked();
    cmd.csv_path = csv_path_;
    cmd.items = watched_items_;
    engine_.post(std::move(cmd));
}

void MeasuringDialog::on_copy_values() {
    if (watch_model_.rows().empty()) {
        return;
    }
    QClipboard* clip = QGuiApplication::clipboard();
    if (clip != nullptr) {
        clip->setText(to_qstring(format_measuring_tsv(watch_model_.rows())));
        local_notice_ = "Copied " + std::to_string(watch_model_.rows().size()) + " value(s) to clipboard.";
        local_notice_tone_ = Tone::Ok;
        apply_styled_label(status_label_, {local_notice_, local_notice_tone_});
    }
}

void MeasuringDialog::update_controls_state() {
    const bool active = is_measuring_ || start_pending_;
    start_stop_btn_.setText(active ? QStringLiteral("Stop") : QStringLiteral("Start"));
    start_stop_btn_.setEnabled(!stop_pending_ && (active || can_measure_));
    csv_btn_.setEnabled(!active);
    copy_btn_.setEnabled(!watch_model_.rows().empty());
    remove_btn_.setEnabled(!active && !watched_items_.empty());
    turbo_check_.setEnabled(!active);
}

} // namespace med9::ui
