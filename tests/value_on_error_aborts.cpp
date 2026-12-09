#include "result.hpp"

#include <cstdio>
#include <cstdlib>

int main() {
#ifdef _MSC_VER
    // Suppress Windows CRT abort popup dialogs so CTest runs headless.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    med9::Result<int> err = med9::Error::protocol("deliberate abort check");
    const int val = err.value();
    std::printf("DID_NOT_ABORT %d\n", val);
    return 0;
}
