#include "flash/private/wire.hpp"
#include "flasher.hpp"
#include "protocol.hpp"
#include "sim/firmware_ecu.hpp"
#include "sim/frame_tap.hpp"
#include "sim/virtual_clock.hpp"

#include <doctest/doctest.h>

#include <cstdint>

TEST_CASE("VirtualClock advances only on positive sleep_sec") {
    med9::test::VirtualClock clk(1.5);
    CHECK(clk.now_sec() == doctest::Approx(1.5));

    clk.sleep_sec(0.0);
    clk.sleep_sec(-5.0);
    CHECK(clk.now_sec() == doctest::Approx(1.5));

    clk.sleep_sec(0.25);
    CHECK(clk.now_sec() == doctest::Approx(1.75));
}

TEST_CASE("FrameTap records every sent KWP frame and forwards Transport methods") {
    med9::test::FirmwareEcu ecu;
    ecu.voltage_mv = 12400U;
    med9::test::FrameTap tap(ecu);

    const auto ch = tap.channel_setup();
    REQUIRE(ch.ok());
    CHECK(ch.value().generation == 1U);

    const auto v = tap.read_voltage();
    CHECK(v.kind == med9::VoltageKind::Millivolts);
    CHECK(v.millivolts == 12400U);

    tap.set_fast_poll(true);
    tap.set_fast_poll(false);
    CHECK(ecu.fast_poll_calls.size() == 2U);
    CHECK(ecu.fast_poll_calls.at(0) == true);
    CHECK(ecu.fast_poll_calls.at(1) == false);

    tap.keep_alive();
    CHECK(ecu.keep_alive_calls == 1U);

    const med9::Bytes id_req = med9::proto::f_read_id(0x9BU);
    const med9::Bytes id_rsp = tap.send(id_req);
    REQUIRE(id_rsp.size() > 2U);
    CHECK(id_rsp.at(0) == 0x5AU);
    CHECK(id_rsp.at(1) == 0x9BU);
    REQUIRE(tap.sent.size() == 1U);
    CHECK(tap.sent.at(0) == id_req);

    tap.close();
    CHECK(tap.send(id_req).empty());
}

TEST_CASE("FirmwareEcu models 10 85 lock, allowed ranges, and 0x34 format byte") {
    med9::test::FirmwareEcu ecu;
    REQUIRE(ecu.channel_setup().ok());

    // 10 85 before security -> NRC 0x33
    const med9::Bytes refused_1085 = ecu.send(med9::flash::wire::f_start_programming());
    CHECK(refused_1085 == med9::Bytes{0x7FU, 0x10U, 0x33U});
    CHECK(!ecu.in_programming_engine());

    // Unlock via SA2
    const med9::Bytes seed_rsp = ecu.send(med9::flash::wire::f_request_seed());
    REQUIRE(seed_rsp.size() == 6U);
    const auto seed = med9::proto::read_be32(seed_rsp, 2U);
    REQUIRE(seed.ok());
    CHECK(seed.value() == 0x12345678U);

    const med9::Bytes key_rsp = ecu.send(med9::flash::wire::f_send_key(med9::flash::wire::sa2_key(seed.value())));
    CHECK(key_rsp == med9::Bytes{0x67U, 0x02U, 0x34U});

    // 10 85 now transitions to programming engine, locks, and drops channel
    const med9::Bytes ok_1085 = ecu.send(med9::flash::wire::f_start_programming());
    CHECK(ok_1085 == med9::Bytes{0x50U, 0x85U});
    CHECK(ecu.in_programming_engine());
    CHECK(ecu.send(med9::flash::wire::f_request_seed()).empty());

    // Reopen channel: still locked in programming engine
    const auto ch2 = ecu.channel_setup();
    REQUIRE(ch2.ok());
    CHECK(ch2.value().generation == 2U);

    const auto erase_cal = med9::flash::wire::f_erase(0x1C0000U, 0x1EFFFFU);
    REQUIRE(erase_cal.ok());
    CHECK(ecu.send(erase_cal.value()) == med9::Bytes{0x7FU, 0x31U, 0x33U});

    // Re-unlock on fresh channel
    REQUIRE(ecu.send(med9::flash::wire::f_request_seed()).size() == 6U);
    CHECK(ecu.send(med9::flash::wire::f_send_key(med9::flash::wire::sa2_key(0x12345678U))) ==
          med9::Bytes{0x67U, 0x02U, 0x34U});

    // Disallowed bootloader range -> NRC 0x42
    const auto erase_boot = med9::flash::wire::f_erase(0x000000U, 0x01FFFFU);
    REQUIRE(erase_boot.ok());
    CHECK(ecu.send(erase_boot.value()) == med9::Bytes{0x7FU, 0x31U, 0x42U});

    // 0x34 with wrong format byte 0x00 -> NRC 0x40; format 0x99 -> NRC 0x41
    CHECK(ecu.send(med9::Bytes{0x34U, 0x1CU, 0x00U, 0x00U, 0x00U, 0x03U, 0x00U, 0x00U}) ==
          med9::Bytes{0x7FU, 0x34U, 0x40U});
    CHECK(ecu.send(med9::Bytes{0x34U, 0x1CU, 0x00U, 0x00U, 0x99U, 0x03U, 0x00U, 0x00U}) ==
          med9::Bytes{0x7FU, 0x34U, 0x41U});
}

TEST_CASE("make_valid_bin passes prepare_cal unchanged") {
    const med9::Bytes bin = med9::test::make_valid_bin();
    const auto prepared = med9::flash::prepare_cal(bin);
    REQUIRE(prepared.ok());
    CHECK(prepared.value().checksums_fixed() == 0U);
    CHECK(prepared.value().image().size() == bin.size());
    CHECK(std::equal(bin.begin(), bin.end(), prepared.value().image().begin()));
}
