#ifndef __SHARED_DEFS_H
#define __SHARED_DEFS_H

/* 
 * This file defines the memory structures that are shared between
 * the eBPF kernel program (Data Plane) and the Python RL Agent (Control Plane).
 */

#define MAX_ENTRIES 10240

/* 
 * 1. TELEMETRY EVENT (Kernel -> Userspace)
 * This struct is passed via an eBPF Ring Buffer.
 * The kernel populates this when a task is descheduled or enqueued,
 * giving the RL agent state information to learn from.
 */
struct telemetry_event {
    unsigned int pid;         // Process ID
    unsigned int tgid;        // Thread Group ID
    unsigned long run_time;   // How long the task actually ran on the CPU (ns)
    unsigned long wait_time;  // How long the task waited in the runqueue (ns)
    unsigned int state;       // State of the task (e.g., RUNNING, SLEEPING)
};

/*
 * 2. WEIGHT UPDATE (Userspace -> Kernel)
 * The RL agent calculates a new priority weight for a task and 
 * writes it to a BPF_MAP_TYPE_HASH map.
 * The kernel reads this map to decide how much time-slice to give the task.
 */
struct weight_update {
    unsigned int pid;         // The Process ID we are updating
    unsigned int weight;      // The new weight calculated by PyTorch
};

#endif /* __SHARED_DEFS_H */
