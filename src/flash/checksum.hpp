#pragma once

#include "protocol.hpp"
#include "result.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace med9::flash::checksum {

// MED9.1 (MPC562) 16-byte checksum descriptor layout:
//   +0   start   (BE32 runtime address; masked & 0x1FFFFF -> file offset, inclusive, even)
//   +4   end     (BE32 runtime address; masked & 0x1FFFFF -> file offset, inclusive, odd)
//   +8   cksum   (BE32 sum of BE16 words over [start..=end] mod 2^32)
//   +12  ~cksum  (BE32 one's complement; cksum ^ ~cksum == 0xFFFFFFFF)
inline constexpr std::uint32_t kAddrMask = 0x1FFFFFU;
inline constexpr std::uint32_t kMinRange = 0x200U;

struct Descriptor {
    std::size_t offset = 0U; // File offset of the 16-byte descriptor record.
    std::uint32_t start = 0U; // Checked range start (file offset, inclusive).
    std::uint32_t end = 0U;   // Checked range end (file offset, inclusive).

    [[nodiscard]] friend bool operator==(const Descriptor&, const Descriptor&) = default;
};

struct VerifyReport {
    bool all_ok = false;
    std::vector<Descriptor> bad;
};

struct CorrectionResult {
    Bytes image;
    std::vector<Descriptor> changed;
};

// Standalone sum of BE16 words over inclusive [start..=end] mod 2^32.
// Returns 0 on out-of-range inputs. Note (CKS-3): an odd inclusive length sums only len/2
// full BE16 words; real MED9.1 descriptors are always start-even/end-odd (even length).
[[nodiscard]] std::uint32_t checksum_range(
    std::span<const std::uint8_t> blob,
    std::uint32_t start,
    std::uint32_t end) noexcept;

// Scan on a 16-byte grid for structurally valid MED9.1 checksum descriptors.
[[nodiscard]] std::vector<Descriptor> find_descriptors(std::span<const std::uint8_t> blob);

// Return discovered descriptors, or InvalidInput if none exist (rejects non-MED9.1 files).
[[nodiscard]] Result<std::vector<Descriptor>> require_descriptors(std::span<const std::uint8_t> blob);

// Verify all descriptors against live stored values in blob.
[[nodiscard]] VerifyReport verify(std::span<const std::uint8_t> blob);
[[nodiscard]] VerifyReport verify(
    std::span<const std::uint8_t> blob,
    std::span<const Descriptor> descriptors);

// Recompute and write every checksum (value + complement) to a fixpoint (up to 5 passes)
// and verify the final image. Returns InvalidInput if not a MED9.1 image or non-convergent.
[[nodiscard]] Result<CorrectionResult> correct(std::span<const std::uint8_t> blob);

} // namespace med9::flash::checksum
