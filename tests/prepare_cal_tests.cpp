#include "checksum.hpp"
#include "flasher.hpp"
#include "protocol.hpp"

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace {

constexpr std::size_t kTwoMb = 0x200000U;

void write_valid_descriptor(
    med9::Bytes& blob,
    std::size_t offset,
    std::uint32_t start,
    std::uint32_t end) {
    REQUIRE(med9::proto::write_be32(blob, offset, start).ok());
    REQUIRE(med9::proto::write_be32(blob, offset + 4U, end).ok());
    const std::uint32_t ck = med9::flash::checksum::checksum_range(blob, start, end);
    REQUIRE(med9::proto::write_be32(blob, offset + 8U, ck).ok());
    REQUIRE(med9::proto::write_be32(blob, offset + 12U, ~ck).ok());
}

// Build a clean 2 MB synthetic MED9.1 image:
// - all 0xFF by default (so 0x1C0100..0x1C013F and 0x1F0000..0x200000 are blank)
// - two valid checksum descriptors covering ranges inside the calibration region.
med9::Bytes make_clean_2mb_med9_image() {
    med9::Bytes img(kTwoMb, 0xFFU);
    for (std::size_t i = 0x1C2000U; i < 0x1C3000U; ++i) {
        img.at(i) = static_cast<std::uint8_t>((i * 5U + 1U) & 0xFFU);
    }
    write_valid_descriptor(img, 0x1C1000U, 0x1C2000U, 0x1C27FFU);
    write_valid_descriptor(img, 0x1C1010U, 0x1C2800U, 0x1C2FFFU);
    return img;
}

class UnusedTransport final : public med9::Transport {
public:
    med9::Result<med9::ChannelInfo> channel_setup() override {
        return med9::Error::link("unused");
    }
    med9::Bytes send(std::span<const std::uint8_t> /*kwp_msg*/) override { return {}; }
    med9::Bytes recv() override { return {}; }
    void keep_alive() override {}
    void set_fast_poll(bool /*on*/) override {}
    med9::VoltageReading read_voltage() override { return med9::VoltageReading::unavailable(); }
    void close() noexcept override {}
};

} // namespace

TEST_CASE("prepare_cal rejects wrong file sizes and non-MED9 images") {
    const med9::Bytes empty;
    const auto r_empty = med9::flash::prepare_cal(empty);
    REQUIRE(!r_empty.ok());
    CHECK(r_empty.error().kind == med9::ErrorKind::InvalidInput);

    const med9::Bytes short_img(kTwoMb - 1U, 0xFFU);
    const auto r_short = med9::flash::prepare_cal(short_img);
    REQUIRE(!r_short.ok());
    CHECK(r_short.error().kind == med9::ErrorKind::InvalidInput);

    const med9::Bytes long_img(kTwoMb + 1U, 0xFFU);
    const auto r_long = med9::flash::prepare_cal(long_img);
    REQUIRE(!r_long.ok());
    CHECK(r_long.error().kind == med9::ErrorKind::InvalidInput);

    const med9::Bytes blank_2mb(kTwoMb, 0xFFU);
    const auto r_blank = med9::flash::prepare_cal(blank_2mb);
    REQUIRE(!r_blank.ok());
    CHECK(r_blank.error().kind == med9::ErrorKind::InvalidInput);
}

TEST_CASE("prepare_cal accepts clean 2 MB image and auto-fixes stale checksums") {
    med9::Bytes img = make_clean_2mb_med9_image();

    const auto clean = med9::flash::prepare_cal(img);
    REQUIRE(clean.ok());
    CHECK(clean.value().image().size() == kTwoMb);
    CHECK(clean.value().checksums_fixed() == 0U);
    CHECK(clean.value().advisories().empty());

    // Edit bytes inside both checked ranges -> prepare_cal auto-fixes both checksums.
    img.at(0x1C2100U) ^= 0x3CU;
    img.at(0x1C2900U) ^= 0xA5U;
    REQUIRE(!med9::flash::checksum::verify(img).all_ok);

    const auto fixed = med9::flash::prepare_cal(img);
    REQUIRE(fixed.ok());
    CHECK(fixed.value().checksums_fixed() == 2U);
    CHECK(fixed.value().advisories().empty());
    CHECK(med9::flash::checksum::verify(fixed.value().image()).all_ok);
}

TEST_CASE("prepare_cal warns without blocking on 0x1C0100 boot descriptor data") {
    med9::Bytes img = make_clean_2mb_med9_image();

    // Adjacent bytes outside [0x1C0100..0x1C013F] do not trigger the boot-descriptor warning.
    img.at(0x1C00FFU) = 0x11U;
    img.at(0x1C0140U) = 0x22U;
    CHECK(!med9::flash::cal_boot_descriptor_warning(img).has_value());

    // Any non-0xFF byte inside [0x1C0100..0x1C013F] triggers an advisory warning, never a block.
    img.at(0x1C013FU) = 0x00U;
    const auto warn = med9::flash::cal_boot_descriptor_warning(img);
    REQUIRE(warn.has_value());
    CHECK(warn->find("0x1C0100") != std::string::npos);

    const auto cal = med9::flash::prepare_cal(img);
    REQUIRE(cal.ok());
    REQUIRE(cal.value().advisories().size() == 1U);
    CHECK(cal.value().advisories().at(0).find("0x1C0100") != std::string::npos);
}

TEST_CASE("prepare_cal warns without blocking on 0x1F0000..0x200000 out-of-scope data") {
    med9::Bytes img = make_clean_2mb_med9_image();

    // 0x00 and 0xFF in 0x1F0000..0x200000 are treated as blank (zero spans, zero warnings).
    img.at(0x1F0000U) = 0x00U;
    img.at(0x1FFFFFU) = 0x00U;
    CHECK(med9::flash::out_of_scope_data(img).empty());

    // Two distinct non-blank runs inside 0x1F0000..0x200000 (including trailing run at end).
    img.at(0x1F0010U) = 0x41U;
    img.at(0x1F0011U) = 0x42U;
    img.at(0x1FFFFEU) = 0x7EU;
    img.at(0x1FFFFFU) = 0x7FU;

    const auto spans = med9::flash::out_of_scope_data(img);
    REQUIRE(spans.size() == 2U);
    CHECK(spans.at(0) == med9::flash::ByteSpan{0x1F0010U, 2U});
    CHECK(spans.at(1) == med9::flash::ByteSpan{0x1FFFFEU, 2U});

    // Also add boot-descriptor data to verify both advisories accumulate without blocking.
    img.at(0x1C0100U) = 0x55U;
    const auto cal = med9::flash::prepare_cal(img);
    REQUIRE(cal.ok());
    REQUIRE(cal.value().advisories().size() == 2U);
    CHECK(cal.value().advisories().at(0).find("0x1C0100") != std::string::npos);
    CHECK(cal.value().advisories().at(1).find("0x1F0000..0x200000") != std::string::npos);

    // Wrong-size buffer yields empty out_of_scope_data.
    CHECK(med9::flash::out_of_scope_data(med9::Bytes(16U, 0x42U)).empty());
}

TEST_CASE("flash_cal refuses any confirm token other than FLASH with NotArmed and Untouched") {
    const med9::Bytes img = make_clean_2mb_med9_image();
    auto cal = med9::flash::prepare_cal(img);
    REQUIRE(cal.ok());

    UnusedTransport transport;
    med9::SteadyClock clock;
    med9::flash::CalStage stage = med9::flash::CalStage::WriteStarted;

    const auto res = med9::flash::flash_cal(std::move(cal).value(), "flash", transport, clock, &stage);
    REQUIRE(!res.ok());
    CHECK(res.error().kind == med9::ErrorKind::NotArmed);
    CHECK(stage == med9::flash::CalStage::Untouched);
}

TEST_CASE("prepare_cal keeps zero-sum blocks idempotent and ignores inverted fake descriptors") {
    // Zero-sum range: first prepare_cal writes ck=0x00000000/~ck=0xFFFFFFFF, second is idempotent,
    // and editing a word inside the range updates the checksum instead of leaving stale 0x00000000.
    med9::Bytes img(kTwoMb, 0xFFU);
    for (std::size_t i = 0x1C2000U; i < 0x1C2800U; ++i) {
        img.at(i) = 0x00U;
    }
    REQUIRE(med9::proto::write_be32(img, 0x1C1000U, 0x801C2000U).ok());
    REQUIRE(med9::proto::write_be32(img, 0x1C1004U, 0x801C27FFU).ok());
    REQUIRE(med9::proto::write_be32(img, 0x1C1008U, 0x12345678U).ok());
    REQUIRE(med9::proto::write_be32(img, 0x1C100CU, ~0x12345678U).ok());

    // Place an inverted/cross-window fake descriptor inside calibration data.
    REQUIRE(med9::proto::write_be32(img, 0x1C4000U, 0x80100000U).ok());
    REQUIRE(med9::proto::write_be32(img, 0x1C4004U, 0x001005FFU).ok());
    REQUIRE(med9::proto::write_be32(img, 0x1C4008U, 0xCAFEBABEU).ok());
    REQUIRE(med9::proto::write_be32(img, 0x1C400CU, ~0xCAFEBABEU).ok());

    const auto first = med9::flash::prepare_cal(img);
    REQUIRE(first.ok());
    CHECK(first.value().checksums_fixed() == 1U);
    const auto ck1 = med9::proto::read_be32(first.value().image(), 0x1C1008U);
    REQUIRE(ck1.ok());
    CHECK(ck1.value() == 0U);
    // Calibration bytes at the inverted fake descriptor were not overwritten.
    const auto fake_ck = med9::proto::read_be32(first.value().image(), 0x1C4008U);
    REQUIRE(fake_ck.ok());
    CHECK(fake_ck.value() == 0xCAFEBABEU);

    // Re-running prepare_cal on the zero-summed image succeeds and changes nothing.
    const auto second = med9::flash::prepare_cal(first.value().image());
    REQUIRE(second.ok());
    CHECK(second.value().checksums_fixed() == 0U);

    // Editing a word inside the zero-summed block recomputes the checksum cleanly.
    med9::Bytes edited(second.value().image().begin(), second.value().image().end());
    edited.at(0x1C2000U) = 0x12U;
    edited.at(0x1C2001U) = 0x34U;
    const auto third = med9::flash::prepare_cal(edited);
    REQUIRE(third.ok());
    CHECK(third.value().checksums_fixed() == 1U);
    const auto ck3 = med9::proto::read_be32(third.value().image(), 0x1C1008U);
    REQUIRE(ck3.ok());
    CHECK(ck3.value() == 0x00001234U);
}

TEST_CASE("flash_cal rejects a moved-from PreparedCal cleanly before touching the transport") {
    const med9::Bytes img = make_clean_2mb_med9_image();
    auto cal_res = med9::flash::prepare_cal(img);
    REQUIRE(cal_res.ok());
    med9::flash::PreparedCal moved_from = std::move(cal_res).value();
    med9::flash::PreparedCal sink = std::move(moved_from);
    (void)sink;

    class CountingTransport final : public med9::Transport {
    public:
        med9::Result<med9::ChannelInfo> channel_setup() override {
            ++setup_calls;
            return med9::ChannelInfo{0x740U, 0x300U, 1U};
        }
        med9::Bytes send(std::span<const std::uint8_t> /*kwp_msg*/) override {
            ++send_calls;
            return {};
        }
        med9::Bytes recv() override { return {}; }
        void keep_alive() override {}
        void set_fast_poll(bool /*on*/) override {}
        med9::VoltageReading read_voltage() override { return med9::VoltageReading::unavailable(); }
        void close() noexcept override {}

        std::uint32_t setup_calls = 0U;
        std::uint32_t send_calls = 0U;
    };

    CountingTransport transport;
    med9::SteadyClock clock;
    med9::flash::CalStage stage = med9::flash::CalStage::WriteStarted;

    // NOLINTNEXTLINE(bugprone-use-after-move)
    const auto res = med9::flash::flash_cal(std::move(moved_from), "FLASH", transport, clock, &stage);
    REQUIRE(!res.ok());
    CHECK(res.error().kind == med9::ErrorKind::InvalidInput);
    CHECK(stage == med9::flash::CalStage::Untouched);
    CHECK(transport.setup_calls == 0U);
    CHECK(transport.send_calls == 0U);
}
