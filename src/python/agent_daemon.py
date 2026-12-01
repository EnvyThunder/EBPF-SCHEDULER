"""
Neural CPU Scheduler - userspace control plane.

Connects to the C loader's Unix socket, receives one JSON line of per-task
stats per window (default 100 ms), decides a new weight for each active task,
and sends back "pid weight" lines. The loader writes them into the kernel's
weight_map, and the eBPF scheduler uses them for its vtime accounting.

This process does NOT need root and does NOT touch BPF directly.

Policies (same daemon for every benchmark configuration):
    static     observe only, never change weights (baseline B)
    heuristic  boost tasks that mostly sleep voluntarily, demote CPU hogs (C)
    dqn        Deep Q-Network policy (D); trains online unless --eval

Examples:
    python3 src/python/agent_daemon.py --policy dqn --save models/dqn.pt
    python3 src/python/agent_daemon.py --policy dqn --load models/dqn.pt --eval
    python3 src/python/agent_daemon.py --policy heuristic
"""
import argparse
import json
import math
import os
import signal
import socket
import sys
import time

DEFAULT_WEIGHT = 100
W_MIN, W_MAX = 10, 1000
ACTION_FACTORS = {0: 0.8, 1: 1.0, 2: 1.25}

# Kernel housekeeping threads: never adjust these.
SKIP_PREFIXES = ("kworker", "ksoftirqd", "migration", "rcu_", "cpuhp", "idle_inject",
                 "watchdog", "kthreadd", "irq/")

STARVATION_MS = 100.0  # max wait above this is penalized hard


# --------------------------------------------------------------------------- #
# Features & reward                                                           #
# --------------------------------------------------------------------------- #

def task_metrics(t, window_ms):
    bursts = max(t["bursts"], 1)
    return {
        "avg_wait_ms": t["wait_ns"] / bursts / 1e6,
        "max_wait_ms": t["max_wait_ns"] / 1e6,
        "avg_run_ms": t["run_ns"] / bursts / 1e6,
        "vol_ratio": t["voluntary"] / bursts,
        "cpu_share": min(t["run_ns"] / (window_ms * 1e6), 1.0),
        "weight": t["weight"],
    }


def state_vector(m, load):
    """Normalized 7-dim state (must match rl_model.STATE_DIM)."""
    return [
        math.log1p(m["avg_wait_ms"]),
        math.log1p(m["max_wait_ms"]),
        math.log1p(m["avg_run_ms"]),
        m["vol_ratio"],
        m["cpu_share"],
        math.log(max(m["weight"], 1) / DEFAULT_WEIGHT),
        min(load, 10.0) / 10.0,
    ]


def latency_cost(m):
    """Wait time matters in proportion to how interactive the task is."""
    return m["vol_ratio"] * math.log1p(m["avg_wait_ms"])


def reward_for(m, global_latency, cpu_util):
    r = -latency_cost(m)                 # local latency
    r -= 0.5 * global_latency            # cross-task effect of everyone's weights
    if m["max_wait_ms"] > STARVATION_MS:  # never neglect anything
        r -= 5.0
    r += 0.1 * cpu_util                  # don't win by idling CPUs
    return r


# --------------------------------------------------------------------------- #
# Policies                                                                    #
# --------------------------------------------------------------------------- #

def heuristic_action(m):
    if m["vol_ratio"] > 0.7:
        return 2
    if m["vol_ratio"] < 0.3:
        return 0
    return 1


def new_weight(current, action):
    return int(min(W_MAX, max(W_MIN, round(current * ACTION_FACTORS[action]))))


# --------------------------------------------------------------------------- #
# Daemon                                                                      #
# --------------------------------------------------------------------------- #

class AgentDaemon:
    def __init__(self, args):
        self.args = args
        self.agent = None
        if args.policy == "dqn":
            from rl_model import RLAgent  # torch only needed for dqn

            self.agent = RLAgent()
            if args.load:
                self.agent.load(args.load)
                print(f"[agent] loaded checkpoint {args.load}")
            if args.eval:
                self.agent.epsilon = 0.0

        self.my_tgid = os.getpid()
        self.pending = {}  # pid -> (state, action) from the previous window
        self.windows = 0
        self.reward_sum = 0.0
        self.reward_n = 0
        self.stop = False

    # ------------------------------------------------------------- plumbing
    def connect(self):
        while not self.stop:
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.connect(self.args.socket)
                print(f"[agent] connected to loader at {self.args.socket} "
                      f"(policy={self.args.policy})")
                return s
            except OSError:
                print("[agent] waiting for loader (sudo ./build/neural_sched)...")
                time.sleep(1)
        return None

    def skip(self, t):
        return t["tgid"] == self.my_tgid or t["comm"].startswith(SKIP_PREFIXES)

    # ------------------------------------------------------------ main step
    def handle_window(self, msg):
        window_ms = msg["window_ms"]
        nr_cpus = max(msg["nr_cpus"], 1)
        cpu_util = msg["cpu_util"]
        tasks = [t for t in msg["tasks"] if not self.skip(t)]
        load = len(tasks) / nr_cpus

        metrics = {t["pid"]: task_metrics(t, window_ms) for t in tasks}
        interactive = [latency_cost(m) for m in metrics.values() if m["vol_ratio"] > 0.5]
        global_latency = sum(interactive) / len(interactive) if interactive else 0.0

        states = {pid: state_vector(m, load) for pid, m in metrics.items()}

        # 1) Reward last window's actions, using what happened in this window.
        for pid, (prev_state, action) in self.pending.items():
            if pid not in metrics:
                continue  # task exited or went idle
            r = reward_for(metrics[pid], global_latency, cpu_util)
            self.reward_sum += r
            self.reward_n += 1
            if self.agent and not self.args.eval:
                self.agent.remember(prev_state, action, r, states[pid])
        self.pending = {}

        # 2) Decide new actions.
        pids = list(states.keys())
        if self.args.policy == "dqn":
            actions = self.agent.act_batch([states[p] for p in pids],
                                           greedy=self.args.eval)
        elif self.args.policy == "heuristic":
            actions = [heuristic_action(metrics[p]) for p in pids]
        else:  # static
            actions = [1] * len(pids)

        updates = []
        for pid, action in zip(pids, actions):
            self.pending[pid] = (states[pid], action)
            cur = metrics[pid]["weight"]
            w = new_weight(cur, action)
            if w != cur:
                updates.append(f"{pid} {w}\n")

        # 3) Learn.
        if self.agent and not self.args.eval:
            for _ in range(self.args.train_steps):
                self.agent.train_step()

        self.windows += 1
        return "".join(updates), metrics

    def log(self, metrics):
        avg_r = self.reward_sum / self.reward_n if self.reward_n else 0.0
        self.reward_sum, self.reward_n = 0.0, 0
        extra = ""
        if self.agent:
            loss = self.agent.last_loss
            extra = (f" eps={self.agent.epsilon:.3f} loss="
                     f"{loss:.4f}" if loss is not None else
                     f" eps={self.agent.epsilon:.3f} loss=-")
        top = sorted(metrics.items(), key=lambda kv: kv[1]["cpu_share"] + kv[1]["vol_ratio"],
                     reverse=True)[:5]
        summary = ", ".join(
            f"{pid}:w{m['weight']}/vol{m['vol_ratio']:.0%}/wait{m['avg_wait_ms']:.1f}ms"
            for pid, m in top)
        print(f"[agent] win={self.windows} avg_reward={avg_r:+.3f}{extra} | {summary}",
              flush=True)

    def run(self):
        sock = self.connect()
        if sock is None:
            return
        f = sock.makefile("r", encoding="utf-8")
        try:
            for line in f:
                if self.stop:
                    break
                try:
                    msg = json.loads(line)
                except json.JSONDecodeError:
                    continue
                updates, metrics = self.handle_window(msg)
                if updates:
                    sock.sendall(updates.encode())
                if self.windows % self.args.log_every == 0:
                    self.log(metrics)
                if (self.agent and self.args.save and not self.args.eval
                        and self.windows % 1000 == 0):
                    self.agent.save(self.args.save)
        except (ConnectionResetError, BrokenPipeError):
            print("[agent] loader closed the connection")
        finally:
            if self.agent and self.args.save and not self.args.eval:
                self.agent.save(self.args.save)
                print(f"[agent] saved checkpoint to {self.args.save}")
            sock.close()


def main():
    p = argparse.ArgumentParser(description="Neural CPU Scheduler agent")
    p.add_argument("--socket", default="/tmp/neural_sched.sock")
    p.add_argument("--policy", choices=["static", "heuristic", "dqn"], default="dqn")
    p.add_argument("--load", help="load DQN checkpoint")
    p.add_argument("--save", help="save DQN checkpoint here (every 1000 windows + on exit)")
    p.add_argument("--eval", action="store_true", help="greedy policy, no training")
    p.add_argument("--train-steps", type=int, default=1, help="gradient steps per window")
    p.add_argument("--log-every", type=int, default=10, help="log every N windows")
    args = p.parse_args()

    daemon = AgentDaemon(args)

    def on_signal(*_):
        daemon.stop = True
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, on_signal)
    try:
        daemon.run()
    except KeyboardInterrupt:
        print("\n[agent] stopping")


if __name__ == "__main__":
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    main()
