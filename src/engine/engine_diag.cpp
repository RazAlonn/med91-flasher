#include "private/engine_impl.hpp"
#include "private/engine_mapping.hpp"

#include "csv.hpp"
#include "faults.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace med9 {

namespace {

constexpr auto kMeasuringYieldInterval = std::chrono::milliseconds(10);

} // namespace

void Engine::Impl::handle_start_measuring(const CmdStartMeasuring& cmd) {
    const std::vector<std::uint8_t> poll_groups = engine_private::derive_poll_groups(cmd);
    std::vector<MeasuringRow> prev_rows;
    if (!cmd.items.empty()) {
        prev_rows.reserve(cmd.items.size());
        for (const auto& item : cmd.items) {
            MeasuringRow row;
            row.group = item.group;
            row.field = item.field;
            row.name = item.name;
            row.unit = item.unit;
            row.spec = item.spec;
            prev_rows.push_back(std::move(row));
        }
    }

    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity == Activity::PreparingFlash) {
            append_log_locked(LogLevel::Warning, "Cannot start measuring while a calibration write is staged.");
            return;
        }
        if (poll_groups.empty()) {
            state.activity = Activity::Idle;
            state.csv_recording_active = false;
            state.fast_timing_active = false;
            state.last_flash_verdict = FlashVerdict::None;
            state.last_error = "Select at least one measurement before starting.";
            state.status_text = state.last_error;
            state.gates = engine_private::compute_gates(
                state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
            append_log_locked(LogLevel::Error, state.last_error);
            return;
        }
        state.activity = Activity::Measuring;
        state.last_flash_verdict = FlashVerdict::None;
        state.last_error.clear();
        state.measuring_rows = prev_rows;
        state.measuring_samples = 0U;
        state.fast_timing_active = false;
        state.csv_recording_active = false;
        state.csv_rows_written = 0U;
        state.status_text = "Starting live data...";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    const Done ready = ensure_transport_on_worker();
    if (!ready.ok()) {
        set_idle_error(ready.error().message);
        return;
    }

    if (diag_session->channel_generation() == 0U) {
        const Done linked = diag_session->reconnect("measuring");
        if (!linked.ok()) {
            set_idle_error(
                linked.error().message,
                linked.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
            return;
        }
    }

    bool fast_active = false;
    if (cmd.fast_timing) {
        const auto ft = diag_session->enable_fast_timing();
        if (ft.ok()) {
            fast_active = (ft.value() == diag::FastTimingStatus::Engaged);
            append_log(
                LogLevel::Info,
                fast_active ? "Fast Timing (0x83) engaged."
                            : "ECU does not support Fast Timing; using standard timing.");
        } else {
            // Unsupported ECUs return Ok(FastTimingStatus::Unsupported); any error here means
            // link/device/abort failure and must return cleanly to Idle rather than spinning.
            set_idle_error(
                ft.error().message,
                ft.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
            return;
        }
    } else {
        const Done disabled = diag_session->disable_fast_timing();
        if (!disabled.ok()) {
            set_idle_error(
                disabled.error().message,
                disabled.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
            return;
        }
    }

    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.fast_timing_active = fast_active;
        state.status_text = "Streaming live data...";
    }

    std::optional<diag::DiagnosticCsvWriter> csv_writer;
    bool csv_enabled = !cmd.csv_path.empty();
    bool csv_pending_open = csv_enabled;
    const double csv_start_sec = clock->now_sec();

    const auto close_csv_writer = [&]() {
        if (csv_writer.has_value()) {
            const Done flushed = csv_writer->flush();
            if (!flushed.ok()) {
                append_log(LogLevel::Warning, "CSV flush warning: " + flushed.error().message);
            }
            csv_writer.reset();
        }
    };

    bool stop_measuring = false;
    while (!stop_measuring &&
           !stop_requested.load(std::memory_order_acquire) &&
           !abort_requested.load(std::memory_order_acquire)) {
        const auto sample_res = diag_session->read_measuring_blocks(poll_groups);
        if (!sample_res.ok()) {
            close_csv_writer();
            set_idle_error(
                sample_res.error().message,
                sample_res.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
            return;
        }
        const auto& sample = sample_res.value();
        std::vector<MeasuringRow> rows;
        if (!cmd.items.empty()) {
            rows = engine_private::build_watched_measuring_rows(cmd.items, sample, prev_rows, catalog_ptr());
            prev_rows = rows;
        } else {
            rows = engine_private::build_measuring_rows(sample, catalog_ptr(), detected_family);
        }

        if (csv_enabled && !sample.empty()) {
            if (csv_pending_open) {
                std::vector<diag::CsvColumn> cols;
                if (!cmd.items.empty()) {
                    std::vector<diag::CsvColumn> requested;
                    requested.reserve(cmd.items.size());
                    for (const auto& item : cmd.items) {
                        requested.push_back(diag::CsvColumn{item.group, item.field, item.name, item.unit});
                    }
                    cols = diag::resolve_csv_columns(requested, sample);
                } else {
                    cols = diag::build_csv_columns(sample, catalog_ptr(), detected_family);
                }
                auto csv_fs_path = engine_private::path_from_utf8(cmd.csv_path);
                if (!csv_fs_path.ok()) {
                    csv_enabled = false;
                    csv_pending_open = false;
                    const std::lock_guard<std::mutex> lock(state_mutex);
                    state.csv_recording_active = false;
                    state.last_error = csv_fs_path.error().message;
                    append_log_locked(LogLevel::Error, csv_fs_path.error().message);
                } else {
                    auto opened = diag::DiagnosticCsvWriter::open(csv_fs_path.value(), cols);
                    if (opened.ok()) {
                        csv_writer = std::move(opened).value();
                        csv_pending_open = false;
                        append_log(LogLevel::Info, "Recording diagnostic CSV: " + cmd.csv_path);
                    } else {
                        csv_enabled = false;
                        csv_pending_open = false;
                        const std::lock_guard<std::mutex> lock(state_mutex);
                        state.csv_recording_active = false;
                        state.last_error = opened.error().message;
                        append_log_locked(LogLevel::Error, opened.error().message);
                    }
                }
            }
            if (csv_writer.has_value()) {
                double elapsed = clock->now_sec() - csv_start_sec;
                if (elapsed < 0.0) {
                    elapsed = 0.0;
                }
                const Done written = csv_writer->write_sample(elapsed, sample, catalog_ptr());
                if (!written.ok()) {
                    csv_enabled = false;
                    csv_writer.reset();
                    const std::lock_guard<std::mutex> lock(state_mutex);
                    state.csv_recording_active = false;
                    state.last_error = written.error().message;
                    append_log_locked(LogLevel::Error, written.error().message);
                }
            }
        }

        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            state.measuring_rows = std::move(rows);
            if (!sample.empty()) {
                ++state.measuring_samples;
            }
            state.fast_timing_active =
                diag_session->fast_timing_enabled() &&
                diag_session->fast_timing_generation().has_value() &&
                *diag_session->fast_timing_generation() == diag_session->channel_generation() &&
                diag_session->channel_generation() > 0U;
            state.csv_recording_active = csv_writer.has_value();
            if (csv_writer.has_value()) {
                state.csv_rows_written = csv_writer->rows_written();
            }
        }

        if (stop_requested.load(std::memory_order_acquire) ||
            abort_requested.load(std::memory_order_acquire)) {
            break;
        }

        std::unique_lock<std::mutex> qlock(queue_mutex);
        queue_cv.wait_for(qlock, kMeasuringYieldInterval, [this] {
            return stop_requested.load(std::memory_order_acquire) ||
                   !queue.empty() ||
                   abort_requested.load(std::memory_order_acquire);
        });
        if (stop_requested.load(std::memory_order_acquire) ||
            abort_requested.load(std::memory_order_acquire)) {
            break;
        }
        while (!queue.empty()) {
            if (stop_requested.load(std::memory_order_acquire) ||
                abort_requested.load(std::memory_order_acquire)) {
                break;
            }
            if (std::holds_alternative<CmdStopMeasuring>(queue.front().cmd)) {
                queue.pop_front();
                stop_measuring = true;
                break;
            }
            // Any non-stop command posted during measuring is refused so live measuring stays
            // single-flight (if a CmdStopMeasuring was queued behind it, stop cleanly).
            const bool has_stop = std::any_of(
                queue.begin(),
                queue.end(),
                [](const engine_private::QueuedCommand& q) {
                    return std::holds_alternative<CmdStopMeasuring>(q.cmd);
                });
            queue.pop_front();
            qlock.unlock();
            append_log(
                LogLevel::Warning,
                has_stop ? "Ignored command queued before StopMeasuring."
                         : "Stop measuring before starting another operation.");
            qlock.lock();
        }
    }

    close_csv_writer();

    const bool aborted_exit =
        !stop_measuring &&
        !stop_requested.load(std::memory_order_acquire) &&
        abort_requested.load(std::memory_order_acquire);
    const std::lock_guard<std::mutex> lock(state_mutex);
    state.activity = Activity::Idle;
    state.csv_recording_active = false;
    if (aborted_exit) {
        state.fast_timing_active = false;
        state.last_error = "Measuring aborted.";
        state.status_text = state.last_error;
        append_log_locked(LogLevel::Warning, state.status_text);
    } else {
        state.status_text = "Live data stopped.";
    }
    state.gates = engine_private::compute_gates(
        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
}

void Engine::Impl::handle_read_faults() {
    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity == Activity::PreparingFlash) {
            append_log_locked(LogLevel::Warning, "Cannot read fault codes while a calibration write is staged.");
            return;
        }
        state.activity = Activity::ReadingFaults;
        state.last_flash_verdict = FlashVerdict::None;
        state.last_error.clear();
        state.status_text = "Reading fault codes...";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    const Done ready = ensure_transport_on_worker();
    if (!ready.ok()) {
        set_idle_error(ready.error().message);
        return;
    }

    const auto res = faults::read_faults(*diag_session, catalog_ptr());
    if (!res.ok()) {
        set_idle_error(
            res.error().message,
            res.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
        return;
    }

    auto mapped = engine_private::map_faults(res.value());
    const std::size_t count = mapped.size();
    const std::lock_guard<std::mutex> lock(state_mutex);
    state.activity = Activity::Idle;
    state.fast_timing_active = false;
    state.faults = std::move(mapped);
    state.has_read_faults = true;
    state.faults_reread_ok = true;
    state.freeze_frame = FreezeFrameSnapshot{};
    state.status_text = count == 0U
                            ? "No fault codes stored."
                            : ("Found " + std::to_string(count) +
                               (count == 1U ? " fault code." : " fault codes."));
    state.gates = engine_private::compute_gates(
        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    append_log_locked(LogLevel::Info, state.status_text);
}

void Engine::Impl::handle_read_freeze_frame(const CmdReadFreezeFrame& cmd) {
    std::uint16_t code16 = cmd.dtc_code;
    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity == Activity::PreparingFlash) {
            append_log_locked(LogLevel::Warning, "Cannot read freeze frame while a calibration write is staged.");
            return;
        }
        state.last_flash_verdict = FlashVerdict::None;
        if (code16 == 0U && !state.faults.empty()) {
            code16 = state.faults.front().code;
        }
        if (code16 == 0U) {
            state.last_error = "No fault code selected for freeze frame.";
            state.status_text = state.last_error;
            append_log_locked(LogLevel::Warning, state.last_error);
            return;
        }
        state.activity = Activity::ReadingFreezeFrame;
        state.last_error.clear();
        state.status_text = "Reading freeze frame...";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    const Done ready = ensure_transport_on_worker();
    if (!ready.ok()) {
        set_idle_error(ready.error().message);
        return;
    }

    const auto res = faults::read_freeze_frame(*diag_session, code16);
    if (!res.ok()) {
        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            state.freeze_frame = FreezeFrameSnapshot{};
        }
        set_idle_error(
            res.error().message,
            res.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
        return;
    }

    auto lines = faults::format_freeze_frame_lines(res.value(), catalog_ptr());
    const std::uint16_t echoed_code = res.value().code16;

    const std::lock_guard<std::mutex> lock(state_mutex);
    state.activity = Activity::Idle;
    state.fast_timing_active = false;
    state.freeze_frame.available = true;
    state.freeze_frame.dtc_code = echoed_code != 0U ? echoed_code : code16;
    state.freeze_frame.lines = std::move(lines);
    state.status_text = "Freeze frame loaded.";
    state.gates = engine_private::compute_gates(
        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    append_log_locked(LogLevel::Info, state.status_text);
}

void Engine::Impl::handle_clear_faults() {
    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity == Activity::PreparingFlash) {
            append_log_locked(LogLevel::Warning, "Cannot clear fault codes while a calibration write is staged.");
            return;
        }
        state.activity = Activity::ClearingFaults;
        state.last_flash_verdict = FlashVerdict::None;
        state.last_error.clear();
        state.status_text = "Clearing fault codes...";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    const Done ready = ensure_transport_on_worker();
    if (!ready.ok()) {
        set_idle_error(ready.error().message);
        return;
    }

    const auto res = faults::clear_faults_and_reread(*diag_session, catalog_ptr());
    if (!res.ok()) {
        set_idle_error(
            res.error().message,
            res.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
        return;
    }

    const auto& report = res.value();
    auto remaining = engine_private::map_faults(report.remaining);
    const std::size_t rem_count = remaining.size();

    const std::lock_guard<std::mutex> lock(state_mutex);
    state.activity = Activity::Idle;
    state.fast_timing_active = false;
    state.freeze_frame = FreezeFrameSnapshot{};
    state.faults_reread_ok = report.reread_ok;
    if (report.reread_ok) {
        state.faults = std::move(remaining);
        state.has_read_faults = true;
        state.status_text = rem_count == 0U
                                ? "Fault codes cleared (0 remaining)."
                                : ("Fault codes cleared; " + std::to_string(rem_count) +
                                   (rem_count == 1U ? " code remains." : " codes remain."));
        append_log_locked(LogLevel::Info, state.status_text);
    } else {
        // Never present old codes as clean when the post-clear re-read fails.
        state.faults.clear();
        state.last_error = report.reread_error;
        state.status_text = "Fault codes cleared, but verification re-read failed. Read faults again.";
        append_log_locked(LogLevel::Warning, state.status_text + " (" + report.reread_error + ")");
    }
    state.gates = engine_private::compute_gates(
        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
}

} // namespace med9
