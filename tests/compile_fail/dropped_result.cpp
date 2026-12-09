#include "result.hpp"

namespace {

med9::Result<int> produce_result() {
    return 42;
}

} // namespace

int main() {
    // Must fail to compile under /we4834 (C4834: discarding [[nodiscard]] return value).
    produce_result();
    return 0;
}
