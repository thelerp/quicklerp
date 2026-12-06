#!/usr/bin/env bash
# Runs the SharedRhiRenderLoop + ScreencopyView battle test under both
# QS_SHARED_RC=1 (shared QSGRenderContext) and QS_SHARED_RC=0 (per-window RC).
set -euo pipefail

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
QS_BIN="${1:-$SCRIPT_DIR/../build/src/quickshell}"

if [ ! -x "$QS_BIN" ]; then
    echo "Usage: $0 [/path/to/quickshell]" >&2
    echo "Executable not found: $QS_BIN" >&2
    exit 1
fi

run_case() {
    local rc_mode=$1
    local log
    log=$(mktemp "${TMPDIR:-/tmp}/quicklerp-battle-rc${rc_mode}.XXXXXX.log")
    trap 'rm -f "$log"' RETURN

    echo "=== quicklerp battle test (QS_SHARED_RHI=1 QS_SHARED_RC=${rc_mode}) ==="
    QS_SHARED_RHI=1 \
    QS_SHARED_RC="$rc_mode" \
    QS_MEM_TRIM=1 \
    QS_MEM_STATS=1 \
    QS_NO_WATCH=1 \
    QS_PIXMAP_CACHE_KB=2048 \
    QSG_ATLAS_WIDTH=512 \
    QSG_ATLAS_HEIGHT=512 \
    QSG_DISTANCEFIELD_MAX_TEXTURE_SIZE=512 \
    QSG_NO_DEPTH_BUFFER=1 \
    MALLOC_CONF="narenas:1,dirty_decay_ms:500,muzzy_decay_ms:500" \
    timeout 25 "$QS_BIN" -p "$SCRIPT_DIR/shared_rhi_battle.qml" >"$log" 2>&1

    grep -q "EXIT_CLEAN" "$log" || {
        echo "FAIL: did not reach EXIT_CLEAN" >&2
        cat "$log" >&2
        exit 1
    }
    if grep -q "without current GL context" "$log"; then
        echo "FAIL: WlDmaBufferQSGTexture destroyed without current GL context" >&2
        cat "$log" >&2
        exit 1
    fi
    grep -E "BATTLE|mem-trim|SharedRhi" "$log"
}

run_case 1
run_case 0
echo "ALL BATTLE TESTS PASSED"
