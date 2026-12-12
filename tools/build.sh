#!/usr/bin/env bash
set -euo pipefail

PRESET="${1:-}"
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

if [[ "$PRESET" != "asan" && "$PRESET" != "tidy" && "$PRESET" != "release" ]]; then
    echo "Usage: $0 <asan|tidy|release>" >&2
    exit 2
fi

CMAKE_PREFIX_ARGS=()
if [[ -n "${MED9_QT_PREFIX:-}" ]]; then
    CMAKE_PREFIX_ARGS+=("-DCMAKE_PREFIX_PATH=$MED9_QT_PREFIX")
elif [[ "$(uname -s)" == "Darwin" ]]; then
    for prefix in /opt/homebrew/opt/qt@6 /usr/local/opt/qt@6; do
        if [[ -d "$prefix" ]]; then
            CMAKE_PREFIX_ARGS+=("-DCMAKE_PREFIX_PATH=$prefix")
            break
        fi
    done
fi

case "$PRESET" in
    asan)
        BUILD_DIR="$REPO_ROOT/build/asan"
        cmake -S "$REPO_ROOT" -B "$BUILD_DIR" -G Ninja \
            -DCMAKE_BUILD_TYPE=RelWithDebInfo \
            -DMED9_BUILD_UI=OFF \
            -DMED9_ENABLE_ASAN=ON \
            -DMED9_BUILD_TESTS=ON
        cmake --build "$BUILD_DIR"
        ctest --test-dir "$BUILD_DIR" --output-on-failure
        echo "=== ASan+UBSan build & tests PASSED ==="
        ;;

    tidy)
        CLANG_TIDY="${CLANG_TIDY:-}"
        if [[ -z "$CLANG_TIDY" ]]; then
            if command -v clang-tidy >/dev/null 2>&1; then
                CLANG_TIDY="$(command -v clang-tidy)"
            elif [[ -x /opt/homebrew/opt/llvm/bin/clang-tidy ]]; then
                CLANG_TIDY="/opt/homebrew/opt/llvm/bin/clang-tidy"
            elif [[ -x /usr/local/opt/llvm/bin/clang-tidy ]]; then
                CLANG_TIDY="/usr/local/opt/llvm/bin/clang-tidy"
            else
                echo "clang-tidy not found on PATH" >&2
                exit 1
            fi
        fi

        BUILD_UI="${MED9_TIDY_UI:-ON}"
        BUILD_DIR="$REPO_ROOT/build/tidy"
        cmake -S "$REPO_ROOT" -B "$BUILD_DIR" -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
            "${CMAKE_PREFIX_ARGS[@]}" \
            "-DMED9_BUILD_UI=$BUILD_UI" \
            -DMED9_ENABLE_ASAN=OFF \
            -DMED9_BUILD_TESTS=ON

        EXTRA_ARGS=()
        if [[ "$(uname -s)" == "Darwin" ]]; then
            SDK_PATH="$(xcrun --show-sdk-path)"
            EXTRA_ARGS+=("--extra-arg=-isysroot" "--extra-arg=$SDK_PATH")
        fi

        FILES="$(python3 - "$REPO_ROOT" "$BUILD_DIR/compile_commands.json" << 'PY'
import json
import os
import sys

repo = os.path.realpath(sys.argv[1])
db = json.load(open(sys.argv[2], encoding="utf-8"))
src_dir = os.path.join(repo, "src") + os.sep
tests_dir = os.path.join(repo, "tests") + os.sep
compile_fail = os.path.join(repo, "tests", "compile_fail") + os.sep
seen = set()
for entry in db:
    path = os.path.realpath(entry["file"])
    if path.startswith(compile_fail):
        continue
    if path.startswith(src_dir) or path.startswith(tests_dir):
        seen.add(path)
print("\n".join(sorted(seen)))
PY
)"
        COUNT=0
        while IFS= read -r file; do
            [[ -z "$file" ]] && continue
            echo "clang-tidy: $file"
            "$CLANG_TIDY" -p "$BUILD_DIR" "${EXTRA_ARGS[@]}" "$file"
            COUNT=$((COUNT + 1))
        done <<< "$FILES"
        echo "=== clang-tidy PASSED ($COUNT files) ==="
        ;;

    release)
        BUILD_DIR="$REPO_ROOT/build/release"
        cmake -S "$REPO_ROOT" -B "$BUILD_DIR" -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            "${CMAKE_PREFIX_ARGS[@]}" \
            -DMED9_BUILD_UI=ON \
            -DMED9_ENABLE_ASAN=OFF \
            -DMED9_BUILD_TESTS=OFF
        cmake --build "$BUILD_DIR"
        echo "=== Release build PASSED ==="
        ;;
esac
