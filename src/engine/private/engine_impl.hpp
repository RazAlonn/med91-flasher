#pragma once

#include "catalog.hpp"
#include "diag.hpp"
#include "engine.hpp"
#include "flasher.hpp"
#include "link.hpp"
#include "result.hpp"
#include "transport.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace med9 {

namespace engine_private {

struct StagedCal {
    std::uint64_t ticket_id = 0U;
    flash::PreparedCal cal;
};

struct QueuedCommand {
    std::uint64_t seq = 0U;
    Command cmd;
};

} // namespace engine_private

struct Engine::Impl {
    EngineConfig config;
    TransportFactory transport_factory;
    ClockFactory clock_factory;
    std::optional<diag::DiagCatalog> catalog;
    bool use_test_poll_interval = false;

    std::atomic<bool> stop_requested{false};
    std::atomic<bool> abort_requested{false};
    std::atomic<bool> abort_pending{false};
    std::atomic<std::uint64_t> next_cmd_seq{0U};
    std::atomic<std::uint64_t> aborted_up_to_seq{0U};

    mutable std::mutex state_mutex;
    Snapshot state;
    std::deque<LogEntry> log_ring;
    std::uint64_t next_log_seq = 0U;
    std::optional<engine_private::StagedCal> staged_cal;
    std::uint64_t next_ticket_id = 0U;
    bool selecting_cable = false;

    std::mutex queue_mutex;
    std::condition_variable queue_cv;
    std::deque<engine_private::QueuedCommand> queue;

    // Worker-thread-exclusive members (never touched outside worker).
    std::unique_ptr<Clock> clock;
    std::unique_ptr<Transport> transport;
    Link* link_ptr = nullptr;
    std::unique_ptr<diag::DiagSession> diag_session;
    std::string selected_cable_id;
    std::optional<diag::EngineFamily> detected_family;

    std::thread worker;

    Impl(EngineConfig cfg, TransportFactory tf, ClockFactory cf);
    ~Impl();

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    // Core runtime and worker loop (engine.cpp).
    [[nodiscard]] std::chrono::milliseconds current_idle_poll_interval() const;
    void append_log_locked(LogLevel level, std::string_view text);
    void append_log(LogLevel level, std::string_view text);
    void set_idle_error(std::string_view err_text, LogLevel level = LogLevel::Error);
    [[nodiscard]] const diag::DiagCatalog* catalog_ptr() const noexcept;
    void reset_transport_on_worker() noexcept;
    [[nodiscard]] Done ensure_transport_on_worker();
    void poll_idle_link();
    void handle_select_cable(const CmdSelectCable& cmd);
    void resolve_aborted_command(const Command& cmd);
    void dispatch_command(Command&& cmd);
    void worker_loop();

    // Flash and ECU identification handlers (engine_flash.cpp).
    [[nodiscard]] flash::FlashCallbacks make_flash_callbacks();
    void publish_identity_from_flasher(const flash::Med9Flasher& flasher);
    void handle_identify();
    void handle_connect_security();
    void handle_cancel_flash(const CmdCancelFlash& cmd);
    void handle_flash_cal(const CmdFlashCal& cmd);

    // Live measuring and fault diagnostics handlers (engine_diag.cpp).
    void handle_start_measuring(const CmdStartMeasuring& cmd);
    void handle_read_faults();
    void handle_read_freeze_frame(const CmdReadFreezeFrame& cmd);
    void handle_clear_faults();
};

} // namespace med9
