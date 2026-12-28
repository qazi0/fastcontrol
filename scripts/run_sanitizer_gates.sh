#!/usr/bin/env bash
set -euo pipefail

# Unified FastControl + LightDesk Sanitizer, Leak, Concurrency, And Dormancy Gates
# Runs with nice -n 15 and -j 2 to keep system responsive while asserting strict pass criteria.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_ROOT="${FC_SANITIZER_BUILD_ROOT:-/tmp/fc-sanitizer-gates}"
JOBS="${FC_BUILD_JOBS:-2}"
GATE="all"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --gate)
            GATE="${2:-all}"
            shift 2
            ;;
        --jobs)
            JOBS="${2:-2}"
            shift 2
            ;;
        *)
            echo "Unknown Option: $1" >&2
            echo "Usage: $0 [--gate all|asan|tsan|leaks|dormancy] [--jobs N]" >&2
            exit 2
            ;;
    esac
done

mkdir -p "$BUILD_ROOT"
OS_NAME="$(uname -s)"

run_gate_asan() {
    echo "============================================================"
    echo "Gate 1: ASan + UBSan Build And Stress Verification"
    echo "============================================================"
    local bdir="${BUILD_ROOT}/build-asan"
    nice -n 15 cmake -S "$REPO_ROOT" -B "$bdir" \
        -DCMAKE_BUILD_TYPE=Debug \
        -DENABLE_ASAN=ON \
        -DENABLE_TSAN=OFF

    local targets=(fastcontrol test_core test_session_sync test_unified_leaks test_unified_concurrency)
    if [[ "$OS_NAME" == "Darwin" ]]; then
        targets+=(test_screen_macos_leaks)
    fi
    nice -n 15 cmake --build "$bdir" --target "${targets[@]}" -j "$JOBS"

    export ASAN_OPTIONS="detect_leaks=0:halt_on_error=1:abort_on_error=1:strict_string_checks=1:detect_stack_use_after_return=1"
    export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"

    for t in test_core test_session_sync test_unified_leaks test_unified_concurrency; do
        echo "--- Running ASan/UBSan Target: ${t} ---"
        nice -n 15 "${bdir}/${t}"
    done
    if [[ "$OS_NAME" == "Darwin" && -x "${bdir}/test_screen_macos_leaks" ]]; then
        echo "--- Running ASan/UBSan Target: test_screen_macos_leaks ---"
        nice -n 15 "${bdir}/test_screen_macos_leaks"
    fi
    echo "[PASS] Gate 1: ASan + UBSan"
}

run_gate_tsan() {
    echo "============================================================"
    echo "Gate 2: TSan Multi-Threaded Contention Stress Gate"
    echo "============================================================"
    local bdir="${BUILD_ROOT}/build-tsan"
    nice -n 15 cmake -S "$REPO_ROOT" -B "$bdir" \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DENABLE_ASAN=OFF \
        -DENABLE_TSAN=ON

    local targets=(test_session_sync test_unified_concurrency)
    if [[ "$OS_NAME" == "Darwin" ]]; then
        targets+=(test_screen_macos_leaks)
    fi
    nice -n 15 cmake --build "$bdir" --target "${targets[@]}" -j "$JOBS"

    local tsan_opts="halt_on_error=1:second_deadlock_stack=1:history_size=7"
    if [[ "$OS_NAME" == "Darwin" && -f "${REPO_ROOT}/tests/tsan_macos.supp" ]]; then
        tsan_opts="${tsan_opts}:suppressions=${REPO_ROOT}/tests/tsan_macos.supp"
    fi
    export TSAN_OPTIONS="$tsan_opts"

    for t in test_session_sync test_unified_concurrency; do
        echo "--- Running TSan Target: ${t} ---"
        nice -n 15 "${bdir}/${t}"
    done
    if [[ "$OS_NAME" == "Darwin" && -x "${bdir}/test_screen_macos_leaks" ]]; then
        echo "--- Running TSan Target: test_screen_macos_leaks ---"
        nice -n 15 "${bdir}/test_screen_macos_leaks"
    fi
    echo "[PASS] Gate 2: TSan Multi-Threaded Contention"
}

run_leaks_check() {
    local bin="$1"
    local label="$2"
    local log_file="${BUILD_ROOT}/leaks-${label}.log"
    echo "--- Running macOS leaks --atExit Target: ${label} ---"
    set +e
    MallocStackLogging=1 MallocStackLoggingNoCompact=1 \
        nice -n 15 leaks --atExit -- "$bin" >"$log_file" 2>&1
    local rc=$?
    set -e

    if ! grep -q "0 leaks for 0 total leaked bytes" "$log_file"; then
        echo "[FAIL] macOS leaks --atExit Detected Leaks In ${label} (exit=${rc})" >&2
        tail -n 120 "$log_file" >&2
        return 1
    fi
    if [[ "$rc" -ne 0 ]]; then
        echo "[FAIL] Target ${label} Exited Non-Zero (${rc}) Under leaks" >&2
        tail -n 80 "$log_file" >&2
        return 1
    fi
    grep "leaks for" "$log_file" | tail -n 1
}

run_gate_leaks() {
    echo "============================================================"
    echo "Gate 3: macOS leaks --atExit Zero-Leak Gate"
    echo "============================================================"
    if [[ "$OS_NAME" != "Darwin" ]]; then
        echo "[SKIP] macOS leaks --atExit Is Darwin-Only"
        return 0
    fi
    local bdir="${BUILD_ROOT}/build-leaks"
    nice -n 15 cmake -S "$REPO_ROOT" -B "$bdir" \
        -DCMAKE_BUILD_TYPE=Debug \
        -DENABLE_ASAN=OFF \
        -DENABLE_TSAN=OFF

    local targets=(test_core test_session_sync test_unified_leaks)
    if [[ -f "${REPO_ROOT}/tests/test_screen_macos_leaks.mm" ]]; then
        targets+=(test_screen_macos_leaks)
    fi
    nice -n 15 cmake --build "$bdir" --target "${targets[@]}" -j "$JOBS"

    run_leaks_check "${bdir}/test_core" "test_core"
    run_leaks_check "${bdir}/test_session_sync" "test_session_sync"
    run_leaks_check "${bdir}/test_unified_leaks" "test_unified_leaks"
    if [[ -x "${bdir}/test_screen_macos_leaks" ]]; then
        run_leaks_check "${bdir}/test_screen_macos_leaks" "test_screen_macos_leaks"
    fi
    echo "[PASS] Gate 3: macOS leaks --atExit Strictly Zero Leaks"
}

run_gate_dormancy() {
    echo "============================================================"
    echo "Gate 4: Idle Dormancy (0.0% CPU/GPU, Zero Disk Writes) And Grok Zero-Spawn"
    echo "============================================================"
    local bdir="${BUILD_ROOT}/build-dormancy"
    nice -n 15 cmake -S "$REPO_ROOT" -B "$bdir" \
        -DCMAKE_BUILD_TYPE=Release \
        -DENABLE_ASAN=OFF \
        -DENABLE_TSAN=OFF

    nice -n 15 cmake --build "$bdir" --target fastcontrol test_dormancy_and_grok -j "$JOBS"
    nice -n 15 "${bdir}/test_dormancy_and_grok" "${bdir}/fastcontrol"
    echo "[PASS] Gate 4: Idle Dormancy And Grok Zero-Spawn"
}

case "$GATE" in
    all)
        run_gate_asan
        run_gate_tsan
        run_gate_leaks
        run_gate_dormancy
        echo "============================================================"
        echo "ALL 4 SANITIZER, LEAK, CONCURRENCY, AND DORMANCY GATES PASSED"
        echo "============================================================"
        ;;
    asan)
        run_gate_asan
        ;;
    tsan)
        run_gate_tsan
        ;;
    leaks)
        run_gate_leaks
        ;;
    dormancy)
        run_gate_dormancy
        ;;
    *)
        echo "Unknown Gate: $GATE" >&2
        exit 2
        ;;
esac
