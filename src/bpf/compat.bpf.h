#ifndef __NEURAL_COMPAT_BPF_H
#define __NEURAL_COMPAT_BPF_H

/*
 * Minimal sched_ext compatibility layer.
 *
 * sched_ext kfuncs were renamed in 6.13 and some changed return type later:
 *   scx_bpf_dispatch        -> scx_bpf_dsq_insert
 *   scx_bpf_dispatch_vtime  -> scx_bpf_dsq_insert_vtime
 *   scx_bpf_consume         -> scx_bpf_dsq_move_to_local
 *
 * Every variant is declared __weak, so a symbol missing from the running
 * kernel resolves to NULL instead of failing the load. bpf_ksym_exists()
 * then picks the one that exists, and the verifier drops the dead branches.
 * The "___vN" suffixes are libbpf "flavors": libbpf strips them and binds the
 * declaration whose prototype matches the kernel's BTF. This is the same
 * technique as upstream sched-ext/scx compat.bpf.h, cut down to what we use.
 */

#include <bpf/bpf_helpers.h>

/* --- kfuncs stable since 6.12 --- */
s32 scx_bpf_create_dsq(u64 dsq_id, s32 node) __ksym;
s32 scx_bpf_select_cpu_dfl(struct task_struct *p, s32 prev_cpu, u64 wake_flags,
			   bool *is_idle) __ksym;

/* --- insert (dispatch) into a DSQ --- */
void scx_bpf_dsq_insert___v1(struct task_struct *p, u64 dsq_id, u64 slice,
			     u64 enq_flags) __ksym __weak;
bool scx_bpf_dsq_insert___v2(struct task_struct *p, u64 dsq_id, u64 slice,
			     u64 enq_flags) __ksym __weak;
void scx_bpf_dispatch(struct task_struct *p, u64 dsq_id, u64 slice,
		      u64 enq_flags) __ksym __weak;

static __always_inline void neural_dsq_insert(struct task_struct *p, u64 dsq_id,
					      u64 slice, u64 enq_flags)
{
	if (bpf_ksym_exists(scx_bpf_dsq_insert___v2))
		scx_bpf_dsq_insert___v2(p, dsq_id, slice, enq_flags);
	else if (bpf_ksym_exists(scx_bpf_dsq_insert___v1))
		scx_bpf_dsq_insert___v1(p, dsq_id, slice, enq_flags);
	else
		scx_bpf_dispatch(p, dsq_id, slice, enq_flags);
}

/* --- insert into a vtime-ordered DSQ (the priority queue) --- */
void scx_bpf_dsq_insert_vtime___v1(struct task_struct *p, u64 dsq_id, u64 slice,
				   u64 vtime, u64 enq_flags) __ksym __weak;
bool scx_bpf_dsq_insert_vtime___v2(struct task_struct *p, u64 dsq_id, u64 slice,
				   u64 vtime, u64 enq_flags) __ksym __weak;
void scx_bpf_dispatch_vtime(struct task_struct *p, u64 dsq_id, u64 slice,
			    u64 vtime, u64 enq_flags) __ksym __weak;

static __always_inline void neural_dsq_insert_vtime(struct task_struct *p,
						    u64 dsq_id, u64 slice,
						    u64 vtime, u64 enq_flags)
{
	if (bpf_ksym_exists(scx_bpf_dsq_insert_vtime___v2))
		scx_bpf_dsq_insert_vtime___v2(p, dsq_id, slice, vtime, enq_flags);
	else if (bpf_ksym_exists(scx_bpf_dsq_insert_vtime___v1))
		scx_bpf_dsq_insert_vtime___v1(p, dsq_id, slice, vtime, enq_flags);
	else
		scx_bpf_dispatch_vtime(p, dsq_id, slice, vtime, enq_flags);
}

/* --- move the head of a DSQ to this CPU's local queue --- */
bool scx_bpf_dsq_move_to_local(u64 dsq_id) __ksym __weak;
bool scx_bpf_consume(u64 dsq_id) __ksym __weak;

static __always_inline bool neural_move_to_local(u64 dsq_id)
{
	if (bpf_ksym_exists(scx_bpf_dsq_move_to_local))
		return scx_bpf_dsq_move_to_local(dsq_id);
	return scx_bpf_consume(dsq_id);
}

#endif /* __NEURAL_COMPAT_BPF_H */

