# Neural CPU Scheduler (sched_ext + RL)

A custom Linux CPU scheduler built using eBPF, `sched_ext`, and PyTorch. This scheduler bypasses the default Linux Completely Fair Scheduler (CFS) and uses a Reinforcement Learning (DQN) agent running in userspace to dynamically adjust process priorities (weights) based on real-time telemetry.

## Architecture

- **Data Plane (Kernel Space):** eBPF programs hooking into `sched_ext` to dispatch tasks and stream telemetry (wait times, context switches) via an eBPF Ring Buffer.
- **Control Plane (User Space):** A PyTorch DQN agent that consumes telemetry, calculates optimal time-slice weights, and pushes them down to an eBPF Hash Map to steer the kernel scheduler.

---

## Deployment Guide (Linux Only)

> [!WARNING]  
> **CRITICAL KERNEL REQUIREMENT**  
> `sched_ext` is a brand new feature in the Linux kernel. You **must** be running a Linux distribution with **Kernel 6.11 or higher**. Furthermore, the kernel must have been compiled with `CONFIG_SCHED_CLASS_EXT=y`. 

### 1. Transfer the Code
Copy this entire directory to your target Linux machine. You cannot run or test this on Windows or macOS.

### 2. Install Prerequisites
On your target Linux machine, ensure you have the necessary eBPF compilation tools and Python environment:

```bash
sudo apt-get update
sudo apt-get install -y clang llvm libelf-dev libbpf-dev linux-tools-common linux-headers-$(uname -r) python3-pip
```

### 3. Setup Python Environment
Install the required userspace dependencies for the RL agent and the eBPF loader:

```bash
# bcc is required to load the eBPF bytecode into the kernel
sudo apt-get install -y bpfcc-tools python3-bpfcc
pip3 install torch numpy psutil
```

### 4. Compile the Kernel eBPF Code
Currently, the Makefile uses Docker, but if you are running natively on the Linux target, you can compile the C code using clang:

```bash
# Navigate to the BPF source directory
cd src/bpf

# Compile to eBPF bytecode (.o object file)
clang -g -O2 -target bpf -D__TARGET_ARCH_x86 -I/usr/include/$(uname -m)-linux-gnu -c scheduler.bpf.c -o scheduler.bpf.o
```

### 5. Run the Userspace Daemon
You must run the daemon as `root` because injecting code into the kernel via eBPF requires maximum privileges.

```bash
cd ../python
sudo python3 agent_daemon.py
```
*If successful, the daemon will load the eBPF program, attach to `sched_ext`, and take over CPU scheduling for the system.*

---

## Testing & Verification

To prove that the PyTorch scheduler is working, we run a synthetic chaotic workload. Keep the `agent_daemon.py` running in one terminal, and open a second terminal:

1. **Run the Workload Generator:**
   ```bash
   chmod +x test_workload.sh
   ./test_workload.sh
   ```
   *This spawns 4 CPU-heavy background tasks (`stress-ng`) and a simple Python web server.*

2. **Measure Latency:**
   In a third terminal, use a benchmarking tool to hit the web server while the CPU hogs are running:
   ```bash
   wrk -t4 -c100 -d30s http://localhost:8080/payload.txt
   ```

3. **Compare Results:**
   Run the test workload script *without* the `agent_daemon.py` running (using the default CFS scheduler) and measure the p99 latency. Then run it *with* the `agent_daemon.py` running. You should observe the DQN agent learning to boost the web server's priority weight, resulting in significantly lower p99 response times.
