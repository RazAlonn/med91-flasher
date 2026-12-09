#include "checksum.hpp"
#include "protocol.hpp"

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

void write_descriptor(
    med9::Bytes& blob,
    std::size_t offset,
    std::uint32_t start_addr,
    std::uint32_t end_addr) {
    REQUIRE(med9::proto::write_be32(blob, offset, start_addr).ok());
    REQUIRE(med9::proto::write_be32(blob, offset + 4U, end_addr).ok());
    const std::uint32_t sm = start_addr & med9::flash::checksum::kAddrMask;
    const std::uint32_t em = end_addr & med9::flash::checksum::kAddrMask;
    const std::uint32_t ck = med9::flash::checksum::checksum_range(blob, sm, em);
    REQUIRE(med9::proto::write_be32(blob, offset + 8U, ck).ok());
    REQUIRE(med9::proto::write_be32(blob, offset + 12U, ~ck).ok());
}

med9::Bytes make_synth_image() {
    med9::Bytes blob(0x1000U, 0x00U);
    for (std::size_t i = 0x100U; i < 0x500U; ++i) {
        blob.at(i) = static_cast<std::uint8_t>(i & 0xFFU);
    }
    // Use runtime high bits (0x80000000) to verify ADDR_MASK 0x1FFFFF masking.
    write_descriptor(blob, 0x20U, 0x80000100U, 0x800004FFU);
    return blob;
}

} // namespace

TEST_CASE("Checksum discovers runtime-masked descriptors and verifies cleanly") {
    namespace ck = med9::flash::checksum;

    const med9::Bytes blob = make_synth_image();
    const auto descs = ck::find_descriptors(blob);
    REQUIRE(descs.size() == 1U);
    CHECK(descs.at(0).offset == 0x20U);
    CHECK(descs.at(0).start == 0x100U);
    CHECK(descs.at(0).end == 0x4FFU);

    const auto report = ck::verify(blob);
    CHECK(report.all_ok);
    CHECK(report.bad.empty());
}

TEST_CASE("Checksum detects corruption, auto-corrects, and is idempotent") {
    namespace ck = med9::flash::checksum;

    med9::Bytes blob = make_synth_image();
    blob.at(0x150U) ^= 0xFFU;

    const auto before = ck::verify(blob);
    CHECK(!before.all_ok);
    CHECK(before.bad.size() == 1U);

    const auto fixed_res = ck::correct(blob);
    REQUIRE(fixed_res.ok());
    CHECK(fixed_res.value().changed.size() == 1U);

    const auto after = ck::verify(fixed_res.value().image);
    CHECK(after.all_ok);
    CHECK(after.bad.empty());

    // Idempotent: second correct() changes nothing and is byte-identical.
    const auto second_res = ck::correct(fixed_res.value().image);
    REQUIRE(second_res.ok());
    CHECK(second_res.value().changed.empty());
    CHECK(second_res.value().image == fixed_res.value().image);
}

TEST_CASE("Checksum rejects non-MED9 images, blank flash, and off-grid false positives") {
    namespace ck = med9::flash::checksum;

    const med9::Bytes zeros(0x1000U, 0x00U);
    CHECK(!ck::require_descriptors(zeros).ok());
    CHECK(!ck::verify(zeros).all_ok);

    const med9::Bytes ones(0x1000U, 0xFFU);
    CHECK(!ck::require_descriptors(ones).ok());
    CHECK(!ck::verify(ones).all_ok);

    // Blank cksum/nck pairs (0x00000000/0x00000000 and 0xFFFFFFFF/0xFFFFFFFF) fail the complement check.
    med9::Bytes blank_pair(0x1000U, 0x00U);
    REQUIRE(med9::proto::write_be32(blank_pair, 0x20U, 0x100U).ok());
    REQUIRE(med9::proto::write_be32(blank_pair, 0x24U, 0x4FFU).ok());
    REQUIRE(med9::proto::write_be32(blank_pair, 0x28U, 0x00000000U).ok());
    REQUIRE(med9::proto::write_be32(blank_pair, 0x2CU, 0x00000000U).ok());
    REQUIRE(med9::proto::write_be32(blank_pair, 0x40U, 0x100U).ok());
    REQUIRE(med9::proto::write_be32(blank_pair, 0x44U, 0x4FFU).ok());
    REQUIRE(med9::proto::write_be32(blank_pair, 0x48U, 0xFFFFFFFFU).ok());
    REQUIRE(med9::proto::write_be32(blank_pair, 0x4CU, 0xFFFFFFFFU).ok());
    CHECK(ck::find_descriptors(blank_pair).empty());

    // Off-16-byte-grid record (offset 0x24) must be ignored (rejects 1K0907115J false positive).
    med9::Bytes off_grid(0x1000U, 0x00U);
    for (std::size_t i = 0x100U; i < 0x500U; ++i) {
        off_grid.at(i) = static_cast<std::uint8_t>(i & 0xFFU);
    }
    write_descriptor(off_grid, 0x24U, 0x100U, 0x4FFU);
    CHECK(ck::find_descriptors(off_grid).empty());
}

TEST_CASE("Checksum verify fails closed on empty descriptors and corrupted complements") {
    namespace ck = med9::flash::checksum;

    const med9::Bytes empty;
    CHECK(!ck::verify(empty).all_ok);
    CHECK(!ck::verify(empty, std::span<const ck::Descriptor>{}).all_ok);

    med9::Bytes blob = make_synth_image();
    const auto descs = ck::find_descriptors(blob);
    REQUIRE(descs.size() == 1U);
    CHECK(!ck::verify(blob, std::span<const ck::Descriptor>{}).all_ok);

    // Flip a single bit in ~cksum at offset + 12.
    blob.at(descs.at(0).offset + 12U) ^= 0x80U;
    const auto explicit_report = ck::verify(blob, descs);
    CHECK(!explicit_report.all_ok);
    CHECK(explicit_report.bad == descs);

    // Auto-discovery also fails closed because zero valid descriptors remain.
    const auto scan_report = ck::verify(blob);
    CHECK(!scan_report.all_ok);
    CHECK(scan_report.bad.empty());
}

TEST_CASE("Checksum supports zero-sum and 0xFFFFFFFF-sum blocks and rejects cross-window bounds") {
    namespace ck = med9::flash::checksum;

    // Legitimate zero-sum block (ck = 0x00000000, ~ck = 0xFFFFFFFF) stays discoverable and idempotent.
    med9::Bytes zero_sum(0x1000U, 0x00U);
    write_descriptor(zero_sum, 0x20U, 0x80000100U, 0x800004FFU);
    REQUIRE(ck::find_descriptors(zero_sum).size() == 1U);
    CHECK(ck::verify(zero_sum).all_ok);
    const auto zero_fixed = ck::correct(zero_sum);
    REQUIRE(zero_fixed.ok());
    CHECK(zero_fixed.value().changed.empty());

    // Legitimate 0xFFFFFFFF-sum block (ck = 0xFFFFFFFF, ~ck = 0x00000000) stays discoverable.
    // 0x10000 BE16 words of 0xFFFF sum to 0xFFFF0000; add 0xFFFF in another word -> 0xFFFFFFFF.
    med9::Bytes ff_sum(0x21000U, 0x00U);
    for (std::size_t i = 0x100U; i < 0x20102U; ++i) {
        ff_sum.at(i) = 0xFFU;
    }
    REQUIRE(ck::checksum_range(ff_sum, 0x100U, 0x20101U) == 0xFFFFFFFFU);
    write_descriptor(ff_sum, 0x20U, 0x80000100U, 0x80020101U);
    REQUIRE(ck::find_descriptors(ff_sum).size() == 1U);
    CHECK(ck::verify(ff_sum).all_ok);

    // Inverted raw addresses (s_raw > e_raw) and cross-window addresses must be ignored.
    med9::Bytes bogus(0x1000U, 0x00U);
    REQUIRE(med9::proto::write_be32(bogus, 0x20U, 0x80000100U).ok());
    REQUIRE(med9::proto::write_be32(bogus, 0x24U, 0x000005FFU).ok());
    REQUIRE(med9::proto::write_be32(bogus, 0x28U, 0x11223344U).ok());
    REQUIRE(med9::proto::write_be32(bogus, 0x2CU, ~0x11223344U).ok());

    REQUIRE(med9::proto::write_be32(bogus, 0x40U, 0x00000100U).ok());
    REQUIRE(med9::proto::write_be32(bogus, 0x44U, 0x800005FFU).ok());
    REQUIRE(med9::proto::write_be32(bogus, 0x48U, 0x55667788U).ok());
    REQUIRE(med9::proto::write_be32(bogus, 0x4CU, ~0x55667788U).ok());

    REQUIRE(med9::proto::write_be32(bogus, 0x60U, 0x00000100U).ok());
    REQUIRE(med9::proto::write_be32(bogus, 0x64U, 0x002005FFU).ok());
    REQUIRE(med9::proto::write_be32(bogus, 0x68U, 0xAABBCCDDU).ok());
    REQUIRE(med9::proto::write_be32(bogus, 0x6CU, ~0xAABBCCDDU).ok());
    CHECK(ck::find_descriptors(bogus).empty());
}

TEST_CASE("Checksum verify rejects unaligned ranges, reversed bounds, and OOB offsets safely") {
    namespace ck = med9::flash::checksum;

    const med9::Bytes blob = make_synth_image();
    const auto found = ck::find_descriptors(blob);
    REQUIRE(found.size() == 1U);
    const ck::Descriptor good = found.at(0);

    const ck::Descriptor odd_start{good.offset, good.start + 1U, good.end};
    const ck::Descriptor even_end{good.offset, good.start, good.end - 1U};
    const std::vector<ck::Descriptor> mix = {good, odd_start, even_end};
    const auto res = ck::verify(blob, mix);
    CHECK(!res.all_ok);
    CHECK(res.bad == std::vector<ck::Descriptor>{odd_start, even_end});

    const ck::Descriptor huge_off{std::numeric_limits<std::size_t>::max() - 4U, good.start, good.end};
    const std::vector<ck::Descriptor> huge_list = {huge_off};
    const auto huge_res = ck::verify(blob, huge_list);
    CHECK(!huge_res.all_ok);
    CHECK(huge_res.bad.size() == 1U);

    const ck::Descriptor reversed{0U, 0x500U, 0x100U};
    const std::vector<ck::Descriptor> rev_list = {reversed};
    CHECK(!ck::verify(blob, rev_list).all_ok);

    const med9::Bytes tiny(0x40U, 0x00U);
    const ck::Descriptor oob{0x30U, 0U, 0x1000U};
    const std::vector<ck::Descriptor> oob_list = {oob};
    const auto oob_res = ck::verify(tiny, oob_list);
    CHECK(!oob_res.all_ok);
    CHECK(oob_res.bad.size() == 1U);
}

TEST_CASE("Overlapping descriptors converge across multiple passes (CKS-2)") {
    namespace ck = med9::flash::checksum;

    // Inner descriptor at 0x40 covers [0x200..0x4FF]; its ~cksum sits at [0x4C..0x4F].
    // Outer descriptor at 0x20 covers [0x4C..0x5FF] - covering inner's ~cksum (not its cksum),
    // so changing inner genuinely alters outer's BE16 sum on pass 2!
    med9::Bytes blob(0x1000U, 0x00U);
    for (std::size_t i = 0x200U; i < 0x600U; ++i) {
        blob.at(i) = static_cast<std::uint8_t>((i * 7U + 3U) & 0xFFU);
    }
    write_descriptor(blob, 0x40U, 0x200U, 0x4FFU);
    write_descriptor(blob, 0x20U, 0x04CU, 0x5FFU);

    REQUIRE(ck::find_descriptors(blob).size() == 2U);
    REQUIRE(ck::verify(blob).all_ok);

    // Corrupt a byte inside inner's range (not directly inside outer's? Actually 0x250 is in both,
    // so pass 1 updates both using stale ~cksum, then pass 2 updates outer again to converge!).
    blob.at(0x250U) ^= 0x5AU;
    REQUIRE(!ck::verify(blob).all_ok);

    const auto fixed = ck::correct(blob);
    REQUIRE(fixed.ok());
    CHECK(fixed.value().changed.size() == 2U);
    CHECK(ck::verify(fixed.value().image).all_ok);
}

TEST_CASE("132 descriptors across a 2 MB synthetic image discover, detect, and auto-fix") {
    namespace ck = med9::flash::checksum;

    med9::Bytes image(0x200000U, 0xFFU);
    // Populate 132 non-overlapping 0x400-byte data blocks starting at 0x10000, with their
    // 16-byte descriptors placed in a table at 0x1000..0x183F.
    constexpr std::size_t kDescCount = 132U;
    for (std::size_t idx = 0U; idx < kDescCount; ++idx) {
        const std::uint32_t start = static_cast<std::uint32_t>(0x10000U + idx * 0x400U);
        const std::uint32_t end = start + 0x3FFU;
        for (std::uint32_t a = start; a <= end; ++a) {
            image.at(a) = static_cast<std::uint8_t>((a + idx * 13U) & 0xFFU);
        }
        write_descriptor(image, 0x1000U + idx * 16U, start, end);
    }

    const auto descs = ck::find_descriptors(image);
    REQUIRE(descs.size() == kDescCount);
    REQUIRE(ck::verify(image).all_ok);

    // Corrupt 3 distinct regions.
    image.at(0x10000U + 0U * 0x400U + 10U) ^= 0x01U;
    image.at(0x10000U + 65U * 0x400U + 20U) ^= 0x02U;
    image.at(0x10000U + 131U * 0x400U + 30U) ^= 0x04U;

    const auto bad_report = ck::verify(image);
    CHECK(!bad_report.all_ok);
    CHECK(bad_report.bad.size() == 3U);

    const auto fixed = ck::correct(image);
    REQUIRE(fixed.ok());
    CHECK(fixed.value().changed.size() == 3U);
    CHECK(ck::verify(fixed.value().image).all_ok);
}
