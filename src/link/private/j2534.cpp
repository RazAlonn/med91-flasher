#include "private/j2534.hpp"
#include "protocol.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>

namespace med9::link_private {
namespace {

// J2534 PassThru API is strictly __stdcall on 32-bit x86. Using __cdecl corrupts the stack.
using FnOpen = std::int32_t(__stdcall*)(const void*, std::uint32_t*);
using FnClose = std::int32_t(__stdcall*)(std::uint32_t);
using FnConnect = std::int32_t(__stdcall*)(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t*);
using FnDisconnect = std::int32_t(__stdcall*)(std::uint32_t);
using FnReadMsgs = std::int32_t(__stdcall*)(std::uint32_t, PassThruMsg*, std::uint32_t*, std::uint32_t);
using FnWriteMsgs = std::int32_t(__stdcall*)(std::uint32_t, const PassThruMsg*, std::uint32_t*, std::uint32_t);
using FnStartMsgFilter = std::int32_t(__stdcall*)(
    std::uint32_t,
    std::uint32_t,
    const PassThruMsg*,
    const PassThruMsg*,
    const PassThruMsg*,
    std::uint32_t*);
using FnGetLastError = std::int32_t(__stdcall*)(char*);
using FnIoctl = std::int32_t(__stdcall*)(std::uint32_t, std::uint32_t, const void*, void*);
using FnStartPeriodic = std::int32_t(__stdcall*)(std::uint32_t, const PassThruMsg*, std::uint32_t*, std::uint32_t);
using FnStopPeriodic = std::int32_t(__stdcall*)(std::uint32_t, std::uint32_t);

struct SConfig {
    std::uint32_t parameter = 0U;
    std::uint32_t value = 0U;
};

struct SConfigList {
    std::uint32_t num_of_params = 0U;
    const SConfig* config_ptr = nullptr;
};

std::wstring utf8_to_wide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    const int written = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    if (written <= 0) {
        return {};
    }
    out.resize(static_cast<std::size_t>(written));
    return out;
}

template <typename Fn>
Fn resolve_symbol(HMODULE lib, const char* name) noexcept {
    const FARPROC raw = GetProcAddress(lib, name);
    return reinterpret_cast<Fn>(raw);
}

class J2534Device final : public J2534Port {
public:
    J2534Device() = default;

    ~J2534Device() override {
        close();
    }

    J2534Device(const J2534Device&) = delete;
    J2534Device& operator=(const J2534Device&) = delete;
    J2534Device(J2534Device&&) = delete;
    J2534Device& operator=(J2534Device&&) = delete;

    Done load(std::string_view dll_path) {
        if (dll_path.empty()) {
            return Error::device_open("No J2534 driver DLL path selected.");
        }
        const std::wstring wide = utf8_to_wide(dll_path);
        if (wide.empty()) {
            return Error::device_open("Invalid J2534 driver DLL path.");
        }

        const bool has_dir_sep = (wide.find_first_of(L"\\/") != std::wstring::npos);
        if (has_dir_sep) {
            std::filesystem::path load_path{wide};
            load_path.make_preferred();
            if (!load_path.is_absolute()) {
                std::error_code ec;
                const auto abs_path = std::filesystem::absolute(load_path, ec);
                if (!ec && !abs_path.empty()) {
                    load_path = abs_path;
                }
            }
            if (load_path.is_absolute()) {
                const std::wstring full_wide = load_path.wstring();
                lib_ = LoadLibraryExW(full_wide.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            } else {
                lib_ = LoadLibraryW(wide.c_str());
            }
        } else {
            lib_ = LoadLibraryW(wide.c_str());
        }
        if (lib_ == nullptr) {
            const DWORD win_err = GetLastError();
            return Error::device_open(
                "Could not load J2534 driver " + std::string{dll_path} +
                " (Windows error " + std::to_string(win_err) + ")");
        }

        f_open_ = resolve_symbol<FnOpen>(lib_, "PassThruOpen");
        f_close_ = resolve_symbol<FnClose>(lib_, "PassThruClose");
        f_connect_ = resolve_symbol<FnConnect>(lib_, "PassThruConnect");
        f_disconnect_ = resolve_symbol<FnDisconnect>(lib_, "PassThruDisconnect");
        f_read_ = resolve_symbol<FnReadMsgs>(lib_, "PassThruReadMsgs");
        f_write_ = resolve_symbol<FnWriteMsgs>(lib_, "PassThruWriteMsgs");
        f_filter_ = resolve_symbol<FnStartMsgFilter>(lib_, "PassThruStartMsgFilter");
        f_lasterr_ = resolve_symbol<FnGetLastError>(lib_, "PassThruGetLastError");

        if (f_open_ == nullptr || f_close_ == nullptr || f_connect_ == nullptr ||
            f_disconnect_ == nullptr || f_read_ == nullptr || f_write_ == nullptr ||
            f_filter_ == nullptr || f_lasterr_ == nullptr) {
            close();
            return Error::device_open(
                "J2534 driver " + std::string{dll_path} + " is missing required PassThru exports.");
        }

        // Optional exports: a driver build lacking them still works (echo backstop + host 0xC0 loop).
        f_ioctl_ = resolve_symbol<FnIoctl>(lib_, "PassThruIoctl");
        f_start_periodic_ = resolve_symbol<FnStartPeriodic>(lib_, "PassThruStartPeriodicMsg");
        f_stop_periodic_ = resolve_symbol<FnStopPeriodic>(lib_, "PassThruStopPeriodicMsg");
        return ok();
    }

    Done open_device() {
        if (f_open_ == nullptr) {
            return Error::device_open("J2534 driver not loaded");
        }
        // Adopt dev_ only on rc == 0 so a failing driver's garbage out-param is never closed.
        std::uint32_t dev = 0U;
        const std::int32_t rc = f_open_(nullptr, &dev);
        if (rc == 0) {
            dev_ = dev;
            return ok();
        }
        if (rc == kErrDeviceNotConnected) {
            // J2534 rc=8 = ERR_DEVICE_NOT_CONNECTED / "no devices available": not transient.
            return Error::device_open(
                "PassThruOpen: J2534 rc=8 no devices available -- the OpenPort cable could not be "
                "opened. Check that it is plugged in, close any other J2534 or diagnostic app "
                "(the OpenPort cable can only be used by one app at a time), or unplug its USB "
                "cable, wait 5 seconds, and plug it back in.");
        }
        return Error::link(format_rc_error(rc, "PassThruOpen"));
    }

    Done connect_can() {
        if (f_connect_ == nullptr || f_filter_ == nullptr || !dev_.has_value()) {
            return Error::device_open("J2534 device not open");
        }
        std::uint32_t chan = 0U;
        const std::int32_t rc = f_connect_(*dev_, kJ2534Can, 0U, kJ2534Can500k, &chan);
        if (rc != 0) {
            return Error::link(format_rc_error(rc, "PassThruConnect(CAN)"));
        }
        chan_ = chan;

        // Pass-all filter so all 11-bit IDs (0x200 / 0x201 / 0x300 / dynamic TP2.0) reach us.
        // Raw CAN PASS_FILTER messages must have TxFlags == 0 (ISO15765_FRAME_PAD is invalid on filters).
        const PassThruMsg mask = build_filter_msg(0U);
        const PassThruMsg patt = build_filter_msg(0U);
        std::uint32_t fid = 0U;
        const std::int32_t frc = f_filter_(*chan_, kJ2534PassFilter, &mask, &patt, nullptr, &fid);
        if (frc != 0) {
            return Error::link(format_rc_error(frc, "PassThruStartMsgFilter"));
        }

        // Echo layer (a): turn cable TX loopback off at the source (best-effort; backstop covers fallback).
        set_loopback_off();
        clear_rx_buffer();
        return ok();
    }

    Done write_can(std::uint32_t can_id, std::span<const std::uint8_t> data, std::uint32_t timeout_ms) override {
        if (f_write_ == nullptr || !chan_.has_value()) {
            return Error::device_open("PassThruWriteMsgs called on closed J2534 port");
        }
        const PassThruMsg msg = build_tx_msg(can_id, data);
        std::uint32_t count = 1U;
        const std::int32_t rc = f_write_(*chan_, &msg, &count, timeout_ms);
        if (rc != 0) {
            return make_rc_error(rc, "PassThruWriteMsgs");
        }
        if (count == 0U) {
            return Error::link("PassThruWriteMsgs wrote 0 messages (TX dropped)");
        }
        // Echo layer (b): remember recent TX so mirrored echoes with TX_MSG_TYPE clear are dropped.
        if (tx_echo_.size() == kEchoRingSize) {
            tx_echo_.pop_front();
        }
        tx_echo_.push_back(CanFrame{can_id, Bytes(data.begin(), data.end())});
        return ok();
    }

    Result<std::optional<CanFrame>> read_can(std::uint32_t timeout_ms) override {
        MED9_TRY(raw_opt, read_msg(timeout_ms));
        if (!raw_opt.has_value()) {
            return std::optional<CanFrame>{std::nullopt};
        }
        auto decoded = decode_read_msg(raw_opt->rx_status, raw_opt->data_size, raw_opt->data);
        if (!decoded.has_value()) {
            return std::optional<CanFrame>{std::nullopt};
        }
        if (echo_ring_take(tx_echo_, decoded->can_id, decoded->data)) {
            return std::optional<CanFrame>{std::nullopt};
        }
        return decoded;
    }

    Result<std::optional<RawCanFrame>> read_raw(std::uint32_t timeout_ms) override {
        MED9_TRY(raw_opt, read_msg(timeout_ms));
        if (!raw_opt.has_value()) {
            return std::optional<RawCanFrame>{std::nullopt};
        }
        return decode_raw_msg(*raw_opt);
    }

    Result<std::uint32_t> read_vbatt() override {
        if (!dev_.has_value()) {
            return Error::device_open("READ_VBATT called on closed J2534 device");
        }
        if (f_ioctl_ == nullptr) {
            return Error::link("PassThruIoctl not available in this driver -- cannot READ_VBATT");
        }
        // Zero-init: a failing driver may leave pOutput untouched; never interpret garbage as voltage.
        std::uint32_t mv = 0U;
        // READ_VBATT takes the PassThruOpen device handle (dev_), never the CAN channel handle.
        const std::int32_t rc = f_ioctl_(*dev_, kJ2534ReadVbatt, nullptr, &mv);
        if (rc != 0) {
            return make_rc_error(rc, "PassThruIoctl(READ_VBATT)");
        }
        return mv;
    }

    Result<std::uint32_t> start_periodic(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t interval_ms) override {
        if (!chan_.has_value()) {
            return Error::device_open("PassThruStartPeriodicMsg called on closed J2534 port");
        }
        if (f_start_periodic_ == nullptr) {
            return Error::link("PassThruStartPeriodicMsg not exported");
        }
        const PassThruMsg msg = build_tx_msg(can_id, data);
        std::uint32_t mid = 0U;
        const std::int32_t rc = f_start_periodic_(*chan_, &msg, &mid, interval_ms);
        if (rc != 0) {
            return make_rc_error(rc, "PassThruStartPeriodicMsg");
        }
        return mid;
    }

    void stop_periodic(std::uint32_t msg_id) noexcept override {
        if (f_stop_periodic_ != nullptr && chan_.has_value()) {
            (void)f_stop_periodic_(*chan_, msg_id);
        }
    }

    void close() noexcept override {
        if (chan_.has_value() && f_disconnect_ != nullptr) {
            (void)f_disconnect_(*chan_);
        }
        if (dev_.has_value() && f_close_ != nullptr) {
            (void)f_close_(*dev_);
        }
        chan_.reset();
        dev_.reset();
        tx_echo_.clear();
        f_open_ = nullptr;
        f_close_ = nullptr;
        f_connect_ = nullptr;
        f_disconnect_ = nullptr;
        f_read_ = nullptr;
        f_write_ = nullptr;
        f_filter_ = nullptr;
        f_lasterr_ = nullptr;
        f_ioctl_ = nullptr;
        f_start_periodic_ = nullptr;
        f_stop_periodic_ = nullptr;
        if (lib_ != nullptr) {
            (void)FreeLibrary(lib_);
            lib_ = nullptr;
        }
    }

private:
    std::string last_error_str() const {
        if (f_lasterr_ == nullptr) {
            return {};
        }
        std::array<char, 160> buf{};
        (void)f_lasterr_(buf.data());
        // Force a trailing NUL so a non-conformant driver filling all 160 bytes cannot over-read.
        buf.back() = '\0';
        return std::string{buf.data()};
    }

    std::string format_rc_error(std::int32_t rc, const char* what) const {
        return std::string{what} + ": J2534 rc=" + std::to_string(rc) + " " + last_error_str();
    }

    Error make_rc_error(std::int32_t rc, const char* what) const {
        const std::string text = format_rc_error(rc, what);
        if (read_rc_is_fatal(rc)) {
            return Error::device_open(text);
        }
        return Error::link(text);
    }

    void set_loopback_off() const noexcept {
        if (f_ioctl_ == nullptr || !chan_.has_value()) {
            return;
        }
        const SConfig cfg{kJ2534CfgLoopback, 0U};
        const SConfigList list{1U, &cfg};
        (void)f_ioctl_(*chan_, kJ2534SetConfig, &list, nullptr);
    }

    void clear_rx_buffer() const noexcept {
        if (f_ioctl_ == nullptr || !chan_.has_value()) {
            return;
        }
        (void)f_ioctl_(*chan_, kJ2534ClearRxBuffer, nullptr, nullptr);
    }

    Result<std::optional<PassThruMsg>> read_msg(std::uint32_t timeout_ms) const {
        if (f_read_ == nullptr || !chan_.has_value()) {
            return Error::device_open("PassThruReadMsgs called on closed J2534 port");
        }
        PassThruMsg msg{};
        std::uint32_t count = 1U;
        const auto t0 = std::chrono::steady_clock::now();
        const std::int32_t rc = f_read_(*chan_, &msg, &count, timeout_ms);
        if (rc == 0 && count > 0U) {
            return std::optional<PassThruMsg>{msg};
        }
        if (read_rc_is_fatal(rc)) {
            return Error::device_open(format_rc_error(rc, "PassThruReadMsgs"));
        }
        // Prevent a non-blocking driver return from turning caller deadline loops into a hot spin.
        if (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(1)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return std::optional<PassThruMsg>{std::nullopt};
    }

    HMODULE lib_ = nullptr;
    std::optional<std::uint32_t> dev_;
    std::optional<std::uint32_t> chan_;

    FnOpen f_open_ = nullptr;
    FnClose f_close_ = nullptr;
    FnConnect f_connect_ = nullptr;
    FnDisconnect f_disconnect_ = nullptr;
    FnReadMsgs f_read_ = nullptr;
    FnWriteMsgs f_write_ = nullptr;
    FnStartMsgFilter f_filter_ = nullptr;
    FnGetLastError f_lasterr_ = nullptr;
    FnIoctl f_ioctl_ = nullptr;
    FnStartPeriodic f_start_periodic_ = nullptr;
    FnStopPeriodic f_stop_periodic_ = nullptr;

    std::deque<CanFrame> tx_echo_;
};

} // namespace

bool read_rc_is_fatal(std::int32_t rc) noexcept {
    return rc == kErrInvalidChannelId || rc == kErrDeviceNotConnected;
}

PassThruMsg build_tx_msg(std::uint32_t can_id, std::span<const std::uint8_t> data) noexcept {
    // ISO15765_FRAME_PAD on every TX so op20pt32.dll pads short CAN frames to DLC=8 while
    // DataSize stays the true byte count (4-byte BE CAN ID + payload).
    PassThruMsg msg{};
    msg.protocol_id = kJ2534Can;
    msg.tx_flags = kTxIso15765FramePad;
    msg.data[0] = static_cast<std::uint8_t>((can_id >> 24U) & 0xFFU);
    msg.data[1] = static_cast<std::uint8_t>((can_id >> 16U) & 0xFFU);
    msg.data[2] = static_cast<std::uint8_t>((can_id >> 8U) & 0xFFU);
    msg.data[3] = static_cast<std::uint8_t>(can_id & 0xFFU);

    const std::size_t max_payload = msg.data.size() - 4U;
    const std::size_t n = std::min(data.size(), max_payload);
    for (std::size_t i = 0; i < n; ++i) {
        msg.data.at(4U + i) = data[i];
    }
    msg.data_size = static_cast<std::uint32_t>(4U + n);
    return msg;
}

PassThruMsg build_filter_msg(std::uint32_t can_id) noexcept {
    PassThruMsg msg{};
    msg.protocol_id = kJ2534Can;
    msg.tx_flags = 0U;
    msg.data[0] = static_cast<std::uint8_t>((can_id >> 24U) & 0xFFU);
    msg.data[1] = static_cast<std::uint8_t>((can_id >> 16U) & 0xFFU);
    msg.data[2] = static_cast<std::uint8_t>((can_id >> 8U) & 0xFFU);
    msg.data[3] = static_cast<std::uint8_t>(can_id & 0xFFU);
    msg.data_size = 4U;
    return msg;
}

std::optional<CanFrame> decode_read_msg(
    std::uint32_t rx_status,
    std::uint32_t data_size,
    std::span<const std::uint8_t> data) {
    if ((rx_status & kRxTxMsgType) != 0U) {
        return std::nullopt; // Our own TX loopback echo -- never a real bus frame.
    }
    // Clamp driver-supplied data_size against buffer length to prevent OOB reads on misbehaving DLLs.
    const std::size_t sz = std::min(static_cast<std::size_t>(data_size), data.size());
    if (sz < 4U) {
        return std::nullopt;
    }
    const auto id_res = proto::read_be32(data.subspan(0U, sz), 0U);
    if (!id_res.ok()) {
        return std::nullopt;
    }
    const auto payload = data.subspan(4U, sz - 4U);
    return CanFrame{id_res.value(), Bytes(payload.begin(), payload.end())};
}

std::optional<RawCanFrame> decode_raw_msg(const PassThruMsg& msg) {
    const bool is_echo = (msg.rx_status & kRxTxMsgType) != 0U;
    const std::span<const std::uint8_t> buf{msg.data};
    const std::size_t sz = std::min(static_cast<std::size_t>(msg.data_size), buf.size());
    if (sz < 4U) {
        return std::nullopt;
    }
    const auto id_res = proto::read_be32(buf.subspan(0U, sz), 0U);
    if (!id_res.ok()) {
        return std::nullopt;
    }
    const auto payload = buf.subspan(4U, sz - 4U);
    return RawCanFrame{id_res.value(), Bytes(payload.begin(), payload.end()), is_echo};
}

bool echo_ring_take(
    std::deque<CanFrame>& ring,
    std::uint32_t can_id,
    std::span<const std::uint8_t> data) {
    const auto it = std::find_if(ring.begin(), ring.end(), [&](const CanFrame& rec) {
        if (rec.can_id != can_id || data.size() < rec.data.size()) {
            return false;
        }
        if (!std::equal(rec.data.begin(), rec.data.end(), data.begin())) {
            return false;
        }
        // Accept DLC-8 zero-padded echoes (trailing 0x00 bytes only).
        const auto tail = data.subspan(rec.data.size());
        return std::all_of(tail.begin(), tail.end(), [](std::uint8_t b) { return b == 0U; });
    });
    if (it == ring.end()) {
        return false;
    }
    ring.erase(it);
    return true;
}

bool env_var_is_set(const wchar_t* name) noexcept {
    if (name == nullptr) {
        return false;
    }
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    return needed > 1U;
}

Result<std::unique_ptr<J2534Port>> open_j2534_port(std::string_view dll_path) {
    auto dev = std::make_unique<J2534Device>();
    MED9_TRY_DONE(dev->load(dll_path));
    MED9_TRY_DONE(dev->open_device());
    MED9_TRY_DONE(dev->connect_can());
    return std::unique_ptr<J2534Port>{std::move(dev)};
}

} // namespace med9::link_private
