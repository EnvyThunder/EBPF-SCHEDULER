#include <vmlinux.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "shared_defs.h"

char LICENSE[] SEC("license") = "GPL";

/* 
 * 1. THE RING BUFFER
 * This is where we push telemetry_event structs to be read by the Python RL Agent.
 */
struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);
    __uint(max_entries, 256 * 1024); // 256 KB buffer
} telemetry_ringbuf SEC(".maps");

/*
 * 2. THE WEIGHT HASH MAP
 * This is where we read the weight_update structs written by the Python RL Agent.
 * Key: PID (u32), Value: Weight (u32)
 */
struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, MAX_ENTRIES);
    __type(key, u32);
    __type(value, u32);
} weight_map SEC(".maps");

/*
 * 3. SCHED_EXT: enqueue
 * Called when a task wakes up or is newly created and needs CPU time.
 */
SEC("struct_ops/enqueue")
void BPF_PROG(enqueue, struct task_struct *p, u64 enq_flags)
{
    // For now, we simply dispatch the task to the default global queue.
    // In a full implementation, we'd calculate its initial queue placement based on weights.
    scx_bpf_dispatch(p, SCX_DSQ_GLOBAL, SCX_SLICE_DFL, enq_flags);
}

/*
 * 4. SCHED_EXT: dispatch
 * Called when a CPU is looking for a new task to run.
 */
SEC("struct_ops/dispatch")
void BPF_PROG(dispatch, s32 cpu, struct task_struct *prev)
{
    // Consume from the global queue.
    scx_bpf_consume(SCX_DSQ_GLOBAL);
}

/*
 * 5. TELEMETRY EXTRACTION
 * We hook into the kernel's context switch tracepoint to measure exactly 
 * when a task gets on and off the CPU.
 */
SEC("tracepoint/sched/sched_switch")
int handle_sched_switch(struct trace_event_raw_sched_switch *ctx)
{
    // Reserve space in the ring buffer
    struct telemetry_event *event;
    event = bpf_ringbuf_reserve(&telemetry_ringbuf, sizeof(*event), 0);
    if (!event) {
        return 0; // Ring buffer full, drop the event
    }

    // Populate the telemetry data for the process that is being switched OUT.
    event->pid = ctx->prev_pid;
    event->state = ctx->prev_state;
    // Note: To calculate true run_time and wait_time, we would need to track timestamps 
    // using bpf_ktime_get_ns() in another map, but this is the skeleton of the extraction.

    // Submit the event to userspace (PyTorch agent)
    bpf_ringbuf_submit(event, 0);

    return 0;
}
