#include "engine.hpp"

#include <cstdio>

static_assert(__cplusplus == 201703L, "engine_hpp_cxx17 must compile strictly as C++17.");

int main() {
    med9::EngineConfig cfg;
    cfg.data_dir = "data";

    med9::Engine engine(cfg);
    const med9::Snapshot snap = engine.snapshot();
    if (snap.activity != med9::Activity::Idle) {
        std::fprintf(stderr, "Expected Idle activity\n");
        return 1;
    }
    if (snap.link.state != med9::CableState::Searching || !snap.link.auto_selected) {
        std::fprintf(stderr, "Expected initial Searching/auto_selected link snapshot\n");
        return 1;
    }
    if (snap.gates.can_abort) {
        std::fprintf(stderr, "Expected can_abort == false while Idle\n");
        return 1;
    }
    if (!snap.gates.can_write || !snap.gates.can_identify || !snap.gates.can_change_cable) {
        std::fprintf(stderr, "Expected can_write, can_identify, and can_change_cable true while Idle/Unavailable\n");
        return 1;
    }

    if (snap.has_read_faults || snap.csv_recording_active || snap.abort_pending) {
        std::fprintf(stderr, "Expected initial Snapshot flags to be false\n");
        return 1;
    }
    for (const med9::LogEntry& entry : snap.log) {
        if (entry.seq == 0U) {
            std::fprintf(stderr, "Expected monotonic non-zero LogEntry::seq\n");
            return 1;
        }
    }

    // Exercise every Command alternative under C++17 (with a nonexistent pinned cable so no hardware is opened).
    engine.post(med9::CmdSelectCable{"nonexistent_cxx17_test_cable"});
    engine.post(med9::CmdIdentify{});
    engine.post(med9::CmdConnectSecurity{});
    engine.post(med9::CmdFlashCal{1U, "FLASH"});
    engine.post(med9::CmdCancelFlash{});
    engine.post(med9::CmdCancelFlash{1U});
    engine.post(med9::CmdStartMeasuring{{1U, 2U}, true, {}, {}});
    engine.post(med9::CmdStopMeasuring{});
    engine.post(med9::CmdReadFaults{});
    engine.post(med9::CmdReadFreezeFrame{});
    engine.post(med9::CmdReadFreezeFrame{0x3019U});
    engine.post(med9::CmdClearFaults{});

    const med9::ImageCheck check = engine.prepare_cal("unused.bin");
    if (check.ok) {
        std::fprintf(stderr, "Expected prepare_cal on missing file to return ok == false\n");
        return 1;
    }

    engine.abort();
    return 0;
}
