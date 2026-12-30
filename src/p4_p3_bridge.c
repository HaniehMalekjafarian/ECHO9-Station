/*
 * AgentOS P4 — Non-gating P3+P4 Reactor Crisis integration bridge.
 *
 * Links directly against the student's src/res_*.c, src/sched_*.c, and Phase 2
 * runtime (deliberately omitting harness_cpu.o and harness_res.o). Defines
 * hcpu_migrate(), hcpu_now(), and hres_now() locally without touching any
 * frozen P1-P3 or P4 contract header.
 *
 * Scene A (Scenario 8 — p3_p4_priority_inversion):
 *   Low-priority NORMAL task holds POWER_UNIT(1), 4 medium FIFO(50) Scrubbers
 *   run finite C12 bursts across all 4 CPUs, and high-priority DEADLINE Life
 *   Support blocks on POWER_UNIT(1) via WAIT_LOCK + DEQ_SLEEP (no sched_pi_boost),
 *   measuring exact logical-resource inversion_delay_ticks.
 *
 * Scene B (4-Core Reactor Deadlock & Live Recovery):
 *   4 scheduled tasks across 4 CPUs form a cyclic 4-way resource deadlock
 *   under RES_POLICY_DETECT_RECOVER; the bridge detects the cycle, selects and
 *   terminates the lowest-cost victim, dequeues it, wakes survivors, and
 *   verifies Available == Total upon completion.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agentos_res.h"
#include "agentos_sched.h"

#define BRIDGE_NCPUS 4

/* ---------------- Local Harness Service Symbols ---------------- */

static int      g_ncpus = BRIDGE_NCPUS;
static uint64_t g_tick = 0;
static uint64_t g_migrations = 0;

void hcpu_migrate(task_t *t, int dst_cpu) {
    if (!t || dst_cpu < 0 || dst_cpu >= g_ncpus) return;
    if (!((t->affinity >> dst_cpu) & 1u)) return;
    if (t->cpu != dst_cpu) {
        g_migrations++;
    }
    t->cpu = dst_cpu;
}

uint64_t hcpu_now(void) {
    return g_tick;
}

uint64_t hres_now(void) {
    return g_tick;
}

/* ---------------- Backing Real P2 Thread Wrapper ---------------- */

typedef struct {
    task_t          task;
    char            name[RES_NAME_MAX];
    int32_t         criticality;
    uint64_t        arrival;

    /* Simple state machine for the two integrated scenes */
    int             phase;
    uint32_t        first_res;
    uint32_t        second_res;
    uint64_t        work_before_second;
    uint64_t        work_after_second;
    uint64_t        work_done;
    uint64_t        wait_start;
    bool            has_second_req;

    bool            arrived;
    bool            enqueued;
    bool            waiting_res;
    bool            finished;
    bool            victim;

    pthread_t       th;
    pthread_mutex_t m;
    pthread_cond_t  cv;
    bool            started;
    bool            stop;
} bridge_proc_t;

static void *bridge_thread_main(void *arg) {
    bridge_proc_t *p = (bridge_proc_t *)arg;
    agentos_thread_node_t *node = NULL;
    int32_t prio = p->criticality;
    if (p->task.attr.policy == SCHED_DEADLINE_P) {
        prio = AGENTOS_PRIO_CRIT_LIFESUPPORT;
    } else if (p->task.attr.policy == SCHED_FIFO_P || p->task.attr.policy == SCHED_RR_P) {
        prio = p->task.attr.rt_prio;
    }
    if (agentos_thread_register(p->name, prio, &node) == AGENTOS_OK) {
        agentos_thread_set_current(node);
    }

    pthread_mutex_lock(&p->m);
    p->task.thread = node;
    p->started = true;
    pthread_cond_signal(&p->cv);
    while (!p->stop) {
        pthread_cond_wait(&p->cv, &p->m);
    }
    pthread_mutex_unlock(&p->m);

    if (node) {
        agentos_thread_unregister(node);
    }
    return NULL;
}

static bool spawn_bridge_threads(bridge_proc_t *procs, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        pthread_mutex_init(&procs[i].m, NULL);
        pthread_cond_init(&procs[i].cv, NULL);
        if (pthread_create(&procs[i].th, NULL, bridge_thread_main, &procs[i]) != 0) {
            fprintf(stderr, "FAIL: BRIDGE pthread_create failed for pid %u\n",
                    procs[i].task.pid);
            return false;
        }
        pthread_mutex_lock(&procs[i].m);
        while (!procs[i].started) {
            pthread_cond_wait(&procs[i].cv, &procs[i].m);
        }
        pthread_mutex_unlock(&procs[i].m);
        if (!procs[i].task.thread) {
            fprintf(stderr, "FAIL: BRIDGE agentos_thread_register failed for pid %u\n",
                    procs[i].task.pid);
            return false;
        }
    }
    return true;
}

static void stop_bridge_threads(bridge_proc_t *procs, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (!procs[i].started) continue;
        pthread_mutex_lock(&procs[i].m);
        procs[i].stop = true;
        pthread_cond_signal(&procs[i].cv);
        pthread_mutex_unlock(&procs[i].m);
        pthread_join(procs[i].th, NULL);
        pthread_cond_destroy(&procs[i].cv);
        pthread_mutex_destroy(&procs[i].m);
    }
}

static bridge_proc_t *find_bridge_proc(bridge_proc_t *procs, size_t n, uint32_t pid) {
    for (size_t i = 0; i < n; ++i) {
        if (procs[i].task.pid == pid) return &procs[i];
    }
    return NULL;
}

static void enqueue_task(bridge_proc_t *p, int prev_cpu, int flags) {
    p->task.runnable = true; /* Preserve wait_reason across ENQ_WAKEUP. */
    int dst = sched_select_cpu(&p->task, prev_cpu);
    if (dst < 0 || dst >= g_ncpus || !((p->task.affinity >> dst) & 1u)) {
        for (int c = 0; c < g_ncpus; ++c) {
            if ((p->task.affinity >> c) & 1u) {
                dst = c;
                break;
            }
        }
    }
    if (prev_cpu < 0) {
        p->task.cpu = dst;
    } else if (p->task.cpu != dst) {
        hcpu_migrate(&p->task, dst);
    }
    sched_enqueue(dst, &p->task, flags);
    p->task.wait_reason = WAIT_NONE;
    p->enqueued = true;
}

static void block_task_on_res(bridge_proc_t *p, uint64_t now) {
    p->waiting_res = true;
    p->wait_start = now;
    p->task.runnable = false;
    p->task.wait_reason = WAIT_LOCK;
    if (p->enqueued) {
        sched_dequeue(p->task.cpu, &p->task, DEQ_SLEEP);
        p->enqueued = false;
    }
}

static bool exit_task(bridge_proc_t *p, res_term_reason_t reason, const char *scene) {
    p->finished = true;
    p->waiting_res = false;
    p->task.runnable = false;
    p->task.wait_reason = WAIT_NONE;
    if (p->enqueued) {
        sched_dequeue(p->task.cpu, &p->task, DEQ_EXIT);
        p->enqueued = false;
    }
    int rc = res_agent_terminate(p->task.pid, reason);
    if (rc != AGENTOS_OK) {
        fprintf(stderr, "FAIL: BRIDGE %s res_agent_terminate(pid=%u, reason=%d) rc=%d\n",
                scene, p->task.pid, (int)reason, rc);
        return false;
    }
    return true;
}

static bool release_or_fail(bridge_proc_t *p, const uint32_t rel[RES_MAX_TYPES],
                            const char *scene) {
    int rc = res_release(p->task.pid, rel);
    if (rc != AGENTOS_OK) {
        fprintf(stderr, "FAIL: BRIDGE %s res_release(pid=%u) rc=%d\n",
                scene, p->task.pid, rc);
        return false;
    }
    return true;
}

static void drain_remaining_tasks(bridge_proc_t *procs, size_t n, const char *scene) {
    for (size_t i = 0; i < n; ++i) {
        bridge_proc_t *p = &procs[i];
        if (p->enqueued) {
            p->task.runnable = false;
            p->task.wait_reason = WAIT_NONE;
            sched_dequeue(p->task.cpu, &p->task, DEQ_EXIT);
            p->enqueued = false;
        }
        if (p->arrived && !p->finished) {
            p->finished = true;
            p->waiting_res = false;
            int rc = res_agent_terminate(p->task.pid, RES_TERM_CANCELED);
            if (rc != AGENTOS_OK) {
                fprintf(stderr, "FAIL: BRIDGE %s drain res_agent_terminate(pid=%u) rc=%d\n",
                        scene, p->task.pid, rc);
            }
        }
    }
}

static bool all_resources_returned(const res_config_t *cfg) {
    res_snapshot_t snap;
    if (res_snapshot(&snap) != AGENTOS_OK) return false;
    for (uint32_t r = 0; r < cfg->num_types; ++r) {
        if (snap.available[r] != cfg->types[r].total) return false;
    }
    return true;
}

static bool already_picked(task_t *const *picked, int count, const task_t *cand) {
    for (int i = 0; i < count; ++i) {
        if (picked[i] == cand) return true;
    }
    return false;
}

static void wake_and_enqueue(bridge_proc_t *procs, size_t n,
                             uint64_t *max_wait_out, bool record_life_support_delay,
                             uint32_t ls_pid, uint64_t *ls_delay_out) {
    uint32_t woken[RES_MAX_AGENTS];
    size_t nw = res_wake_waiters(woken, RES_MAX_AGENTS);
    for (size_t k = 0; k < nw; ++k) {
        bridge_proc_t *w = find_bridge_proc(procs, n, woken[k]);
        if (!w || w->finished) continue;
        uint64_t delay = (g_tick >= w->wait_start) ? (g_tick - w->wait_start) : 0;
        if (max_wait_out && delay > *max_wait_out) {
            *max_wait_out = delay;
        }
        if (record_life_support_delay && w->task.pid == ls_pid && ls_delay_out) {
            *ls_delay_out = delay;
        }
        w->waiting_res = false;
        w->phase = 2; /* Granted pending resource */
        enqueue_task(w, w->task.cpu, ENQ_WAKEUP);
    }
}

/* ---------------- Scene A: Scenario 8 (Priority Inversion) ---------------- */

static int run_scene_a_priority_inversion(void) {
    res_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.num_types = 1;
    snprintf(cfg.types[0].name, sizeof(cfg.types[0].name), "POWER_UNIT");
    cfg.types[0].total = 1;
    cfg.types[0].order_rank = 0;
    cfg.policy = RES_POLICY_NONE;
    cfg.detect_period = 0;
    cfg.max_rollbacks_per_agent = 0;

    if (res_init(&cfg) != AGENTOS_OK) {
        fprintf(stderr, "FAIL: BRIDGE Scene A res_init failed\n");
        return -1;
    }

    bridge_proc_t procs[6];
    memset(procs, 0, sizeof(procs));

    /* pid 1: low-priority NORMAL holder of POWER_UNIT(1), needs C4 then releases */
    procs[0].task.pid = 1;
    snprintf(procs[0].name, sizeof(procs[0].name), "maint-low");
    procs[0].criticality = 15;
    procs[0].arrival = 0;
    procs[0].task.attr = (sched_attr_t){ SCHED_NORMAL_P, 10, 0, 0, 0, 0 };
    procs[0].task.affinity = 0xFu;
    procs[0].has_second_req = false;
    procs[0].first_res = 0;
    procs[0].work_before_second = 4;

    /* pid 2..5: 4 medium FIFO(50) Scrubbers, finite C12 bursts across 4 CPUs */
    for (int i = 0; i < 4; ++i) {
        bridge_proc_t *p = &procs[1 + i];
        p->task.pid = (uint32_t)(2 + i);
        snprintf(p->name, sizeof(p->name), "scrubber-%d", i);
        p->criticality = 50;
        p->arrival = 1;
        p->task.attr = (sched_attr_t){ SCHED_FIFO_P, 0, 50, 0, 0, 0 };
        p->task.affinity = 1u << (uint32_t)i;
        p->work_before_second = 12;
        p->phase = 1; /* No resource needed */
    }

    /* pid 6: high-priority DEADLINE Life Support blocked on POWER_UNIT(1) */
    procs[5].task.pid = 6;
    snprintf(procs[5].name, sizeof(procs[5].name), "life-support");
    procs[5].criticality = 99;
    procs[5].arrival = 1;
    procs[5].task.attr = (sched_attr_t){ SCHED_DEADLINE_P, 0, 0, 4, 10, 20 };
    procs[5].task.affinity = 0xFu;
    procs[5].first_res = 0;
    procs[5].work_after_second = 2;

    if (!spawn_bridge_threads(procs, 6)) {
        stop_bridge_threads(procs, 6);
        res_destroy();
        return -1;
    }

    uint64_t inversion_delay_ticks = 0;
    const uint64_t start_tick = g_tick;
    bool ok = false;

    for (uint64_t step = 0; step < 200; ++step) {
        g_tick = start_tick + step;

        size_t done = 0;
        for (size_t i = 0; i < 6; ++i) {
            if (procs[i].finished) done++;
        }
        if (done == 6) {
            ok = true;
            break;
        }

        /* Arrivals */
        for (size_t i = 0; i < 6; ++i) {
            bridge_proc_t *p = &procs[i];
            if (p->arrived || p->arrival != step) continue;
            res_agent_spec_t rspec;
            memset(&rspec, 0, sizeof(rspec));
            rspec.pid = p->task.pid;
            snprintf(rspec.name, sizeof(rspec.name), "%s", p->name);
            rspec.criticality = p->criticality;
            if (res_agent_register(&rspec) != AGENTOS_OK) {
                fprintf(stderr, "FAIL: BRIDGE Scene A res_agent_register pid %u\n", p->task.pid);
                goto cleanup_a;
            }
            p->task.arrival_tick = g_tick;
            sched_task_new(&p->task);
            enqueue_task(p, -1, ENQ_NEW);
            p->arrived = true;
        }

        if (step > 0 && (step % 4) == 0) {
            for (int c = 0; c < g_ncpus; ++c) {
                sched_balance(c, BAL_PERIODIC);
            }
        }

        task_t *picked[BRIDGE_NCPUS] = { NULL, NULL, NULL, NULL };
        int picked_count = 0;

        for (int c = 0; c < g_ncpus; ++c) {
            task_t *curr = NULL;
            for (int attempt = 0; attempt < 8; ++attempt) {
                curr = sched_pick_next(c);
                if (!curr) {
                    sched_balance(c, BAL_IDLE);
                    curr = sched_pick_next(c);
                }
                if (!curr || already_picked(picked, picked_count, curr)) {
                    curr = NULL;
                    break;
                }
                bridge_proc_t *p = find_bridge_proc(procs, 6, curr->pid);
                if (!p || p->finished || !p->enqueued) {
                    curr = NULL;
                    break;
                }

                /* Life Support (pid 6) immediately requests POWER_UNIT(1) on first run */
                if (p->task.pid == 6 && p->phase == 0) {
                    uint32_t req[RES_MAX_TYPES] = { 0 };
                    req[p->first_res] = 1;
                    res_decision_t dec = res_request(p->task.pid, req);
                    if (dec == RES_GRANTED) {
                        p->phase = 2;
                    } else if (dec == RES_WAIT) {
                        /* Deliberately NO sched_pi_boost: demonstrates logical-resource PI */
                        block_task_on_res(p, g_tick);
                        continue;
                    } else {
                        fprintf(stderr, "FAIL: BRIDGE Scene A res_request(pid=6) denied/error dec=%d\n",
                                (int)dec);
                        (void)exit_task(p, RES_TERM_DENIED, "Scene A");
                        goto cleanup_a;
                    }
                }

                /* Low-priority maint (pid 1) acquires POWER_UNIT(1) at tick 0 */
                if (p->task.pid == 1 && p->phase == 0) {
                    uint32_t req[RES_MAX_TYPES] = { 0 };
                    req[p->first_res] = 1;
                    res_decision_t dec = res_request(p->task.pid, req);
                    if (dec == RES_GRANTED) {
                        p->phase = 1;
                    } else if (dec == RES_WAIT) {
                        block_task_on_res(p, g_tick);
                        continue;
                    } else {
                        fprintf(stderr, "FAIL: BRIDGE Scene A res_request(pid=1) denied/error dec=%d\n",
                                (int)dec);
                        (void)exit_task(p, RES_TERM_DENIED, "Scene A");
                        goto cleanup_a;
                    }
                }
                break;
            }
            if (!curr) continue;
            picked[picked_count++] = curr;
            sched_tick(c, curr);

            bridge_proc_t *p = find_bridge_proc(procs, 6, curr->pid);
            p->work_done++;

            if (p->task.pid == 1 && p->phase == 1 && p->work_done >= p->work_before_second) {
                uint32_t rel[RES_MAX_TYPES] = { 0 };
                rel[p->first_res] = 1;
                if (!release_or_fail(p, rel, "Scene A")) goto cleanup_a;
                wake_and_enqueue(procs, 6, NULL, true, 6, &inversion_delay_ticks);
                if (!exit_task(p, RES_TERM_NORMAL, "Scene A")) goto cleanup_a;
            } else if (p->task.pid >= 2 && p->task.pid <= 5 &&
                       p->work_done >= p->work_before_second) {
                if (!exit_task(p, RES_TERM_NORMAL, "Scene A")) goto cleanup_a;
            } else if (p->task.pid == 6 && p->phase == 2 &&
                       p->work_done >= p->work_after_second) {
                uint32_t rel[RES_MAX_TYPES] = { 0 };
                rel[p->first_res] = 1;
                if (!release_or_fail(p, rel, "Scene A")) goto cleanup_a;
                if (!exit_task(p, RES_TERM_NORMAL, "Scene A")) goto cleanup_a;
            }
        }
    }

cleanup_a:
    if (ok && !all_resources_returned(&cfg)) {
        fprintf(stderr, "FAIL: BRIDGE Scene A resource leak (Available != Total)\n");
        ok = false;
    }
    if (ok && inversion_delay_ticks == 0) {
        fprintf(stderr, "FAIL: BRIDGE Scene A expected inversion_delay_ticks > 0\n");
        ok = false;
    }
    drain_remaining_tasks(procs, 6, "Scene A");
    printf("SCENE-A p3_p4_priority_inversion: %s inversion_delay_ticks=%llu\n",
           ok ? "PASS" : "FAIL", (unsigned long long)inversion_delay_ticks);

    stop_bridge_threads(procs, 6);
    res_destroy();
    return ok ? 0 : -1;
}

/* ---------------- Scene B: 4-Core Reactor Deadlock & Live Recovery ---------------- */

static int run_scene_b_deadlock_recover(void) {
    res_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.num_types = 4;
    for (uint32_t r = 0; r < 4; ++r) {
        snprintf(cfg.types[r].name, sizeof(cfg.types[r].name), "BAY_%u", r);
        cfg.types[r].total = 1;
        cfg.types[r].order_rank = r;
    }
    cfg.policy = RES_POLICY_DETECT_RECOVER;
    cfg.detect_period = 1;
    cfg.max_rollbacks_per_agent = 0;

    if (res_init(&cfg) != AGENTOS_OK) {
        fprintf(stderr, "FAIL: BRIDGE Scene B res_init failed\n");
        return -1;
    }

    bridge_proc_t procs[4];
    memset(procs, 0, sizeof(procs));
    static const int32_t crits[4] = { 20, 60, 75, 90 };

    for (uint32_t i = 0; i < 4; ++i) {
        bridge_proc_t *p = &procs[i];
        p->task.pid = 11 + i;
        snprintf(p->name, sizeof(p->name), "reactor-%u", i);
        p->criticality = crits[i];
        p->arrival = 0;
        p->task.attr = (sched_attr_t){ SCHED_NORMAL_P, 0, 0, 0, 0, 0 };
        p->task.affinity = 1u << i;
        p->first_res = i;
        p->second_res = (i + 1) % 4;
        p->has_second_req = true;
        p->work_before_second = 2;
        p->work_after_second = 1;
    }

    if (!spawn_bridge_threads(procs, 4)) {
        stop_bridge_threads(procs, 4);
        res_destroy();
        return -1;
    }

    uint32_t deadlocks_detected = 0;
    uint32_t victims_terminated = 0;
    uint32_t survivors_completed = 0;
    uint32_t victim_pid = 0;
    uint64_t max_wait = 0;
    const uint64_t start_tick = g_tick + 1;
    bool ok = false;

    for (uint64_t step = 0; step < 100; ++step) {
        g_tick = start_tick + step;

        size_t done = 0;
        for (size_t i = 0; i < 4; ++i) {
            if (procs[i].finished) done++;
        }
        if (done == 4) {
            ok = true;
            break;
        }

        if (step == 0) {
            for (size_t i = 0; i < 4; ++i) {
                bridge_proc_t *p = &procs[i];
                res_agent_spec_t rspec;
                memset(&rspec, 0, sizeof(rspec));
                rspec.pid = p->task.pid;
                snprintf(rspec.name, sizeof(rspec.name), "%s", p->name);
                rspec.criticality = p->criticality;
                if (res_agent_register(&rspec) != AGENTOS_OK) {
                    fprintf(stderr, "FAIL: BRIDGE Scene B res_agent_register pid %u\n", p->task.pid);
                    goto cleanup_b;
                }
                p->task.arrival_tick = g_tick;
                sched_task_new(&p->task);
                enqueue_task(p, -1, ENQ_NEW);
                p->arrived = true;
            }
        }

        task_t *picked[BRIDGE_NCPUS] = { NULL, NULL, NULL, NULL };
        int picked_count = 0;

        for (int c = 0; c < g_ncpus; ++c) {
            task_t *curr = sched_pick_next(c);
            if (!curr) {
                sched_balance(c, BAL_IDLE);
                curr = sched_pick_next(c);
            }
            if (!curr || already_picked(picked, picked_count, curr)) continue;

            bridge_proc_t *p = find_bridge_proc(procs, 4, curr->pid);
            if (!p || p->finished || !p->enqueued) continue;

            if (p->phase == 0) {
                uint32_t req[RES_MAX_TYPES] = { 0 };
                req[p->first_res] = 1;
                res_decision_t dec = res_request(p->task.pid, req);
                if (dec == RES_GRANTED) {
                    p->phase = 1;
                } else if (dec == RES_WAIT) {
                    block_task_on_res(p, g_tick);
                    continue;
                } else {
                    fprintf(stderr, "FAIL: BRIDGE Scene B res_request(pid=%u, first) denied/error dec=%d\n",
                            p->task.pid, (int)dec);
                    (void)exit_task(p, RES_TERM_DENIED, "Scene B");
                    goto cleanup_b;
                }
            }

            picked[picked_count++] = curr;
            sched_tick(c, curr);
            p->work_done++;

            if (p->phase == 1 && p->work_done >= p->work_before_second) {
                uint32_t req[RES_MAX_TYPES] = { 0 };
                req[p->second_res] = 1;
                res_decision_t dec = res_request(p->task.pid, req);
                if (dec == RES_GRANTED) {
                    p->phase = 2;
                } else if (dec == RES_WAIT) {
                    block_task_on_res(p, g_tick);
                } else {
                    fprintf(stderr, "FAIL: BRIDGE Scene B res_request(pid=%u, second) denied/error dec=%d\n",
                            p->task.pid, (int)dec);
                    (void)exit_task(p, RES_TERM_DENIED, "Scene B");
                    goto cleanup_b;
                }
            } else if (p->phase == 2 &&
                       p->work_done >= p->work_before_second + p->work_after_second) {
                uint32_t rel[RES_MAX_TYPES] = { 0 };
                rel[p->first_res] = 1;
                rel[p->second_res] = 1;
                if (!release_or_fail(p, rel, "Scene B")) goto cleanup_b;
                if (!exit_task(p, RES_TERM_NORMAL, "Scene B")) goto cleanup_b;
                survivors_completed++;
                wake_and_enqueue(procs, 4, &max_wait, false, 0, NULL);
            }
        }

        /* Run deadlock detection and live recovery */
        uint32_t dead[RES_MAX_AGENTS];
        int dcnt = res_detect_wfg(dead, RES_MAX_AGENTS);
        if (dcnt < 0 || dcnt > RES_MAX_AGENTS) {
            fprintf(stderr, "FAIL: BRIDGE Scene B res_detect_wfg invalid count %d\n", dcnt);
            goto cleanup_b;
        }
        if (dcnt > 0) {
            deadlocks_detected++;
            res_agent_meta_t metas[RES_MAX_AGENTS];
            size_t mc = 0;
            for (size_t i = 0; i < 4; ++i) {
                if (procs[i].finished) continue;
                metas[mc].pid = procs[i].task.pid;
                metas[mc].criticality = procs[i].criticality;
                metas[mc].work_done = procs[i].work_done;
                metas[mc].victim_count = 0;
                metas[mc].reversible = false;
                metas[mc].irreversible_tainted = false;
                mc++;
            }
            res_victim_plan_t plan;
            memset(&plan, 0, sizeof(plan));
            if (res_select_victim(dead, (size_t)dcnt, metas, mc, &plan) != AGENTOS_OK) {
                fprintf(stderr, "FAIL: BRIDGE Scene B res_select_victim failed\n");
                goto cleanup_b;
            }
            bridge_proc_t *vp = find_bridge_proc(procs, 4, plan.victim_pid);
            if (!vp || vp->finished) {
                fprintf(stderr, "FAIL: BRIDGE Scene B invalid victim pid %u\n", plan.victim_pid);
                goto cleanup_b;
            }
            vp->victim = true;
            victim_pid = vp->task.pid;
            victims_terminated++;
            if (!exit_task(vp, RES_TERM_VICTIM, "Scene B")) goto cleanup_b;
            wake_and_enqueue(procs, 4, &max_wait, false, 0, NULL);
        }
    }

cleanup_b:
    if (ok && (deadlocks_detected < 1 || victims_terminated != 1 ||
               survivors_completed != 3 || !all_resources_returned(&cfg))) {
        fprintf(stderr,
                "FAIL: BRIDGE Scene B bad recovery (dl=%u victims=%u survivors=%u)\n",
                deadlocks_detected, victims_terminated, survivors_completed);
        ok = false;
    }
    drain_remaining_tasks(procs, 4, "Scene B");
    printf("SCENE-B reactor_deadlock_recovery: %s deadlocks=%u victim_pid=%u "
           "victims=%u survivors=%u max_wait=%llu migrations=%llu\n",
           ok ? "PASS" : "FAIL", deadlocks_detected, victim_pid,
           victims_terminated, survivors_completed,
           (unsigned long long)max_wait, (unsigned long long)g_migrations);

    stop_bridge_threads(procs, 4);
    res_destroy();
    return ok ? 0 : -1;
}

int main(int argc, char **argv) {
    fair_algo_t algo = FAIR_CFS;
    const char *algo_name = "cfs";

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--fair") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Usage: %s [--fair cfs|eevdf|mlfq]\n", argv[0]);
                return 2;
            }
            algo_name = argv[++i];
            if (strcmp(algo_name, "cfs") == 0) {
                algo = FAIR_CFS;
            } else if (strcmp(algo_name, "eevdf") == 0) {
                algo = FAIR_EEVDF;
            } else if (strcmp(algo_name, "mlfq") == 0) {
                algo = FAIR_MLFQ;
            } else {
                fprintf(stderr, "Unknown fair algorithm: %s (use cfs|eevdf|mlfq)\n", algo_name);
                return 2;
            }
        } else {
            fprintf(stderr, "Unknown option: %s\nUsage: %s [--fair cfs|eevdf|mlfq]\n",
                    argv[i], argv[0]);
            return 2;
        }
    }

    printf("=== AgentOS P3+P4 Reactor Crisis Bridge (fair=%s) ===\n", algo_name);
    agentos_engine_init(NULL);
    if (sched_init(BRIDGE_NCPUS, algo) != AGENTOS_OK) {
        fprintf(stderr, "FAIL: BRIDGE sched_init(%d, %s) failed\n", BRIDGE_NCPUS, algo_name);
        agentos_engine_destroy(NULL);
        return 1;
    }

    int rc_a = run_scene_a_priority_inversion();
    int rc_b = -1;
    if (rc_a == 0) {
        rc_b = run_scene_b_deadlock_recover();
    } else {
        fprintf(stderr, "FAIL: BRIDGE skipping Scene B because Scene A failed\n");
    }

    agentos_engine_destroy(NULL);
    if (rc_a == 0 && rc_b == 0) {
        printf("=== BRIDGE ALL PASSED ===\n");
        return 0;
    }
    printf("=== BRIDGE FAILED ===\n");
    return 1;
}
