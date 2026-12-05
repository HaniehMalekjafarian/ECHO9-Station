#ifndef AGENTOS_SCHED_H
#define AGENTOS_SCHED_H

/*
=========================================================================
* AgentOS P3 — Multicore Scheduler Contract (INSTRUCTOR-OWNED, DO NOT MODIFY)
*
* The harness owns the logical clock and the CPUs. It calls the sched_*
* hooks below; students implement them (src/sched_*.c). Every task is a
* real P2 thread. Only what is declared here is frozen; everything behind
* these hooks (runqueues, trees, balancing, tuning) is the student's design.
=========================================================================
*/

#include <stdint.h>
#include <stdbool.h>
#include "agentos_sync.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SCHED_MAX_CPUS   20
#define SCHED_PRIV_BYTES 256

/* Fair-class algorithm, chosen once at sched_init. */
typedef enum { FAIR_CFS, FAIR_EEVDF, FAIR_MLFQ } fair_algo_t;

/* Linux-style policies. Class order (high -> low):
 * DEADLINE > FIFO/RR (realtime) > NORMAL/BATCH (fair) > IDLE. */
typedef enum {
    SCHED_DEADLINE_P,
    SCHED_FIFO_P,
    SCHED_RR_P,
    SCHED_NORMAL_P,
    SCHED_BATCH_P,
    SCHED_IDLE_P
} sched_policy_t;

typedef enum { BAL_IDLE, BAL_PERIODIC, BAL_NEWTASK } balance_reason_t;

enum { ENQ_WAKEUP = 1, ENQ_NEW = 2 };
enum { DEQ_SLEEP = 1, DEQ_EXIT = 2 };

/* Why a task is not runnable (valid while t->runnable is false). */
typedef enum { WAIT_NONE, WAIT_SLEEP, WAIT_LOCK, WAIT_AI } wait_reason_t;

typedef struct {
    sched_policy_t policy;
    int      nice;          /* -20..19, fair class only */
    int      rt_prio;       /* 1..99, FIFO/RR only */
    uint64_t dl_runtime;    /* ticks, DEADLINE only: runtime <= deadline <= period */
    uint64_t dl_deadline;
    uint64_t dl_period;
} sched_attr_t;

typedef struct task {
    /* ---- harness-owned: students may read, never write ---- */
    uint32_t pid;
    sched_attr_t attr;              /* current attributes (sched_setattr updates them) */
    uint32_t affinity;              /* bit i set => may run on CPU i */
    int      cpu;                   /* runqueue CPU; changed only via hcpu_migrate() */
    bool     runnable;              /* false while sleeping, blocked on a lock, waiting on the AI core, or exited */
    wait_reason_t wait_reason;      /* last reason it stopped being runnable (WAIT_AI = LLM inference) */
    uint64_t arrival_tick;
    agentos_thread_node_t *thread;  /* the underlying P2 thread */

    /* ---- student-owned scratch space (vruntime, deadline, rb-node, ...) ---- */
    _Alignas(16) unsigned char sched_priv[SCHED_PRIV_BYTES];
} task_t;

/* Class rank used by the harness invariant check: lower = higher class. */
static inline int sched_class_rank(sched_policy_t p) {
    switch (p) {
    case SCHED_DEADLINE_P: return 0;
    case SCHED_FIFO_P:
    case SCHED_RR_P:       return 1;
    case SCHED_NORMAL_P:
    case SCHED_BATCH_P:    return 2;
    default:               return 3;
    }
}

/*
-------------------------------------------------------------------------
* Student hooks — called by the harness only, always from one thread,
* never concurrently. Never call them yourself.
-------------------------------------------------------------------------
*/

/* Called once. ncpus is 1..SCHED_MAX_CPUS; return AGENTOS_ERR_INVALID_ARG otherwise. */
int     sched_init(int ncpus, fair_algo_t algo);

/* A task was created (attr/affinity filled). Initialise sched_priv. Not yet queued. */
void    sched_task_new(task_t *t);

/* Choose the CPU a new or waking task is queued on. Must be a CPU in t->affinity.
 * prev_cpu is -1 for a new task. The harness then calls hcpu_migrate + sched_enqueue. */
int     sched_select_cpu(task_t *t, int prev_cpu);

/* Put t on cpu's runqueue (flags: ENQ_NEW or ENQ_WAKEUP). t->cpu == cpu. */
void    sched_enqueue(int cpu, task_t *t, int flags);

/* Remove t from cpu's runqueue (flags: DEQ_SLEEP or DEQ_EXIT). t->runnable is false. */
void    sched_dequeue(int cpu, task_t *t, int flags);

/* One logical tick elapsed on cpu while curr ran (curr is never NULL here). */
void    sched_tick(int cpu, task_t *curr);

/* Load balancing opportunity for cpu. Move tasks only with hcpu_migrate(). */
void    sched_balance(int cpu, balance_reason_t why);

/* Who runs on cpu for the next tick. Must be runnable, have t->cpu == cpu,
 * and not be picked on another CPU this tick. Among runnable tasks queued on
 * cpu it must be the most urgent: class first (deadline > realtime > fair >
 * idle), then higher RT priority. A PI-boosted task counts as realtime at its
 * boosted P2 priority. A DEADLINE task may be skipped (CBS throttling).
 * Order inside the fair class is yours. NULL means idle. */
task_t *sched_pick_next(int cpu);

/* Policy/nice/priority change at runtime. The harness updates t->attr after this returns. */
void    sched_setattr(task_t *t, const sched_attr_t *a);

/* P2 bridge: t holds a lock that donor is blocked on (rt-mutex style boost). */
void    sched_pi_boost(task_t *t, const task_t *donor);

/* P2 bridge: t released the lock(s); drop any boost it no longer deserves. */
void    sched_pi_unboost(task_t *t);

/*
-------------------------------------------------------------------------
* Harness services students may call (from inside their hooks).
-------------------------------------------------------------------------
*/

/* Move t to dst_cpu's runqueue ownership (updates t->cpu, counts a migration).
 * dst_cpu must be in t->affinity. Your own queues are yours to update. */
void    hcpu_migrate(task_t *t, int dst_cpu);

/* Current logical tick. */
uint64_t hcpu_now(void);

#ifdef __cplusplus
}
#endif

#endif /* AGENTOS_SCHED_H */
