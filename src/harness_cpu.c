/*
 * AgentOS P3 — N-CPU deterministic harness (INSTRUCTOR-OWNED, DO NOT MODIFY).
 *
 * The coordinator (caller of hcpu_run) owns the logical clock. Each task is a
 * real P2 thread that executes one script step only while granted, and grants
 * are handed out one at a time in ascending CPU order. All handoffs go through
 * one pthread mutex, so runs are deterministic and ThreadSanitizer-visible.
 */
#define _GNU_SOURCE
#include "harness_cpu.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { R_NONE, R_RAN, R_SLEEP, R_AI, R_BLOCK, R_EXIT } hcpu_res_t;

typedef struct {
    task_t         t;
    const char    *pc;            /* script cursor */
    uint64_t       cpu_left;      /* ticks left in the current C token */
    pthread_t      th;
    pthread_cond_t cv;
    bool           granted, abort, started, exited, woken, has_nice, lock_failed;
    hcpu_res_t     res;
    uint64_t       res_arg;
    uint32_t       unlocked_mask; /* locks released during the last step */
    int            blocked_lock;  /* -1 if not blocked */
    int            new_nice;
    uint64_t       wake_tick;     /* sleeping until (UINT64_MAX = not sleeping) */
} hcpu_proc_t;

static struct {
    pthread_mutex_t m;
    pthread_cond_t  coord_cv;
    hcpu_proc_t    *procs;
    size_t          n;
    int             ncpus;
    uint64_t        tick;
    uint64_t        hash;
    char            violation[192];
    bool            violated;
    agentos_mutex_t locks[HCPU_MAX_LOCKS];
} H = { .m = PTHREAD_MUTEX_INITIALIZER, .coord_cv = PTHREAD_COND_INITIALIZER };

static volatile uint64_t hcpu_work_sink;

static void violate(const char *fmt, uint32_t a, uint32_t b) {
    if (H.violated) return;
    H.violated = true;
    snprintf(H.violation, sizeof H.violation, fmt, a, b);
}

static void mix_hash(uint64_t tick, int cpu, uint32_t pid) {
    uint64_t v = (tick << 24) ^ ((uint64_t)cpu << 16) ^ pid;
    H.hash ^= v + 0x9E3779B97F4A7C15ULL + (H.hash << 6) + (H.hash >> 2);
}

static int32_t p2_prio(const sched_attr_t *a) {
    if (a->policy == SCHED_DEADLINE_P) return AGENTOS_PRIO_CRIT_LIFESUPPORT;
    if (a->policy == SCHED_FIFO_P || a->policy == SCHED_RR_P) return a->rt_prio;
    return AGENTOS_PRIO_MIN;
}

static bool cpu_ok(const task_t *t, int cpu) {
    return cpu >= 0 && cpu < H.ncpus && (t->affinity >> cpu) & 1u;
}

/* ---- services exposed to students ---- */

void hcpu_migrate(task_t *t, int dst_cpu) {
    if (!t || !cpu_ok(t, dst_cpu)) {
        violate("hcpu_migrate: pid %u to cpu %u outside affinity/range",
                t ? t->pid : 0, (uint32_t)dst_cpu);
        return;
    }
    t->cpu = dst_cpu;
}

uint64_t hcpu_now(void) { return H.tick; }
uint64_t hcpu_trace_hash(void) { return H.hash; }
const char *hcpu_last_violation(void) { return H.violated ? H.violation : NULL; }

/* ---- task thread ---- */

/* Execute script tokens until one CPU tick is consumed or the task stops.
 * Runs while the coordinator waits, so it may touch only its own proc. */
static hcpu_res_t step(hcpu_proc_t *p) {
    p->unlocked_mask = 0;
    p->has_nice = false;
    for (;;) {
        if (p->cpu_left > 0) {
            p->cpu_left--;
            hcpu_work_sink = hcpu_work_sink * 6364136223846793005ULL + p->t.pid;
            return R_RAN;
        }
        while (*p->pc == ' ') p->pc++;
        char op = *p->pc;
        if (op == '\0' || op == 'X') return R_EXIT;
        char *end;
        long v = strtol(p->pc + 1, &end, 10);
        p->pc = end;
        switch (op) {
        case 'C': p->cpu_left = (uint64_t)v; break;
        case 'S': p->res_arg = (uint64_t)v; return R_SLEEP;
        case 'A': p->res_arg = (uint64_t)v; return R_AI;
        case 'n': p->has_nice = true; p->new_nice = (int)v; break;
        case 'L':
            if (agentos_mutex_trylock(&H.locks[v]) == AGENTOS_ERR_BUSY) {
                p->blocked_lock = (int)v;
                return R_BLOCK;
            }
            break;
        case 'U':
            /* valid_input guarantees we hold it; count only a real release */
            if (agentos_mutex_unlock(&H.locks[v]) == AGENTOS_OK) p->unlocked_mask |= 1u << v;
            break;
        default: return R_EXIT;   /* scripts are validated before the run */
        }
    }
}

/* Aborted run: drop every P2 lock this thread holds so its waiters can return. */
static void release_held_locks(agentos_thread_node_t *node) {
    agentos_lockdep_engine_t *eng = agentos_get_engine();
    for (;;) {
        agentos_wfg_lock(eng);
        agentos_mutex_t *m = node->held_locks_head;
        agentos_wfg_unlock(eng);
        if (!m || agentos_mutex_unlock(m) != AGENTOS_OK) return;
    }
}

static void *proc_main(void *arg) {
    hcpu_proc_t *p = arg;
    char name[32];
    snprintf(name, sizeof name, "task-%u", p->t.pid);
    agentos_thread_node_t *node = NULL;
    agentos_err_t reg = agentos_thread_register(name, p2_prio(&p->t.attr), &node);
    if (reg == AGENTOS_OK) agentos_thread_set_current(node);

    pthread_mutex_lock(&H.m);
    p->t.thread = reg == AGENTOS_OK ? node : NULL;
    p->started = true;
    pthread_cond_signal(&H.coord_cv);
    while (p->t.thread) {
        while (!p->granted) pthread_cond_wait(&p->cv, &H.m);
        p->granted = false;
        if (p->abort) break;
        pthread_mutex_unlock(&H.m);

        hcpu_res_t r = step(p);

        pthread_mutex_lock(&H.m);
        p->res = r;
        pthread_cond_signal(&H.coord_cv);
        if (r == R_EXIT) break;
        if (r == R_BLOCK) {
            /* Block for real inside P2 so its PIP/lockdep see the wait. */
            pthread_mutex_unlock(&H.m);
            agentos_err_t rc = agentos_mutex_lock(&H.locks[p->blocked_lock]);
            pthread_mutex_lock(&H.m);
            p->lock_failed = rc != AGENTOS_OK;
            p->woken = true;
            pthread_cond_signal(&H.coord_cv);
            if (p->abort) break;
        }
    }
    pthread_mutex_unlock(&H.m);
    if (p->t.thread) {
        release_held_locks(node);
        agentos_thread_unregister(node);
    }
    return NULL;
}

/* ---- coordinator helpers (called with H.m held) ---- */

static hcpu_proc_t *proc_of(const task_t *t) {
    if (!t) return NULL;
    hcpu_proc_t *p = (hcpu_proc_t *)(void *)t;   /* task_t is the first member */
    if (p < H.procs || p >= H.procs + H.n) return NULL;
    return p;
}

static hcpu_proc_t *lock_owner(int id) {
    agentos_lockdep_engine_t *eng = agentos_get_engine();
    agentos_wfg_lock(eng);
    agentos_thread_node_t *o = H.locks[id].owner;
    agentos_wfg_unlock(eng);
    for (size_t i = 0; o && i < H.n; ++i)
        if (H.procs[i].t.thread == o) return &H.procs[i];
    return NULL;
}

static bool waiting_in_p2(hcpu_proc_t *p) {
    agentos_lockdep_engine_t *eng = agentos_get_engine();
    agentos_wfg_lock(eng);
    bool w = p->t.thread->waiting_on_lock == &H.locks[p->blocked_lock];
    agentos_wfg_unlock(eng);
    return w;
}

static void make_runnable(hcpu_proc_t *p, int prev_cpu, int flags) {
    p->t.runnable = true;   /* wait_reason kept so ENQ_WAKEUP can see why it slept */
    int c = sched_select_cpu(&p->t, prev_cpu);
    if (!cpu_ok(&p->t, c)) {
        violate("sched_select_cpu: pid %u -> cpu %u outside affinity/range", p->t.pid, (uint32_t)c);
        return;
    }
    p->t.cpu = c;
    sched_enqueue(c, &p->t, flags);
}

static void grant_and_wait(hcpu_proc_t *p) {
    p->res = R_NONE;
    p->granted = true;
    pthread_cond_signal(&p->cv);
    while (p->res == R_NONE) pthread_cond_wait(&H.coord_cv, &H.m);
}

/* A lock with harness-known waiters was released: wait for P2's handoff,
 * requeue the new owner, and let the releaser drop its boost. */
static void handle_unlocks(hcpu_proc_t *rel) {
    for (int id = 0; id < HCPU_MAX_LOCKS; ++id) {
        if (!(rel->unlocked_mask & (1u << id))) continue;
        bool had_waiters = false;
        for (size_t i = 0; i < H.n; ++i)
            if (H.procs[i].blocked_lock == id) had_waiters = true;
        if (!had_waiters) continue;
        hcpu_proc_t *w = NULL;
        while (!w) {
            for (size_t i = 0; i < H.n && !w; ++i)
                if (H.procs[i].blocked_lock == id && H.procs[i].woken) w = &H.procs[i];
            if (!w) pthread_cond_wait(&H.coord_cv, &H.m);
        }
        w->woken = false;
        w->blocked_lock = -1;
        if (w->lock_failed) {
            violate("P2 lock failed for pid %u (lock %u)", w->t.pid, (uint32_t)id);
            return;
        }
        make_runnable(w, w->t.cpu, ENQ_WAKEUP);
        sched_pi_unboost(&rel->t);
    }
}

static void handle_result(hcpu_proc_t *p, int cpu) {
    task_t *t = &p->t;
    if (p->has_nice) {
        sched_attr_t a = t->attr;
        a.nice = p->new_nice;
        sched_setattr(t, &a);
        t->attr = a;
    }
    handle_unlocks(p);
    switch (p->res) {
    case R_SLEEP:
    case R_AI:   /* inference runs on the AI core, not on a CPU: same wait shape as sleep */
        t->runnable = false;
        t->wait_reason = p->res == R_AI ? WAIT_AI : WAIT_SLEEP;
        sched_dequeue(cpu, t, DEQ_SLEEP);
        p->wake_tick = H.tick + 1 + p->res_arg;
        break;
    case R_BLOCK: {
        t->runnable = false;
        t->wait_reason = WAIT_LOCK;
        sched_dequeue(cpu, t, DEQ_SLEEP);
        /* Wait until P2 really queued the waiter (or it already got the lock). */
        pthread_mutex_unlock(&H.m);
        while (!waiting_in_p2(p)) {
            pthread_mutex_lock(&H.m);
            bool done = p->woken;
            pthread_mutex_unlock(&H.m);
            if (done) break;
            sched_yield();
        }
        pthread_mutex_lock(&H.m);
        if (p->lock_failed) {
            violate("P2 lock failed for pid %u (lock %u)", t->pid, (uint32_t)p->blocked_lock);
            break;
        }
        hcpu_proc_t *owner = lock_owner(p->blocked_lock);
        if (owner && owner != p) sched_pi_boost(&owner->t, t);
        break;
    }
    case R_EXIT:
        t->runnable = false;
        t->wait_reason = WAIT_NONE;
        p->exited = true;
        sched_dequeue(cpu, t, DEQ_EXIT);
        break;
    default:
        break;
    }
}

/* Ordering key for the per-CPU pick rule: class first, then RT priority.
 * A PI-boosted task (P2 eff_prio > base_prio) competes as RT at its boosted
 * priority; nice/vruntime order inside the fair class is not checked here. */
static int urgency(const task_t *t) {
    int32_t base = t->thread ? t->thread->base_prio : 0;
    int32_t eff = t->thread ? agentos_thread_get_effective_prio(t->thread) : 0;
    switch (t->attr.policy) {
    case SCHED_DEADLINE_P: return 300;
    case SCHED_FIFO_P:
    case SCHED_RR_P:       return 100 + (eff > base ? eff : t->attr.rt_prio);
    default:
        if (eff > base) return 100 + eff;
        return t->attr.policy == SCHED_IDLE_P ? 0 : 50;
    }
}

/* Returns false (and records why) if the pick breaks the contract. */
static bool check_pick(int cpu, task_t *t, hcpu_proc_t *const picked[]) {
    hcpu_proc_t *p = proc_of(t);
    if (!p) { violate("sched_pick_next(cpu %u): unknown task pointer%u", (uint32_t)cpu, 0); return false; }
    if (!t->runnable) { violate("cpu %u picked non-runnable pid %u", (uint32_t)cpu, t->pid); return false; }
    if (t->cpu != cpu) { violate("cpu %u picked pid %u queued on another cpu", (uint32_t)cpu, t->pid); return false; }
    if (!cpu_ok(t, cpu)) { violate("cpu %u picked pid %u outside its affinity", (uint32_t)cpu, t->pid); return false; }
    for (int c = 0; c < cpu; ++c)
        if (picked[c] == p) { violate("pid %u picked on two cpus (second: %u)", t->pid, (uint32_t)cpu); return false; }
    for (size_t i = 0; i < H.n; ++i) {
        const task_t *o = &H.procs[i].t;
        if (o == t || !o->runnable || o->cpu != cpu) continue;
        /* A DEADLINE task may be skipped: CBS throttles it once its budget is spent. */
        if (o->attr.policy == SCHED_DEADLINE_P) continue;
        if (urgency(o) > urgency(t)) {
            violate("cpu %u picked pid %u over a more urgent runnable task", (uint32_t)cpu, t->pid);
            return false;
        }
    }
    return true;
}

/* Strict script check: every token is op+number (X alone), numbers in range,
 * and each task releases exactly the locks it took, before it ends. */
static bool valid_script(const char *c) {
    uint32_t held = 0;
    for (;;) {
        while (*c == ' ') c++;
        if (*c == '\0') return held == 0;
        char op = *c++;
        if (op == 'X') return held == 0 && (*c == '\0' || *c == ' ');
        if (!strchr("CSALUn", op)) return false;
        bool neg = (*c == '-');
        if (neg && op != 'n') return false;
        if (neg) c++;
        if (*c < '0' || *c > '9') return false;
        char *end;
        long v = strtol(c, &end, 10);
        if (end - c > 6 || (*end != '\0' && *end != ' ')) return false;
        c = end;
        if (neg) v = -v;
        switch (op) {
        case 'C': case 'A': if (v < 1) return false; break;
        case 'n': if (v < -20 || v > 19) return false; break;
        case 'L':
            if (v >= HCPU_MAX_LOCKS || (held >> v) & 1u) return false;
            held |= 1u << v;
            break;
        case 'U':
            if (v >= HCPU_MAX_LOCKS || !((held >> v) & 1u)) return false;
            held &= ~(1u << v);
            break;
        default: break;
        }
    }
}

static bool valid_input(const hcpu_task_spec_t *s, size_t n, int ncpus) {
    if (!s || n == 0 || n >= AGENTOS_MAX_THREADS) return false;
    uint32_t all = (1u << ncpus) - 1u;
    for (size_t i = 0; i < n; ++i) {
        if (!s[i].script || !valid_script(s[i].script)) return false;
        if (s[i].affinity && !(s[i].affinity & all)) return false;
    }
    return true;
}

/* Stop every task thread and join it. Parked threads exit at once and drop
 * their P2 locks; threads blocked inside P2 get the lock handed over, then exit
 * the same way. Scripts are lock-balanced and lockdep panics on cycles, so
 * every wait chain ends at a parked owner and all joins return. */
static void teardown(void) {
    for (size_t i = 0; i < H.n; ++i) {
        hcpu_proc_t *p = &H.procs[i];
        p->abort = true;
        p->granted = true;
        pthread_cond_signal(&p->cv);
    }
    pthread_mutex_unlock(&H.m);
    for (size_t i = 0; i < H.n; ++i) {
        pthread_join(H.procs[i].th, NULL);
        pthread_cond_destroy(&H.procs[i].cv);
    }
    for (int i = 0; i < HCPU_MAX_LOCKS; ++i) agentos_mutex_destroy(&H.locks[i]);
    free(H.procs);
    H.procs = NULL;
    H.n = 0;
}

static int spawn(const hcpu_task_spec_t *specs, size_t n) {
    H.procs = calloc(n, sizeof *H.procs);
    if (!H.procs) return AGENTOS_ERR_NOMEM;
    H.n = n;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1u << 20);
    for (size_t i = 0; i < n; ++i) {
        hcpu_proc_t *p = &H.procs[i];
        p->t.pid = specs[i].pid;
        p->t.attr = specs[i].attr;
        p->t.affinity = specs[i].affinity ? specs[i].affinity : (1u << H.ncpus) - 1u;
        p->t.affinity &= (1u << H.ncpus) - 1u;
        p->t.cpu = -1;
        p->t.arrival_tick = specs[i].arrival;
        p->pc = specs[i].script;
        p->blocked_lock = -1;
        p->wake_tick = UINT64_MAX;
        pthread_cond_init(&p->cv, NULL);
        pthread_create(&p->th, &attr, proc_main, p);
    }
    pthread_attr_destroy(&attr);
    pthread_mutex_lock(&H.m);
    for (size_t i = 0; i < n; ++i)
        while (!H.procs[i].started) pthread_cond_wait(&H.coord_cv, &H.m);
    return AGENTOS_OK;
}

static int run_ticks(uint64_t max_ticks) {
    hcpu_proc_t *last[SCHED_MAX_CPUS] = {0};
    for (H.tick = 0;; H.tick++) {
        size_t live = 0;
        for (size_t i = 0; i < H.n; ++i) live += !H.procs[i].exited;
        if (live == 0) return AGENTOS_OK;
        if (H.tick >= max_ticks) {
            violate("timeout after %u ticks (%u tasks unfinished)", (uint32_t)max_ticks, (uint32_t)live);
            return AGENTOS_ERR_TIMEDOUT;
        }
        for (size_t i = 0; i < H.n; ++i) {
            hcpu_proc_t *p = &H.procs[i];
            if (p->t.arrival_tick == H.tick && !p->exited) {
                sched_task_new(&p->t);
                make_runnable(p, -1, ENQ_NEW);
                if (!H.violated) sched_balance(p->t.cpu, BAL_NEWTASK);
            }
        }
        for (size_t i = 0; i < H.n; ++i) {
            hcpu_proc_t *p = &H.procs[i];
            if (p->wake_tick == H.tick) {
                p->wake_tick = UINT64_MAX;
                make_runnable(p, p->t.cpu, ENQ_WAKEUP);
            }
        }
        for (int c = 0; c < H.ncpus; ++c)
            if (last[c] && last[c]->t.runnable) sched_tick(c, &last[c]->t);
        for (int c = 0; c < H.ncpus; ++c)
            sched_balance(c, last[c] && last[c]->t.runnable ? BAL_PERIODIC : BAL_IDLE);
        if (H.violated) return AGENTOS_ERR_INVALID_ARG;

        hcpu_proc_t *picked[SCHED_MAX_CPUS] = {0};
        for (int c = 0; c < H.ncpus; ++c) {
            task_t *t = sched_pick_next(c);
            if (t && !check_pick(c, t, picked)) return AGENTOS_ERR_INVALID_ARG;
            picked[c] = proc_of(t);
        }
        for (int c = 0; c < H.ncpus; ++c) {
            if (!picked[c]) continue;
            mix_hash(H.tick, c, picked[c]->t.pid);
            grant_and_wait(picked[c]);
            handle_result(picked[c], c);
            if (H.violated) return AGENTOS_ERR_INVALID_ARG;
        }
        memcpy(last, picked, sizeof last);
    }
}

int hcpu_run(int ncpus, fair_algo_t algo, const hcpu_task_spec_t *specs,
             size_t n, uint64_t max_ticks) {
    H.violated = false;
    H.violation[0] = '\0';
    H.hash = 0x9E3779B97F4A7C15ULL;
    H.tick = 0;
    if (ncpus < 1 || ncpus > SCHED_MAX_CPUS) {
        violate("ncpus %u outside 1..%u", (uint32_t)ncpus, SCHED_MAX_CPUS);
        return AGENTOS_ERR_INVALID_ARG;
    }
    if (!valid_input(specs, n, ncpus)) {
        violate("invalid workload (%u tasks, max %u)", (uint32_t)n, AGENTOS_MAX_THREADS - 1);
        return AGENTOS_ERR_INVALID_ARG;
    }
    H.ncpus = ncpus;
    if (sched_init(ncpus, algo) != AGENTOS_OK) {
        violate("sched_init(%u, %u) failed", (uint32_t)ncpus, (uint32_t)algo);
        return AGENTOS_ERR_INVALID_ARG;
    }
    agentos_engine_init(NULL);
    agentos_sched_init(AGENTOS_SCHED_PASSTHROUGH, 0, NULL, 0);
    for (int i = 0; i < HCPU_MAX_LOCKS; ++i) {
        static const char *names[HCPU_MAX_LOCKS] = {
            "L_P3_0", "L_P3_1", "L_P3_2", "L_P3_3", "L_P3_4", "L_P3_5", "L_P3_6", "L_P3_7",
            "L_P3_8", "L_P3_9", "L_P3_10", "L_P3_11", "L_P3_12", "L_P3_13", "L_P3_14", "L_P3_15"};
        agentos_mutex_init(&H.locks[i], names[i], (uint32_t)i);
    }
    int rc = spawn(specs, n);
    if (rc != AGENTOS_OK) return rc;
    for (size_t i = 0; i < n; ++i)
        if (!H.procs[i].t.thread) {
            violate("P2 thread registration failed for pid %u%u", H.procs[i].t.pid, 0);
            rc = AGENTOS_ERR_NOMEM;
        }
    if (rc == AGENTOS_OK) rc = run_ticks(max_ticks);
    teardown();
    return rc;
}
