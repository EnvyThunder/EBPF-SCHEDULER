# Neural CPU Scheduler (`sched_ext` + DQN)

A custom Linux CPU scheduler built with eBPF (`sched_ext`), a `libbpf` C loader, and a PyTorch Deep Q-Network (DQN) agent. Runnable tasks are dispatched through a weighted virtual-time (`vtime`) queue in kernel space while a userspace RL agent adjusts per-PID weights every 100 ms based on real-time scheduling telemetry.

See [implementation.md](implementation.md) for the full design and [theory.md](theory.md) for the RL/DQN background.

---

## Architecture

- **Data Plane (Kernel Space — `src/bpf/scheduler.bpf.c`):** A `sched_ext` weighted `vtime` scheduler. Tasks with higher weights accumulate `vtime` more slowly (getting more CPU share and lower wakeup latency) without starving lower-weight tasks. Every CPU burst emits a `telemetry_event` (run time, wait time, voluntary vs. preempted switch) into an eBPF ring buffer.
- **Bridge / Loader (`src/loader/loader.c`):** A `libbpf` skeleton loader that attaches `sched_ext_ops`, aggregates ring-buffer events per PID over 100 ms windows, streams JSON summaries over `/tmp/neural_sched.sock`, and writes weight updates back into `weight_map`.
- **Control Plane (`src/python/agent_daemon.py` + `src/python/rl_model.py`):** Connects to the loader socket (no root or BCC required) and supports three policies: `static`, `heuristic`, and `dqn`.

---

## Deployment Guide (Linux Only)

> [!WARNING]
> **KERNEL REQUIREMENT**
> `sched_ext` was merged in **Linux 6.12** with `CONFIG_SCHED_CLASS_EXT=y`. If your Fedora 41 VM is still on 6.11, upgrade the kernel first:
> ```bash
> sudo dnf upgrade --refresh -y && sudo reboot
> ```

### 1. Install Prerequisites (Fedora 41+)
```bash
sudo dnf install -y clang llvm bpftool libbpf-devel elfutils-libelf-devel \
    zlib-devel gcc make python3 stress-ng httpd-tools
```
Install CPU-only PyTorch for the DQN policy:
```bash
pip3 install torch --extra-index-url https://download.pytorch.org/whl/cpu
pip3 install numpy
```

### 2. Verify Your Environment
```bash
make check
```

### 3. Build
```bash
make
```
This generates `build/vmlinux.h`, compiles `build/scheduler.bpf.o`, generates `build/scheduler.skel.h`, and links `build/neural_sched`.

### 4. Smoke Test (Live Telemetry Table)
```bash
make dump
```
In another terminal, verify the kernel attached our scheduler:
```bash
cat /sys/kernel/sched_ext/root/ops   # should print: neural
```
Press `Ctrl+C` in the `make dump` terminal to detach and immediately revert to the default Linux scheduler (EEVDF).

### 5. Run with the RL Agent
Terminal 1 (kernel scheduler + loader):
```bash
make run
```
Terminal 2 (DQN agent — does not need `sudo`):
```bash
python3 src/python/agent_daemon.py --policy dqn --save models/dqn.pt
```
Or try the rule-based baseline:
```bash
python3 src/python/agent_daemon.py --policy heuristic
```

---

## Benchmarking

### Interactive Workload
While the scheduler and agent are running, start the synthetic workload (4 `stress-ng` CPU hogs + Python HTTP server):
```bash
./test_workload.sh
```
In a third terminal, measure HTTP latency under load:
```bash
ab -n 5000 -c 20 http://localhost:8080/payload.txt
```

### Automated A/B/C/D Comparison
Run all four configurations (`baseline` EEVDF, `static`, `heuristic`, and `dqn` if `models/dqn.pt` exists) and write results to `results/summary.csv`:
```bash
sudo ./bench/run_bench.sh 3
```
