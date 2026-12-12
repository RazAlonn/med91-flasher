#include "private/engine_impl.hpp"
#include "private/engine_mapping.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace med9 {

flash::FlashCallbacks Engine::Impl::make_flash_callbacks() {
    flash::FlashCallbacks cbs;
    cbs.log = [this](std::string_view line) {
        append_log(engine_private::classify_log_level(line), line);
    };
    cbs.progress = [this](double frac, std::string_view msg) {
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.progress = std::clamp(frac, 0.0, 1.0);
        if (!msg.empty()) {
            state.status_text = std::string(msg);
        }
    };
    cbs.frame_log = [](const flash::FrameRecord& rec) {
        engine_private::capture_frame_record(rec);
    };
    cbs.abort_flag = &abort_requested;
    return cbs;
}

void Engine::Impl::publish_identity_from_flasher(const flash::Med9Flasher& flasher) {
    const EcuIdentity id =
        engine_private::decode_ecu_identity(flasher.ecu_ident_lids(), flasher.ecu_ident());
    if (!engine_private::has_any_identity_field(id)) {
        return;
    }
    std::optional<diag::EngineFamily> fam;
    if (catalog.has_value() && !id.part_number.empty()) {
        fam = catalog->engine_family(id.part_number);
    }
    detected_family = fam;

    const std::lock_guard<std::mutex> lock(state_mutex);
    state.has_identity = true;
    state.identity = id;
    state.engine_family =
        fam.has_value() ? std::string(diag::engine_family_name(*fam)) : std::string{};
    if (catalog.has_value() && fam.has_value()) {
        state.available_measurements = engine_private::map_available_measurements(*catalog, *fam);
    }
}

void Engine::Impl::handle_identify() {
    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity == Activity::PreparingFlash) {
            append_log_locked(LogLevel::Warning, "Cannot identify ECU while a calibration write is staged.");
            return;
        }
        state.activity = Activity::Identifying;
        state.last_flash_verdict = FlashVerdict::None;
        state.last_error.clear();
        state.status_text = "Identifying ECU...";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    const Done ready = ensure_transport_on_worker();
    if (!ready.ok()) {
        set_idle_error(ready.error().message);
        return;
    }

    flash::Med9Flasher flasher(*transport, *clock, make_flash_callbacks());
    const Done linked = flasher.reconnect(flash::ReconnectReason::Initial);
    if (!linked.ok()) {
        diag_session->notify_channel_generation(0U);
        set_idle_error(
            linked.error().message,
            linked.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
        return;
    }

    diag_session->notify_channel_generation(flasher.channel_generation());
    (void)flasher.read_ecu_ident();
    if (abort_requested.load(std::memory_order_acquire)) {
        set_idle_error("Identify aborted.", LogLevel::Warning);
        return;
    }
    if (transport->device_lost()) {
        diag_session->notify_channel_generation(0U);
        set_idle_error("OpenPort 2.0 adapter disconnected while reading ECU identity.");
        return;
    }
    publish_identity_from_flasher(flasher);

    const std::lock_guard<std::mutex> lock(state_mutex);
    state.activity = Activity::Idle;
    state.fast_timing_active = false;
    state.status_text = state.has_identity && !state.identity.part_number.empty()
                            ? ("Identified ECU: " + state.identity.part_number)
                            : "ECU link established.";
    state.gates = engine_private::compute_gates(
        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    append_log_locked(LogLevel::Info, state.status_text);
}

void Engine::Impl::handle_connect_security() {
    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (state.activity == Activity::PreparingFlash) {
            append_log_locked(LogLevel::Warning, "Cannot connect security while a calibration write is staged.");
            return;
        }
        state.activity = Activity::ConnectingSecurity;
        state.last_flash_verdict = FlashVerdict::None;
        state.last_error.clear();
        state.status_text = "Connecting and unlocking ECU security...";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    const Done ready = ensure_transport_on_worker();
    if (!ready.ok()) {
        set_idle_error(ready.error().message);
        return;
    }

    flash::Med9Flasher flasher(*transport, *clock, make_flash_callbacks());
    const Done linked = flasher.reconnect(flash::ReconnectReason::Initial);
    if (!linked.ok()) {
        diag_session->notify_channel_generation(0U);
        set_idle_error(
            linked.error().message,
            linked.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
        return;
    }

    diag_session->notify_channel_generation(flasher.channel_generation());
    // Car-proven order: read ident first so ECU data is shown even if SA2 fails.
    (void)flasher.read_ecu_ident();
    if (abort_requested.load(std::memory_order_acquire)) {
        set_idle_error("Security connect aborted.", LogLevel::Warning);
        return;
    }
    if (transport->device_lost()) {
        diag_session->notify_channel_generation(0U);
        set_idle_error("OpenPort 2.0 adapter disconnected while reading ECU identity.");
        return;
    }
    publish_identity_from_flasher(flasher);

    const auto sa2 = flasher.security_access(false);
    if (!sa2.ok()) {
        if (transport->device_lost() || sa2.error().kind == ErrorKind::DeviceOpen) {
            diag_session->notify_channel_generation(0U);
        }
        set_idle_error(
            sa2.error().message,
            sa2.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
        return;
    }

    const std::lock_guard<std::mutex> lock(state_mutex);
    state.activity = Activity::Idle;
    state.fast_timing_active = false;
    state.status_text = "ECU identified and security unlocked.";
    state.gates = engine_private::compute_gates(
        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    append_log_locked(LogLevel::Info, state.status_text);
}

void Engine::Impl::handle_cancel_flash(const CmdCancelFlash& cmd) {
    const std::lock_guard<std::mutex> lock(state_mutex);
    if (staged_cal.has_value() && cmd.ticket_id != 0U && staged_cal->ticket_id != cmd.ticket_id) {
        return;
    }
    staged_cal.reset();
    if (state.activity == Activity::PreparingFlash) {
        state.activity = Activity::Idle;
        state.status_text = "Calibration write cancelled.";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
        append_log_locked(LogLevel::Info, "Calibration write cancelled before starting.");
    }
}

void Engine::Impl::handle_flash_cal(const CmdFlashCal& cmd) {
    std::optional<flash::PreparedCal> cal;
    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (!staged_cal.has_value() || cmd.ticket_id == 0U || staged_cal->ticket_id != cmd.ticket_id) {
            staged_cal.reset();
            if (state.activity == Activity::PreparingFlash) {
                state.activity = Activity::Idle;
            }
            state.last_flash_verdict = FlashVerdict::Failed;
            state.last_error = "No staged calibration matches the requested ticket. Select the file again.";
            state.status_text = state.last_error;
            state.gates = engine_private::compute_gates(
                state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
            append_log_locked(LogLevel::Error, state.last_error);
            return;
        }
        cal = std::move(staged_cal->cal);
        staged_cal.reset();
        state.activity = Activity::Writing;
        state.progress = 0.0;
        state.last_flash_verdict = FlashVerdict::None;
        state.last_error.clear();
        state.status_text = "Starting calibration write...";
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    if (cmd.confirm_token != "FLASH") {
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.activity = Activity::Idle;
        state.last_flash_verdict = FlashVerdict::Failed;
        state.last_error = "Calibration write refused: missing confirmation token (ECU untouched).";
        state.status_text = state.last_error;
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
        append_log_locked(LogLevel::Error, state.last_error);
        return;
    }

    const Done ready = ensure_transport_on_worker();
    if (!ready.ok()) {
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.activity = Activity::Idle;
        state.fast_timing_active = false;
        state.last_flash_verdict = FlashVerdict::Failed;
        state.last_error = ready.error().message;
        state.status_text = ready.error().message;
        state.gates = engine_private::compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
        append_log_locked(LogLevel::Error, ready.error().message);
        return;
    }

    flash::Med9Flasher flasher(*transport, *clock, make_flash_callbacks());
    const auto res = flasher.flash_cal(std::move(*cal), cmd.confirm_token);
    diag_session->notify_channel_generation(res.ok() ? flasher.channel_generation() : 0U);
    publish_identity_from_flasher(flasher);

    const std::lock_guard<std::mutex> lock(state_mutex);
    state.activity = Activity::Idle;
    state.fast_timing_active = false;
    if (res.ok()) {
        switch (res.value()) {
            case flash::FlashVerdict::Confirmed:
                state.last_flash_verdict = FlashVerdict::Confirmed;
                state.progress = 1.0;
                state.status_text =
                    "Calibration write confirmed by ECU. Turn ignition OFF for 10 seconds before starting.";
                append_log_locked(LogLevel::Info, state.status_text);
                break;
            case flash::FlashVerdict::ChecksumUnconfirmed:
                state.last_flash_verdict = FlashVerdict::ChecksumUnconfirmed;
                state.status_text =
                    "Calibration written, but ECU checksum confirmation was not seen. "
                    "Cycle ignition and verify before driving.";
                append_log_locked(LogLevel::Warning, state.status_text);
                break;
            case flash::FlashVerdict::FinalizeUnconfirmed:
                state.last_flash_verdict = FlashVerdict::FinalizeUnconfirmed;
                state.status_text =
                    "Calibration written and checksum passed, but finalization repeats did not all complete. "
                    "Cycle ignition and verify before driving.";
                append_log_locked(LogLevel::Warning, state.status_text);
                break;
        }
    } else {
        const auto& err = res.error();
        state.last_flash_verdict =
            (err.kind == ErrorKind::Aborted) ? FlashVerdict::Aborted : FlashVerdict::Failed;
        state.last_error = err.message;
        state.status_text = err.message;
        append_log_locked(
            err.kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error,
            err.message);
    }
    state.gates = engine_private::compute_gates(
        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
}

} // namespace med9
