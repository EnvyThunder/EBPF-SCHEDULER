#!/bin/bash

# ==============================================================================
# Neural CPU Scheduler - Synthetic Workload Generator
# ==============================================================================
# This script simulates a chaotic server environment to test the effectiveness
# of the PyTorch RL CPU Scheduler.
# 
# It runs:
# 1. 4x CPU-bound background processes (stress-ng) to hog CPU time.
# 2. 1x Latency-sensitive Web Server (Python http.server).
# 
# Usage: ./test_workload.sh
# ==============================================================================

STRESS_PID=""
SERVER_PID=""
cleanup() {
    echo "[*] Cleaning up..."
    [ -n "$SERVER_PID" ] && kill "$SERVER_PID" 2>/dev/null || true
    [ -n "$STRESS_PID" ] && kill "$STRESS_PID" 2>/dev/null || true
    rm -f payload.txt
}
trap cleanup EXIT INT TERM

echo "[*] Starting Synthetic Workload..."

# 1. Start the CPU hogs in the background
# Spawns 4 workers that constantly burn CPU, fighting for CPU time.
echo "[*] Spawning 4 CPU-bound stress workers..."
stress-ng --cpu 4 --cpu-method all -t 60s &
STRESS_PID=$!

# Give the system a second to get bogged down
sleep 1

# 2. Start the Latency-sensitive Web Server
echo "[*] Starting simple Python Web Server on port 8080..."
echo "Hello from the test server!" > payload.txt
python3 -m http.server 8080 >/dev/null 2>&1 &
SERVER_PID=$!

echo "[*] Web server started with PID: $SERVER_PID"
echo "[*] The system is now under heavy load."
echo ""
echo "====================================================================="
echo "TEST INSTRUCTIONS:"
echo "1. Run a benchmarking tool from another terminal:"
echo "   ab -n 5000 -c 20 http://localhost:8080/payload.txt"
echo "   (or: wrk -t4 -c100 -d30s http://localhost:8080/payload.txt)"
echo "2. Look at the p95 / p99 Latency."
echo "3. The goal of the RL Scheduler is to recognize PID $SERVER_PID"
echo "   is latency-sensitive and boost its weight, dropping the p99 latency"
echo "   compared to running under the default Linux scheduler (EEVDF)."
echo "====================================================================="
echo ""
echo "[*] Waiting for stress-ng to finish (60 seconds)..."
wait $STRESS_PID
echo "[*] Done."
