#ifndef __SHARED_DEFS_H
#define __SHARED_DEFS_H

/*
 * Memory layouts shared between the eBPF scheduler (kernel) and the C loader
 * (userspace). Python never sees these structs directly: the loader
 * aggregates events and talks to Python over a Unix socket as JSON.
 *
 * Use only fixed-width __uXX types so both sides agree on the layout.
 * The BPF side gets them from vmlinux.h, the loader from <linux/types.h>.
 */

#define MAX_WEIGHT_ENTRIES 10240

#define WEIGHT_DEFAULT 100
#define WEIGHT_MIN     10
#define WEIGHT_MAX     1000

#define TASK_COMM_LEN_ 16

/*
 * Kernel -> userspace, pushed through the ring buffer from ops.stopping,
 * i.e. once per CPU burst of a task.
 */
struct telemetry_event {
	__u64 run_ns;    /* time on CPU in this burst */
	__u64 wait_ns;   /* time runnable-but-waiting before this burst */
	__u32 pid;       /* thread id (kernel "pid") */
	__u32 tgid;      /* process id */
	__u32 weight;    /* weight that was in effect */
	__u8  voluntary; /* 1 = blocked/slept, 0 = preempted (still runnable) */
	__u8  _pad[3];
	char  comm[TASK_COMM_LEN_];
};

#endif /* __SHARED_DEFS_H */
