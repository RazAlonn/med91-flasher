#include "result.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>

namespace {

void on_sigabrt(int /*sig*/) noexcept {
    std::_Exit(3);
}

} // namespace

int main() {
#ifdef _MSC_VER
    // Suppress Windows CRT abort popup dialogs so CTest runs headless.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    // Translate SIGABRT into a clean non-zero exit so CTest PASS_REGULAR_EXPRESSION
    // does not mark the expected abort as an unhandled signal exception on POSIX/MinGW.
    (void)std::signal(SIGABRT, on_sigabrt);

    med9::Result<int> err = med9::Error::protocol("deliberate abort check");
    const int val = err.value();
    std::printf("DID_NOT_ABORT %d\n", val);
    return 0;
}
