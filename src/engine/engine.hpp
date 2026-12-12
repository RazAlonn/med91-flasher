#pragma once

// C++17-clean Engine facade: the only project header included by src/ui/.
// Verified under /std:c++17 by the engine_hpp_cxx17 target.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace med9 {

class Transport;
class Clock;

using TransportFactory = std::function<std::unique_ptr<Transport>()>;
using ClockFactory = std::function<std::unique_ptr<Clock>()>;

struct EngineConfig {
    std::string data_dir;
};

enum class Activity {
    Idle,
    Identifying,
    ConnectingSecurity,
    PreparingFlash,
    Writing,
    Measuring,
    ReadingFaults,
    ReadingFreezeFrame,
    ClearingFaults,
};

struct UiGates {
    bool can_identify = false;
    bool can_write = false;
    bool can_measure = false;
    bool can_faults = false;
    bool can_abort = false;
    bool can_change_cable = false;
};

enum class CableState {
    Searching,
    Connected,
    DriverBlocked,
    PermissionDenied,
    Busy,
};

struct CableOption {
    std::string id;
    std::string label;
    bool ready = true;
};

struct LinkSnapshot {
    CableState state = CableState::Searching;
    std::string active_id;
    std::string active_label;
    std::string guidance;
    std::vector<CableOption> choices;
    bool auto_selected = true;
    std::string preferred_id;
};

enum class VoltageStatus {
    Millivolts,
    Unavailable,
    ReadFailed,
};

struct VoltageSnapshot {
    VoltageStatus status = VoltageStatus::Unavailable;
    std::uint32_t millivolts = 0;
    std::string detail;
};

struct EcuIdentity {
    std::string bosch_hw;
    std::string bosch_sw;
    std::string vw_sw;
    std::string part_number;
    std::string system_name;
    std::string flash_counter;
};

struct ImageCheck {
    bool ok = false;
    std::uint64_t ticket_id = 0;
    std::size_t checksums_fixed = 0;
    std::vector<std::string> advisories;
    std::string reject_reason;
};

enum class FlashVerdict {
    None,
    Confirmed,
    ChecksumUnconfirmed,
    FinalizeUnconfirmed,
    Failed,
    Aborted,
};

struct MeasuringItem {
    std::uint8_t group = 0;
    std::uint8_t field = 0; // 1..4
    std::string name;
    std::string unit;
    std::string spec;
};

struct MeasuringRow {
    std::uint8_t group = 0;
    std::uint8_t field = 0;
    std::string name;
    std::string value_text;
    std::string unit;
    std::string spec;
};

struct FaultEntry {
    std::uint16_t code = 0;
    std::uint8_t status = 0;
    std::string sae_code;
    std::string vag_code;
    std::string status_bits;
    std::string description;
};

struct FreezeFrameSnapshot {
    bool available = false;
    std::uint16_t dtc_code = 0;
    std::vector<std::string> lines;
};

enum class LogLevel {
    Info,
    Warning,
    Error,
};

struct LogEntry {
    double timestamp_sec = 0.0;
    LogLevel level = LogLevel::Info;
    std::string text;
    std::uint64_t seq = 0;
};

struct CmdSelectCable {
    std::string cable_id;
};

struct CmdIdentify {};

struct CmdConnectSecurity {};

struct CmdFlashCal {
    std::uint64_t ticket_id = 0;
    std::string confirm_token;
};

struct CmdCancelFlash {
    std::uint64_t ticket_id = 0;
};

struct CmdStartMeasuring {
    std::vector<std::uint8_t> groups;
    bool fast_timing = false;
    std::string csv_path;
    std::vector<MeasuringItem> items;
};

struct CmdStopMeasuring {};

struct CmdReadFaults {};

struct CmdReadFreezeFrame {
    std::uint16_t dtc_code = 0;
};

struct CmdClearFaults {};

using Command = std::variant<
    CmdSelectCable,
    CmdIdentify,
    CmdConnectSecurity,
    CmdFlashCal,
    CmdCancelFlash,
    CmdStartMeasuring,
    CmdStopMeasuring,
    CmdReadFaults,
    CmdReadFreezeFrame,
    CmdClearFaults>;

struct Snapshot {
    Activity activity = Activity::Idle;
    UiGates gates;
    LinkSnapshot link;
    VoltageSnapshot voltage;
    bool has_identity = false;
    EcuIdentity identity;
    std::string engine_family;
    double progress = 0.0;
    std::string status_text;
    FlashVerdict last_flash_verdict = FlashVerdict::None;
    std::string last_error;
    std::vector<MeasuringItem> available_measurements;
    std::vector<MeasuringRow> measuring_rows;
    std::uint64_t measuring_samples = 0;
    bool fast_timing_active = false;
    bool csv_recording_active = false;
    std::size_t csv_rows_written = 0;
    std::vector<FaultEntry> faults;
    bool has_read_faults = false;
    bool faults_reread_ok = true;
    FreezeFrameSnapshot freeze_frame;
    bool abort_pending = false;
    std::vector<LogEntry> log;
};

class Engine {
public:
    explicit Engine(EngineConfig cfg);
    Engine(EngineConfig cfg, TransportFactory transport_factory, ClockFactory clock_factory);
    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    Engine(Engine&&) = delete;
    Engine& operator=(Engine&&) = delete;

    // Offline pre-check: validates and stages a 2 MB MED9.1 binary behind ticket_id.
    [[nodiscard]] ImageCheck prepare_cal(const std::string& bin_path);

    // Non-blocking command dispatch to the ECU worker thread.
    void post(Command cmd);

    // Lock-free abort request; never waits behind queued work.
    void abort() noexcept;

    // Thread-safe copy of current UI-facing state and derived UiGates.
    [[nodiscard]] Snapshot snapshot() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace med9
