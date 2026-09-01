# Agent Handoff Context: Neural CPU Scheduler (sched_ext)

**To the Antigravity Agent reading this:** 
The user is migrating to a new IDE session. Read this document carefully to understand the context of the project we are building. Treat this as the absolute source of truth for the current state and goals.

## Project Overview
We are building a custom Linux CPU scheduler using `sched_ext` (eBPF) to replace default heuristics with a PyTorch Reinforcement Learning agent.
- **Kernel Space (eBPF/C):** Collects telemetry (runqueue metrics, context switches) and reads priority weights from maps.
- **Userspace Real-time (Python/PyTorch):** An RL agent that reads the eBPF ring buffer and computes optimal time-slice weights dynamically.
- **Userspace Offline (LangGraph):** An offline agentic workflow to analyze system logs, crashes, and suggest hyperparameter tuning.

## Constraints & Environment
1. **Host OS:** macOS. (eBPF and `sched_ext` are Linux-only).
2. **Development Strategy:** We must use a local Linux VM (Docker/Lima) on macOS to compile the C code using clang/llvm against Linux headers.
3. **Deployment Target:** Eventually an old HP laptop dual-booted with a bleeding-edge Linux distro (kernel 6.11+) to test heavy loads (eBPF verifier limitations apply).
4. **Timeline:** The user has an Online Assessment (OA)/Interview in 7 days. The immediate goal is to get a *basic* version up and running (eBPF probes passing data via ring buffers to a simple Python userspace daemon) so they can talk about the architecture in the interview.

## Current Status
- We have conceptualized the architecture.
- We have appended this project to the user's resume to highlight hardcore low-level systems programming.
- **Next Step:** Begin the actual coding phase. Start by setting up the Docker environment for cross-compiling the eBPF C code on macOS, or writing the skeleton `scheduler.bpf.c` and Python daemon.

## Instructions for Agent
Do not ask the user to explain the project again. Acknowledge that you have read this handoff file, and immediately propose the first technical step (likely generating the Dockerfile to setup the Linux compilation environment for eBPF on Mac).
