#include "checksum.hpp"

#include <string>
#include <unordered_set>

namespace med9::flash::checksum {

namespace {

// Running sum of BE16 words mod 2^32 into `ps`; ps[i] = sum of words [0, i).
void prefix_sums_into(std::span<const std::uint8_t> blob, std::vector<std::uint32_t>& ps) {
    const std::size_t word_count = blob.size() / 2U;
    ps.clear();
    ps.reserve(word_count + 1U);
    ps.push_back(0U);

    std::uint32_t acc = 0U;
    for (std::size_t i = 0U; i < word_count; ++i) {
        const auto pair = blob.subspan(i * 2U, 2U);
        const auto word =
            (static_cast<std::uint32_t>(pair[0]) << 8U) | static_cast<std::uint32_t>(pair[1]);
        acc += word;
        ps.push_back(acc);
    }
}

// Sum of BE16 words over inclusive [start..=end] (start even, end odd, end < blob.size()) mod 2^32.
[[nodiscard]] std::uint32_t range_sum(
    const std::vector<std::uint32_t>& ps,
    std::uint32_t start,
    std::uint32_t end) {
    const std::size_t hi = (static_cast<std::size_t>(end) + 1U) / 2U;
    const std::size_t lo = static_cast<std::size_t>(start) / 2U;
    return ps.at(hi) - ps.at(lo);
}

} // namespace

std::uint32_t checksum_range(
    std::span<const std::uint8_t> blob,
    std::uint32_t start,
    std::uint32_t end) noexcept {
    const auto s = static_cast<std::size_t>(start);
    const auto e = static_cast<std::size_t>(end);
    if (s > e || e >= blob.size()) {
        return 0U;
    }

    const std::size_t seg_len = (e - s) + 1U;
    const auto seg = blob.subspan(s, seg_len);
    const std::size_t word_count = seg_len / 2U;
    std::uint32_t acc = 0U;
    for (std::size_t i = 0U; i < word_count; ++i) {
        const auto pair = seg.subspan(i * 2U, 2U);
        const auto word =
            (static_cast<std::uint32_t>(pair[0]) << 8U) | static_cast<std::uint32_t>(pair[1]);
        acc += word;
    }
    return acc;
}

std::vector<Descriptor> find_descriptors(std::span<const std::uint8_t> blob) {
    std::vector<Descriptor> out;
    const std::size_t n = blob.size();
    std::size_t off = 0U;

    // 16-byte grid scan rejects off-grid false positives (e.g. 1K0907115J @ 0x1CDAD4).
    while (n >= off && (n - off) >= 16U) {
        const auto ck_res = proto::read_be32(blob, off + 8U);
        const auto nck_res = proto::read_be32(blob, off + 12U);
        if (!ck_res.ok() || !nck_res.ok()) {
            break;
        }
        const std::uint32_t ck = ck_res.value();
        const std::uint32_t nck = nck_res.value();

        // Structural fingerprint: cksum and ~cksum must be exact one's complements.
        // Blank 0x00 / 0xFF flash pages have ck == nck (ck ^ nck == 0) and s_raw == e_raw,
        // so legitimately zero-summed or 0xFFFFFFFF-summed blocks remain discoverable.
        if ((ck ^ nck) != 0xFFFFFFFFU) {
            off += 16U;
            continue;
        }

        const auto s_res = proto::read_be32(blob, off);
        const auto e_res = proto::read_be32(blob, off + 4U);
        if (!s_res.ok() || !e_res.ok()) {
            break;
        }
        const std::uint32_t s_raw = s_res.value();
        const std::uint32_t e_raw = e_res.value();
        // Validate raw 32-bit addresses before masking to 21-bit offsets so inverted
        // or cross-window words in calibration data are not misidentified as descriptors.
        if (s_raw >= e_raw || (s_raw & ~kAddrMask) != (e_raw & ~kAddrMask)) {
            off += 16U;
            continue;
        }
        const std::uint32_t sm = s_raw & kAddrMask;
        const std::uint32_t em = e_raw & kAddrMask;

        if (em <= sm || static_cast<std::size_t>(em) >= n) {
            off += 16U;
            continue;
        }
        if ((sm & 1U) != 0U || (em & 1U) == 0U) {
            // Real MED9.1 ranges are always start-even, end-odd.
            off += 16U;
            continue;
        }
        if ((em - sm) < kMinRange) {
            off += 16U;
            continue;
        }

        out.push_back(Descriptor{off, sm, em});
        off += 16U;
    }
    return out;
}

Result<std::vector<Descriptor>> require_descriptors(std::span<const std::uint8_t> blob) {
    std::vector<Descriptor> descs = find_descriptors(blob);
    if (descs.empty()) {
        return Error::invalid_input(
            "No MED9.1 checksum descriptors found -- not a MED9.1 image "
            "(wrong file, truncated, or a raw chip dump?).");
    }
    return descs;
}

VerifyReport verify(std::span<const std::uint8_t> blob) {
    const std::vector<Descriptor> descs = find_descriptors(blob);
    return verify(blob, descs);
}

VerifyReport verify(
    std::span<const std::uint8_t> blob,
    std::span<const Descriptor> descriptors) {
    // CKS-1: validates the exact byte ranges named by the discovered descriptors (matching the
    // ECU's own integrity definition). Uncovered cal header bytes are protected by byte-exact
    // TransferData and recoverable cal-only erase.
    std::vector<std::uint32_t> ps;
    prefix_sums_into(blob, ps);

    std::vector<Descriptor> bad;
    for (const Descriptor& d : descriptors) {
        // Re-validate every descriptor against this blob before indexing so a hand-built
        // or foreign descriptor can never index out of bounds or overflow.
        const bool valid_bounds =
            (d.start <= d.end) &&
            (static_cast<std::size_t>(d.end) < blob.size()) &&
            (d.offset <= blob.size()) &&
            ((blob.size() - d.offset) >= 16U) &&
            ((d.start & 1U) == 0U) &&
            ((d.end & 1U) != 0U);
        if (!valid_bounds) {
            bad.push_back(d);
            continue;
        }

        const auto stored = proto::read_be32(blob, d.offset + 8U);
        const auto stored_comp = proto::read_be32(blob, d.offset + 12U);
        if (!stored.ok() ||
            !stored_comp.ok() ||
            (stored.value() ^ stored_comp.value()) != 0xFFFFFFFFU ||
            range_sum(ps, d.start, d.end) != stored.value()) {
            bad.push_back(d);
        }
    }

    const bool all_ok = !descriptors.empty() && bad.empty();
    return VerifyReport{all_ok, std::move(bad)};
}

Result<CorrectionResult> correct(std::span<const std::uint8_t> blob) {
    MED9_TRY(descs, require_descriptors(blob));

    Bytes buf(blob.begin(), blob.end());
    std::vector<Descriptor> changed;
    std::unordered_set<std::size_t> seen;
    std::vector<std::uint32_t> ps;

    // CKS-2: `prefix_sums_into` is computed once per pass before writing new cksum+complement
    // bytes into `buf`. Overlapping / self-referential descriptors converge via this outer
    // 5-pass fixpoint plus the `verify()` backstop below. Do NOT collapse to a single pass.
    for (int pass = 0; pass < 5; ++pass) {
        prefix_sums_into(buf, ps);
        std::size_t pass_changed = 0U;

        for (const Descriptor& d : descs) {
            const std::uint32_t new_ck = range_sum(ps, d.start, d.end);
            MED9_TRY(cur, proto::read_be32(buf, d.offset + 8U));
            if (new_ck != cur) {
                MED9_TRY_DONE(proto::write_be32(buf, d.offset + 8U, new_ck));
                MED9_TRY_DONE(proto::write_be32(buf, d.offset + 12U, ~new_ck));
                ++pass_changed;
                if (seen.insert(d.offset).second) {
                    changed.push_back(d);
                }
            }
        }
        if (pass_changed == 0U) {
            break;
        }
    }

    const VerifyReport check = verify(buf, descs);
    if (!check.all_ok) {
        return Error::invalid_input(
            "Checksum correction did not converge (" +
            std::to_string(check.bad.size()) +
            " descriptors still bad).");
    }

    return CorrectionResult{std::move(buf), std::move(changed)};
}

} // namespace med9::flash::checksum
