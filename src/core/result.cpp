#include "result.hpp"

#include <cstdio>
#include <cstdlib>

namespace med9 {

const char* error_kind_name(ErrorKind kind) noexcept {
    switch (kind) {
        case ErrorKind::DeviceOpen:
            return "DeviceOpen";
        case ErrorKind::Link:
            return "Link";
        case ErrorKind::Timeout:
            return "Timeout";
        case ErrorKind::Protocol:
            return "Protocol";
        case ErrorKind::InvalidInput:
            return "InvalidInput";
        case ErrorKind::Io:
            return "Io";
        case ErrorKind::NoVoltage:
            return "NoVoltage";
        case ErrorKind::VoltageReadFailed:
            return "VoltageReadFailed";
        case ErrorKind::NotArmed:
            return "NotArmed";
        case ErrorKind::Aborted:
            return "Aborted";
        case ErrorKind::Internal:
            return "Internal";
    }
    return "Unknown";
}

namespace detail {

[[noreturn]] void abort_on_result_error(const Error& err) noexcept {
    std::fprintf(
        stderr,
        "med9::Result::value() called on error (%s): %s\n",
        error_kind_name(err.kind),
        err.message.c_str());
    std::fflush(stderr);
    std::abort();
}

[[noreturn]] void abort_on_result_ok() noexcept {
    std::fprintf(stderr, "med9::Result::error() called on ok Result\n");
    std::fflush(stderr);
    std::abort();
}

} // namespace detail

} // namespace med9
