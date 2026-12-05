/*
 * AgentOS P3 — YOUR scheduler (STUDENT-OWNED).
 *
 * Implement every hook declared in include/agentos_sched.h. Split the work
 * into as many src/sched_*.c files as you like; the Makefile builds them all.
 * This starter compiles but never runs anything, so `make test-m3` fails
 * its smoke checks until you replace it.
 */
#include "agentos_sched.h"

int sched_init(int ncpus, fair_algo_t algo) {
    (void)algo;
    if (ncpus < 1 || ncpus > SCHED_MAX_CPUS) return AGENTOS_ERR_INVALID_ARG;
    /* TODO: per-CPU runqueues, fair-class algorithm selection (CFS/EEVDF/MLFQ). */
    return AGENTOS_OK;
}

void sched_task_new(task_t *t) { (void)t; /* TODO */ }

int sched_select_cpu(task_t *t, int prev_cpu) {
    (void)prev_cpu;
    for (int c = 0; c < SCHED_MAX_CPUS; ++c)
        if ((t->affinity >> c) & 1u) return c;   /* TODO: real placement */
    return 0;
}

void sched_enqueue(int cpu, task_t *t, int flags) { (void)cpu; (void)t; (void)flags; /* TODO */ }
void sched_dequeue(int cpu, task_t *t, int flags) { (void)cpu; (void)t; (void)flags; /* TODO */ }
void sched_tick(int cpu, task_t *curr) { (void)cpu; (void)curr; /* TODO */ }
void sched_balance(int cpu, balance_reason_t why) { (void)cpu; (void)why; /* TODO: load balancer */ }
task_t *sched_pick_next(int cpu) { (void)cpu; return NULL; /* TODO */ }
void sched_setattr(task_t *t, const sched_attr_t *a) { (void)t; (void)a; /* TODO */ }
void sched_pi_boost(task_t *t, const task_t *donor) { (void)t; (void)donor; /* TODO */ }
void sched_pi_unboost(task_t *t) { (void)t; /* TODO */ }
