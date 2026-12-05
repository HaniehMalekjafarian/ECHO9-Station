#ifndef HARNESS_CPU_H
#define HARNESS_CPU_H

/* AgentOS P3 — instructor N-CPU harness driver API (INSTRUCTOR-OWNED). */

#include <stddef.h>
#include "agentos_sched.h"

#define HCPU_MAX_LOCKS 16

/*
 * One task of a workload. script is a space-separated token list run by the
 * task's P2 thread, one CPU tick per grant:
 *   C<n>   compute for n ticks        S<n>   sleep n ticks
 *   L<id>  lock P2 mutex id (0..15)   U<id>  unlock P2 mutex id
 *   n<v>   change own nice to v       X      exit (implicit at end)
 *   A<n>   LLM inference on the AI core for n ticks: the task leaves its CPU
 *          (WAITING, wait_reason = WAIT_AI) and comes back READY afterwards
 * Rules: C>=1, S>=0, A>=1, nice -20..19; a task unlocks every lock it took, in any
 * order, before it ends. Exiting takes one extra grant after the last C tick.
 * Bad scripts or an affinity with no CPU in 0..ncpus-1 are rejected up front.
 */
typedef struct {
    uint32_t     pid;
    sched_attr_t attr;
    uint32_t     affinity;   /* 0 means "all CPUs" */
    uint64_t     arrival;    /* tick */
    const char  *script;
} hcpu_task_spec_t;

/* Run a workload to completion on ncpus logical CPUs (1..SCHED_MAX_CPUS).
 * Returns AGENTOS_OK, AGENTOS_ERR_INVALID_ARG on a contract violation or bad
 * input (see hcpu_last_violation), or AGENTOS_ERR_TIMEDOUT after max_ticks. */
int         hcpu_run(int ncpus, fair_algo_t algo, const hcpu_task_spec_t *specs,
                     size_t n, uint64_t max_ticks);

/* Hash of every (tick, cpu, pid) dispatch of the last run. Same workload => same hash. */
uint64_t    hcpu_trace_hash(void);

/* Human-readable reason the last run was rejected, or NULL. */
const char *hcpu_last_violation(void);

#endif /* HARNESS_CPU_H */
