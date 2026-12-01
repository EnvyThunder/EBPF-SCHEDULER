// SPDX-License-Identifier: GPL-2.0
/*
 * Neural CPU Scheduler - eBPF data plane (sched_ext).
 *
 * A weighted virtual-time (vtime) scheduler:
 *   - All runnable tasks sit in one shared DSQ ordered by vtime (min first).
 *   - When a task stops running it is charged:  vtime += run_ns * 100 / weight
 *     so high-weight tasks age slowly (more CPU, picked sooner) and low-weight
 *     tasks age fast (less CPU) but are never starved.
 *   - Weights come from weight_map (pid -> weight), written by userspace (the
 *     RL agent via the loader). Tasks without an entry use their nice weight.
 *   - Every CPU burst produces a telemetry_event in the ring buffer.
 *
 * Requires Linux >= 6.12 with CONFIG_SCHED_CLASS_EXT=y.
 */
#define BPF_NO_KFUNC_PROTOTYPES /* we declare kfuncs ourselves in compat.bpf.h */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "compat.bpf.h"
#include "shared_defs.h"

char LICENSE[] SEC("license") = "GPL";

#define BPF_STRUCT_OPS(name, args...) \
	SEC("struct_ops/" #name) BPF_PROG(name, ##args)
#define BPF_STRUCT_OPS_SLEEPABLE(name, args...) \
	SEC("struct_ops.s/" #name) BPF_PROG(name, ##args)

#define NEURAL_DSQ 0          /* id of our shared vtime-ordered queue */
#define SLICE_NS   5000000ULL /* 5 ms: short slices make latency effects visible */

static __always_inline bool time_before(u64 a, u64 b)
{
	return (s64)(a - b) < 0;
}

/* ------------------------------------------------------------------------ */
/* Globals (visible to the loader through the skeleton's .bss)               */
/* ------------------------------------------------------------------------ */

u64 vtime_now;          /* max vtime of any task that started running */
u64 nr_events_dropped;  /* ring buffer full */
s32 exit_kind;          /* set by ops.exit; non-zero = scheduler was unloaded */
char exit_reason[128];
char exit_msg[256];

/* ------------------------------------------------------------------------ */
/* Maps                                                                      */
/* ------------------------------------------------------------------------ */

/* Kernel -> userspace telemetry. */
struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 1 << 20); /* 1 MiB */
} telemetry_ringbuf SEC(".maps");

/*
 * Userspace -> kernel weights. LRU so entries of exited PIDs get evicted
 * automatically instead of filling the map.
 */
struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, MAX_WEIGHT_ENTRIES);
	__type(key, u32);   /* pid */
	__type(value, u32); /* weight */
} weight_map SEC(".maps");

/* Per-task timestamps; freed automatically when the task exits. */
struct task_ctx {
	u64 runnable_at; /* when it last became runnable (start of waiting) */
	u64 running_at;  /* when it last got on a CPU */
	u64 last_wait;   /* wait measured at the last ops.running */
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_ctx);
} task_ctx_stor SEC(".maps");

static __always_inline struct task_ctx *get_tctx(struct task_struct *p)
{
	return bpf_task_storage_get(&task_ctx_stor, p, 0,
				    BPF_LOCAL_STORAGE_GET_F_CREATE);
}

/* Weight for a task: map override if present, else its nice weight. Clamped. */
static __always_inline u32 task_weight(struct task_struct *p)
{
	u32 pid = p->pid;
	u32 *w = bpf_map_lookup_elem(&weight_map, &pid);
	u32 weight = w ? *w : p->scx.weight;

	if (weight < WEIGHT_MIN)
		weight = WEIGHT_MIN;
	if (weight > WEIGHT_MAX)
		weight = WEIGHT_MAX;
	return weight;
}

/* ------------------------------------------------------------------------ */
/* sched_ext callbacks                                                       */
/* ------------------------------------------------------------------------ */

/*
 * Pick a CPU for a waking task. If the default picker finds an idle CPU,
 * skip the queue entirely and put the task straight on that CPU.
 */
s32 BPF_STRUCT_OPS(neural_select_cpu, struct task_struct *p, s32 prev_cpu,
		   u64 wake_flags)
{
	bool is_idle = false;
	s32 cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);

	if (is_idle)
		neural_dsq_insert(p, SCX_DSQ_LOCAL, SLICE_NS, 0);
	return cpu;
}

/* Task enters the queue: insert into the vtime-ordered DSQ. */
void BPF_STRUCT_OPS(neural_enqueue, struct task_struct *p, u64 enq_flags)
{
	u64 vtime = p->scx.dsq_vtime;

	/*
	 * A task that slept for a long time would come back with a tiny vtime
	 * and hog the CPU to "catch up". Allow at most one slice of credit.
	 */
	if (time_before(vtime, vtime_now - SLICE_NS))
		vtime = vtime_now - SLICE_NS;

	neural_dsq_insert_vtime(p, NEURAL_DSQ, SLICE_NS, vtime, enq_flags);
}

/* A CPU needs work: take the lowest-vtime task from the shared queue. */
void BPF_STRUCT_OPS(neural_dispatch, s32 cpu, struct task_struct *prev)
{
	neural_move_to_local(NEURAL_DSQ);
}

/* Task woke up / became runnable: start the wait clock. */
void BPF_STRUCT_OPS(neural_runnable, struct task_struct *p, u64 enq_flags)
{
	struct task_ctx *tctx = get_tctx(p);

	if (tctx)
		tctx->runnable_at = bpf_ktime_get_ns();
}

/* Task got a CPU: stop the wait clock, start the run clock. */
void BPF_STRUCT_OPS(neural_running, struct task_struct *p)
{
	struct task_ctx *tctx = get_tctx(p);
	u64 now = bpf_ktime_get_ns();

	if (time_before(vtime_now, p->scx.dsq_vtime))
		vtime_now = p->scx.dsq_vtime;

	if (!tctx)
		return;
	tctx->last_wait = tctx->runnable_at ? now - tctx->runnable_at : 0;
	tctx->runnable_at = 0;
	tctx->running_at = now;
}

/*
 * Task leaves the CPU. `runnable` is true if it was preempted (still wants
 * CPU) and false if it blocked/slept on its own (voluntary).
 * Charge vtime and emit telemetry.
 */
void BPF_STRUCT_OPS(neural_stopping, struct task_struct *p, bool runnable)
{
	struct task_ctx *tctx = get_tctx(p);
	struct telemetry_event *ev;
	u64 now = bpf_ktime_get_ns();
	u64 run_ns;
	u32 weight;

	if (!tctx || !tctx->running_at)
		return;

	run_ns = now - tctx->running_at;
	tctx->running_at = 0;
	if (runnable)
		tctx->runnable_at = now; /* preempted: it is waiting again */

	weight = task_weight(p);
	p->scx.dsq_vtime += run_ns * WEIGHT_DEFAULT / weight;

	ev = bpf_ringbuf_reserve(&telemetry_ringbuf, sizeof(*ev), 0);
	if (!ev) {
		__sync_fetch_and_add(&nr_events_dropped, 1);
		return;
	}
	ev->run_ns = run_ns;
	ev->wait_ns = tctx->last_wait;
	ev->pid = p->pid;
	ev->tgid = p->tgid;
	ev->weight = weight;
	ev->voluntary = runnable ? 0 : 1;
	bpf_probe_read_kernel_str(ev->comm, sizeof(ev->comm), p->comm);
	bpf_ringbuf_submit(ev, 0);
}

/* Task is (re)joining sched_ext: start it at the current global vtime. */
void BPF_STRUCT_OPS(neural_enable, struct task_struct *p)
{
	p->scx.dsq_vtime = vtime_now;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(neural_init)
{
	return scx_bpf_create_dsq(NEURAL_DSQ, -1);
}

/* Scheduler is being unloaded (by us, by an error, or by the watchdog). */
void BPF_STRUCT_OPS(neural_exit, struct scx_exit_info *ei)
{
	bpf_probe_read_kernel_str(exit_reason, sizeof(exit_reason), ei->reason);
	bpf_probe_read_kernel_str(exit_msg, sizeof(exit_msg), ei->msg);
	exit_kind = ei->kind;
}

SEC(".struct_ops.link")
struct sched_ext_ops neural_ops = {
	.select_cpu = (void *)neural_select_cpu,
	.enqueue    = (void *)neural_enqueue,
	.dispatch   = (void *)neural_dispatch,
	.runnable   = (void *)neural_runnable,
	.running    = (void *)neural_running,
	.stopping   = (void *)neural_stopping,
	.enable     = (void *)neural_enable,
	.init       = (void *)neural_init,
	.exit       = (void *)neural_exit,
	.timeout_ms = 5000, /* watchdog: revert to EEVDF if a task stalls 5 s */
	.name       = "neural",
};
