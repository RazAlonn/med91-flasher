#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <vector>

static_assert(sizeof(void*) == 8, "med91-flasher must be built as 64-bit");

int main(int argc, char* argv[]) {
    bool trigger_oob = false;
    if (argc > 1 && argv != nullptr && argv[1] != nullptr) {
        if (std::string_view(argv[1]) == "--trigger-oob") {
            trigger_oob = true;
        }
    }

    if (trigger_oob) {
        std::vector<std::uint8_t> buf(16U, 0x42U);
        const volatile std::size_t bad_index = buf.size() + 4U;
        const std::uint8_t leaked = buf.data()[bad_index];
        std::printf("unexpected survival: %u\n", static_cast<unsigned>(leaked));
        return 0;
    }

#if defined(__SANITIZE_ADDRESS__)
    std::puts("asan_probe: 64-bit AddressSanitizer active");
    return 0;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    std::puts("asan_probe: 64-bit AddressSanitizer active");
    return 0;
#else
    std::puts("asan_probe: 64-bit (non-ASan build)");
    return 0;
#endif
#else
    std::puts("asan_probe: 64-bit (non-ASan build)");
    return 0;
#endif
}
