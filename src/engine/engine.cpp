#include "engine.hpp"

#include "capture.hpp"
#include "catalog.hpp"
#include "csv.hpp"
#include "diag.hpp"
#include "faults.hpp"
#include "flasher.hpp"
#include "j2534_discovery.hpp"
#include "measuring.hpp"
#include "openport_tp20.hpp"
#include "protocol.hpp"
#include "transport.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace med9 {

namespace {

constexpr std::size_t kExpectedBinSize = 0x200000U;
constexpr std::size_t kMaxLogEntries = 200U;
constexpr auto kProdIdleVoltagePollInterval = std::chrono::milliseconds(1500);
constexpr auto kTestIdleVoltagePollInterval = std::chrono::milliseconds(25);
constexpr auto kMeasuringYieldInterval = std::chrono::milliseconds(10);

[[nodiscard]] bool voltage_allows_write(const VoltageSnapshot& v) noexcept {
    switch (v.status) {
        case VoltageStatus::Millivolts:
            return v.millivolts > 0U;
        case VoltageStatus::Unavailable:
            return true;
        case VoltageStatus::ReadFailed:
            return false;
    }
    return false;
}

[[nodiscard]] UiGates compute_gates(
    Activity activity,
    const VoltageSnapshot& voltage,
    bool abort_pending) noexcept {
    const bool idle = (activity == Activity::Idle);
    UiGates g;
    g.can_identify = idle;
    g.can_write = idle && voltage_allows_write(voltage);
    g.can_measure = idle;
    g.can_faults = idle;
    g.can_abort = (activity == Activity::Writing) && !abort_pending;
    g.can_change_driver = idle;
    return g;
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view utf8) {
    std::u8string u8;
    u8.reserve(utf8.size());
    for (const char ch : utf8) {
        u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
    }
    return std::filesystem::path(u8);
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const std::u8string u8 = path.u8string();
    std::string out;
    out.reserve(u8.size());
    for (const char8_t ch : u8) {
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

[[nodiscard]] VoltageSnapshot to_voltage_snapshot(const VoltageReading& reading) {
    VoltageSnapshot out;
    switch (reading.kind) {
        case VoltageKind::Millivolts:
            out.status = VoltageStatus::Millivolts;
            out.millivolts = reading.millivolts;
            out.detail = reading.detail;
            break;
        case VoltageKind::Unavailable:
            out.status = VoltageStatus::Unavailable;
            out.millivolts = 0U;
            out.detail = reading.detail;
            break;
        case VoltageKind::ReadFailed:
            out.status = VoltageStatus::ReadFailed;
            out.millivolts = 0U;
            out.detail = reading.detail;
            break;
    }
    return out;
}

[[nodiscard]] bool ascii_contains_ci(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) {
        return false;
    }
    const auto to_lower = [](char c) noexcept -> char {
        if (c >= 'A' && c <= 'Z') {
            return static_cast<char>(c - 'A' + 'a');
        }
        return c;
    };
    for (std::size_t i = 0U; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0U; j < needle.size(); ++j) {
            if (to_lower(haystack.at(i + j)) != to_lower(needle.at(j))) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] LogLevel classify_log_level(std::string_view text) noexcept {
    if (ascii_contains_ci(text, "error") || ascii_contains_ci(text, "failed") ||
        ascii_contains_ci(text, "refused")) {
        return LogLevel::Error;
    }
    if (ascii_contains_ci(text, "warning") || ascii_contains_ci(text, "warn") ||
        ascii_contains_ci(text, "abort") || ascii_contains_ci(text, "unconfirmed")) {
        return LogLevel::Warning;
    }
    return LogLevel::Info;
}

[[nodiscard]] std::string format_hex_bytes(std::span<const std::uint8_t> data) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    if (!data.empty()) {
        out.reserve(data.size() * 3U - 1U);
    }
    bool first = true;
    for (const std::uint8_t b : data) {
        if (!first) {
            out.push_back(' ');
        }
        first = false;
        out.push_back(kHex[(b >> 4U) & 0x0FU]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

void capture_frame_record(const flash::FrameRecord& rec) noexcept {
    try {
        std::string nrc = "-";
        if (rec.nrc.has_value()) {
            char buf[8] = {};
            const int n = std::snprintf(buf, sizeof(buf), "0x%02X", static_cast<unsigned>(*rec.nrc));
            if (n > 0) {
                nrc.assign(buf, static_cast<std::size_t>(n));
            }
        }
        char ms_buf[32] = {};
        const int ms_n = std::snprintf(ms_buf, sizeof(ms_buf), "%.0fms", rec.ms);
        const std::string_view ms_str =
            ms_n > 0 ? std::string_view(ms_buf, static_cast<std::size_t>(ms_n)) : std::string_view("0ms");

        std::string line;
        line.reserve(64U + rec.what.size() + (rec.tx.size() + rec.rx.size()) * 3U);
        line += "FRAME ";
        line += rec.what;
        line += " tx=[";
        line += format_hex_bytes(rec.tx);
        line += "] rx=[";
        line += format_hex_bytes(rec.rx);
        line += "] nrc=";
        line += nrc;
        line += ' ';
        line += ms_str;
        capture_line(line);
    } catch (...) {
        // Best-effort flight recorder; never throw from callback.
    }
}

[[nodiscard]] std::string printable_ascii(std::span<const std::uint8_t> bytes, std::size_t start, std::size_t count) {
    std::string out;
    if (start >= bytes.size() || count == 0U) {
        return out;
    }
    const std::size_t len = std::min(bytes.size() - start, count);
    out.reserve(len);
    for (const std::uint8_t b : bytes.subspan(start, len)) {
        out.push_back((b >= 0x20U && b < 0x7FU) ? static_cast<char>(b) : ' ');
    }
    return out;
}

[[nodiscard]] std::string collapse_spaces(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    bool in_space = true;
    for (const char ch : text) {
        const bool is_ws = (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n');
        if (is_ws) {
            if (!in_space) {
                out.push_back(' ');
                in_space = true;
            }
        } else {
            out.push_back(ch);
            in_space = false;
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] std::vector<std::string> split_spaces(std::string_view text) {
    std::vector<std::string> tokens;
    std::size_t i = 0U;
    while (i < text.size()) {
        while (i < text.size() && text.at(i) == ' ') {
            ++i;
        }
        const std::size_t start = i;
        while (i < text.size() && text.at(i) != ' ') {
            ++i;
        }
        if (i > start) {
            tokens.emplace_back(text.substr(start, i - start));
        }
    }
    return tokens;
}

[[nodiscard]] std::string format_vag_number(std::string_view pn) {
    if (pn.size() < 9U) {
        return std::string(pn);
    }
    std::string out;
    out.reserve(pn.size() + 3U);
    out.append(pn.substr(0U, 3U));
    out.push_back(' ');
    out.append(pn.substr(3U, 3U));
    out.push_back(' ');
    out.append(pn.substr(6U, 3U));
    if (pn.size() > 9U) {
        out.push_back(' ');
        out.append(pn.substr(9U));
    }
    return out;
}

[[nodiscard]] std::string longest_printable_run(std::span<const std::uint8_t> bytes, std::size_t start) {
    std::string best;
    std::string cur;
    if (start >= bytes.size()) {
        return best;
    }
    for (const std::uint8_t b : bytes.subspan(start)) {
        if (b >= 0x20U && b < 0x7FU) {
            cur.push_back(static_cast<char>(b));
        } else {
            if (cur.size() > best.size()) {
                best = cur;
            }
            cur.clear();
        }
    }
    if (cur.size() > best.size()) {
        best = cur;
    }
    return collapse_spaces(best);
}

[[nodiscard]] EcuIdentity decode_ecu_identity(
    std::span<const flash::IdentLid> lids,
    std::span<const std::uint8_t> raw_ident) {
    EcuIdentity id;

    const auto find_lid = [&](std::uint8_t lid) -> std::span<const std::uint8_t> {
        for (const auto& entry : lids) {
            if (entry.lid == lid) {
                return entry.data;
            }
        }
        return {};
    };

    // Mapping RE'd on MED9.1:
    // 0x92 = Bosch software number, 0x94 = Bosch hardware number,
    // 0x9B = VW part number + coding + component descriptor,
    // 0x9C = [degrade(byte0), attempts(byte1), counter(byte2), 0].
    const auto b92 = find_lid(0x92U);
    if (!b92.empty()) {
        id.bosch_sw = collapse_spaces(printable_ascii(b92, 0U, b92.size()));
    }
    const auto b94 = find_lid(0x94U);
    if (!b94.empty()) {
        id.bosch_hw = collapse_spaces(printable_ascii(b94, 0U, b94.size()));
    }

    const auto b9b = find_lid(0x9BU);
    if (!b9b.empty()) {
        const std::size_t head = std::min<std::size_t>(16U, b9b.size());
        const auto toks = split_spaces(collapse_spaces(printable_ascii(b9b, 0U, head)));
        if (!toks.empty()) {
            const std::string norm = diag::normalize_part_number(toks.at(0U));
            id.part_number = norm;
            id.vw_sw = format_vag_number(norm.empty() ? std::string_view(toks.at(0U)) : std::string_view(norm));
        }
        const std::string coding = toks.size() > 1U ? toks.at(1U) : std::string{};
        const std::string component = longest_printable_run(b9b, 18U);
        if (!component.empty() && !coding.empty()) {
            id.system_name = component + "     " + coding;
        } else if (!component.empty()) {
            id.system_name = component;
        } else {
            id.system_name = coding;
        }
    }

    if (id.part_number.empty() && !raw_ident.empty()) {
        const auto pns = proto::vw_part_numbers(raw_ident);
        if (!pns.empty()) {
            id.part_number = diag::normalize_part_number(pns.at(0U));
            if (id.vw_sw.empty()) {
                id.vw_sw = format_vag_number(id.part_number);
            }
        }
    }

    const auto b9c = find_lid(0x9CU);
    const auto attempts = proto::read_u8(b9c, 1U);
    const auto counter = proto::read_u8(b9c, 2U);
    if (attempts.ok() && counter.ok()) {
        id.flash_counter = std::to_string(static_cast<unsigned>(attempts.value())) + " attempts, " +
                           std::to_string(static_cast<unsigned>(counter.value())) + " successful";
    } else if (attempts.ok()) {
        id.flash_counter = std::to_string(static_cast<unsigned>(attempts.value())) + " attempts";
    }

    return id;
}

[[nodiscard]] bool has_any_identity_field(const EcuIdentity& id) noexcept {
    return !id.bosch_hw.empty() || !id.bosch_sw.empty() || !id.vw_sw.empty() ||
           !id.part_number.empty() || !id.system_name.empty() || !id.flash_counter.empty();
}

[[nodiscard]] std::vector<FaultEntry> map_faults(std::span<const faults::FaultCode> codes) {
    std::vector<FaultEntry> out;
    out.reserve(codes.size());
    for (const auto& fc : codes) {
        FaultEntry entry;
        entry.code = fc.code;
        entry.status = fc.status;
        entry.sae_code = fc.sae_code;
        entry.vag_code = fc.vag_code;
        entry.status_bits = fc.status_bits;
        entry.description = fc.description;
        out.push_back(std::move(entry));
    }
    return out;
}

[[nodiscard]] std::vector<MeasuringItem> map_available_measurements(
    const diag::DiagCatalog& catalog,
    diag::EngineFamily family) {
    const auto labels = catalog.unique_named_measurements(family);
    std::vector<MeasuringItem> out;
    out.reserve(labels.size());
    for (const auto& lbl : labels) {
        MeasuringItem item;
        item.group = lbl.group;
        item.field = lbl.field;
        item.name = lbl.name;
        item.unit = lbl.unit;
        item.spec = lbl.spec;
        out.push_back(std::move(item));
    }
    return out;
}

[[nodiscard]] std::vector<std::uint8_t> derive_poll_groups(const CmdStartMeasuring& cmd) {
    if (cmd.items.empty()) {
        return cmd.groups;
    }
    std::vector<std::uint8_t> groups;
    groups.reserve(cmd.items.size());
    for (const auto& item : cmd.items) {
        if (item.group < 1U || item.group > 254U) {
            continue;
        }
        if (std::find(groups.begin(), groups.end(), item.group) == groups.end()) {
            groups.push_back(item.group);
        }
    }
    return groups;
}

[[nodiscard]] std::vector<MeasuringRow> build_watched_measuring_rows(
    std::span<const MeasuringItem> items,
    std::span<const diag::MeasuringGroup> sample,
    std::span<const MeasuringRow> prev_rows,
    const diag::DiagCatalog* catalog) {
    std::vector<MeasuringRow> rows;
    rows.reserve(items.size());
    for (std::size_t i = 0U; i < items.size(); ++i) {
        const auto& item = items[i];
        MeasuringRow row;
        row.group = item.group;
        row.field = item.field;
        row.name = item.name;
        row.spec = item.spec;

        bool matched = false;
        if (item.field >= 1U) {
            const std::size_t field_idx = static_cast<std::size_t>(item.field) - 1U;
            for (const auto& mg : sample) {
                if (mg.group == item.group && field_idx < mg.fields.size()) {
                    const auto& f = mg.fields.at(field_idx);
                    if (row.name.empty()) {
                        row.name = std::string(diag::default_label(f.raw_type));
                    }
                    row.value_text = diag::format_field_value(f, catalog);
                    std::string unit(diag::display_unit(f));
                    if (unit.empty() && !f.text.has_value() && !std::isnan(f.value) && !item.unit.empty()) {
                        unit = item.unit;
                    }
                    row.unit = std::move(unit);
                    matched = true;
                    break;
                }
            }
        }
        if (!matched && i < prev_rows.size() &&
            prev_rows[i].group == item.group && prev_rows[i].field == item.field) {
            row.value_text = prev_rows[i].value_text;
            row.unit = prev_rows[i].unit;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

[[nodiscard]] std::vector<MeasuringRow> build_measuring_rows(
    std::span<const diag::MeasuringGroup> sample,
    const diag::DiagCatalog* catalog,
    std::optional<diag::EngineFamily> family) {
    std::vector<MeasuringRow> rows;
    for (const auto& mg : sample) {
        for (std::size_t idx = 0U; idx < mg.fields.size(); ++idx) {
            const auto& f = mg.fields.at(idx);
            const auto field_num = static_cast<std::uint8_t>(idx + 1U);
            std::optional<diag::MeasuringLabel> label;
            if (catalog != nullptr && family.has_value()) {
                label = catalog->measuring_label(*family, mg.group, field_num);
            }

            MeasuringRow row;
            row.group = mg.group;
            row.field = field_num;
            if (label.has_value() && !label->name.empty()) {
                row.name = label->name;
            } else {
                row.name = std::string(diag::default_label(f.raw_type));
            }
            row.value_text = diag::format_field_value(f, catalog);

            std::string unit(diag::display_unit(f));
            if (unit.empty() && !f.text.has_value() && !std::isnan(f.value) && label.has_value() &&
                !label->unit.empty()) {
                unit = label->unit;
            }
            row.unit = std::move(unit);
            if (label.has_value()) {
                row.spec = label->spec;
            }
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

[[nodiscard]] Result<Bytes> read_exact_2mb_file(const std::filesystem::path& path) {
    std::error_code ec;
    const auto status = std::filesystem::status(path, ec);
    if (ec || !std::filesystem::is_regular_file(status)) {
        return Error::io("Could not open calibration file: " + path_to_utf8(path));
    }

    const auto file_sz = std::filesystem::file_size(path, ec);
    if (ec) {
        return Error::io("Could not read calibration file size: " + path_to_utf8(path));
    }
    if (file_sz != kExpectedBinSize) {
        return Error::invalid_input(
            "Expected a 2 MB (2,097,152 byte) MED9.1 binary, got " + std::to_string(file_sz) + " bytes.");
    }

    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return Error::io("Could not open calibration file for reading: " + path_to_utf8(path));
    }

    std::string raw(kExpectedBinSize, '\0');
    file.read(raw.data(), static_cast<std::streamsize>(kExpectedBinSize));
    if (file.gcount() != static_cast<std::streamsize>(kExpectedBinSize)) {
        return Error::io("Short read while reading calibration file: " + path_to_utf8(path));
    }
    if (file.peek() != std::char_traits<char>::eof()) {
        return Error::invalid_input("Calibration file grew beyond 2 MB while reading.");
    }

    Bytes bytes;
    bytes.reserve(kExpectedBinSize);
    for (const char ch : raw) {
        bytes.push_back(static_cast<std::uint8_t>(static_cast<unsigned char>(ch)));
    }
    return bytes;
}

struct StagedCal {
    std::uint64_t ticket_id = 0U;
    flash::PreparedCal cal;
};

struct QueuedCommand {
    std::uint64_t seq = 0U;
    Command cmd;
};

} // namespace

struct Engine::Impl {
    EngineConfig config;
    TransportFactory transport_factory;
    ClockFactory clock_factory;
    std::optional<diag::DiagCatalog> catalog;
    std::chrono::milliseconds idle_poll_interval = kProdIdleVoltagePollInterval;

    std::atomic<bool> abort_requested{false};
    std::atomic<bool> abort_pending{false};
    std::atomic<std::uint64_t> next_cmd_seq{0U};
    std::atomic<std::uint64_t> aborted_up_to_seq{0U};

    mutable std::mutex state_mutex;
    Snapshot state;
    std::deque<LogEntry> log_ring;
    std::uint64_t next_log_seq = 0U;
    std::optional<StagedCal> staged_cal;
    std::uint64_t next_ticket_id = 0U;

    std::mutex queue_mutex;
    std::condition_variable_any queue_cv;
    std::deque<QueuedCommand> queue;

    // Worker-thread-exclusive members (never touched outside worker_).
    std::unique_ptr<Clock> clock;
    std::unique_ptr<Transport> transport;
    std::unique_ptr<diag::DiagSession> diag_session;
    std::string active_driver_dll;
    std::optional<diag::EngineFamily> detected_family;

    std::jthread worker;

    Impl(EngineConfig cfg, TransportFactory tf, ClockFactory cf)
        : config(std::move(cfg)),
          transport_factory(std::move(tf)),
          clock_factory(std::move(cf)),
          idle_poll_interval(clock_factory ? kTestIdleVoltagePollInterval : kProdIdleVoltagePollInterval) {
        if (!config.data_dir.empty()) {
            auto loaded = diag::DiagCatalog::load(path_from_utf8(config.data_dir));
            if (loaded.ok()) {
                catalog = std::move(loaded).value();
                // Populate named measurements immediately with the CDL catalog as default until
                // ECU identification resolves the exact family (AXX vs CDL).
                state.available_measurements =
                    map_available_measurements(*catalog, diag::EngineFamily::Cdl);
            } else {
                append_log_locked(
                    LogLevel::Warning,
                    "Diagnostic catalog unavailable (" + loaded.error().message +
                        "); measuring labels and fault descriptions will use defaults.");
            }
        }

        if (!transport_factory) {
            const auto found = discover_j2534_drivers();
            state.drivers.reserve(found.size());
            for (const auto& d : found) {
                state.drivers.push_back(DriverInfo{d.name, d.dll_path});
            }
            if (!config.driver_dll_path.empty()) {
                state.selected_driver_dll = config.driver_dll_path;
            } else if (!state.drivers.empty()) {
                state.selected_driver_dll = state.drivers.front().dll_path;
            }
            state.driver_present =
                !state.selected_driver_dll.empty() && driver_dll_exists(state.selected_driver_dll);
        } else {
            state.selected_driver_dll = config.driver_dll_path;
            state.driver_present = true;
        }

        active_driver_dll = state.selected_driver_dll;
        state.gates = compute_gates(state.activity, state.voltage, false);

        worker = std::jthread([this](std::stop_token st) { worker_loop(std::move(st)); });
    }

    ~Impl() {
        worker.request_stop();
        abort_requested.store(true, std::memory_order_seq_cst);
        abort_pending.store(true, std::memory_order_seq_cst);
        queue_cv.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
    }

    void append_log_locked(LogLevel level, std::string_view text) {
        if (log_ring.size() >= kMaxLogEntries) {
            log_ring.pop_front();
        }
        log_ring.push_back(LogEntry{capture_now_sec(), level, std::string(text), ++next_log_seq});
    }

    void append_log(LogLevel level, std::string_view text) {
        const std::lock_guard<std::mutex> lock(state_mutex);
        append_log_locked(level, text);
    }

    void set_idle_error(std::string_view err_text, LogLevel level = LogLevel::Error) {
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.activity = Activity::Idle;
        state.csv_recording_active = false;
        state.last_error = std::string(err_text);
        state.status_text = std::string(err_text);
        state.gates = compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
        append_log_locked(level, err_text);
    }

    [[nodiscard]] const diag::DiagCatalog* catalog_ptr() const noexcept {
        return catalog.has_value() ? &(*catalog) : nullptr;
    }

    // Worker thread only: reset existing transport and diagnostic session cleanly.
    void reset_transport_on_worker() noexcept {
        diag_session.reset();
        if (transport) {
            transport->set_abort_flag(nullptr);
            transport->close();
            transport.reset();
        }
    }

    // Worker thread only: ensure clock, transport, and diag_session exist.
    [[nodiscard]] Done ensure_transport_on_worker() {
        if (!clock) {
            if (clock_factory) {
                clock = clock_factory();
            }
            if (!clock) {
                clock = std::make_unique<SteadyClock>();
            }
        }
        if (transport) {
            return ok();
        }

        if (transport_factory) {
            transport = transport_factory();
            if (!transport) {
                return Error::device_open("Transport factory returned a null transport.");
            }
        } else {
            if (active_driver_dll.empty()) {
                return Error::device_open(
                    "No OpenPort 2.0 (J2534) driver is selected. Install Tactrix OpenPort 2.0 drivers.");
            }
            if (!driver_dll_exists(active_driver_dll)) {
                return Error::device_open("Selected J2534 driver DLL was not found: " + active_driver_dll);
            }
            transport = std::make_unique<OpenPortTp20>(active_driver_dll);
        }

        transport->set_abort_flag(&abort_requested);

        diag::DiagCallbacks diag_cbs;
        diag_cbs.log = [this](std::string_view line) { append_log(classify_log_level(line), line); };
        diag_cbs.abort_flag = &abort_requested;
        diag_session = std::make_unique<diag::DiagSession>(*transport, *clock, std::move(diag_cbs));
        return ok();
    }

    // Worker thread only: build FlashCallbacks wired to Snapshot + flight recorder + abort flag.
    [[nodiscard]] flash::FlashCallbacks make_flash_callbacks() {
        flash::FlashCallbacks cbs;
        cbs.log = [this](std::string_view line) { append_log(classify_log_level(line), line); };
        cbs.progress = [this](double frac, std::string_view msg) {
            const std::lock_guard<std::mutex> lock(state_mutex);
            state.progress = std::clamp(frac, 0.0, 1.0);
            if (!msg.empty()) {
                state.status_text = std::string(msg);
            }
        };
        cbs.frame_log = [](const flash::FrameRecord& rec) { capture_frame_record(rec); };
        cbs.abort_flag = &abort_requested;
        return cbs;
    }

    // Worker thread only: decode and publish ECU identity + engine family.
    void publish_identity_from_flasher(const flash::Med9Flasher& flasher) {
        const EcuIdentity id = decode_ecu_identity(flasher.ecu_ident_lids(), flasher.ecu_ident());
        if (!has_any_identity_field(id)) {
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
            state.available_measurements = map_available_measurements(*catalog, *fam);
        }
    }

    // Worker thread only: idle READ_VBATT poll. Never runs unless Activity::Idle.
    void poll_idle_voltage() {
        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            if (state.activity != Activity::Idle) {
                return;
            }
        }

        if (!transport) {
            const bool can_create =
                static_cast<bool>(transport_factory) ||
                (!active_driver_dll.empty() && driver_dll_exists(active_driver_dll));
            if (!can_create) {
                const std::lock_guard<std::mutex> lock(state_mutex);
                state.voltage = VoltageSnapshot{VoltageStatus::Unavailable, 0U, {}};
                state.gates = compute_gates(
                    state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
                return;
            }
            const Done created = ensure_transport_on_worker();
            if (!created.ok()) {
                const std::lock_guard<std::mutex> lock(state_mutex);
                state.voltage = VoltageSnapshot{VoltageStatus::Unavailable, 0U, created.error().message};
                state.gates = compute_gates(
                    state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
                return;
            }
        }

        const VoltageReading reading = transport->read_voltage();
        const VoltageSnapshot snap_v = to_voltage_snapshot(reading);
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.voltage = snap_v;
        state.gates = compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    [[nodiscard]] bool is_preparing_flash() const {
        const std::lock_guard<std::mutex> lock(state_mutex);
        return state.activity == Activity::PreparingFlash;
    }

    void handle_select_driver(const CmdSelectDriver& cmd) {
        if (is_preparing_flash()) {
            append_log(LogLevel::Warning, "Cannot change driver while a calibration write is staged.");
            return;
        }
        reset_transport_on_worker();
        active_driver_dll = cmd.dll_path;
        const bool present = transport_factory ? true : (!cmd.dll_path.empty() && driver_dll_exists(cmd.dll_path));

        const std::lock_guard<std::mutex> lock(state_mutex);
        state.selected_driver_dll = cmd.dll_path;
        state.driver_present = present;
        state.voltage = VoltageSnapshot{};
        state.last_flash_verdict = FlashVerdict::None;
        state.last_error.clear();
        state.status_text = present ? "Driver selected." : "Selected driver DLL was not found.";
        state.gates = compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
        append_log_locked(
            present ? LogLevel::Info : LogLevel::Warning,
            "Selected J2534 driver: " + cmd.dll_path);
    }

    void handle_identify() {
        if (is_preparing_flash()) {
            append_log(LogLevel::Warning, "Cannot identify ECU while a calibration write is staged.");
            return;
        }
        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            state.activity = Activity::Identifying;
            state.last_flash_verdict = FlashVerdict::None;
            state.last_error.clear();
            state.status_text = "Identifying ECU...";
            state.gates = compute_gates(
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
            set_idle_error(
                linked.error().message,
                linked.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
            return;
        }

        diag_session->notify_channel_generation(flasher.channel_generation());
        (void)flasher.read_ecu_ident();
        publish_identity_from_flasher(flasher);

        const std::lock_guard<std::mutex> lock(state_mutex);
        state.activity = Activity::Idle;
        state.status_text = state.has_identity && !state.identity.part_number.empty()
                                ? ("Identified ECU: " + state.identity.part_number)
                                : "ECU link established.";
        state.gates = compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
        append_log_locked(LogLevel::Info, state.status_text);
    }

    void handle_connect_security() {
        if (is_preparing_flash()) {
            append_log(LogLevel::Warning, "Cannot connect security while a calibration write is staged.");
            return;
        }
        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            state.activity = Activity::ConnectingSecurity;
            state.last_flash_verdict = FlashVerdict::None;
            state.last_error.clear();
            state.status_text = "Connecting and unlocking ECU security...";
            state.gates = compute_gates(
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
            set_idle_error(
                linked.error().message,
                linked.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
            return;
        }

        diag_session->notify_channel_generation(flasher.channel_generation());
        // Car-proven order: read ident first so ECU data is shown even if SA2 fails.
        (void)flasher.read_ecu_ident();
        publish_identity_from_flasher(flasher);

        const auto sa2 = flasher.security_access(false);
        if (!sa2.ok()) {
            set_idle_error(
                sa2.error().message,
                sa2.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
            return;
        }

        const std::lock_guard<std::mutex> lock(state_mutex);
        state.activity = Activity::Idle;
        state.status_text = "ECU identified and security unlocked.";
        state.gates = compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
        append_log_locked(LogLevel::Info, state.status_text);
    }

    void handle_cancel_flash(const CmdCancelFlash& cmd) {
        const std::lock_guard<std::mutex> lock(state_mutex);
        if (staged_cal.has_value() && cmd.ticket_id != 0U && staged_cal->ticket_id != cmd.ticket_id) {
            return;
        }
        staged_cal.reset();
        if (state.activity == Activity::PreparingFlash) {
            state.activity = Activity::Idle;
            state.status_text = "Calibration write cancelled.";
            state.gates = compute_gates(
                state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
            append_log_locked(LogLevel::Info, "Calibration write cancelled before starting.");
        }
    }

    void handle_flash_cal(const CmdFlashCal& cmd) {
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
                state.gates = compute_gates(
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
            state.gates = compute_gates(
                state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
        }

        if (cmd.confirm_token != "FLASH") {
            const std::lock_guard<std::mutex> lock(state_mutex);
            state.activity = Activity::Idle;
            state.last_flash_verdict = FlashVerdict::Failed;
            state.last_error = "Calibration write refused: missing confirmation token (ECU untouched).";
            state.status_text = state.last_error;
            state.gates = compute_gates(
                state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
            append_log_locked(LogLevel::Error, state.last_error);
            return;
        }

        const Done ready = ensure_transport_on_worker();
        if (!ready.ok()) {
            const std::lock_guard<std::mutex> lock(state_mutex);
            state.activity = Activity::Idle;
            state.last_flash_verdict = FlashVerdict::Failed;
            state.last_error = ready.error().message;
            state.status_text = ready.error().message;
            state.gates = compute_gates(
                state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
            append_log_locked(LogLevel::Error, ready.error().message);
            return;
        }

        flash::Med9Flasher flasher(*transport, *clock, make_flash_callbacks());
        const auto res = flasher.flash_cal(std::move(*cal), cmd.confirm_token);
        diag_session->notify_channel_generation(flasher.channel_generation());
        publish_identity_from_flasher(flasher);

        const std::lock_guard<std::mutex> lock(state_mutex);
        state.activity = Activity::Idle;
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
        state.gates = compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    void handle_start_measuring(const CmdStartMeasuring& cmd, std::stop_token st) {
        if (is_preparing_flash()) {
            append_log(LogLevel::Warning, "Cannot start measuring while a calibration write is staged.");
            return;
        }
        const std::vector<std::uint8_t> poll_groups = derive_poll_groups(cmd);
        if (poll_groups.empty()) {
            {
                const std::lock_guard<std::mutex> lock(state_mutex);
                state.last_flash_verdict = FlashVerdict::None;
            }
            set_idle_error("Select at least one measurement before starting.");
            return;
        }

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
            state.activity = Activity::Measuring;
            state.last_flash_verdict = FlashVerdict::None;
            state.last_error.clear();
            state.measuring_rows = prev_rows;
            state.measuring_samples = 0U;
            state.fast_timing_active = false;
            state.csv_recording_active = false;
            state.csv_rows_written = 0U;
            state.status_text = "Starting live data...";
            state.gates = compute_gates(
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
            } else if (ft.error().kind == ErrorKind::DeviceOpen || ft.error().kind == ErrorKind::Aborted) {
                set_idle_error(
                    ft.error().message,
                    ft.error().kind == ErrorKind::Aborted ? LogLevel::Warning : LogLevel::Error);
                return;
            } else {
                append_log(LogLevel::Warning, "Fast Timing failed: " + ft.error().message);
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
        while (!stop_measuring && !st.stop_requested() && !abort_requested.load(std::memory_order_acquire)) {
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
                rows = build_watched_measuring_rows(cmd.items, sample, prev_rows, catalog_ptr());
                prev_rows = rows;
            } else {
                rows = build_measuring_rows(sample, catalog_ptr(), detected_family);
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
                    auto opened = diag::DiagnosticCsvWriter::open(path_from_utf8(cmd.csv_path), cols);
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
                    diag_session->fast_timing_enabled() && diag_session->fast_timing_generation().has_value();
                state.csv_recording_active = csv_writer.has_value();
                if (csv_writer.has_value()) {
                    state.csv_rows_written = csv_writer->rows_written();
                }
            }

            if (st.stop_requested() || abort_requested.load(std::memory_order_acquire)) {
                break;
            }

            std::unique_lock<std::mutex> qlock(queue_mutex);
            queue_cv.wait_for(qlock, st, kMeasuringYieldInterval, [this] {
                return !queue.empty() || abort_requested.load(std::memory_order_acquire);
            });
            if (st.stop_requested() || abort_requested.load(std::memory_order_acquire)) {
                break;
            }
            while (!queue.empty()) {
                if (std::holds_alternative<CmdStopMeasuring>(queue.front().cmd)) {
                    queue.pop_front();
                    stop_measuring = true;
                    break;
                }
                // Any non-stop command posted during measuring is refused so live measuring stays
                // single-flight (if a CmdStopMeasuring was queued behind it, stop cleanly).
                const bool has_stop = std::any_of(queue.begin(), queue.end(), [](const QueuedCommand& q) {
                    return std::holds_alternative<CmdStopMeasuring>(q.cmd);
                });
                if (has_stop) {
                    // Drop the premature command and keep draining until CmdStopMeasuring.
                    queue.pop_front();
                    qlock.unlock();
                    append_log(LogLevel::Warning, "Ignored command queued before StopMeasuring.");
                    qlock.lock();
                } else {
                    queue.pop_front();
                    qlock.unlock();
                    append_log(LogLevel::Warning, "Stop measuring before starting another operation.");
                    qlock.lock();
                }
            }
        }

        close_csv_writer();

        const bool aborted_exit =
            !stop_measuring && !st.stop_requested() && abort_requested.load(std::memory_order_acquire);
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.activity = Activity::Idle;
        state.csv_recording_active = false;
        if (aborted_exit) {
            state.last_error = "Measuring aborted.";
            state.status_text = state.last_error;
            append_log_locked(LogLevel::Warning, state.status_text);
        } else {
            state.status_text = "Live data stopped.";
        }
        state.gates = compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    void handle_read_faults() {
        if (is_preparing_flash()) {
            append_log(LogLevel::Warning, "Cannot read fault codes while a calibration write is staged.");
            return;
        }
        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            state.activity = Activity::ReadingFaults;
            state.last_flash_verdict = FlashVerdict::None;
            state.last_error.clear();
            state.status_text = "Reading fault codes...";
            state.gates = compute_gates(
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

        auto mapped = map_faults(res.value());
        const std::size_t count = mapped.size();
        const std::lock_guard<std::mutex> lock(state_mutex);
        state.activity = Activity::Idle;
        state.faults = std::move(mapped);
        state.has_read_faults = true;
        state.faults_reread_ok = true;
        state.freeze_frame = FreezeFrameSnapshot{};
        state.status_text = count == 0U
                                ? "No fault codes stored."
                                : ("Found " + std::to_string(count) +
                                   (count == 1U ? " fault code." : " fault codes."));
        state.gates = compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
        append_log_locked(LogLevel::Info, state.status_text);
    }

    void handle_read_freeze_frame(const CmdReadFreezeFrame& cmd) {
        if (is_preparing_flash()) {
            append_log(LogLevel::Warning, "Cannot read freeze frame while a calibration write is staged.");
            return;
        }
        std::uint16_t code16 = cmd.dtc_code;
        {
            const std::lock_guard<std::mutex> lock(state_mutex);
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
            state.gates = compute_gates(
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
        state.freeze_frame.available = true;
        state.freeze_frame.dtc_code = echoed_code != 0U ? echoed_code : code16;
        state.freeze_frame.lines = std::move(lines);
        state.status_text = "Freeze frame loaded.";
        state.gates = compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
        append_log_locked(LogLevel::Info, state.status_text);
    }

    void handle_clear_faults() {
        if (is_preparing_flash()) {
            append_log(LogLevel::Warning, "Cannot clear fault codes while a calibration write is staged.");
            return;
        }
        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            state.activity = Activity::ClearingFaults;
            state.last_flash_verdict = FlashVerdict::None;
            state.last_error.clear();
            state.status_text = "Clearing fault codes...";
            state.gates = compute_gates(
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
        auto remaining = map_faults(report.remaining);
        const std::size_t rem_count = remaining.size();

        const std::lock_guard<std::mutex> lock(state_mutex);
        state.activity = Activity::Idle;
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
        state.gates = compute_gates(
            state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
    }

    void resolve_aborted_command(const Command& cmd) {
        std::visit(
            [this](const auto& c) {
                using T = std::decay_t<decltype(c)>;
                if constexpr (std::is_same_v<T, CmdCancelFlash>) {
                    handle_cancel_flash(c);
                } else if constexpr (std::is_same_v<T, CmdStopMeasuring>) {
                    // Already idle; safe no-op.
                } else if constexpr (std::is_same_v<T, CmdFlashCal>) {
                    const std::lock_guard<std::mutex> lock(state_mutex);
                    if (staged_cal.has_value() &&
                        (c.ticket_id == 0U || staged_cal->ticket_id == c.ticket_id)) {
                        staged_cal.reset();
                    }
                    if (state.activity == Activity::PreparingFlash) {
                        state.activity = Activity::Idle;
                    }
                    state.last_flash_verdict = FlashVerdict::Aborted;
                    state.last_error = "Calibration write aborted before starting (ECU untouched).";
                    state.status_text = state.last_error;
                    state.gates = compute_gates(
                        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
                    append_log_locked(LogLevel::Warning, state.last_error);
                } else {
                    const std::lock_guard<std::mutex> lock(state_mutex);
                    if (state.activity == Activity::PreparingFlash) {
                        append_log_locked(LogLevel::Warning, "Queued operation cancelled by abort.");
                        return;
                    }
                    state.activity = Activity::Idle;
                    state.csv_recording_active = false;
                    state.last_flash_verdict = FlashVerdict::None;
                    state.last_error = "Operation aborted.";
                    state.status_text = state.last_error;
                    state.gates = compute_gates(
                        state.activity, state.voltage, abort_pending.load(std::memory_order_acquire));
                    append_log_locked(LogLevel::Warning, state.last_error);
                }
            },
            cmd);
    }

    void dispatch_command(Command&& cmd, const std::stop_token& st) {
        std::visit(
            [this, &st](auto&& c) {
                using T = std::decay_t<decltype(c)>;
                if constexpr (std::is_same_v<T, CmdSelectDriver>) {
                    handle_select_driver(c);
                } else if constexpr (std::is_same_v<T, CmdIdentify>) {
                    handle_identify();
                } else if constexpr (std::is_same_v<T, CmdConnectSecurity>) {
                    handle_connect_security();
                } else if constexpr (std::is_same_v<T, CmdFlashCal>) {
                    handle_flash_cal(c);
                } else if constexpr (std::is_same_v<T, CmdCancelFlash>) {
                    handle_cancel_flash(c);
                } else if constexpr (std::is_same_v<T, CmdStartMeasuring>) {
                    handle_start_measuring(c, st);
                } else if constexpr (std::is_same_v<T, CmdStopMeasuring>) {
                    // Already idle; safe no-op.
                } else if constexpr (std::is_same_v<T, CmdReadFaults>) {
                    handle_read_faults();
                } else if constexpr (std::is_same_v<T, CmdReadFreezeFrame>) {
                    handle_read_freeze_frame(c);
                } else if constexpr (std::is_same_v<T, CmdClearFaults>) {
                    handle_clear_faults();
                }
            },
            std::move(cmd));
    }

    void worker_loop(std::stop_token st) {
        while (!st.stop_requested()) {
            std::optional<QueuedCommand> next;
            bool timed_out = false;
            {
                std::unique_lock<std::mutex> lock(queue_mutex);
                if (queue.empty() && abort_pending.load(std::memory_order_acquire)) {
                    // All commands posted before abort() have completed; return cleanly to Idle.
                    abort_requested.store(false, std::memory_order_seq_cst);
                    abort_pending.store(false, std::memory_order_seq_cst);
                }
                const bool woken = queue_cv.wait_for(
                    lock,
                    st,
                    idle_poll_interval,
                    [this] {
                        return !queue.empty() || abort_pending.load(std::memory_order_acquire);
                    });
                if (st.stop_requested()) {
                    break;
                }
                if (woken && !queue.empty()) {
                    next = std::move(queue.front());
                    queue.pop_front();
                } else if (queue.empty() && abort_pending.load(std::memory_order_acquire)) {
                    abort_requested.store(false, std::memory_order_seq_cst);
                    abort_pending.store(false, std::memory_order_seq_cst);
                } else {
                    timed_out = true;
                }
            }

            if (next.has_value()) {
                const bool is_control =
                    std::holds_alternative<CmdCancelFlash>(next->cmd) ||
                    std::holds_alternative<CmdStopMeasuring>(next->cmd);
                if (!is_control && next->seq <= aborted_up_to_seq.load(std::memory_order_seq_cst)) {
                    resolve_aborted_command(next->cmd);
                    continue;
                }
                if (!is_control) {
                    // Clear prior abort state, then re-verify against concurrent abort() / shutdown.
                    abort_requested.store(false, std::memory_order_seq_cst);
                    abort_pending.store(false, std::memory_order_seq_cst);
                    if (st.stop_requested()) {
                        abort_requested.store(true, std::memory_order_seq_cst);
                        break;
                    }
                    if (next->seq <= aborted_up_to_seq.load(std::memory_order_seq_cst)) {
                        abort_pending.store(true, std::memory_order_seq_cst);
                        abort_requested.store(true, std::memory_order_seq_cst);
                        resolve_aborted_command(next->cmd);
                        continue;
                    }
                }
                dispatch_command(std::move(next->cmd), st);
            } else if (timed_out) {
                poll_idle_voltage();
            }
        }

        // Release hardware/transport deterministically on the owning ECU worker thread.
        reset_transport_on_worker();
        clock.reset();
    }
};

Engine::Engine(EngineConfig cfg)
    : Engine(std::move(cfg), TransportFactory{}, ClockFactory{}) {}

Engine::Engine(EngineConfig cfg, TransportFactory transport_factory, ClockFactory clock_factory)
    : impl_(std::make_unique<Impl>(
          std::move(cfg),
          std::move(transport_factory),
          std::move(clock_factory))) {}

Engine::~Engine() = default;

ImageCheck Engine::prepare_cal(const std::string& bin_path) {
    ImageCheck out;
    {
        const std::lock_guard<std::mutex> lock(impl_->state_mutex);
        if (impl_->state.activity != Activity::Idle &&
            impl_->state.activity != Activity::PreparingFlash) {
            out.ok = false;
            out.reject_reason = "Cannot prepare a calibration file while another operation is running.";
            return out;
        }
        if (!voltage_allows_write(impl_->state.voltage)) {
            out.ok = false;
            out.reject_reason =
                "Cannot prepare calibration write: OBD power is unavailable or voltage read failed.";
            return out;
        }
    }

    auto raw = read_exact_2mb_file(path_from_utf8(bin_path));
    if (!raw.ok()) {
        out.ok = false;
        out.reject_reason = raw.error().message;
        return out;
    }

    auto prepared = flash::prepare_cal(raw.value());
    if (!prepared.ok()) {
        out.ok = false;
        out.reject_reason = prepared.error().message;
        return out;
    }

    auto cal = std::move(prepared).value();
    const std::lock_guard<std::mutex> lock(impl_->state_mutex);
    if (impl_->state.activity != Activity::Idle &&
        impl_->state.activity != Activity::PreparingFlash) {
        out.ok = false;
        out.reject_reason = "Another operation started while checking the calibration file.";
        return out;
    }
    if (!voltage_allows_write(impl_->state.voltage)) {
        out.ok = false;
        out.reject_reason =
            "Cannot prepare calibration write: OBD power is unavailable or voltage read failed.";
        return out;
    }

    const std::uint64_t ticket = ++impl_->next_ticket_id;
    out.ok = true;
    out.ticket_id = ticket;
    out.checksums_fixed = cal.checksums_fixed();
    out.advisories = cal.advisories();

    impl_->staged_cal.emplace(StagedCal{ticket, std::move(cal)});
    impl_->state.activity = Activity::PreparingFlash;
    impl_->state.last_flash_verdict = FlashVerdict::None;
    impl_->state.last_error.clear();
    impl_->state.status_text = "Calibration verified. Confirm to begin write.";
    impl_->state.gates = compute_gates(
        impl_->state.activity, impl_->state.voltage, impl_->abort_pending.load(std::memory_order_acquire));

    impl_->append_log_locked(
        LogLevel::Info,
        "Prepared calibration image (checksums auto-fixed: " + std::to_string(out.checksums_fixed) + ").");
    for (const auto& adv : out.advisories) {
        impl_->append_log_locked(LogLevel::Warning, adv);
    }

    return out;
}

void Engine::post(Command cmd) {
    {
        const std::lock_guard<std::mutex> qlock(impl_->queue_mutex);
        const std::uint64_t seq = impl_->next_cmd_seq.fetch_add(1U, std::memory_order_seq_cst) + 1U;
        impl_->queue.push_back(QueuedCommand{seq, std::move(cmd)});
    }
    impl_->queue_cv.notify_one();
}

void Engine::abort() noexcept {
    const std::uint64_t up_to = impl_->next_cmd_seq.load(std::memory_order_seq_cst);
    std::uint64_t prev = impl_->aborted_up_to_seq.load(std::memory_order_seq_cst);
    while (prev < up_to && !impl_->aborted_up_to_seq.compare_exchange_weak(
                               prev, up_to, std::memory_order_seq_cst, std::memory_order_seq_cst)) {
    }
    impl_->abort_pending.store(true, std::memory_order_seq_cst);
    impl_->abort_requested.store(true, std::memory_order_seq_cst);
    impl_->queue_cv.notify_all();
}

Snapshot Engine::snapshot() const {
    const std::lock_guard<std::mutex> lock(impl_->state_mutex);
    Snapshot snap = impl_->state;
    snap.abort_pending = impl_->abort_pending.load(std::memory_order_acquire);
    snap.gates = compute_gates(snap.activity, snap.voltage, snap.abort_pending);
    snap.log.assign(impl_->log_ring.begin(), impl_->log_ring.end());
    return snap;
}

} // namespace med9
