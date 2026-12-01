# Implementation Plan: Neural CPU Scheduler (sched_ext + DQN)

This is the final plan for turning the current skeleton into a scheduler that works end to end. It covers how the system works, what each file does, the RL formulation, how starvation is avoided, and how we prove it helps.

---

## 1. Where We Are vs. Where We're Going

| Piece | Today | Target |
| :--- | :--- | :--- |
| eBPF scheduler | Skeleton: one FIFO queue, no `sched_ext_ops` registration, weights ignored | Weighted virtual-time scheduler that reads per-PID weights from a BPF map |
| Telemetry | Fields never filled in | Real run time, wait time and voluntary/involuntary switch info per task |
| Build | `make bpf` is a placeholder | Native build: `vmlinux.h`, `clang -target bpf`, libbpf skeleton, C loader |
| Loader / bridge | None (BCC calls commented out) | Small C loader: attaches the scheduler, reads the ring buffer, talks to Python over a Unix socket |
| RL agent | DQN code exists but gets no data | Gets aggregated per-task stats every 100 ms and sends weights back |
| Evaluation | `test_workload.sh` only | Repeatable benchmark: default EEVDF vs. static weights vs. heuristic vs. RL |

---

## 2. Architecture

```mermaid
flowchart LR
    subgraph Kernel["Kernel (eBPF, sched_ext)"]
        OPS["scheduler.bpf.c: enqueue / dispatch / running / stopping"]
        DSQ["Shared DSQ ordered by vtime"]
        WMAP[("weight_map: pid to weight")]
        RB[("telemetry ring buffer")]
        OPS --> DSQ
        WMAP --> OPS
        OPS --> RB
    end
    subgraph User["Userspace"]
        LOADER["loader (C + libbpf): attach, aggregate, bridge"]
        AGENT["agent_daemon.py: DQN policy"]
    end
    RB --> LOADER
    LOADER -- "per-task stats every 100 ms (Unix socket)" --> AGENT
    AGENT -- "pid weight pairs" --> LOADER
    LOADER --> WMAP
```

**Two loops at very different speeds:**

- **Fast loop (kernel, microseconds):** On every scheduling decision, the eBPF code picks the next task using weights that are already in the map. It never waits for Python.
- **Slow loop (userspace, ~100 ms):** The agent looks at what happened over the last window and adjusts weights.

This split is the key design decision. If Python had to answer each context switch (thousands per second), it would add latency to every decision and could stall the system. Instead, the RL agent acts as a **policy tuner**, not as the scheduler's inner loop.

---

## 3. How the Scheduler Picks Threads (Is It a Priority Queue?)

**Mostly yes, with one important change.** Runnable threads go into a priority queue, but the key is **virtual time (vtime)**, not the raw weight.

### Why not just "highest weight runs first"?
A strict max-weight queue starves low-weight tasks: as long as any high-weight task is runnable, the low ones never run.

### What we do instead: weighted fair queueing
Each task has a `vtime`. The queue is a min-heap (sched_ext's vtime-ordered DSQ), so the **task with the lowest vtime runs next**. When a task finishes running, it is charged:

$$
\text{vtime} \mathrel{+}= \frac{\text{time actually run} \times 100}{\text{weight}}
$$

- **Weight 100 (default):** vtime advances at real-time speed.
- **Weight 400 (boosted by the agent):** vtime advances 4× slower, so the task returns to the front of the queue sooner and gets about 4× the CPU share under contention.
- **Weight 25 (demoted):** vtime advances 4× faster, so the task gets less CPU, but it **still runs**, because eventually its vtime is the lowest in the queue.

So the weight controls **how fast a task's priority decays as it uses the CPU**, not an absolute ranking. This is the same idea the kernel's CFS/EEVDF uses with `nice` values, and what the reference `scx_simple` scheduler does in weighted mode.

### Sleeping tasks
When a task wakes up after sleeping (for example the web server waiting on a socket), its vtime is clamped to at most one time slice behind the current global vtime. Without this, a task that slept for 10 seconds would come back with a tiny vtime and hog the CPU to "catch up."

### Safety guarantees (why this can't brick the VM)
1. **Starvation is bounded by design:** vtime ordering means every runnable task eventually reaches the front of the queue.
2. **Weights are clamped** to `[10, 1000]` in the eBPF code itself, so a bad agent output can't produce an extreme value.
3. **sched_ext watchdog:** if any runnable task isn't scheduled for ~30 s, the kernel unloads our scheduler and goes back to EEVDF automatically.
4. **Escape hatch:** `SysRq + S`, or just killing the loader, reverts to the default scheduler instantly.

---

## 4. Component Design

### 4.1 `src/bpf/scheduler.bpf.c` (data plane)

| Callback | What it does |
| :--- | :--- |
| `init` | Creates the shared DSQ (`NEURAL_DSQ`). |
| `select_cpu` | Uses the default CPU selection. If an idle CPU is found, dispatches straight to it (fast path). |
| `runnable` | Records the time the task became runnable (start of wait time). |
| `enqueue` | Looks up the PID's weight in `weight_map` (default 100, clamped), clamps vtime for woken tasks, inserts into `NEURAL_DSQ` ordered by vtime. |
| `dispatch` | Moves the lowest-vtime task from `NEURAL_DSQ` to this CPU's local queue. |
| `running` | Records the start-on-CPU time. Wait time = now − runnable time. Advances the global vtime. |
| `stopping` | Run time = now − start time. Charges vtime (formula above). Pushes a telemetry event to the ring buffer. |
| `exit` | Records the exit reason (UEI) so the loader can print why the scheduler was unloaded. |

**Per-task timestamps** live in a `BPF_MAP_TYPE_TASK_STORAGE` map (cleaned up automatically when a task exits).

**Telemetry event** (`shared_defs.h`), sent from `stopping`:

```c
struct telemetry_event {
    __u32 pid;
    __u32 tgid;
    __u64 run_ns;      // time on CPU this burst
    __u64 wait_ns;     // time runnable but waiting before this burst
    __u32 weight;      // weight in effect
    __u8  voluntary;   // 1 = task blocked/slept, 0 = preempted (slice expired)
    char  comm[16];    // process name, for logs and demos
};
```

`voluntary` is the most useful signal: interactive/latency-sensitive tasks (web servers, shells) mostly block voluntarily, while CPU hogs (`stress-ng`) get preempted.

**Kernel API compatibility:** sched_ext was merged in kernel 6.12 and renamed some helpers in kernel 6.13 (`scx_bpf_dispatch` became `scx_bpf_dsq_insert`, `scx_bpf_consume` became `scx_bpf_dsq_move_to_local`). `src/bpf/compat.bpf.h` uses weak ksym declarations + `bpf_ksym_exists()` to pick the right helper for the running kernel. This keeps the code working across kernel upgrades.

### 4.2 `src/loader/loader.c` (bridge)

A small C program (~330 lines) using a libbpf skeleton generated by `bpftool gen skeleton`:

1. Opens, loads and **attaches** the `sched_ext_ops` struct (this is the moment the kernel switches to our scheduler).
2. Polls the ring buffer and **aggregates events per PID** over a 100 ms window: total run time, total wait time, number of bursts, voluntary count, max wait.
3. Every window, sends the aggregated stats to Python over a Unix socket (`/tmp/neural_sched.sock`) as one JSON line per window.
4. Reads `pid weight` replies and writes them to `weight_map`.
5. Handles SIGINT cleanly (detaches; the kernel reverts to EEVDF) and prints the exit reason if the kernel ejected the scheduler.

**Why C instead of BCC:** BCC doesn't handle `sched_ext` struct_ops well and compiles at runtime. libbpf + skeleton is the standard way production `scx` schedulers are built. It also removes the BCC dependency from Python.

**Fallback mode:** if Python isn't connected, the loader keeps running with whatever weights are in the map (default 100), so the system always has a working scheduler.

### 4.3 `src/python/agent_daemon.py` (control plane)

- Connects to the loader's socket and reads one window of stats at a time.
- For each **active** task in the window (top N by run+wait time, N≈64, to bound compute), builds a state vector, asks the DQN for an action, computes the new weight, and sends it back.
- Computes rewards for the previous window's actions, stores transitions in replay memory, and trains every window.
- Has a `--policy {dqn,heuristic,static}` flag so the same daemon drives every benchmark configuration.
- Saves and loads model checkpoints (`--load`, `--save`), so a trained policy can be demoed without retraining.

### 4.4 `src/python/rl_model.py` (DQN)

Kept from the current version, with these additions: a **target network** (synced every 500 steps), **Huber loss**, gradient clipping, and checkpoint saving. One shared network is applied to every task (parameter sharing), so it learns a general "how should a task like this be weighted" policy rather than per-PID behavior.

---

## 5. RL Formulation

| Element | Definition |
| :--- | :--- |
| **Decision step** | One 100 ms window, one decision per active task |
| **State** (per task, normalized) | `log(1 + avg_wait_ms)`, `log(1 + max_wait_ms)`, `log(1 + avg_run_burst_ms)`, voluntary ratio (0–1), CPU share in window (0–1), `log(weight / 100)`, system runnable-task count / nr_cpus |
| **Actions** | 0 = weight × 0.8, 1 = keep, 2 = weight × 1.25 (clamped to `[10, 1000]`) |
| **Reward** (per task, next window) | `−latency_term − starvation_penalty + throughput_term` (below) |

**Reward details:**
- `latency_term = voluntary_ratio × log(1 + avg_wait_ms)`: penalizes wait time, scaled by how interactive the task is. Making a web server wait hurts; making a batch job wait slightly is fine.
- `starvation_penalty = 5` if the task's `max_wait_ms` exceeds 100 ms, else 0: a hard signal against neglecting anything.
- `throughput_term = 0.1 × system CPU utilization`: stops the agent from "winning" by leaving CPUs idle.

The coefficients are a starting point and will be tuned in Phase 4. The **heuristic baseline** (boost tasks with voluntary ratio > 0.7, demote ones < 0.3) is the bar the DQN has to beat. If it can't, that's an honest and still interesting result to discuss in interviews.

---

## 6. Build System (native, inside the VM)

The Docker targets stay for reference, but the default `make` becomes the native build:

```text
make            # everything below
make vmlinux    # bpftool btf dump file /sys/kernel/btf/vmlinux format c > build/vmlinux.h
make bpf        # clang -O2 -g -target bpf -D__TARGET_ARCH_arm64 -> build/scheduler.bpf.o
make skel       # bpftool gen skeleton build/scheduler.bpf.o > build/scheduler.skel.h
make loader     # cc src/loader/loader.c -lbpf -lelf -lz -> build/neural_sched
make run        # sudo build/neural_sched & python3 src/python/agent_daemon.py
make clean
```

**Packages needed in the VM** (most are already installed):
`clang llvm bpftool libbpf-devel elfutils-libelf-devel zlib-devel gcc make stress-ng httpd-tools`

---

## 7. Evaluation Plan

Four configurations, same workload (`test_workload.sh`: 4 CPU hogs plus the HTTP server), each run 5 times:

| Config | Scheduler | Weights |
| :--- | :--- | :--- |
| A. Baseline | Default Linux EEVDF (loader not running) | — |
| B. Static | Our sched_ext scheduler | All 100 (checks our scheduler alone doesn't make things worse) |
| C. Heuristic | Our sched_ext scheduler | Voluntary-ratio rule |
| D. RL | Our sched_ext scheduler | Trained DQN (loaded from checkpoint, ε = 0.01) |

**Metrics:**
- **Latency:** `ab -n 5000 -c 20 http://localhost:8080/` → p50, p95, p99.
- **Throughput:** `stress-ng --metrics-brief` bogo-ops/s (did we steal too much from batch work?).
- **Fairness:** max wait time per task from loader logs.

`bench/run_bench.sh` automates all four configs and writes `results/summary.csv`.

> [!NOTE]
> Results come from a VM, so absolute numbers include hypervisor noise. The **relative** difference between configs on the same VM is what matters, which is why each config runs 5 times and we report the median.

---

## 8. Phased Roadmap

| Phase | Work | Done when |
| :--- | :--- | :--- |
| **0. Sanity check** | Check `uname -r` and that `/sys/kernel/sched_ext` exists. If Fedora's `scx-scheds` package is available, run `sudo scx_simple` once. | sched_ext can attach in this VM |
| **1. Weighted scheduler** | Rewrite `scheduler.bpf.c` (vtime DSQ, weight map, task storage), vendor scx headers, native Makefile, minimal loader that only attaches. | Loader runs; `cat /sys/kernel/sched_ext/root/ops` shows `neural`; system stays responsive under `stress-ng` |
| **2. Telemetry** | Ring-buffer events, per-PID aggregation in the loader, `--dump` mode that prints a live table. | Live table shows real wait/run times; `stress-ng` shows ~0% voluntary, the web server ~100% |
| **3. Control loop** | Unix socket bridge, map writes, `heuristic` and `static` policies in Python. | Manually set a weight → measurable CPU share change; heuristic lowers web-server p99 vs. static |
| **4. RL** | Wire up the DQN (state, reward, target net, checkpoints), training run, tune reward. | Reward curve trends up; trained policy is at least as good as the heuristic |
| **5. Benchmark & docs** | `run_bench.sh`, results table, update README/theory.md. | `results/summary.csv` + a chart of A/B/C/D you can show in an interview |

**Workflow:** code is written on the Mac and pushed to GitHub, then pulled and tested in the VM (`git pull && make && make run`).

---

## 9. Risks & Mitigations

| Risk | Mitigation |
| :--- | :--- |
| Verifier rejects the BPF program | Keep helpers simple, bounded loops only, check `bpftool prog load` logs; build incrementally (Phase 1 is minimal) |
| Kernel helper renames between versions | Vendored `compat.bpf.h` |
| Python too slow for per-event decisions | Aggregated 100 ms windows, top-N tasks only |
| Bad policy hurts the system | Weight clamps, vtime fairness, watchdog, loader fallback to default weights |
| RL doesn't beat the heuristic | Report it honestly; that comparison is itself a strong interview discussion point |
| VM noise | 5 runs per config, report medians, compare relatively |

