/*
 * AgentOS P3 — public contract tests (INSTRUCTOR-OWNED).
 *
 * Links the harness with a tiny in-test scheduler (not yours) to prove the
 * harness enforces the frozen contract: every rule is checked once with a
 * correct scheduler and once with a deliberately broken one.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "harness_cpu.h"

_Static_assert(SCHED_MAX_CPUS == 20, "P3 supports 1..20 CPUs");
_Static_assert(AGENTOS_MAX_THREADS == 256, "P3 raises the P2 thread cap");

/* ---------------- in-test scheduler: per-CPU FIFO, highest class first ---------------- */

enum { OK_SCHED, BREAK_DOUBLE, BREAK_AFFINITY, BREAK_BLOCKED, BREAK_CLASS, BREAK_FOREIGN };
static int mode;
static int ncpu;
static task_t *rq[SCHED_MAX_CPUS][AGENTOS_MAX_THREADS];
static int rqn[SCHED_MAX_CPUS];
static task_t *stale;
static int boosts, unboosts;

static void rq_del(int cpu, task_t *t) {
    for (int i = 0; i < rqn[cpu]; ++i)
        if (rq[cpu][i] == t) {
            memmove(&rq[cpu][i], &rq[cpu][i + 1], sizeof(task_t *) * (size_t)(rqn[cpu] - i - 1));
            rqn[cpu]--;
            return;
        }
}

int sched_init(int n, fair_algo_t algo) {
    (void)algo;
    if (n < 1 || n > SCHED_MAX_CPUS) return AGENTOS_ERR_INVALID_ARG;
    ncpu = n;
    memset(rqn, 0, sizeof rqn);
    stale = NULL;
    boosts = unboosts = 0;
    return AGENTOS_OK;
}
void sched_task_new(task_t *t) { (void)t; }
int sched_select_cpu(task_t *t, int prev) {
    if (mode == BREAK_AFFINITY) return ncpu - 1;
    if (prev >= 0 && (t->affinity >> prev) & 1u) return prev;
    for (int k = 0; k < ncpu; ++k) {
        int c = (int)((t->pid + (uint32_t)k) % (uint32_t)ncpu);
        if ((t->affinity >> c) & 1u) return c;
    }
    return 0;
}
static int ai_dequeues, ai_wakeups;
void sched_enqueue(int cpu, task_t *t, int flags) {
    if (flags == ENQ_WAKEUP && t->wait_reason == WAIT_AI) ai_wakeups++;
    rq[cpu][rqn[cpu]++] = t;
}
void sched_dequeue(int cpu, task_t *t, int flags) {
    if (flags == DEQ_SLEEP && t->wait_reason == WAIT_AI) ai_dequeues++;
    rq_del(cpu, t);
    if (mode == BREAK_BLOCKED) stale = t;
}
void sched_tick(int cpu, task_t *curr) {
    /* round-robin within the queue so every task progresses */
    rq_del(cpu, curr);
    rq[cpu][rqn[cpu]++] = curr;
}
void sched_balance(int cpu, balance_reason_t why) { (void)cpu; (void)why; }
task_t *sched_pick_next(int cpu) {
    if (mode == BREAK_BLOCKED && stale) return stale;
    if (mode == BREAK_DOUBLE && cpu == 1) return sched_pick_next(0);
    if (mode == BREAK_FOREIGN && cpu == 1 && rqn[0] > 0) return rq[0][0];
    task_t *best = NULL;
    int best_key = 0;
    for (int i = 0; i < rqn[cpu]; ++i) {
        task_t *t = rq[cpu][i];
        /* class first, then RT priority (PI boosts are ignored by this toy) */
        int key = (3 - sched_class_rank(t->attr.policy)) * 100 + t->attr.rt_prio;
        if (mode == BREAK_CLASS) key = -key;
        if (!best || key > best_key) { best = t; best_key = key; }
    }
    return best;
}
void sched_setattr(task_t *t, const sched_attr_t *a) { (void)t; (void)a; }
void sched_pi_boost(task_t *t, const task_t *donor) { (void)t; (void)donor; boosts++; }
void sched_pi_unboost(task_t *t) { (void)t; unboosts++; }

/* ---------------- tiny test framework ---------------- */

static int failures;
#define CHECK(cond, name, msg) do { \
    if (cond) printf("PASS: %s\n", name); \
    else { printf("FAIL: %s: %s (violation: %s)\n", name, msg, \
                  hcpu_last_violation() ? hcpu_last_violation() : "none"); failures++; } \
} while (0)

#define NORMAL(nice_) { SCHED_NORMAL_P, (nice_), 0, 0, 0, 0 }
#define FIFO(prio_)   { SCHED_FIFO_P, 0, (prio_), 0, 0, 0 }

static void test_ncpus_range(void) {
    hcpu_task_spec_t s[] = { { 1, NORMAL(0), 0, 0, "C1" } };
    mode = OK_SCHED;
    CHECK(hcpu_run(0, FAIR_CFS, s, 1, 10) == AGENTOS_ERR_INVALID_ARG, "ncpus_0_rejected", "accepted 0 cpus");
    CHECK(hcpu_run(21, FAIR_CFS, s, 1, 10) == AGENTOS_ERR_INVALID_ARG, "ncpus_21_rejected", "accepted 21 cpus");
    CHECK(hcpu_run(1, FAIR_CFS, s, 1, 10) == AGENTOS_OK, "ncpus_1_accepted", "1 cpu failed");
    CHECK(hcpu_run(20, FAIR_CFS, s, 1, 10) == AGENTOS_OK, "ncpus_20_accepted", "20 cpus failed");
}

static void test_trace_deterministic(void) {
    hcpu_task_spec_t s[] = {
        { 1, NORMAL(0), 0, 0, "C3 S2 C2" }, { 2, NORMAL(5), 0, 1, "C4" },
        { 3, FIFO(10), 0, 2, "C2 S1 C1" }, { 4, NORMAL(-3), 0, 0, "C5" } };
    mode = OK_SCHED;
    int rc1 = hcpu_run(2, FAIR_CFS, s, 4, 100);
    uint64_t h1 = hcpu_trace_hash();
    int rc2 = hcpu_run(2, FAIR_CFS, s, 4, 100);
    CHECK(rc1 == AGENTOS_OK && rc2 == AGENTOS_OK && h1 == hcpu_trace_hash(),
          "trace_deterministic", "same workload gave different traces");
}

static void expect_violation(int m, const char *name, const hcpu_task_spec_t *s, size_t n, int cpus) {
    mode = OK_SCHED;
    int good = hcpu_run(cpus, FAIR_CFS, s, n, 200);
    mode = m;
    int bad = hcpu_run(cpus, FAIR_CFS, s, n, 200);
    mode = OK_SCHED;
    CHECK(good == AGENTOS_OK && bad == AGENTOS_ERR_INVALID_ARG && hcpu_last_violation(),
          name, "harness did not separate the correct and broken scheduler");
}

static void test_no_double_run(void) {
    hcpu_task_spec_t s[] = { { 2, NORMAL(0), 0, 0, "C3" } };   /* pid 2 lands on cpu 0 */
    expect_violation(BREAK_DOUBLE, "no_double_run", s, 1, 2);
}

static void test_affinity_respected(void) {
    hcpu_task_spec_t s[] = { { 1, NORMAL(0), 0x1, 0, "C2" } };
    expect_violation(BREAK_AFFINITY, "affinity_respected", s, 1, 4);
}

static void test_never_pick_blocked(void) {
    hcpu_task_spec_t s[] = { { 1, NORMAL(0), 0, 0, "C1 S5 C1" } };
    expect_violation(BREAK_BLOCKED, "never_pick_blocked", s, 1, 1);
}

static void test_class_order(void) {
    hcpu_task_spec_t s[] = { { 1, NORMAL(0), 0, 0, "C3" }, { 2, FIFO(50), 0, 0, "C3" } };
    expect_violation(BREAK_CLASS, "class_order", s, 2, 1);
}

static void test_no_foreign_pick(void) {
    hcpu_task_spec_t s[] = { { 1, NORMAL(0), 0x1, 0, "C3" } };
    expect_violation(BREAK_FOREIGN, "no_foreign_pick", s, 1, 2);
}

static void test_pi_boost_and_unboost(void) {
    /* pid 1 (fair) takes lock 0; pid 2 (RT) blocks on it; pid 1 releases. */
    hcpu_task_spec_t s[] = {
        { 1, NORMAL(0), 0x1, 0, "L0 C3 U0 C1" },
        { 2, FIFO(90), 0x2, 1, "L0 C1 U0" } };
    mode = OK_SCHED;
    int rc = hcpu_run(2, FAIR_CFS, s, 2, 100);
    CHECK(rc == AGENTOS_OK && boosts == 1 && unboosts == 1, "pi_boost_and_unboost",
          "expected exactly one boost and one unboost");
}

static void test_bad_workloads_rejected(void) {
    static const char *bad[] = { "L0 C2", "U0", "L0 L0 U0", "C-3", "C3 4", "n50", "C0", "A0", "L16 U16", "Q1" };
    mode = OK_SCHED;
    for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i) {
        hcpu_task_spec_t s[] = { { 1, NORMAL(0), 0, 0, bad[i] } };
        char name[64];
        snprintf(name, sizeof name, "bad_script_rejected[%s]", bad[i]);
        CHECK(hcpu_run(1, FAIR_CFS, s, 1, 50) == AGENTOS_ERR_INVALID_ARG, name, "bad script accepted");
    }
    hcpu_task_spec_t s[] = { { 1, NORMAL(0), 0x2, 0, "C1" } };
    CHECK(hcpu_run(1, FAIR_CFS, s, 1, 50) == AGENTOS_ERR_INVALID_ARG, "affinity_outside_cpus_rejected",
          "affinity with no usable CPU accepted");
}

static void test_rt_priority_order(void) {
    hcpu_task_spec_t s[] = { { 1, FIFO(10), 0, 0, "C3" }, { 2, FIFO(60), 0, 0, "C3" } };
    expect_violation(BREAK_CLASS, "rt_priority_order", s, 2, 1);
}

static void test_aborted_run_with_blocked_waiter(void) {
    /* Holder never gets CPU again (broken scheduler picks a blocked task), so
     * the run aborts while pid 2 waits inside P2: teardown must still join. */
    hcpu_task_spec_t s[] = {
        { 1, NORMAL(0), 0, 0, "L0 C1 S3 U0" },
        { 2, NORMAL(0), 0, 1, "L0 U0" } };
    mode = BREAK_BLOCKED;
    int rc = hcpu_run(1, FAIR_CFS, s, 2, 50);
    mode = OK_SCHED;
    int again = hcpu_run(1, FAIR_CFS, s, 2, 50);
    CHECK(rc == AGENTOS_ERR_INVALID_ARG && again == AGENTOS_OK, "aborted_run_tears_down_cleanly",
          "abort with a blocked waiter did not recover");
}

static void test_ai_inference_wait(void) {
    /* pid 1 asks the LLM for 4 ticks; it must leave the CPU and come back. */
    hcpu_task_spec_t s[] = { { 1, NORMAL(0), 0, 0, "C1 A4 C1" }, { 2, NORMAL(0), 0, 0, "C6" } };
    mode = OK_SCHED;
    ai_dequeues = ai_wakeups = 0;
    int rc = hcpu_run(1, FAIR_CFS, s, 2, 100);
    CHECK(rc == AGENTOS_OK && ai_dequeues == 1 && ai_wakeups == 1, "ai_inference_wait",
          "A<n> did not dequeue with WAIT_AI and wake up once");
}

static void test_smoke_20cpu(void) {
    static hcpu_task_spec_t s[255];
    for (uint32_t i = 0; i < 255; ++i)
        s[i] = (hcpu_task_spec_t){ i + 1, NORMAL((int)(i % 40) - 20), 0, i % 7, "C5 S1 C2" };
    mode = OK_SCHED;
    CHECK(hcpu_run(20, FAIR_CFS, s, 255, 2000) == AGENTOS_OK, "smoke_20cpu_255_tasks",
          "large run did not complete cleanly");
}

int main(void) {
    printf("=== AgentOS P3 public contract tests ===\n");
    test_ncpus_range();
    test_trace_deterministic();
    test_no_double_run();
    test_affinity_respected();
    test_never_pick_blocked();
    test_class_order();
    test_no_foreign_pick();
    test_pi_boost_and_unboost();
    test_bad_workloads_rejected();
    test_rt_priority_order();
    test_aborted_run_with_blocked_waiter();
    test_ai_inference_wait();
    test_smoke_20cpu();
    printf("=== %s (%d failure%s) ===\n", failures ? "FAILED" : "ALL PASSED",
           failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
