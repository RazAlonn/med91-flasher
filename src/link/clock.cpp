#include "transport.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace med9 {

SteadyClock::SteadyClock()
    : origin_(std::chrono::steady_clock::now()) {}

double SteadyClock::now_sec() const {
    const auto elapsed = std::chrono::steady_clock::now() - origin_;
    return std::chrono::duration<double>(elapsed).count();
}

std::chrono::steady_clock::duration SteadyClock::clamp_sleep_duration(double secs) noexcept {
    if (!std::isfinite(secs) || secs <= 0.0) {
        return std::chrono::steady_clock::duration::zero();
    }
    // Cap well below steady_clock::duration::max() (~292 years in ns) so duration_cast cannot overflow.
    constexpr double kMaxSleepSec = 86400.0;
    const double clamped = std::min(secs, kMaxSleepSec);
    const auto duration = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(clamped));
    return (duration > std::chrono::steady_clock::duration::zero())
        ? duration
        : std::chrono::steady_clock::duration::zero();
}

void SteadyClock::sleep_sec(double secs) {
    const auto duration = clamp_sleep_duration(secs);
    if (duration > std::chrono::steady_clock::duration::zero()) {
        std::this_thread::sleep_for(duration);
    }
}

} // namespace med9
