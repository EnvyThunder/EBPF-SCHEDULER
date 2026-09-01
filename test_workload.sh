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

echo "[*] Starting Synthetic Workload..."

# 1. Start the CPU hogs in the background
# This will spawn 4 workers that constantly calculate matrix operations,
# fighting for CPU time.
echo "[*] Spawning 4 CPU-bound stress workers..."
stress-ng --cpu 4 --cpu-method matrix -t 60s &
STRESS_PID=$!

# Give the system a second to get bogged down
sleep 1

# 2. Start the Latency-sensitive Web Server
echo "[*] Starting simple Python Web Server on port 8080..."
# Create a dummy payload file
echo "Hello from the test server!" > payload.txt
python3 -m http.server 8080 &
SERVER_PID=$!

echo "[*] Web server started with PID: $SERVER_PID"
echo "[*] The system is now under heavy load."
echo ""
echo "====================================================================="
echo "TEST INSTRUCTIONS:"
echo "1. Run a benchmarking tool (like 'wrk' or 'ab') from another terminal:"
echo "   wrk -t4 -c100 -d30s http://localhost:8080/payload.txt"
echo "2. Look at the p99 Latency."
echo "3. The goal of the RL Scheduler is to recognize PID $SERVER_PID"
echo "   is latency-sensitive and boost its weight, dropping the p99 latency"
echo "   compared to running this under the default Linux CFS."
echo "====================================================================="
echo ""
echo "[*] Waiting for stress-ng to finish (60 seconds)..."
wait $STRESS_PID

echo "[*] Workload complete. Cleaning up..."
kill $SERVER_PID
rm payload.txt
echo "[*] Done."
