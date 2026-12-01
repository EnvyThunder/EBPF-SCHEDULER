#!/usr/bin/env bash
# Automated benchmark comparing:
#   baseline  - default Linux scheduler (EEVDF)
#   static    - neural_sched with default weights (no weight updates)
#   heuristic - neural_sched + voluntary-ratio heuristic
#   dqn       - neural_sched + trained DQN checkpoint (if models/dqn.pt exists)
#
# Usage:
#   sudo ./bench/run_bench.sh [runs_per_config]   (default: 3)
set -euo pipefail

RUNS="${1:-3}"
MODEL_PATH="${MODEL_PATH:-models/dqn.pt}"
LOADER="./build/neural_sched"
OUT_DIR="results"
OUT_CSV="$OUT_DIR/summary.csv"
SOCK="/tmp/neural_sched.sock"

if [ "$(id -u)" -ne 0 ]; then
    echo "Run with sudo (needed to attach/detach the eBPF scheduler)." >&2
    exit 1
fi
if [ ! -x "$LOADER" ]; then
    echo "Build first: run 'make'" >&2
    exit 1
fi
for bin in stress-ng ab python3; do
    command -v "$bin" >/dev/null 2>&1 || { echo "Missing $bin" >&2; exit 1; }
done

mkdir -p "$OUT_DIR"
echo "config,run,req_per_sec,mean_ms,p50_ms,p95_ms,p99_ms,stress_bogo_ops_s" > "$OUT_CSV"

LOADER_PID=""
AGENT_PID=""
SERVER_PID=""
STRESS_PID=""

cleanup_run() {
    [ -n "$STRESS_PID" ] && kill "$STRESS_PID" 2>/dev/null || true
    [ -n "$SERVER_PID" ] && kill "$SERVER_PID" 2>/dev/null || true
    [ -n "$AGENT_PID" ]  && kill "$AGENT_PID"  2>/dev/null || true
    [ -n "$LOADER_PID" ] && kill -INT "$LOADER_PID" 2>/dev/null || true
    wait "$STRESS_PID" "$SERVER_PID" "$AGENT_PID" "$LOADER_PID" 2>/dev/null || true
    LOADER_PID=""
    AGENT_PID=""
    SERVER_PID=""
    STRESS_PID=""
    rm -f payload.txt "$SOCK"
}
trap cleanup_run EXIT INT TERM

CONFIGS=(baseline static heuristic)
if [ -f "$MODEL_PATH" ]; then
    CONFIGS+=(dqn)
else
    echo "[bench] $MODEL_PATH not found; skipping 'dqn' config (train first with --save $MODEL_PATH)."
fi

for cfg in "${CONFIGS[@]}"; do
    for r in $(seq 1 "$RUNS"); do
        echo "[bench] config=$cfg run=$r/$RUNS"

        if [ "$cfg" != "baseline" ]; then
            "$LOADER" --socket "$SOCK" >/dev/null 2>&1 &
            LOADER_PID=$!
            for _ in $(seq 1 30); do
                [ -S "$SOCK" ] && break
                sleep 0.1
            done
            if [ ! -S "$SOCK" ]; then
                echo "[bench] loader failed to start for $cfg" >&2
                exit 1
            fi

            if [ "$cfg" = "dqn" ]; then
                python3 src/python/agent_daemon.py --socket "$SOCK" --policy dqn --load "$MODEL_PATH" --eval >/dev/null 2>&1 &
                AGENT_PID=$!
            else
                python3 src/python/agent_daemon.py --socket "$SOCK" --policy "$cfg" >/dev/null 2>&1 &
                AGENT_PID=$!
            fi
            sleep 0.5
        fi

        echo "Hello from the benchmark server!" > payload.txt
        python3 -m http.server 8080 >/dev/null 2>&1 &
        SERVER_PID=$!
        sleep 0.5

        STRESS_LOG=$(mktemp)
        stress-ng --cpu 4 --cpu-method all -t 25s --metrics-brief >"$STRESS_LOG" 2>&1 &
        STRESS_PID=$!
        sleep 1

        AB_OUT=$(ab -n 3000 -c 20 http://127.0.0.1:8080/payload.txt 2>/dev/null || true)

        wait "$STRESS_PID" 2>/dev/null || true
        STRESS_PID=""

        RPS=$(echo "$AB_OUT"   | awk '/Requests per second:/ {print $4; exit}')
        MEAN=$(echo "$AB_OUT"  | awk '/Time per request:/ {print $4; exit}')
        P50=$(echo "$AB_OUT"   | awk '/^ *50%/ {print $2; exit}')
        P95=$(echo "$AB_OUT"   | awk '/^ *95%/ {print $2; exit}')
        P99=$(echo "$AB_OUT"   | awk '/^ *99%/ {print $2; exit}')
        BOGO=$(awk '/cpu/ && /[0-9]+\.[0-9]+/ {val=$(NF-1)} END {print val}' "$STRESS_LOG")
        rm -f "$STRESS_LOG"

        echo "$cfg,$r,${RPS:-0},${MEAN:-0},${P50:-0},${P95:-0},${P99:-0},${BOGO:-0}" >> "$OUT_CSV"
        echo "        rps=${RPS:-0} mean=${MEAN:-0}ms p50=${P50:-0}ms p95=${P95:-0}ms p99=${P99:-0}ms bogo/s=${BOGO:-0}"

        cleanup_run
        sleep 1
    done
done

echo "[bench] Done. Results written to $OUT_CSV"
