#pragma once

#include "transport.hpp"

namespace med9::test {

// Deterministic test clock: time advances only when sleep_sec() is called,
// so long flash timeouts (60 s erase/checksum deadlines) run instantaneously.
class VirtualClock final : public Clock {
public:
    explicit VirtualClock(double initial_sec = 0.0) noexcept : now_(initial_sec) {}

    [[nodiscard]] double now_sec() const override { return now_; }

    void sleep_sec(double secs) override {
        if (secs > 0.0) {
            now_ += secs;
        }
    }

    void set_now(double secs) noexcept { now_ = secs; }

private:
    double now_ = 0.0;
};

} // namespace med9::test
