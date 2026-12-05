/*
 * AgentOS P3 — public smoke tests for YOUR scheduler (INSTRUCTOR-OWNED).
 *
 * These only check that your scheduler honours the contract and finishes a few
 * small workloads. They are NOT the grading benchmark: real grading uses a
 * different, private benchmark. Write your own tests and benchmarks.
 */
#include <stdio.h>
#include "harness_cpu.h"

static int failures;

#define NORMAL(n)  { SCHED_NORMAL_P, (n), 0, 0, 0, 0 }
#define BATCH(n)   { SCHED_BATCH_P, (n), 0, 0, 0, 0 }
#define FIFO(p)    { SCHED_FIFO_P, 0, (p), 0, 0, 0 }
#define RR(p)      { SCHED_RR_P, 0, (p), 0, 0, 0 }
#define DL(r,d,p)  { SCHED_DEADLINE_P, 0, 0, (r), (d), (p) }
#define IDLE       { SCHED_IDLE_P, 0, 0, 0, 0, 0 }

static void run(const char *name, int cpus, fair_algo_t algo,
                const hcpu_task_spec_t *s, size_t n) {
    int rc = hcpu_run(cpus, algo, s, n, 5000);
    if (rc == AGENTOS_OK) {
        printf("PASS: P3-SMOKE %s\n", name);
    } else {
        printf("FAIL: P3-SMOKE %s (rc=%d, %s)\n", name, rc,
               hcpu_last_violation() ? hcpu_last_violation() : "no detail");
        failures++;
    }
}

int main(void) {
    static const hcpu_task_spec_t mixed[] = {
        { 1, NORMAL(0),   0, 0, "C4 A3 C3" },     /* AI-diag: asks the LLM mid-task */
        { 2, NORMAL(10),  0, 0, "C6" },
        { 3, BATCH(-5),   0, 1, "C5" },
        { 4, FIFO(40),    0, 2, "C2 S3 C2" },
        { 5, RR(20),      0, 2, "C3" },
        { 6, DL(2, 5, 10), 0, 0, "C2 S6 C2" },
        { 7, IDLE,        0, 0, "C3" },
        { 8, NORMAL(-10), 0x1, 3, "C4 n5 C2" } };
    static const hcpu_task_spec_t locks[] = {
        { 1, NORMAL(5), 0, 0, "L0 C4 U0 C1" },
        { 2, FIFO(80),  0, 1, "C1 L0 C2 U0" },
        { 3, NORMAL(0), 0, 0, "C6" } };
    static hcpu_task_spec_t many[200];
    for (uint32_t i = 0; i < 200; ++i)
        many[i] = (hcpu_task_spec_t){ i + 1, NORMAL((int)(i % 40) - 20), 0, 0, i % 2 ? "C3 S2 C3" : "C2 A2 C3" };

    printf("=== AgentOS P3 public smoke tests ===\n");
    const fair_algo_t algos[] = { FAIR_CFS, FAIR_EEVDF, FAIR_MLFQ };
    const char *names[] = { "CFS", "EEVDF", "MLFQ" };
    for (int a = 0; a < 3; ++a) {
        char buf[64];
        const int cpus[] = { 1, 2, 4, 20 };
        for (int c = 0; c < 4; ++c) {
            snprintf(buf, sizeof buf, "mixed_%s_%dcpu", names[a], cpus[c]);
            run(buf, cpus[c], algos[a], mixed, sizeof mixed / sizeof *mixed);
        }
        snprintf(buf, sizeof buf, "p2_locks_%s_2cpu", names[a]);
        run(buf, 2, algos[a], locks, sizeof locks / sizeof *locks);
        snprintf(buf, sizeof buf, "burst_200_tasks_%s_20cpu", names[a]);
        run(buf, 20, algos[a], many, 200);
    }
    printf("=== %s (%d failure%s) ===\n", failures ? "FAILED" : "ALL PASSED",
           failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
