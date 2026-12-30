/*
 * AgentOS P4 — Dual-mode resource harness (INSTRUCTOR-OWNED, DO NOT MODIFY).
 *
 * Provides:
 *   1. Strict upfront workload & script validation (valid_input / valid_script).
 *   2. Independent 7-point invariant auditor (conservation, zombie zero-hold,
 *      ACTIVE/WAITING request consistency, Banker safety, Claim-RAG acyclicity,
 *      and post-rollback clean state verification).
 *   3. hres_run_controlled(): deterministic logical-clock execution across real
 *      P2 threads using a coordinator mutex/condvar handoff.
 *   4. hres_run_live(): concurrent real-pthread execution across up to 64 P2
 *      threads with monitor-driven deadlock detection and cancel storms.
 *   5. Optional streaming JSON trace output (hres_set_trace_file).
 *
 * Pure standard C11 + POSIX pthreads (zero sleep/usleep/nanosleep calls,
 * zero Linux-only headers).
 */
#define _GNU_SOURCE
#include "harness_res.h"

#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---------------- Internal Types ---------------- */

#define HRES_MAX_EVENTS_CAP 256
#define HRES_EVENT_DETAIL_SZ 64

typedef enum {
    CMD_NONE = 0,
    CMD_STEP,
    CMD_ABORT_TX,  /* Run agentos_tx_cleanup_handler only (rollback) */
    CMD_ABORT_ALL, /* Run TX cleanup (if open) + release all held P2 locks */
    CMD_EXIT
} ctrl_cmd_t;

typedef enum {
    ACT_NONE = 0,
    ACT_WORK,      /* Consumed 1 tick of C<n> */
    ACT_SLEEP,     /* S<n> */
    ACT_AI,        /* A<n> (irreversible) */
    ACT_REQ,       /* R<t>:<q> or B<...> */
    ACT_REL,       /* F<t>:<q> */
    ACT_REL_ALL,   /* F* */
    ACT_LOCK_BLK,  /* Blocked trying to acquire P2 mutex */
    ACT_EXIT       /* X or end of script */
} ctrl_act_t;

typedef struct {
    char     type[24];
    uint32_t pid;
    char     detail[HRES_EVENT_DETAIL_SZ];
} hres_event_t;

typedef struct {
    hres_agent_spec_t    spec;
    size_t               spec_idx;
    const char          *pc;
    const char          *tx_start_pc;
    uint64_t             cpu_left;
    volatile uint64_t    work_sink;
    uint64_t             work_done;
    uint64_t             tx_start_work;
    uint64_t             wake_tick;
    uint64_t             wait_start;
    uint32_t             victim_count;
    uint32_t             held[RES_MAX_TYPES];
    uint32_t             pending_req[RES_MAX_TYPES];
    bool                 arrived;
    bool                 runnable;
    bool                 sleeping;
    bool                 waiting_res;
    bool                 finished;
    bool                 in_tx;
    bool                 reversible;
    bool                 irreversible_tainted;
    hres_outcome_t       outcome;

    pthread_t            th;
    pthread_cond_t       cv;
    bool                 thread_created;
    bool                 started;
    bool                 exited;
    bool                 tx_needs_cleanup;
    bool                 has_cmd;
    ctrl_cmd_t           cmd;
    bool                 cmd_done;
    ctrl_act_t           act;
    uint64_t             act_arg;
    uint32_t             act_vec[RES_MAX_TYPES];
    char                 act_detail[HRES_EVENT_DETAIL_SZ];
    uint32_t             unlocked_mask;
    int                  blocked_lock;
    bool                 woken_lock;
    bool                 lock_failed;

    agentos_thread_node_t *node;
    agentos_tx_journal_t   tx;

    /* Live mode coordination fields (guarded by H.live_m) */
    bool                 live_registered;
    bool                 live_done;
    bool                 live_woken;
    bool                 live_cancel_req;
    bool                 live_rollback_req;
    bool                 live_victim_req;
    bool                 live_pending_action;
} hres_proc_t;

static struct {
    pthread_mutex_t      m;
    pthread_cond_t       coord_cv;
    pthread_mutex_t      mem_m;
    pthread_mutex_t      viol_m;
    pthread_mutex_t      live_m;
    pthread_cond_t       live_cv;
    bool                 live_abort;
    uint32_t             live_done_count;

    const res_config_t  *cfg;
    hres_proc_t         *procs;
    size_t               n;

    _Atomic uint64_t     tick;
    uint64_t             hash;
    _Atomic bool         violated;
    char                 violation[256];

    agentos_mutex_t      locks[HRES_MAX_LOCKS];
    uint32_t             station_mem[HRES_STATE_SLOTS];

    /* Wait latency samples */
    uint64_t            *wait_samples;
    size_t               wait_count;
    size_t               wait_cap;

    /* Per-tick trace scratch */
    hres_event_t        *events;
    size_t               event_count;
    size_t               event_cap;
    uint32_t             tick_deadlocked[RES_MAX_AGENTS];
    size_t               tick_deadlocked_count;
    bool                 tick_has_plan;       /* res_select_victim answered this tick */
    bool                 tick_recovered;      /* ...and the harness applied that plan */
    res_victim_plan_t    tick_plan;

    /* JSON trace output */
    size_t               trace_event_start;   /* events already written this tick */
    char                 trace_path[512];
    char                 trace_scenario[128];
    FILE                *trace_fp;
    bool                 trace_first_frame;
} H = {
    .m      = PTHREAD_MUTEX_INITIALIZER,
    .coord_cv = PTHREAD_COND_INITIALIZER,
    .mem_m  = PTHREAD_MUTEX_INITIALIZER,
    .viol_m = PTHREAD_MUTEX_INITIALIZER,
    .live_m = PTHREAD_MUTEX_INITIALIZER,
    .live_cv = PTHREAD_COND_INITIALIZER
};

/* ---------------- Utility Helpers ---------------- */

static void violate(const char *msg) {
    pthread_mutex_lock(&H.viol_m);
    if (!atomic_load_explicit(&H.violated, memory_order_relaxed)) {
        snprintf(H.violation, sizeof(H.violation), "%s", msg ? msg : "contract violation");
        atomic_store_explicit(&H.violated, true, memory_order_release);
    }
    pthread_mutex_unlock(&H.viol_m);
}

static void violate_fmt(const char *msg, uint32_t a, uint32_t b) {
    char buf[256];
    snprintf(buf, sizeof(buf), msg, a, b);
    violate(buf);
}

static void mix_hash(uint64_t tick, uint32_t pid, const char *tag, const char *detail) {
    uint64_t v = (tick << 20) ^ ((uint64_t)pid << 8);
    for (const char *s = tag; s && *s; ++s) {
        v = (v * 131ULL) ^ (uint64_t)(unsigned char)*s;
    }
    for (const char *s = detail; s && *s; ++s) {
        v = (v * 131ULL) ^ (uint64_t)(unsigned char)*s;
    }
    H.hash ^= v + 0x9E3779B97F4A7C15ULL + (H.hash << 6) + (H.hash >> 2);
}

static void hres_now_ts(struct timespec *ts) {
    (void)clock_gettime(CLOCK_REALTIME, ts);
}

static uint64_t timespec_diff_ms(const struct timespec *a, const struct timespec *b) {
    if (b->tv_sec < a->tv_sec || (b->tv_sec == a->tv_sec && b->tv_nsec <= a->tv_nsec)) {
        return 0;
    }
    uint64_t ds = (uint64_t)(b->tv_sec - a->tv_sec);
    int64_t dns = (int64_t)b->tv_nsec - (int64_t)a->tv_nsec;
    if (dns < 0) {
        ds -= 1;
        dns += 1000000000L;
    }
    return ds * 1000ULL + (uint64_t)dns / 1000000ULL;
}

static void timespec_add_ms(struct timespec *ts, uint64_t add_ms) {
    uint64_t ns = (uint64_t)ts->tv_nsec + (add_ms % 1000ULL) * 1000000ULL;
    ts->tv_sec += (time_t)(add_ms / 1000ULL + ns / 1000000000ULL);
    ts->tv_nsec = (long)(ns % 1000000000ULL);
}

static const char *policy_name(res_policy_t pol) {
    switch (pol) {
    case RES_POLICY_NONE:                return "NONE";
    case RES_POLICY_PREVENT_ORDER:       return "PREVENT_ORDER";
    case RES_POLICY_PREVENT_ALL_OR_NONE: return "PREVENT_ALL_OR_NONE";
    case RES_POLICY_AVOID_BANKER:        return "AVOID_BANKER";
    case RES_POLICY_AVOID_CLAIM_RAG:     return "AVOID_CLAIM_RAG";
    case RES_POLICY_DETECT_RECOVER:      return "DETECT_RECOVER";
    default:                             return "UNKNOWN";
    }
}

static const char *agent_state_name(res_agent_state_t st) {
    switch (st) {
    case RES_AGENT_ACTIVE:     return "ACTIVE";
    case RES_AGENT_WAITING:    return "WAITING";
    case RES_AGENT_TERMINATED: return "TERMINATED";
    default:                   return "UNKNOWN";
    }
}

static int cmp_u64(const void *pa, const void *pb) {
    uint64_t a = *(const uint64_t *)pa;
    uint64_t b = *(const uint64_t *)pb;
    if (a < b) return -1;
    if (a > b) return 1;
    return 0;
}

static void record_wait_sample(uint64_t ticks) {
    if (H.wait_count == H.wait_cap) {
        size_t ncap = H.wait_cap ? H.wait_cap * 2 : 64;
        uint64_t *tmp = realloc(H.wait_samples, ncap * sizeof(*tmp));
        if (!tmp) return;
        H.wait_samples = tmp;
        H.wait_cap = ncap;
    }
    H.wait_samples[H.wait_count++] = ticks;
}

static void emit_event(const char *type, uint32_t pid, const char *detail) {
    mix_hash(atomic_load(&H.tick), pid, type, detail ? detail : "");
    if (!H.trace_fp) return;
    if (H.event_count == H.event_cap) {
        size_t ncap = H.event_cap ? H.event_cap * 2 : 32;
        if (ncap > HRES_MAX_EVENTS_CAP) {
            return;
        }
        hres_event_t *tmp = realloc(H.events, ncap * sizeof(*tmp));
        if (!tmp) return;
        H.events = tmp;
        H.event_cap = ncap;
    }
    hres_event_t *ev = &H.events[H.event_count++];
    snprintf(ev->type, sizeof(ev->type), "%s", type ? type : "");
    ev->pid = pid;
    snprintf(ev->detail, sizeof(ev->detail), "%s", detail ? detail : "");
}

static hres_proc_t *find_proc(uint32_t pid) {
    if (pid == 0) return NULL;
    for (size_t i = 0; i < H.n; ++i) {
        if (H.procs[i].spec.pid == pid) return &H.procs[i];
    }
    return NULL;
}

static int cmp_proc_order_idx(const void *pa, const void *pb) {
    size_t ia = *(const size_t *)pa;
    size_t ib = *(const size_t *)pb;
    if (H.procs[ia].spec.pid < H.procs[ib].spec.pid) return -1;
    if (H.procs[ia].spec.pid > H.procs[ib].spec.pid) return 1;
    return 0;
}

static uint64_t sum_held(const uint32_t held[RES_MAX_TYPES], uint32_t nt) {
    uint64_t s = 0;
    for (uint32_t r = 0; r < nt; ++r) s += held[r];
    return s;
}

/* ---------------- Exposed Harness Services ---------------- */

uint64_t hres_now(void) {
    return atomic_load(&H.tick);
}

uint64_t hres_trace_hash(void) {
    return H.hash;
}

const char *hres_last_violation(void) {
    return atomic_load_explicit(&H.violated, memory_order_acquire) ? H.violation : NULL;
}

void hres_set_trace_file(const char *path, const char *scenario_name) {
    if (!path || path[0] == '\0') {
        H.trace_path[0] = '\0';
        H.trace_scenario[0] = '\0';
        return;
    }
    snprintf(H.trace_path, sizeof(H.trace_path), "%s", path);
    snprintf(H.trace_scenario, sizeof(H.trace_scenario), "%s",
             scenario_name ? scenario_name : "unnamed");
}

/* ---------------- JSON Trace Emitter ---------------- */

static void json_write_escaped(FILE *fp, const char *s) {
    fputc('"', fp);
    for (; s && *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            fputc('\\', fp);
            fputc((int)c, fp);
        } else if (c == '\n') {
            fputs("\\n", fp);
        } else if (c == '\r') {
            fputs("\\r", fp);
        } else if (c == '\t') {
            fputs("\\t", fp);
        } else if (c < 0x20) {
            fprintf(fp, "\\u%04x", (unsigned)c);
        } else {
            fputc((int)c, fp);
        }
    }
    fputc('"', fp);
}

static void trace_open(const res_config_t *cfg) {
    H.trace_fp = NULL;
    H.trace_first_frame = true;
    if (H.trace_path[0] == '\0') return;

    FILE *fp = fopen(H.trace_path, "wb");
    if (!fp) {
        fprintf(stderr, "WARNING: could not open trace file '%s' (ensure parent directory exists)\n",
                H.trace_path);
        return;
    }

    H.trace_fp = fp;
    fputs("{\n", fp);
    fputs("  \"schema_version\": 1,\n", fp);
    fputs("  \"source\": \"student_c_harness\",\n", fp);
    fputs("  \"scenario\": ", fp);
    json_write_escaped(fp, H.trace_scenario);
    fputs(",\n", fp);
    fputs("  \"policy\": ", fp);
    json_write_escaped(fp, policy_name(cfg->policy));
    fputs(",\n", fp);
    fprintf(fp, "  \"max_rollbacks_per_agent\": %u,\n", cfg->max_rollbacks_per_agent);

    fputs("  \"types\": [", fp);
    for (uint32_t r = 0; r < cfg->num_types; ++r) {
        if (r > 0) fputc(',', fp);
        fprintf(fp, "{\"id\":%u,\"name\":", r);
        json_write_escaped(fp, cfg->types[r].name);
        fprintf(fp, ",\"total\":%u,\"order_rank\":%u}",
                cfg->types[r].total, cfg->types[r].order_rank);
    }
    fputs("],\n", fp);

    fputs("  \"agents\": [", fp);
    for (size_t i = 0; i < H.n; ++i) {
        const hres_agent_spec_t *sp = &H.procs[i].spec;
        if (i > 0) fputc(',', fp);
        fprintf(fp, "{\"pid\":%u,\"name\":", sp->pid);
        json_write_escaped(fp, sp->name ? sp->name : "");
        fprintf(fp, ",\"criticality\":%d,\"max\":[", sp->criticality);
        for (uint32_t r = 0; r < cfg->num_types; ++r) {
            if (r > 0) fputc(',', fp);
            fprintf(fp, "%u", sp->has_max_claim ? sp->max_claim[r] : 0u);
        }
        fputs("]}", fp);
    }
    fputs("],\n", fp);
    fputs("  \"frames\": [\n", fp);
}

static void trace_close(const hres_run_stats_t *st) {
    if (!H.trace_fp) {
        H.trace_path[0] = '\0';
        H.trace_scenario[0] = '\0';
        return;
    }
    FILE *fp = H.trace_fp;
    fprintf(fp, "\n  ],\n");
    fprintf(fp,
            "  \"stats\": {\"ticks\":%llu,\"completed\":%u,\"denied\":%u,"
            "\"victims_terminated\":%u,\"victims_rolled_back\":%u,"
            "\"deadlocks_detected\":%u,\"total_victim_cost\":%lld}\n}\n",
            (unsigned long long)st->ticks,
            st->completed,
            st->denied,
            st->victims_terminated,
            st->victims_rolled_back,
            st->deadlocks_detected,
            (long long)st->total_victim_cost);
    fclose(fp);
    H.trace_fp = NULL;
    H.trace_path[0] = '\0';
    H.trace_scenario[0] = '\0';
}

/* ---------------- Safe-Sequence Witness Verification ----------------
 *
 * Verifies a caller-supplied safe sequence witness against a snapshot without
 * searching for a sequence or building a Claim-RAG graph. Full avoidance
 * correctness is verified by the private grading suite.
 */
static bool verify_safe_witness(const res_snapshot_t *snap,
                                const uint32_t *seq, size_t len) {
    const uint32_t nt = snap->num_types;
    size_t live_count = 0;
    for (uint32_t i = 0; i < snap->num_agents; ++i) {
        if (snap->states[i] == RES_AGENT_TERMINATED) continue;
        live_count++;
        for (uint32_t r = 0; r < nt; ++r) {
            if (snap->allocation[i][r] > snap->max_claim[i][r]) {
                return false;
            }
        }
    }
    if (len != live_count) return false;
    if (live_count == 0) return true;
    if (!seq) return false;

    uint64_t work[RES_MAX_TYPES];
    for (uint32_t r = 0; r < nt; ++r) work[r] = snap->available[r];

    bool seen[RES_MAX_AGENTS] = {false};
    for (size_t k = 0; k < len; ++k) {
        uint32_t pid = seq[k];
        uint32_t idx = snap->num_agents;
        for (uint32_t i = 0; i < snap->num_agents; ++i) {
            if (snap->pids[i] == pid && snap->states[i] != RES_AGENT_TERMINATED) {
                idx = i;
                break;
            }
        }
        if (idx >= snap->num_agents || seen[idx]) return false;
        seen[idx] = true;
        for (uint32_t r = 0; r < nt; ++r) {
            uint32_t need = snap->max_claim[idx][r] - snap->allocation[idx][r];
            if (need > work[r]) return false;
        }
        for (uint32_t r = 0; r < nt; ++r) {
            work[r] += snap->allocation[idx][r];
        }
    }
    return true;
}

/*
 * Writes one JSON frame. On a deadlock tick two frames share the same tick:
 *   1. "DEADLOCK"  - state while the agents are still stuck (before recovery)
 *   2. "RECOVERED" - state after the student's victim plan was applied
 * "SAFE"/"UNSAFE" are used only by the AVOID_* policies, which really check
 * safety; the other policies report "RUNNING" while nobody is waiting.
 */
static void trace_emit_frame(const res_config_t *cfg, bool force_stall) {
    if (!H.trace_fp) return;

    res_snapshot_t snap;
    if (res_snapshot(&snap) != AGENTOS_OK) return;

    uint32_t safe_seq[RES_MAX_AGENTS];
    size_t safe_len = 0;
    bool safe_ok = true;
    const char *label = "RUNNING";

    bool any_waiting = false;
    bool all_done = (snap.num_agents == H.n);
    for (uint32_t i = 0; i < snap.num_agents; ++i) {
        if (snap.states[i] == RES_AGENT_WAITING) any_waiting = true;
        if (snap.states[i] != RES_AGENT_TERMINATED) all_done = false;
    }

    if (H.tick_recovered) {
        label = "RECOVERED";
    } else if (H.tick_deadlocked_count > 0) {
        label = "DEADLOCK";
    } else if (force_stall) {
        label = "STALL";
    } else if (cfg->policy == RES_POLICY_AVOID_BANKER) {
        safe_ok = res_check_safe(safe_seq, &safe_len) &&
                  verify_safe_witness(&snap, safe_seq, safe_len);
        if (!safe_ok) safe_len = 0;
        label = safe_ok ? "SAFE" : "UNSAFE";
    } else if (cfg->policy == RES_POLICY_AVOID_CLAIM_RAG) {
        safe_ok = res_check_safe(NULL, NULL);
        label = safe_ok ? "SAFE" : "UNSAFE";
    } else if (any_waiting) {
        label = "WAITING";
    } else if (all_done) {
        label = "DONE";
    }

    FILE *fp = H.trace_fp;
    if (!H.trace_first_frame) fputs(",\n", fp);
    H.trace_first_frame = false;

    fprintf(fp, "    {\"tick\":%llu,\"state_label\":",
            (unsigned long long)atomic_load(&H.tick));
    json_write_escaped(fp, label);

    fputs(",\"available\":[", fp);
    for (uint32_t r = 0; r < snap.num_types; ++r) {
        if (r > 0) fputc(',', fp);
        fprintf(fp, "%u", snap.available[r]);
    }
    fputs("],\"agents\":[", fp);
    for (uint32_t i = 0; i < snap.num_agents; ++i) {
        if (i > 0) fputc(',', fp);
        const hres_proc_t *p = find_proc(snap.pids[i]);
        fprintf(fp, "{\"pid\":%u,\"state\":", snap.pids[i]);
        json_write_escaped(fp, agent_state_name(snap.states[i]));
        fputs(",\"alloc\":[", fp);
        for (uint32_t r = 0; r < snap.num_types; ++r) {
            if (r > 0) fputc(',', fp);
            fprintf(fp, "%u", snap.allocation[i][r]);
        }
        fputs("],\"req\":[", fp);
        for (uint32_t r = 0; r < snap.num_types; ++r) {
            if (r > 0) fputc(',', fp);
            fprintf(fp, "%u", snap.request[i][r]);
        }
        fprintf(fp,
                "],\"work_done\":%llu,\"victim_count\":%u,"
                "\"reversible\":%s,\"tainted\":%s}",
                (unsigned long long)(p ? p->work_done : 0),
                p ? p->victim_count : 0u,
                (p && p->in_tx && !p->irreversible_tainted) ? "true" : "false",
                (p && p->irreversible_tainted) ? "true" : "false");
    }

    fputs("],\"safe_sequence\":[", fp);
    if (cfg->policy == RES_POLICY_AVOID_BANKER && safe_ok) {
        for (size_t k = 0; k < safe_len; ++k) {
            if (k > 0) fputc(',', fp);
            fprintf(fp, "%u", safe_seq[k]);
        }
    }
    /* Once recovery ran, nobody is deadlocked any more. */
    fputs("],\"deadlocked\":[", fp);
    for (size_t k = 0; !H.tick_recovered && k < H.tick_deadlocked_count; ++k) {
        if (k > 0) fputc(',', fp);
        fprintf(fp, "%u", H.tick_deadlocked[k]);
    }
    fputc(']', fp);
    if (H.tick_has_plan) {
        /* Exactly what the student's res_select_victim returned. */
        fprintf(fp, ",\"recovery\":{\"victim\":%u,\"action\":\"%s\",\"computed_cost\":%lld,"
                    "\"deadlocked\":[",
                H.tick_plan.victim_pid,
                H.tick_plan.action == RES_RECOVER_ROLLBACK ? "ROLLBACK"
                : H.tick_plan.action == RES_RECOVER_TERMINATE ? "TERMINATE" : "INVALID",
                (long long)H.tick_plan.computed_cost);
        for (size_t k = 0; k < H.tick_deadlocked_count; ++k) {
            if (k > 0) fputc(',', fp);
            fprintf(fp, "%u", H.tick_deadlocked[k]);
        }
        fputs("]}", fp);
    }
    fputs(",\"events\":[", fp);
    for (size_t k = H.trace_event_start; k < H.event_count; ++k) {
        if (k > H.trace_event_start) fputc(',', fp);
        fputs("{\"type\":", fp);
        json_write_escaped(fp, H.events[k].type);
        fprintf(fp, ",\"pid\":%u,\"detail\":", H.events[k].pid);
        json_write_escaped(fp, H.events[k].detail);
        fputc('}', fp);
    }
    fputs("]}", fp);
    H.trace_event_start = H.event_count;
}

/* ---------------- 7-Point Invariant Auditor ---------------- */

static bool audit_invariants(const res_config_t *cfg, bool check_avoidance,
                             uint32_t rollback_pid) {
    res_snapshot_t snap;
    if (res_snapshot(&snap) != AGENTOS_OK) {
        violate("invariant 1: res_snapshot failed");
        return false;
    }
    if (snap.num_types != cfg->num_types || snap.num_agents > RES_MAX_AGENTS) {
        violate("invariant 1: snapshot num_types/num_agents mismatch");
        return false;
    }

    for (uint32_t r = 0; r < snap.num_types; ++r) {
        if (snap.total[r] != cfg->types[r].total) {
            violate_fmt("invariant 2: total[%u] mutated to %u", r, snap.total[r]);
            return false;
        }
        if (snap.available[r] > snap.total[r]) {
            violate_fmt("invariant 2: available[%u]=%u exceeds total", r, snap.available[r]);
            return false;
        }
        uint64_t sum = 0;
        for (uint32_t i = 0; i < snap.num_agents; ++i) {
            sum += snap.allocation[i][r];
        }
        if ((uint64_t)snap.available[r] + sum != (uint64_t)snap.total[r]) {
            violate_fmt("invariant 2: conservation broken on type %u (avail=%u)",
                        r, snap.available[r]);
            return false;
        }
    }

    for (uint32_t i = 0; i < snap.num_agents; ++i) {
        uint64_t alloc_sum = sum_held(snap.allocation[i], snap.num_types);
        uint64_t req_sum = sum_held(snap.request[i], snap.num_types);
        if (snap.states[i] == RES_AGENT_TERMINATED) {
            if (alloc_sum != 0 || req_sum != 0) {
                violate_fmt("invariant 3: terminated zombie pid %u holds nonzero alloc/req (%u)",
                            snap.pids[i], (uint32_t)(alloc_sum + req_sum));
                return false;
            }
        } else if (snap.states[i] == RES_AGENT_ACTIVE) {
            if (req_sum != 0) {
                violate_fmt("invariant 4: active pid %u has nonzero request (%u)",
                            snap.pids[i], (uint32_t)req_sum);
                return false;
            }
        } else if (snap.states[i] == RES_AGENT_WAITING) {
            if (req_sum == 0) {
                violate_fmt("invariant 4: waiting pid %u has all-zero request (%u)",
                            snap.pids[i], 0u);
                return false;
            }
        } else {
            violate_fmt("invariant 4: invalid agent state for pid %u (%u)",
                        snap.pids[i], (uint32_t)snap.states[i]);
            return false;
        }
    }

    if (check_avoidance && cfg->policy == RES_POLICY_AVOID_BANKER) {
        uint32_t witness[RES_MAX_AGENTS];
        size_t wlen = 0;
        if (!res_check_safe(witness, &wlen) ||
            !verify_safe_witness(&snap, witness, wlen)) {
            violate("invariant 5: unsafe state or invalid safe-sequence witness under AVOID_BANKER");
            return false;
        }
    }
    if (check_avoidance && cfg->policy == RES_POLICY_AVOID_CLAIM_RAG) {
        for (uint32_t r = 0; r < snap.num_types; ++r) {
            if (snap.total[r] != 1) {
                violate("invariant 6: non-single-instance type under AVOID_CLAIM_RAG");
                return false;
            }
        }
        for (uint32_t i = 0; i < snap.num_agents; ++i) {
            if (snap.states[i] == RES_AGENT_TERMINATED) continue;
            for (uint32_t r = 0; r < snap.num_types; ++r) {
                if (snap.allocation[i][r] > snap.max_claim[i][r]) {
                    violate("invariant 6: allocation exceeds claim under AVOID_CLAIM_RAG");
                    return false;
                }
            }
        }
        if (!res_check_safe(NULL, NULL)) {
            violate("invariant 6: unsafe Claim-RAG state under AVOID_CLAIM_RAG");
            return false;
        }
    }

    if (rollback_pid != 0) {
        bool found = false;
        for (uint32_t i = 0; i < snap.num_agents; ++i) {
            if (snap.pids[i] != rollback_pid) continue;
            found = true;
            uint64_t alloc_sum = sum_held(snap.allocation[i], snap.num_types);
            uint64_t req_sum = sum_held(snap.request[i], snap.num_types);
            if (snap.states[i] != RES_AGENT_ACTIVE || alloc_sum != 0 || req_sum != 0) {
                violate_fmt("invariant 7: post-rollback pid %u dirty (state=%u)",
                            rollback_pid, (uint32_t)snap.states[i]);
                return false;
            }
            break;
        }
        if (!found) {
            violate_fmt("invariant 7: rolled-back pid %u missing from snapshot (%u)",
                        rollback_pid, 0u);
            return false;
        }
    }

    return true;
}

/* ---------------- Upfront Script & Input Validator ---------------- */

static bool parse_uint_token(const char **pp, uint64_t max_val, uint64_t *out) {
    const char *p = *pp;
    if (*p < '0' || *p > '9') return false;
    uint64_t val = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
        if (++digits > 10) return false;
        val = val * 10ULL + (uint64_t)(*p - '0');
        if (val > max_val) return false;
        p++;
    }
    *pp = p;
    *out = val;
    return true;
}

static bool valid_script(const res_config_t *cfg, const char *s) {
    uint32_t locks_held = 0;
    uint32_t tx_locks_held = 0;
    uint64_t held_sim[RES_MAX_TYPES] = {0};
    bool in_tx = false;
    const char *c = s;

    for (;;) {
        while (*c == ' ') c++;
        if (*c == '\0') {
            if (in_tx) { violate("invalid script: unclosed T[ block"); return false; }
            if (locks_held != 0) { violate("invalid script: unbalanced P2 locks"); return false; }
            for (uint32_t r = 0; r < cfg->num_types; ++r) {
                if (held_sim[r] != 0) {
                    violate("invalid script: unreleased station resources at end");
                    return false;
                }
            }
            return true;
        }

        if (c[0] == 'T' && c[1] == '[') {
            c += 2;
            if (*c != '\0' && *c != ' ') {
                violate("invalid script: unexpected char after T[");
                return false;
            }
            if (in_tx) {
                violate("invalid script: nested T[ is forbidden");
                return false;
            }
            for (uint32_t r = 0; r < cfg->num_types; ++r) {
                if (held_sim[r] != 0) {
                    violate("invalid script: cannot enter T[ while holding station resources");
                    return false;
                }
            }
            in_tx = true;
            tx_locks_held = 0;
            continue;
        }

        if (*c == ']') {
            c++;
            if (*c != '\0' && *c != ' ') {
                violate("invalid script: unexpected char after ]");
                return false;
            }
            if (!in_tx) {
                violate("invalid script: stray ] without open T[");
                return false;
            }
            in_tx = false;
            tx_locks_held = 0;
            continue;
        }

        if (*c == 'X') {
            c++;
            while (*c == ' ') c++;
            if (*c != '\0') {
                violate("invalid script: tokens after X are forbidden");
                return false;
            }
            if (in_tx) { violate("invalid script: X inside open T["); return false; }
            if (locks_held != 0) { violate("invalid script: P2 locks held at X"); return false; }
            for (uint32_t r = 0; r < cfg->num_types; ++r) {
                if (held_sim[r] != 0) {
                    violate("invalid script: station resources held at X");
                    return false;
                }
            }
            return true;
        }

        if (c[0] == 'F' && c[1] == '*') {
            c += 2;
            if (*c != '\0' && *c != ' ') {
                violate("invalid script: unexpected char after F*");
                return false;
            }
            uint64_t total_held = 0;
            for (uint32_t r = 0; r < cfg->num_types; ++r) total_held += held_sim[r];
            if (total_held == 0) {
                violate("invalid script: F* with zero statically held resources");
                return false;
            }
            memset(held_sim, 0, sizeof(held_sim));
            continue;
        }

        char op = *c++;
        uint64_t a = 0, b = 0;

        switch (op) {
        case 'C':
        case 'A':
            if (!parse_uint_token(&c, 1000000ULL, &a) || a < 1 || (*c != '\0' && *c != ' ')) {
                violate("invalid script: bad C/A duration");
                return false;
            }
            break;
        case 'S':
            if (!parse_uint_token(&c, 1000000ULL, &a) || (*c != '\0' && *c != ' ')) {
                violate("invalid script: bad S duration");
                return false;
            }
            break;
        case 'L':
            if (!parse_uint_token(&c, HRES_MAX_LOCKS - 1, &a) || (*c != '\0' && *c != ' ')) {
                violate("invalid script: bad L lock id");
                return false;
            }
            if ((locks_held >> a) & 1u) {
                violate("invalid script: double lock on same P2 mutex");
                return false;
            }
            locks_held |= (1u << a);
            if (in_tx) tx_locks_held |= (1u << a);
            break;
        case 'U':
            if (!parse_uint_token(&c, HRES_MAX_LOCKS - 1, &a) || (*c != '\0' && *c != ' ')) {
                violate("invalid script: bad U lock id");
                return false;
            }
            if (!((locks_held >> a) & 1u)) {
                violate("invalid script: unlock of unheld P2 mutex");
                return false;
            }
            if (in_tx && !((tx_locks_held >> a) & 1u)) {
                violate("invalid script: unlock inside T[ of lock acquired outside T[");
                return false;
            }
            locks_held &= ~(1u << a);
            tx_locks_held &= ~(1u << a);
            break;
        case 'R':
            if (!parse_uint_token(&c, cfg->num_types - 1, &a) || *c != ':') {
                violate("invalid script: bad R type id");
                return false;
            }
            c++;
            if (!parse_uint_token(&c, cfg->types[a].total, &b) || b < 1 ||
                (*c != '\0' && *c != ' ')) {
                violate("invalid script: bad R quantity");
                return false;
            }
            if (held_sim[a] > UINT64_MAX - b) {
                violate("invalid script: R quantity overflow");
                return false;
            }
            held_sim[a] += b;
            break;
        case 'B': {
            uint32_t seen_mask = 0;
            for (;;) {
                if (!parse_uint_token(&c, cfg->num_types - 1, &a) || *c != ':') {
                    violate("invalid script: bad B type id");
                    return false;
                }
                if ((seen_mask >> a) & 1u) {
                    violate("invalid script: duplicate resource type in B token");
                    return false;
                }
                seen_mask |= (1u << a);
                c++;
                if (!parse_uint_token(&c, cfg->types[a].total, &b) || b < 1) {
                    violate("invalid script: bad B quantity");
                    return false;
                }
                if (held_sim[a] > UINT64_MAX - b) {
                    violate("invalid script: B quantity overflow");
                    return false;
                }
                held_sim[a] += b;
                if (*c == ',') {
                    c++;
                    continue;
                }
                if (*c == '\0' || *c == ' ') break;
                violate("invalid script: bad separator in B token");
                return false;
            }
            break;
        }
        case 'F':
            if (!parse_uint_token(&c, cfg->num_types - 1, &a) || *c != ':') {
                violate("invalid script: bad F type id");
                return false;
            }
            c++;
            if (!parse_uint_token(&c, RES_MAX_INSTANCES * 100ULL, &b) || b < 1 ||
                (*c != '\0' && *c != ' ')) {
                violate("invalid script: bad F quantity");
                return false;
            }
            if (b > held_sim[a]) {
                violate("invalid script: F releases more units than statically held");
                return false;
            }
            held_sim[a] -= b;
            break;
        case 'W':
            if (!in_tx) {
                violate("invalid script: W<slot>:<val> only allowed inside T[... ]");
                return false;
            }
            if (!parse_uint_token(&c, HRES_STATE_SLOTS - 1, &a) || *c != ':') {
                violate("invalid script: bad W slot");
                return false;
            }
            c++;
            if (!parse_uint_token(&c, UINT32_MAX, &b) || (*c != '\0' && *c != ' ')) {
                violate("invalid script: bad W value");
                return false;
            }
            break;
        default:
            violate("invalid script: unknown opcode");
            return false;
        }
    }
}

static bool valid_input(const res_config_t *cfg, const hres_agent_spec_t *specs, size_t n) {
    if (!cfg || !specs || n == 0 || n > RES_MAX_AGENTS ||
        cfg->num_types == 0 || cfg->num_types > RES_MAX_TYPES) {
        violate("invalid input: bad cfg/specs/n/num_types bounds");
        return false;
    }
    for (uint32_t r = 0; r < cfg->num_types; ++r) {
        if (cfg->types[r].total == 0 || cfg->types[r].total > RES_MAX_INSTANCES) {
            violate("invalid input: resource total out of 1..RES_MAX_INSTANCES");
            return false;
        }
    }
    for (size_t i = 0; i < n; ++i) {
        if (specs[i].pid == 0) {
            violate("invalid input: zero PID forbidden");
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            if (specs[i].pid == specs[j].pid) {
                violate("invalid input: duplicate PID");
                return false;
            }
        }
        if (specs[i].criticality < 1 || specs[i].criticality > 100) {
            violate("invalid input: criticality must be in 1..100");
            return false;
        }
        if (!specs[i].script) {
            violate("invalid input: NULL script pointer");
            return false;
        }
        if (!valid_script(cfg, specs[i].script)) {
            return false;
        }
    }
    return true;
}

/* ---------------- P2 Lock Helpers ---------------- */

static uint32_t held_lock_mask(const hres_proc_t *p) {
    uint32_t mask = 0;
    agentos_lockdep_engine_t *eng = agentos_get_engine();
    agentos_wfg_lock(eng);
    for (int id = 0; id < HRES_MAX_LOCKS; ++id) {
        if (H.locks[id].owner == p->node) mask |= (1u << id);
    }
    agentos_wfg_unlock(eng);
    return mask;
}

static void release_held_locks(agentos_thread_node_t *node) {
    if (!node) return;
    agentos_lockdep_engine_t *eng = agentos_get_engine();
    for (;;) {
        agentos_wfg_lock(eng);
        agentos_mutex_t *m = node->held_locks_head;
        agentos_wfg_unlock(eng);
        if (!m || agentos_mutex_unlock(m) != AGENTOS_OK) return;
    }
}

static bool waiting_in_p2(hres_proc_t *p) {
    agentos_lockdep_engine_t *eng = agentos_get_engine();
    agentos_wfg_lock(eng);
    bool w = p->node && p->blocked_lock >= 0 &&
             p->node->waiting_on_lock == &H.locks[p->blocked_lock];
    agentos_wfg_unlock(eng);
    return w;
}

static void reset_globals_for_run(const res_config_t *cfg, size_t n) {
    H.cfg = cfg;
    H.n = n;
    atomic_store(&H.tick, 0);
    H.hash = 0x9E3779B97F4A7C15ULL;
    atomic_store(&H.violated, false);
    H.violation[0] = '\0';
    memset(H.station_mem, 0, sizeof(H.station_mem));
    H.wait_count = 0;
    H.event_count = 0;
    H.trace_event_start = 0;
    H.tick_deadlocked_count = 0;
    H.tick_has_plan = false;
    H.tick_recovered = false;
    H.live_abort = false;
    H.live_done_count = 0;
}

static void init_p2_locks(void) {
    static const char *names[HRES_MAX_LOCKS] = {
        "L_P4_0", "L_P4_1", "L_P4_2", "L_P4_3", "L_P4_4", "L_P4_5", "L_P4_6", "L_P4_7",
        "L_P4_8", "L_P4_9", "L_P4_10", "L_P4_11", "L_P4_12", "L_P4_13", "L_P4_14", "L_P4_15"
    };
    for (int i = 0; i < HRES_MAX_LOCKS; ++i) {
        agentos_mutex_init(&H.locks[i], names[i], (uint32_t)i);
    }
}

static void destroy_p2_locks(void) {
    for (int i = 0; i < HRES_MAX_LOCKS; ++i) {
        agentos_mutex_destroy(&H.locks[i]);
    }
}

/* ---------------- Controlled Mode Worker Thread ---------------- */

static ctrl_act_t worker_step_ctrl(hres_proc_t *p) {
    p->unlocked_mask = 0;
    memset(p->act_vec, 0, sizeof(p->act_vec));
    p->act_arg = 0;
    p->act_detail[0] = '\0';

    for (;;) {
        if (p->cpu_left > 0) {
            p->cpu_left--;
            p->work_sink = p->work_sink * 6364136223846793005ULL + p->spec.pid;
            return ACT_WORK;
        }
        while (*p->pc == ' ') p->pc++;
        if (*p->pc == '\0' || *p->pc == 'X') return ACT_EXIT;

        const char *tok_start = p->pc;
        if (p->pc[0] == 'T' && p->pc[1] == '[') {
            p->pc += 2;
            p->tx_start_pc = tok_start;
            p->tx_start_work = p->work_done;
            p->in_tx = true;
            p->reversible = true;
            p->irreversible_tainted = false;
            agentos_tx_begin_internal(&p->tx);
            continue;
        }
        if (*p->pc == ']') {
            p->pc++;
            agentos_tx_commit(&p->tx);
            p->in_tx = false;
            p->reversible = false;
            p->irreversible_tainted = false;
            continue;
        }
        if (p->pc[0] == 'F' && p->pc[1] == '*') {
            p->pc += 2;
            snprintf(p->act_detail, sizeof(p->act_detail), "F*");
            return ACT_REL_ALL;
        }

        char op = *p->pc++;
        uint64_t a = 0, b = 0;
        switch (op) {
        case 'C':
            (void)parse_uint_token(&p->pc, 1000000ULL, &a);
            p->cpu_left = a;
            break;
        case 'S':
            (void)parse_uint_token(&p->pc, 1000000ULL, &a);
            p->act_arg = a;
            return ACT_SLEEP;
        case 'A':
            (void)parse_uint_token(&p->pc, 1000000ULL, &a);
            p->act_arg = a;
            return ACT_AI;
        case 'L':
            (void)parse_uint_token(&p->pc, HRES_MAX_LOCKS - 1, &a);
            if (agentos_mutex_trylock(&H.locks[a]) == AGENTOS_ERR_BUSY) {
                p->blocked_lock = (int)a;
                return ACT_LOCK_BLK;
            }
            break;
        case 'U':
            (void)parse_uint_token(&p->pc, HRES_MAX_LOCKS - 1, &a);
            if (agentos_mutex_unlock(&H.locks[a]) == AGENTOS_OK) {
                p->unlocked_mask |= (1u << a);
            }
            break;
        case 'W': {
            (void)parse_uint_token(&p->pc, HRES_STATE_SLOTS - 1, &a);
            p->pc++; /* ':' */
            (void)parse_uint_token(&p->pc, UINT32_MAX, &b);
            uint32_t val = (uint32_t)b;
            pthread_mutex_lock(&H.mem_m);
            agentos_err_t wrc = agentos_tx_write(&p->tx, &H.station_mem[a], &val, sizeof(val));
            pthread_mutex_unlock(&H.mem_m);
            if (wrc != AGENTOS_OK) {
                violate_fmt("agentos_tx_write failed for pid %u (err %u)",
                            p->spec.pid, (uint32_t)wrc);
            }
            break;
        }
        case 'R':
            (void)parse_uint_token(&p->pc, H.cfg->num_types - 1, &a);
            p->pc++; /* ':' */
            (void)parse_uint_token(&p->pc, RES_MAX_INSTANCES, &b);
            p->act_vec[a] = (uint32_t)b;
            snprintf(p->act_detail, sizeof(p->act_detail), "R%u:%u",
                     (unsigned)a, (unsigned)b);
            return ACT_REQ;
        case 'B': {
            size_t pos = 0;
            pos += (size_t)snprintf(p->act_detail, sizeof(p->act_detail), "B");
            for (;;) {
                (void)parse_uint_token(&p->pc, H.cfg->num_types - 1, &a);
                p->pc++; /* ':' */
                (void)parse_uint_token(&p->pc, RES_MAX_INSTANCES, &b);
                p->act_vec[a] = (uint32_t)b;
                if (pos < sizeof(p->act_detail)) {
                    pos += (size_t)snprintf(p->act_detail + pos,
                                            sizeof(p->act_detail) - pos,
                                            "%u:%u", (unsigned)a, (unsigned)b);
                }
                if (*p->pc == ',') {
                    p->pc++;
                    if (pos < sizeof(p->act_detail)) {
                        pos += (size_t)snprintf(p->act_detail + pos,
                                                sizeof(p->act_detail) - pos, ",");
                    }
                    continue;
                }
                break;
            }
            return ACT_REQ;
        }
        case 'F':
            (void)parse_uint_token(&p->pc, H.cfg->num_types - 1, &a);
            p->pc++; /* ':' */
            (void)parse_uint_token(&p->pc, RES_MAX_INSTANCES * 100ULL, &b);
            p->act_vec[a] = (uint32_t)b;
            snprintf(p->act_detail, sizeof(p->act_detail), "F%u:%u",
                     (unsigned)a, (unsigned)b);
            return ACT_REL;
        default:
            return ACT_EXIT;
        }
    }
}

static void *proc_main_ctrl(void *arg) {
    hres_proc_t *p = (hres_proc_t *)arg;
    char tname[32];
    snprintf(tname, sizeof(tname), "res-%u", p->spec.pid);

    agentos_thread_node_t *node = NULL;
    agentos_err_t reg = agentos_thread_register(tname, p->spec.criticality, &node);
    if (reg == AGENTOS_OK) {
        agentos_thread_set_current(node);
    }

    pthread_mutex_lock(&H.m);
    p->node = (reg == AGENTOS_OK) ? node : NULL;
    p->started = true;
    pthread_cond_signal(&H.coord_cv);

    while (p->node) {
        while (!p->has_cmd) pthread_cond_wait(&p->cv, &H.m);
        ctrl_cmd_t cmd = p->cmd;
        p->has_cmd = false;
        p->cmd = CMD_NONE;
        if (cmd == CMD_EXIT) {
            p->cmd_done = true;
            pthread_cond_signal(&H.coord_cv);
            break;
        }

        if (cmd == CMD_ABORT_TX || cmd == CMD_ABORT_ALL) {
            uint32_t before = held_lock_mask(p);
            bool do_tx_cleanup = p->in_tx || p->tx_needs_cleanup;
            p->tx_needs_cleanup = false;
            pthread_mutex_unlock(&H.m);

            if (do_tx_cleanup) {
                pthread_mutex_lock(&H.mem_m);
                agentos_tx_cleanup_handler(&p->tx);
                pthread_mutex_unlock(&H.mem_m);
            }
            if (cmd == CMD_ABORT_ALL) {
                release_held_locks(node);
            }

            pthread_mutex_lock(&H.m);
            uint32_t after = held_lock_mask(p);
            p->unlocked_mask = before & ~after;
            p->cmd_done = true;
            pthread_cond_signal(&H.coord_cv);
            continue;
        }

        /* CMD_STEP */
        pthread_mutex_unlock(&H.m);
        ctrl_act_t act = worker_step_ctrl(p);
        pthread_mutex_lock(&H.m);

        p->act = act;
        p->cmd_done = true;
        pthread_cond_signal(&H.coord_cv);

        if (act == ACT_LOCK_BLK) {
            int lid = p->blocked_lock;
            pthread_mutex_unlock(&H.m);
            agentos_err_t rc = agentos_mutex_lock(&H.locks[lid]);
            pthread_mutex_lock(&H.m);
            p->lock_failed = (rc != AGENTOS_OK);
            p->woken_lock = true;
            pthread_cond_signal(&H.coord_cv);
        }
    }

    bool do_exit_tx_cleanup = p->in_tx || p->tx_needs_cleanup;
    p->in_tx = false;
    p->tx_needs_cleanup = false;
    p->exited = true;
    pthread_mutex_unlock(&H.m);

    if (node) {
        if (do_exit_tx_cleanup) {
            pthread_mutex_lock(&H.mem_m);
            agentos_tx_cleanup_handler(&p->tx);
            pthread_mutex_unlock(&H.mem_m);
        }
        release_held_locks(node);
        agentos_thread_unregister(node);
    }
    return NULL;
}

/* ---------------- Controlled Mode Coordinator Helpers ---------------- */

static void issue_cmd(hres_proc_t *p, ctrl_cmd_t cmd) {
    p->cmd_done = false;
    p->cmd = cmd;
    p->has_cmd = true;
    pthread_cond_signal(&p->cv);
    while (!p->cmd_done) pthread_cond_wait(&H.coord_cv, &H.m);
}

static void abort_proc_tx_ctrl(hres_proc_t *p, bool release_all_locks);

static void handle_unlocks_ctrl(hres_proc_t *rel) {
    for (int id = 0; id < HRES_MAX_LOCKS; ++id) {
        if (!(rel->unlocked_mask & (1u << id))) continue;
        bool had_waiters = false;
        for (size_t i = 0; i < H.n; ++i) {
            if (H.procs[i].blocked_lock == id) had_waiters = true;
        }
        if (!had_waiters) continue;
        hres_proc_t *w = NULL;
        while (!w) {
            for (size_t i = 0; i < H.n && !w; ++i) {
                if (H.procs[i].blocked_lock == id && H.procs[i].woken_lock) {
                    w = &H.procs[i];
                }
            }
            if (!w) pthread_cond_wait(&H.coord_cv, &H.m);
        }
        w->woken_lock = false;
        w->blocked_lock = -1;
        if (w->lock_failed) {
            violate_fmt("P2 lock failed for pid %u (lock %u)", w->spec.pid, (uint32_t)id);
            return;
        }
        if (w->finished) {
            /* Agent was canceled/terminated while blocked; immediately unwind
             * any deferred TX cleanup and release the handed-off lock. */
            abort_proc_tx_ctrl(w, true);
        } else if (!w->waiting_res && !w->sleeping) {
            w->runnable = true;
        }
    }
    rel->unlocked_mask = 0;
}

static void wake_waiters_ctrl(const res_config_t *cfg) {
    uint32_t woken[RES_MAX_AGENTS];
    size_t nw = res_wake_waiters(woken, RES_MAX_AGENTS);
    if (nw > RES_MAX_AGENTS) {
        violate("res_wake_waiters returned count exceeding RES_MAX_AGENTS");
        return;
    }
    for (size_t k = 0; k < nw; ++k) {
        hres_proc_t *w = find_proc(woken[k]);
        if (!w || w->finished || !w->waiting_res) {
            violate_fmt("res_wake_waiters returned invalid/non-waiting pid %u (%u)",
                        woken[k], 0u);
            return;
        }
        uint64_t now = atomic_load(&H.tick);
        uint64_t wt = (now >= w->wait_start) ? (now - w->wait_start) : 0;
        record_wait_sample(wt);
        for (uint32_t r = 0; r < cfg->num_types; ++r) {
            w->held[r] += w->pending_req[r];
            w->pending_req[r] = 0;
        }
        w->waiting_res = false;
        w->runnable = true;
        emit_event("WAKE", w->spec.pid, "granted");
    }
    if (nw > 0) {
        (void)audit_invariants(cfg, true, 0);
    }
}

static void abort_proc_tx_ctrl(hres_proc_t *p, bool release_all_locks) {
    if (p->blocked_lock >= 0) {
        if (p->in_tx) p->tx_needs_cleanup = true;
        p->in_tx = false;
        p->reversible = false;
        p->irreversible_tainted = false;
        return; /* handle_unlocks_ctrl runs CMD_ABORT_ALL upon handoff */
    }
    issue_cmd(p, release_all_locks ? CMD_ABORT_ALL : CMD_ABORT_TX);
    p->in_tx = false;
    p->reversible = false;
    p->irreversible_tainted = false;
    handle_unlocks_ctrl(p);
}

static void run_deadlock_recovery_ctrl(const res_config_t *cfg, hres_run_stats_t *st) {
    bool all_single = true;
    for (uint32_t r = 0; r < cfg->num_types; ++r) {
        if (cfg->types[r].total != 1) {
            all_single = false;
            break;
        }
    }

    uint32_t dead[RES_MAX_AGENTS];
    int dcnt = all_single ? res_detect_wfg(dead, RES_MAX_AGENTS)
                          : res_detect_matrix(dead, RES_MAX_AGENTS);
    if (dcnt < 0 || dcnt > RES_MAX_AGENTS) {
        violate("deadlock detector returned invalid count");
        return;
    }
    if (dcnt == 0) return;

    for (int i = 0; i < dcnt; ++i) {
        hres_proc_t *dp = find_proc(dead[i]);
        if (!dp || dp->finished) {
            violate_fmt("deadlock detector returned unknown/terminated pid %u (%u)",
                        dead[i], 0u);
            return;
        }
        for (int j = 0; j < i; ++j) {
            if (dead[j] == dead[i]) {
                violate_fmt("deadlock detector returned duplicate pid %u (%u)",
                            dead[i], 0u);
                return;
            }
        }
        H.tick_deadlocked[i] = dead[i];
    }
    H.tick_deadlocked_count = (size_t)dcnt;
    st->deadlocks_detected++;

    /* Show the deadlock itself before anyone is rolled back or terminated. */
    trace_emit_frame(cfg, false);

    res_agent_meta_t metas[RES_MAX_AGENTS];
    size_t mc = 0;
    for (size_t i = 0; i < H.n; ++i) {
        hres_proc_t *p = &H.procs[i];
        if (!p->arrived || p->finished) continue;
        metas[mc].pid = p->spec.pid;
        metas[mc].criticality = p->spec.criticality;
        metas[mc].work_done = p->work_done;
        metas[mc].victim_count = p->victim_count;
        metas[mc].reversible = (p->in_tx && !p->irreversible_tainted);
        metas[mc].irreversible_tainted = p->irreversible_tainted;
        mc++;
    }

    res_victim_plan_t plan;
    memset(&plan, 0, sizeof(plan));
    if (res_select_victim(dead, (size_t)dcnt, metas, mc, &plan) != AGENTOS_OK) {
        violate("res_select_victim failed on nonempty deadlock set");
        return;
    }
    H.tick_plan = plan;
    H.tick_has_plan = true;

    bool in_dead = false;
    for (int i = 0; i < dcnt; ++i) {
        if (dead[i] == plan.victim_pid) in_dead = true;
    }
    if (!in_dead) {
        violate_fmt("res_select_victim picked pid %u outside deadlocked set (%u)",
                    plan.victim_pid, 0u);
        return;
    }
    hres_proc_t *vp = find_proc(plan.victim_pid);
    if (!vp || vp->finished || sum_held(vp->held, cfg->num_types) == 0) {
        violate_fmt("res_select_victim picked invalid/non-holding pid %u (%u)",
                    plan.victim_pid, 0u);
        return;
    }

    if (plan.action == RES_RECOVER_ROLLBACK) {
        bool can_rb = vp->in_tx && !vp->irreversible_tainted &&
                      (vp->victim_count < cfg->max_rollbacks_per_agent);
        if (!can_rb) {
            violate("illegal rollback on irreversible/tainted/capped victim");
            return;
        }
        abort_proc_tx_ctrl(vp, false);
        if (res_agent_rollback(vp->spec.pid) != AGENTOS_OK) {
            violate_fmt("res_agent_rollback failed for pid %u (%u)", vp->spec.pid, 0u);
            return;
        }
        if (!audit_invariants(cfg, false, vp->spec.pid)) return;

        vp->victim_count++;
        vp->work_done = vp->tx_start_work;
        vp->pc = vp->tx_start_pc;
        vp->cpu_left = 0;
        memset(vp->held, 0, sizeof(vp->held));
        memset(vp->pending_req, 0, sizeof(vp->pending_req));
        vp->in_tx = false;
        vp->reversible = false;
        vp->irreversible_tainted = false;
        vp->waiting_res = false;
        vp->sleeping = false;
        vp->wake_tick = UINT64_MAX;
        vp->runnable = true;
        st->victims_rolled_back++;
        st->total_victim_cost += plan.computed_cost;
        emit_event("ROLLBACK", vp->spec.pid, "victim_rollback");
        H.tick_recovered = true;
        wake_waiters_ctrl(cfg);
    } else if (plan.action == RES_RECOVER_TERMINATE) {
        abort_proc_tx_ctrl(vp, true);
        if (res_agent_terminate(vp->spec.pid, RES_TERM_VICTIM) != AGENTOS_OK) {
            violate_fmt("res_agent_terminate(VICTIM) failed for pid %u (%u)",
                        vp->spec.pid, 0u);
            return;
        }
        if (!audit_invariants(cfg, false, 0)) return;
        memset(vp->held, 0, sizeof(vp->held));
        memset(vp->pending_req, 0, sizeof(vp->pending_req));
        vp->waiting_res = false;
        vp->sleeping = false;
        vp->runnable = false;
        vp->finished = true;
        vp->outcome = OUTCOME_VICTIM_KILLED;
        st->victims_terminated++;
        st->total_victim_cost += plan.computed_cost;
        emit_event("VICTIM_KILL", vp->spec.pid, "victim_terminated");
        H.tick_recovered = true;
        wake_waiters_ctrl(cfg);
    } else {
        violate_fmt("res_select_victim returned invalid action %u for pid %u",
                    (uint32_t)plan.action, plan.victim_pid);
    }
}

static void finalize_stats(hres_run_stats_t *st, const res_config_t *cfg) {
    st->ticks = atomic_load(&H.tick);
    st->completed = 0;
    st->critical_completed = 0;
    st->critical_total = 0;
    st->denied = 0;
    st->canceled = 0;
    for (size_t i = 0; i < H.n; ++i) {
        const hres_proc_t *p = &H.procs[i];
        st->outcomes[p->spec_idx] = p->outcome;
        if (p->spec.criticality >= AGENTOS_PRIO_HIGH_COOLANT) {
            st->critical_total++;
            if (p->outcome == OUTCOME_COMPLETED) st->critical_completed++;
        }
        switch (p->outcome) {
        case OUTCOME_COMPLETED: st->completed++; break;
        case OUTCOME_DENIED:    st->denied++;    break;
        case OUTCOME_CANCELED:  st->canceled++;  break;
        default: break;
        }
    }
    if (H.wait_count > 0) {
        qsort(H.wait_samples, H.wait_count, sizeof(*H.wait_samples), cmp_u64);
        st->max_wait_ticks = H.wait_samples[H.wait_count - 1];
        size_t idx = (H.wait_count * 99u + 99u) / 100u;
        if (idx == 0) idx = 1;
        st->p99_wait_ticks = H.wait_samples[idx - 1];
    }
    pthread_mutex_lock(&H.mem_m);
    memcpy(st->final_mem, H.station_mem, sizeof(st->final_mem));
    pthread_mutex_unlock(&H.mem_m);
    (void)cfg;
}

static void teardown_ctrl(void) {
    pthread_mutex_lock(&H.m);
    for (size_t i = 0; i < H.n; ++i) {
        hres_proc_t *p = &H.procs[i];
        if (!p->exited && p->thread_created) {
            p->cmd = CMD_EXIT;
            p->has_cmd = true;
            pthread_cond_signal(&p->cv);
        }
    }
    pthread_mutex_unlock(&H.m);

    for (size_t i = 0; i < H.n; ++i) {
        if (H.procs[i].thread_created) {
            pthread_join(H.procs[i].th, NULL);
        }
        pthread_cond_destroy(&H.procs[i].cv);
    }
    destroy_p2_locks();
    free(H.procs);
    H.procs = NULL;
    H.n = 0;
}

/* ---------------- Controlled Mode Entry Point ---------------- */

int hres_run_controlled(const res_config_t *cfg,
                        const hres_agent_spec_t *specs,
                        size_t n, uint64_t max_ticks,
                        hres_run_stats_t *out_stats) {
    hres_run_stats_t local_stats;
    memset(&local_stats, 0, sizeof(local_stats));
    reset_globals_for_run(cfg, n);

    if (!valid_input(cfg, specs, n)) {
        return AGENTOS_ERR_INVALID_ARG;
    }

    agentos_engine_init(NULL);
    agentos_sched_init(AGENTOS_SCHED_PASSTHROUGH, 0, NULL, 0);
    init_p2_locks();

    if (res_init(cfg) != AGENTOS_OK) {
        violate("res_init failed");
        destroy_p2_locks();
        agentos_engine_destroy(NULL);
        return AGENTOS_ERR_INVALID_ARG;
    }

    H.procs = calloc(n, sizeof(*H.procs));
    if (!H.procs) {
        res_destroy();
        destroy_p2_locks();
        agentos_engine_destroy(NULL);
        return AGENTOS_ERR_NOMEM;
    }

    size_t order[RES_MAX_AGENTS];
    for (size_t i = 0; i < n; ++i) {
        hres_proc_t *p = &H.procs[i];
        p->spec = specs[i];
        p->spec_idx = i;
        p->pc = specs[i].script;
        p->wake_tick = UINT64_MAX;
        p->blocked_lock = -1;
        p->outcome = OUTCOME_STALLED;
        pthread_cond_init(&p->cv, NULL);
        order[i] = i;
    }
    qsort(order, n, sizeof(order[0]), cmp_proc_order_idx);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1u << 20);
    size_t spawned = 0;
    for (size_t i = 0; i < n; ++i) {
        if (pthread_create(&H.procs[i].th, &attr, proc_main_ctrl, &H.procs[i]) != 0) {
            violate("pthread_create failed");
            break;
        }
        H.procs[i].thread_created = true;
        spawned++;
    }
    pthread_attr_destroy(&attr);

    pthread_mutex_lock(&H.m);
    for (size_t i = 0; i < spawned; ++i) {
        while (!H.procs[i].started) pthread_cond_wait(&H.coord_cv, &H.m);
        if (!H.procs[i].node) {
            violate_fmt("P2 thread registration failed for pid %u (%u)",
                        H.procs[i].spec.pid, 0u);
        }
    }

    trace_open(cfg);
    int rc = AGENTOS_OK;

    if (!H.violated) {
        for (uint64_t t = 0;; ++t) {
            atomic_store(&H.tick, t);
            H.event_count = 0;
            H.trace_event_start = 0;
            H.tick_deadlocked_count = 0;
            H.tick_has_plan = false;
            H.tick_recovered = false;

            size_t unfinished = 0;
            bool future_arrivals = false;
            for (size_t k = 0; k < n; ++k) {
                if (!H.procs[k].finished) {
                    unfinished++;
                    if (!H.procs[k].arrived) future_arrivals = true;
                }
            }
            if (unfinished == 0) {
                rc = AGENTOS_OK;
                break;
            }
            if (t >= max_ticks) {
                for (size_t k = 0; k < n; ++k) {
                    if (!H.procs[k].finished) H.procs[k].outcome = OUTCOME_STALLED;
                }
                emit_event("STALL", 0, "max_ticks");
                trace_emit_frame(cfg, true);
                rc = AGENTOS_ERR_TIMEDOUT;
                break;
            }

            /* Step 3: Arrivals (ascending PID order) */
            for (size_t k = 0; k < n && !H.violated; ++k) {
                hres_proc_t *p = &H.procs[order[k]];
                if (p->arrived || p->finished || p->spec.arrival != t) continue;
                res_agent_spec_t rspec;
                memset(&rspec, 0, sizeof(rspec));
                rspec.pid = p->spec.pid;
                if (p->spec.name) {
                    snprintf(rspec.name, sizeof(rspec.name), "%s", p->spec.name);
                }
                rspec.criticality = p->spec.criticality;
                rspec.has_max_claim = p->spec.has_max_claim;
                memcpy(rspec.max_claim, p->spec.max_claim, sizeof(rspec.max_claim));
                if (res_agent_register(&rspec) != AGENTOS_OK) {
                    violate_fmt("res_agent_register failed for pid %u (%u)",
                                p->spec.pid, 0u);
                    break;
                }
                p->arrived = true;
                p->runnable = true;
                emit_event("ARRIVE", p->spec.pid, "registered");
                (void)audit_invariants(cfg, false, 0);
            }

            /* Step 4: Sleep / AI wakeups */
            for (size_t k = 0; k < n && !H.violated; ++k) {
                hres_proc_t *p = &H.procs[order[k]];
                if (p->arrived && !p->finished && p->sleeping && p->wake_tick == t) {
                    p->sleeping = false;
                    p->wake_tick = UINT64_MAX;
                    p->runnable = true;
                }
            }

            /* Step 5: External kill_tick cancellations */
            for (size_t k = 0; k < n && !H.violated; ++k) {
                hres_proc_t *p = &H.procs[order[k]];
                if (!p->arrived || p->finished) continue;
                if (p->spec.kill_tick != 0 && p->spec.kill_tick == t) {
                    abort_proc_tx_ctrl(p, true);
                    if (res_agent_terminate(p->spec.pid, RES_TERM_CANCELED) != AGENTOS_OK) {
                        violate_fmt("res_agent_terminate(CANCELED) failed for pid %u (%u)",
                                    p->spec.pid, 0u);
                        break;
                    }
                    memset(p->held, 0, sizeof(p->held));
                    memset(p->pending_req, 0, sizeof(p->pending_req));
                    p->waiting_res = false;
                    p->sleeping = false;
                    p->runnable = false;
                    p->finished = true;
                    p->outcome = OUTCOME_CANCELED;
                    emit_event("CANCEL", p->spec.pid, "kill_tick");
                    if (!audit_invariants(cfg, false, 0)) break;
                    wake_waiters_ctrl(cfg);
                }
            }

            /* Step 6: Step runnable agents in ascending PID order */
            for (size_t k = 0; k < n && !H.violated; ++k) {
                hres_proc_t *p = &H.procs[order[k]];
                if (!p->arrived || p->finished || !p->runnable) continue;

                issue_cmd(p, CMD_STEP);
                handle_unlocks_ctrl(p);
                if (H.violated) break;

                switch (p->act) {
                case ACT_WORK:
                    p->work_done++;
                    emit_event("WORK", p->spec.pid, "C1");
                    break;
                case ACT_SLEEP:
                    p->sleeping = true;
                    p->runnable = false;
                    p->wake_tick = t + 1 + p->act_arg;
                    break;
                case ACT_AI:
                    if (p->in_tx) p->irreversible_tainted = true;
                    p->sleeping = true;
                    p->runnable = false;
                    p->wake_tick = t + 1 + p->act_arg;
                    emit_event("AI_WAIT", p->spec.pid, p->in_tx ? "tainted" : "ok");
                    break;
                case ACT_LOCK_BLK: {
                    p->runnable = false;
                    pthread_mutex_unlock(&H.m);
                    while (!waiting_in_p2(p)) {
                        pthread_mutex_lock(&H.m);
                        bool done = p->woken_lock;
                        pthread_mutex_unlock(&H.m);
                        if (done) break;
                        sched_yield();
                    }
                    pthread_mutex_lock(&H.m);
                    if (p->lock_failed) {
                        violate_fmt("P2 mutex lock failed for pid %u (lock %u)",
                                    p->spec.pid, (uint32_t)p->blocked_lock);
                    }
                    break;
                }
                case ACT_REQ: {
                    res_decision_t dec = res_request(p->spec.pid, p->act_vec);
                    if (dec == RES_GRANTED) {
                        for (uint32_t r = 0; r < cfg->num_types; ++r) {
                            p->held[r] += p->act_vec[r];
                        }
                        emit_event("GRANT", p->spec.pid, p->act_detail);
                        (void)audit_invariants(cfg, true, 0);
                    } else if (dec == RES_WAIT) {
                        memcpy(p->pending_req, p->act_vec, sizeof(p->pending_req));
                        p->waiting_res = true;
                        p->runnable = false;
                        p->wait_start = t;
                        emit_event("WAIT", p->spec.pid, p->act_detail);
                        (void)audit_invariants(cfg, false, 0);
                    } else if (dec == RES_DENIED_ORDER || dec == RES_DENIED_HOLD_WAIT ||
                               dec == RES_DENIED_EXCEEDS_MAX || dec == RES_DENIED_INVALID) {
                        abort_proc_tx_ctrl(p, true);
                        if (res_agent_terminate(p->spec.pid, RES_TERM_DENIED) != AGENTOS_OK) {
                            violate_fmt("res_agent_terminate(DENIED) failed for pid %u (%u)",
                                        p->spec.pid, 0u);
                            break;
                        }
                        memset(p->held, 0, sizeof(p->held));
                        memset(p->pending_req, 0, sizeof(p->pending_req));
                        p->runnable = false;
                        p->finished = true;
                        p->outcome = OUTCOME_DENIED;
                        emit_event("DENIED", p->spec.pid, p->act_detail);
                        if (!audit_invariants(cfg, false, 0)) break;
                        wake_waiters_ctrl(cfg);
                    } else {
                        violate_fmt("res_request returned unknown decision %u for pid %u",
                                    (uint32_t)dec, p->spec.pid);
                    }
                    break;
                }
                case ACT_REL:
                case ACT_REL_ALL: {
                    uint32_t rel[RES_MAX_TYPES];
                    if (p->act == ACT_REL_ALL) {
                        memcpy(rel, p->held, sizeof(rel));
                    } else {
                        memcpy(rel, p->act_vec, sizeof(rel));
                    }
                    if (p->in_tx) p->irreversible_tainted = true;
                    if (res_release(p->spec.pid, rel) != AGENTOS_OK) {
                        violate_fmt("res_release failed for pid %u (%u)", p->spec.pid, 0u);
                        break;
                    }
                    for (uint32_t r = 0; r < cfg->num_types; ++r) {
                        p->held[r] = (p->held[r] >= rel[r]) ? (p->held[r] - rel[r]) : 0;
                    }
                    emit_event("RELEASE", p->spec.pid, p->act_detail);
                    if (!audit_invariants(cfg, false, 0)) break;
                    wake_waiters_ctrl(cfg);
                    break;
                }
                case ACT_EXIT:
                    abort_proc_tx_ctrl(p, true);
                    if (res_agent_terminate(p->spec.pid, RES_TERM_NORMAL) != AGENTOS_OK) {
                        violate_fmt("res_agent_terminate(NORMAL) failed for pid %u (%u)",
                                    p->spec.pid, 0u);
                        break;
                    }
                    memset(p->held, 0, sizeof(p->held));
                    p->runnable = false;
                    p->finished = true;
                    p->outcome = OUTCOME_COMPLETED;
                    emit_event("COMPLETE", p->spec.pid, "X");
                    if (!audit_invariants(cfg, false, 0)) break;
                    wake_waiters_ctrl(cfg);
                    break;
                default:
                    break;
                }
            }

            if (H.violated) {
                trace_emit_frame(cfg, false);
                rc = AGENTOS_ERR_INVALID_ARG;
                break;
            }

            /* Step 7: Deadlock detection / stall check */
            size_t runnable_or_sleep = 0;
            size_t res_waiting = 0;
            future_arrivals = false;
            for (size_t k = 0; k < n; ++k) {
                const hres_proc_t *p = &H.procs[k];
                if (p->finished) continue;
                if (!p->arrived) {
                    future_arrivals = true;
                } else if (p->runnable || p->sleeping) {
                    runnable_or_sleep++;
                } else if (p->waiting_res) {
                    res_waiting++;
                }
            }

            if (cfg->policy == RES_POLICY_NONE) {
                if (runnable_or_sleep == 0 && !future_arrivals && res_waiting > 0) {
                    for (size_t k = 0; k < n; ++k) {
                        if (!H.procs[k].finished) H.procs[k].outcome = OUTCOME_STALLED;
                    }
                    emit_event("STALL", 0, "policy_none_deadlock");
                    trace_emit_frame(cfg, true);
                    rc = AGENTOS_ERR_TIMEDOUT;
                    break;
                }
            } else if (cfg->policy == RES_POLICY_DETECT_RECOVER) {
                bool periodic = (cfg->detect_period > 0 && t > 0 &&
                                 (t % cfg->detect_period) == 0);
                bool stalled = (runnable_or_sleep == 0 && res_waiting > 0);
                if (periodic || stalled) {
                    run_deadlock_recovery_ctrl(cfg, &local_stats);
                    if (H.violated) {
                        trace_emit_frame(cfg, false);
                        rc = AGENTOS_ERR_INVALID_ARG;
                        break;
                    }
                    if (stalled && !future_arrivals && H.tick_deadlocked_count == 0) {
                        for (size_t k = 0; k < n; ++k) {
                            if (!H.procs[k].finished) H.procs[k].outcome = OUTCOME_STALLED;
                        }
                        emit_event("STALL", 0, "undetected_stall");
                        trace_emit_frame(cfg, true);
                        rc = AGENTOS_ERR_TIMEDOUT;
                        break;
                    }
                }
            }

            /* Step 8: Emit per-tick JSON frame */
            trace_emit_frame(cfg, false);
        }
    } else {
        rc = AGENTOS_ERR_INVALID_ARG;
    }

    pthread_mutex_unlock(&H.m);

    finalize_stats(&local_stats, cfg);
    trace_close(&local_stats);
    teardown_ctrl();
    res_destroy();
    agentos_engine_destroy(NULL);

    if (out_stats) *out_stats = local_stats;
    return H.violated ? AGENTOS_ERR_INVALID_ARG : rc;
}

/* ---------------- Live Concurrent Mode ---------------- */

static void wake_waiters_live(void) {
    uint32_t woken[RES_MAX_AGENTS];
    size_t nw = res_wake_waiters(woken, RES_MAX_AGENTS);
    if (nw == 0) return;

    pthread_mutex_lock(&H.live_m);
    for (size_t k = 0; k < nw; ++k) {
        hres_proc_t *w = find_proc(woken[k]);
        if (w) {
            w->live_woken = true;
        } else {
            violate_fmt("live res_wake_waiters returned unknown pid %u (%u)", woken[k], 0u);
        }
    }
    pthread_cond_broadcast(&H.live_cv);
    pthread_mutex_unlock(&H.live_m);
}

/* Timed wait helper using pure C11 timespec_get (zero sleep/usleep/nanosleep). */
static void live_wait_ms_interruptible(hres_proc_t *p, uint64_t ms) {
    struct timespec deadline;
    hres_now_ts(&deadline);
    timespec_add_ms(&deadline, ms);

    pthread_mutex_lock(&H.live_m);
    while (!H.live_abort && !p->live_cancel_req &&
           !p->live_victim_req && !p->live_rollback_req) {
        struct timespec now;
        hres_now_ts(&now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) {
            break;
        }
        (void)pthread_cond_timedwait(&H.live_cv, &H.live_m, &deadline);
    }
    pthread_mutex_unlock(&H.live_m);
}

static bool live_check_actions(hres_proc_t *p, hres_outcome_t *out_outcome, bool *did_rollback) {
    *did_rollback = false;
    pthread_mutex_lock(&H.live_m);
    bool cancel = p->live_cancel_req || H.live_abort;
    bool victim = p->live_victim_req;
    bool rb = p->live_rollback_req;
    pthread_mutex_unlock(&H.live_m);

    if (!cancel && !victim && !rb) return false;

    if (cancel || victim) {
        if (p->in_tx) {
            pthread_mutex_lock(&H.mem_m);
            agentos_tx_cleanup_handler(&p->tx);
            pthread_mutex_unlock(&H.mem_m);
            pthread_mutex_lock(&H.live_m);
            p->in_tx = false;
            p->reversible = false;
            p->irreversible_tainted = false;
            pthread_mutex_unlock(&H.live_m);
        }
        release_held_locks(p->node);
        if (p->live_registered) {
            res_term_reason_t r = victim ? RES_TERM_VICTIM : RES_TERM_CANCELED;
            if (res_agent_terminate(p->spec.pid, r) != AGENTOS_OK) {
                violate_fmt("live res_agent_terminate failed for pid %u (reason %u)",
                            p->spec.pid, (uint32_t)r);
            }
            wake_waiters_live();
        }
        memset(p->held, 0, sizeof(p->held));
        *out_outcome = victim ? OUTCOME_VICTIM_KILLED : OUTCOME_CANCELED;
        return true;
    }

    /* Rollback requested — re-verify legality under H.live_m so a TX that
     * committed or became tainted in the race window is never illegally rewound. */
    pthread_mutex_lock(&H.live_m);
    bool can_rb = p->in_tx && !p->irreversible_tainted &&
                  (p->victim_count < H.cfg->max_rollbacks_per_agent) &&
                  (p->tx_start_pc != NULL);
    if (!can_rb) {
        p->live_rollback_req = false;
        p->live_pending_action = false;
        pthread_mutex_unlock(&H.live_m);
        return false;
    }
    pthread_mutex_unlock(&H.live_m);

    pthread_mutex_lock(&H.mem_m);
    agentos_tx_cleanup_handler(&p->tx);
    pthread_mutex_unlock(&H.mem_m);

    if (res_agent_rollback(p->spec.pid) != AGENTOS_OK) {
        violate_fmt("live res_agent_rollback failed for pid %u (%u)", p->spec.pid, 0u);
    }
    (void)audit_invariants(H.cfg, false, p->spec.pid);

    pthread_mutex_lock(&H.live_m);
    p->live_rollback_req = false;
    p->live_pending_action = false;
    p->live_woken = false;
    p->victim_count++;
    p->work_done = p->tx_start_work;
    p->in_tx = false;
    p->reversible = false;
    p->irreversible_tainted = false;
    pthread_mutex_unlock(&H.live_m);

    p->pc = p->tx_start_pc;
    memset(p->held, 0, sizeof(p->held));
    memset(p->pending_req, 0, sizeof(p->pending_req));
    wake_waiters_live();
    *did_rollback = true;
    return false;
}

static void *proc_main_live(void *arg) {
    hres_proc_t *p = (hres_proc_t *)arg;
    char tname[32];
    snprintf(tname, sizeof(tname), "live-%u", p->spec.pid);

    agentos_thread_node_t *node = NULL;
    if (agentos_thread_register(tname, p->spec.criticality, &node) == AGENTOS_OK) {
        agentos_thread_set_current(node);
        p->node = node;
    } else {
        violate_fmt("live P2 thread registration failed for pid %u (%u)", p->spec.pid, 0u);
    }

    hres_outcome_t outcome = OUTCOME_COMPLETED;
    bool rb = false;

    if (p->spec.arrival > 0) {
        live_wait_ms_interruptible(p, p->spec.arrival);
    }

    if (p->node && !live_check_actions(p, &outcome, &rb)) {
        res_agent_spec_t rspec;
        memset(&rspec, 0, sizeof(rspec));
        rspec.pid = p->spec.pid;
        if (p->spec.name) snprintf(rspec.name, sizeof(rspec.name), "%s", p->spec.name);
        rspec.criticality = p->spec.criticality;
        rspec.has_max_claim = p->spec.has_max_claim;
        memcpy(rspec.max_claim, p->spec.max_claim, sizeof(rspec.max_claim));

        if (res_agent_register(&rspec) == AGENTOS_OK) {
            pthread_mutex_lock(&H.live_m);
            p->live_registered = true;
            pthread_mutex_unlock(&H.live_m);
        } else {
            violate_fmt("live res_agent_register failed for pid %u (%u)", p->spec.pid, 0u);
            outcome = OUTCOME_DENIED;
        }
    } else if (!p->node) {
        outcome = OUTCOME_STALLED;
    }

    bool exited = (!p->live_registered);
    while (!exited && !atomic_load(&H.violated)) {
        if (live_check_actions(p, &outcome, &rb)) {
            exited = true;
            break;
        }
        if (rb) continue;

        while (*p->pc == ' ') p->pc++;
        if (*p->pc == '\0' || *p->pc == 'X') {
            if (p->in_tx) {
                pthread_mutex_lock(&H.mem_m);
                agentos_tx_commit(&p->tx);
                pthread_mutex_unlock(&H.mem_m);
                pthread_mutex_lock(&H.live_m);
                p->in_tx = false;
                p->reversible = false;
                p->irreversible_tainted = false;
                pthread_mutex_unlock(&H.live_m);
            }
            release_held_locks(p->node);
            if (res_agent_terminate(p->spec.pid, RES_TERM_NORMAL) != AGENTOS_OK) {
                violate_fmt("live res_agent_terminate(NORMAL) failed for pid %u (%u)",
                            p->spec.pid, 0u);
            }
            memset(p->held, 0, sizeof(p->held));
            wake_waiters_live();
            outcome = OUTCOME_COMPLETED;
            exited = true;
            break;
        }

        const char *tok_start = p->pc;
        if (p->pc[0] == 'T' && p->pc[1] == '[') {
            p->pc += 2;
            p->tx_start_pc = tok_start;
            agentos_tx_begin_internal(&p->tx);
            pthread_mutex_lock(&H.live_m);
            p->tx_start_work = p->work_done;
            p->in_tx = true;
            p->reversible = true;
            p->irreversible_tainted = false;
            pthread_mutex_unlock(&H.live_m);
            continue;
        }
        if (*p->pc == ']') {
            p->pc++;
            pthread_mutex_lock(&H.mem_m);
            agentos_tx_commit(&p->tx);
            pthread_mutex_unlock(&H.mem_m);
            pthread_mutex_lock(&H.live_m);
            p->in_tx = false;
            p->reversible = false;
            p->irreversible_tainted = false;
            pthread_mutex_unlock(&H.live_m);
            continue;
        }
        if (p->pc[0] == 'F' && p->pc[1] == '*') {
            p->pc += 2;
            if (p->in_tx) {
                pthread_mutex_lock(&H.live_m);
                p->irreversible_tainted = true;
                pthread_mutex_unlock(&H.live_m);
            }
            uint32_t rel[RES_MAX_TYPES];
            memcpy(rel, p->held, sizeof(rel));
            if (res_release(p->spec.pid, rel) != AGENTOS_OK) {
                violate_fmt("live res_release(F*) failed for pid %u (%u)", p->spec.pid, 0u);
            }
            memset(p->held, 0, sizeof(p->held));
            wake_waiters_live();
            continue;
        }

        char op = *p->pc++;
        uint64_t a = 0, b = 0;
        switch (op) {
        case 'C':
            (void)parse_uint_token(&p->pc, 1000000ULL, &a);
            for (uint64_t step = 0; step < a; ++step) {
                p->work_sink = p->work_sink * 6364136223846793005ULL + p->spec.pid;
                pthread_mutex_lock(&H.live_m);
                p->work_done++;
                pthread_mutex_unlock(&H.live_m);
                live_wait_ms_interruptible(p, 1);
                if (live_check_actions(p, &outcome, &rb)) {
                    exited = true;
                    break;
                }
                if (rb) break;
            }
            break;
        case 'S':
            (void)parse_uint_token(&p->pc, 1000000ULL, &a);
            if (a > 0) live_wait_ms_interruptible(p, a);
            break;
        case 'A':
            (void)parse_uint_token(&p->pc, 1000000ULL, &a);
            if (p->in_tx) {
                pthread_mutex_lock(&H.live_m);
                p->irreversible_tainted = true;
                pthread_mutex_unlock(&H.live_m);
            }
            live_wait_ms_interruptible(p, a);
            break;
        case 'L':
            (void)parse_uint_token(&p->pc, HRES_MAX_LOCKS - 1, &a);
            (void)agentos_mutex_lock(&H.locks[a]);
            break;
        case 'U':
            (void)parse_uint_token(&p->pc, HRES_MAX_LOCKS - 1, &a);
            (void)agentos_mutex_unlock(&H.locks[a]);
            break;
        case 'W': {
            (void)parse_uint_token(&p->pc, HRES_STATE_SLOTS - 1, &a);
            p->pc++;
            (void)parse_uint_token(&p->pc, UINT32_MAX, &b);
            uint32_t val = (uint32_t)b;
            pthread_mutex_lock(&H.mem_m);
            agentos_err_t wrc = agentos_tx_write(&p->tx, &H.station_mem[a], &val, sizeof(val));
            pthread_mutex_unlock(&H.mem_m);
            if (wrc != AGENTOS_OK) {
                violate_fmt("live agentos_tx_write failed for pid %u (err %u)",
                            p->spec.pid, (uint32_t)wrc);
            }
            break;
        }
        case 'R':
        case 'B': {
            uint32_t req[RES_MAX_TYPES] = {0};
            if (op == 'R') {
                (void)parse_uint_token(&p->pc, H.cfg->num_types - 1, &a);
                p->pc++;
                (void)parse_uint_token(&p->pc, RES_MAX_INSTANCES, &b);
                req[a] = (uint32_t)b;
            } else {
                for (;;) {
                    (void)parse_uint_token(&p->pc, H.cfg->num_types - 1, &a);
                    p->pc++;
                    (void)parse_uint_token(&p->pc, RES_MAX_INSTANCES, &b);
                    req[a] = (uint32_t)b;
                    if (*p->pc == ',') { p->pc++; continue; }
                    break;
                }
            }
            res_decision_t dec = res_request(p->spec.pid, req);
            if (dec == RES_GRANTED) {
                for (uint32_t r = 0; r < H.cfg->num_types; ++r) p->held[r] += req[r];
            } else if (dec == RES_WAIT) {
                bool got = false;
                for (;;) {
                    pthread_mutex_lock(&H.live_m);
                    while (!p->live_woken && !p->live_cancel_req &&
                           !p->live_victim_req && !p->live_rollback_req && !H.live_abort) {
                        struct timespec ts;
                        hres_now_ts(&ts);
                        timespec_add_ms(&ts, 2);
                        (void)pthread_cond_timedwait(&H.live_cv, &H.live_m, &ts);
                    }
                    if (p->live_cancel_req || p->live_victim_req ||
                        p->live_rollback_req || H.live_abort) {
                        pthread_mutex_unlock(&H.live_m);
                        break;
                    }
                    p->live_woken = false;
                    pthread_mutex_unlock(&H.live_m);

                    /* Defend against ABA stale wakeups from prior TX attempts:
                     * confirm we are actually ACTIVE (granted) in res_*. */
                    res_snapshot_t snap;
                    if (res_snapshot(&snap) != AGENTOS_OK) {
                        violate("live res_snapshot failed while confirming wakeup");
                        break;
                    }
                    bool is_active = false;
                    for (uint32_t si = 0; si < snap.num_agents; ++si) {
                        if (snap.pids[si] == p->spec.pid) {
                            is_active = (snap.states[si] == RES_AGENT_ACTIVE);
                            break;
                        }
                    }
                    if (is_active) {
                        got = true;
                        break;
                    }
                }
                if (got) {
                    for (uint32_t r = 0; r < H.cfg->num_types; ++r) p->held[r] += req[r];
                }
            } else if (dec == RES_DENIED_ORDER || dec == RES_DENIED_HOLD_WAIT ||
                       dec == RES_DENIED_EXCEEDS_MAX || dec == RES_DENIED_INVALID) {
                if (p->in_tx) {
                    pthread_mutex_lock(&H.mem_m);
                    agentos_tx_cleanup_handler(&p->tx);
                    pthread_mutex_unlock(&H.mem_m);
                    pthread_mutex_lock(&H.live_m);
                    p->in_tx = false;
                    p->reversible = false;
                    p->irreversible_tainted = false;
                    pthread_mutex_unlock(&H.live_m);
                }
                release_held_locks(p->node);
                if (res_agent_terminate(p->spec.pid, RES_TERM_DENIED) != AGENTOS_OK) {
                    violate_fmt("live res_agent_terminate(DENIED) failed for pid %u (%u)",
                                p->spec.pid, 0u);
                }
                memset(p->held, 0, sizeof(p->held));
                wake_waiters_live();
                outcome = OUTCOME_DENIED;
                exited = true;
            } else {
                violate_fmt("live res_request returned invalid code %u for pid %u",
                            (uint32_t)dec, p->spec.pid);
                outcome = OUTCOME_DENIED;
                exited = true;
            }
            break;
        }
        case 'F': {
            (void)parse_uint_token(&p->pc, H.cfg->num_types - 1, &a);
            p->pc++;
            (void)parse_uint_token(&p->pc, RES_MAX_INSTANCES * 100ULL, &b);
            uint32_t rel[RES_MAX_TYPES] = {0};
            rel[a] = (uint32_t)b;
            if (p->in_tx) {
                pthread_mutex_lock(&H.live_m);
                p->irreversible_tainted = true;
                pthread_mutex_unlock(&H.live_m);
            }
            if (res_release(p->spec.pid, rel) != AGENTOS_OK) {
                violate_fmt("live res_release failed for pid %u (%u)", p->spec.pid, 0u);
            }
            p->held[a] = (p->held[a] >= rel[a]) ? (p->held[a] - rel[a]) : 0;
            wake_waiters_live();
            break;
        }
        default:
            exited = true;
            break;
        }
    }

    /* Safety net if loop ended because of H.violated before terminating */
    if (!exited && p->live_registered) {
        if (p->in_tx) {
            pthread_mutex_lock(&H.mem_m);
            agentos_tx_cleanup_handler(&p->tx);
            pthread_mutex_unlock(&H.mem_m);
            pthread_mutex_lock(&H.live_m);
            p->in_tx = false;
            p->reversible = false;
            p->irreversible_tainted = false;
            pthread_mutex_unlock(&H.live_m);
        }
        release_held_locks(p->node);
        if (res_agent_terminate(p->spec.pid, RES_TERM_CANCELED) != AGENTOS_OK) {
            violate_fmt("live res_agent_terminate(CANCELED) failed for pid %u (%u)",
                        p->spec.pid, 0u);
        }
        wake_waiters_live();
        outcome = OUTCOME_CANCELED;
    }

    if (p->node) {
        agentos_thread_unregister(p->node);
        p->node = NULL;
    }

    pthread_mutex_lock(&H.live_m);
    p->outcome = outcome;
    p->finished = true;
    p->live_done = true;
    H.live_done_count++;
    pthread_cond_broadcast(&H.live_cv);
    pthread_mutex_unlock(&H.live_m);
    return NULL;
}

int hres_run_live(const res_config_t *cfg,
                  const hres_agent_spec_t *specs,
                  size_t n, uint32_t max_ms,
                  hres_run_stats_t *out_stats) {
    hres_run_stats_t local_stats;
    memset(&local_stats, 0, sizeof(local_stats));
    reset_globals_for_run(cfg, n);

    if (!valid_input(cfg, specs, n)) {
        return AGENTOS_ERR_INVALID_ARG;
    }

    agentos_engine_init(NULL);
    agentos_sched_init(AGENTOS_SCHED_PASSTHROUGH, 0, NULL, 0);
    init_p2_locks();

    if (res_init(cfg) != AGENTOS_OK) {
        violate("live res_init failed");
        destroy_p2_locks();
        agentos_engine_destroy(NULL);
        return AGENTOS_ERR_INVALID_ARG;
    }

    H.procs = calloc(n, sizeof(*H.procs));
    if (!H.procs) {
        res_destroy();
        destroy_p2_locks();
        agentos_engine_destroy(NULL);
        return AGENTOS_ERR_NOMEM;
    }

    bool all_single = true;
    for (uint32_t r = 0; r < cfg->num_types; ++r) {
        if (cfg->types[r].total != 1) all_single = false;
    }

    for (size_t i = 0; i < n; ++i) {
        hres_proc_t *p = &H.procs[i];
        p->spec = specs[i];
        p->spec_idx = i;
        p->pc = specs[i].script;
        p->outcome = OUTCOME_STALLED;
    }

    struct timespec tstart;
    hres_now_ts(&tstart);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1u << 20);
    size_t spawned = 0;
    for (size_t i = 0; i < n; ++i) {
        if (pthread_create(&H.procs[i].th, &attr, proc_main_live, &H.procs[i]) != 0) {
            violate("live pthread_create failed");
            break;
        }
        spawned++;
    }
    pthread_attr_destroy(&attr);

    int rc = AGENTOS_OK;
    if (spawned < n) {
        pthread_mutex_lock(&H.live_m);
        H.live_abort = true;
        pthread_cond_broadcast(&H.live_cv);
        pthread_mutex_unlock(&H.live_m);
        rc = AGENTOS_ERR_NOMEM;
    } else {
        for (;;) {
            struct timespec tnow;
            hres_now_ts(&tnow);
            uint64_t elapsed = timespec_diff_ms(&tstart, &tnow);
            atomic_store(&H.tick, elapsed);

            bool trigger_cancel = false;
            pthread_mutex_lock(&H.live_m);
            if (H.live_done_count == n) {
                pthread_mutex_unlock(&H.live_m);
                break;
            }
            for (size_t i = 0; i < n; ++i) {
                hres_proc_t *p = &H.procs[i];
                if (!p->live_done && !p->live_cancel_req &&
                    p->spec.kill_tick != 0 && elapsed >= p->spec.kill_tick) {
                    p->live_cancel_req = true;
                    p->live_pending_action = true;
                    trigger_cancel = true;
                }
            }
            if (trigger_cancel) pthread_cond_broadcast(&H.live_cv);

            if (elapsed >= (uint64_t)max_ms) {
                H.live_abort = true;
                pthread_cond_broadcast(&H.live_cv);
                pthread_mutex_unlock(&H.live_m);
                rc = AGENTOS_ERR_TIMEDOUT;
                break;
            }
            if (atomic_load_explicit(&H.violated, memory_order_acquire)) {
                H.live_abort = true;
                pthread_cond_broadcast(&H.live_cv);
                pthread_mutex_unlock(&H.live_m);
                rc = AGENTOS_ERR_INVALID_ARG;
                break;
            }
            pthread_mutex_unlock(&H.live_m);

            /* Periodic invariant check & deadlock detection */
            (void)audit_invariants(cfg, true, 0);

            if (cfg->policy == RES_POLICY_DETECT_RECOVER && !atomic_load(&H.violated)) {
                uint32_t dead[RES_MAX_AGENTS];
                int dcnt = all_single ? res_detect_wfg(dead, RES_MAX_AGENTS)
                                      : res_detect_matrix(dead, RES_MAX_AGENTS);
                if (dcnt < 0 || dcnt > RES_MAX_AGENTS) {
                    violate("live deadlock detector returned invalid count");
                } else if (dcnt > 0) {
                    bool dead_valid = true;
                    for (int i = 0; i < dcnt && dead_valid; ++i) {
                        if (!find_proc(dead[i])) {
                            violate_fmt("live deadlock detector returned unknown pid %u (%u)",
                                        dead[i], 0u);
                            dead_valid = false;
                        }
                        for (int j = 0; j < i && dead_valid; ++j) {
                            if (dead[j] == dead[i]) {
                                violate_fmt("live deadlock detector returned duplicate pid %u (%u)",
                                            dead[i], 0u);
                                dead_valid = false;
                            }
                        }
                    }
                    if (!dead_valid) {
                        continue;
                    }
                    res_agent_meta_t metas[RES_MAX_AGENTS];
                    size_t mc = 0;
                    bool any_pending = false;
                    pthread_mutex_lock(&H.live_m);
                    for (size_t i = 0; i < n; ++i) {
                        hres_proc_t *p = &H.procs[i];
                        if (p->live_pending_action && !p->live_done) any_pending = true;
                        if (!p->live_registered || p->live_done) continue;
                        metas[mc].pid = p->spec.pid;
                        metas[mc].criticality = p->spec.criticality;
                        metas[mc].work_done = p->work_done;
                        metas[mc].victim_count = p->victim_count;
                        metas[mc].reversible = (p->in_tx && !p->irreversible_tainted);
                        metas[mc].irreversible_tainted = p->irreversible_tainted;
                        mc++;
                    }
                    pthread_mutex_unlock(&H.live_m);
                    if (!any_pending && mc > 0) {
                        res_victim_plan_t plan;
                        memset(&plan, 0, sizeof(plan));
                        if (res_select_victim(dead, (size_t)dcnt, metas, mc, &plan) == AGENTOS_OK) {
                            bool in_dead = false;
                            for (int i = 0; i < dcnt; ++i) {
                                if (dead[i] == plan.victim_pid) { in_dead = true; break; }
                            }
                            hres_proc_t *vp = find_proc(plan.victim_pid);
                            const res_agent_meta_t *vmeta = NULL;
                            for (size_t j = 0; j < mc; ++j) {
                                if (metas[j].pid == plan.victim_pid) { vmeta = &metas[j]; break; }
                            }
                            if (!in_dead || !vp) {
                                violate_fmt("live res_select_victim picked pid %u outside deadlocked set (%u)",
                                            plan.victim_pid, 0u);
                            } else if (plan.action != RES_RECOVER_ROLLBACK &&
                                       plan.action != RES_RECOVER_TERMINATE) {
                                violate_fmt("live res_select_victim returned invalid action %u for pid %u",
                                            (uint32_t)plan.action, plan.victim_pid);
                            } else if (plan.action == RES_RECOVER_ROLLBACK &&
                                       (!vmeta || !vmeta->reversible || vmeta->irreversible_tainted ||
                                        vmeta->victim_count >= cfg->max_rollbacks_per_agent)) {
                                violate("live illegal rollback on irreversible/tainted/capped victim");
                            } else {
                                pthread_mutex_lock(&H.live_m);
                                if (!vp->live_done && !vp->live_pending_action) {
                                    if (plan.action == RES_RECOVER_ROLLBACK) {
                                        /* Re-verify live state under H.live_m; skip if TX
                                         * committed or became tainted after snapshot. */
                                        if (vp->in_tx && !vp->irreversible_tainted &&
                                            vp->victim_count < cfg->max_rollbacks_per_agent &&
                                            vp->tx_start_pc != NULL) {
                                            vp->live_pending_action = true;
                                            vp->live_rollback_req = true;
                                            local_stats.deadlocks_detected++;
                                            local_stats.victims_rolled_back++;
                                            local_stats.total_victim_cost += plan.computed_cost;
                                            pthread_cond_broadcast(&H.live_cv);
                                        }
                                    } else {
                                        vp->live_pending_action = true;
                                        vp->live_victim_req = true;
                                        local_stats.deadlocks_detected++;
                                        local_stats.victims_terminated++;
                                        local_stats.total_victim_cost += plan.computed_cost;
                                        pthread_cond_broadcast(&H.live_cv);
                                    }
                                }
                                pthread_mutex_unlock(&H.live_m);
                            }
                        }
                    }
                }
            }

            pthread_mutex_lock(&H.live_m);
            if (H.live_done_count < n && !H.live_abort && !H.violated) {
                struct timespec ts;
                hres_now_ts(&ts);
                timespec_add_ms(&ts, 2);
                (void)pthread_cond_timedwait(&H.live_cv, &H.live_m, &ts);
            }
            pthread_mutex_unlock(&H.live_m);
        }
    }

    for (size_t i = 0; i < spawned; ++i) {
        pthread_join(H.procs[i].th, NULL);
    }

    if (!atomic_load_explicit(&H.violated, memory_order_acquire)) {
        (void)audit_invariants(cfg, false, 0);
    }

    finalize_stats(&local_stats, cfg);
    destroy_p2_locks();
    free(H.procs);
    H.procs = NULL;
    H.n = 0;
    res_destroy();
    agentos_engine_destroy(NULL);

    if (out_stats) *out_stats = local_stats;
    return H.violated ? AGENTOS_ERR_INVALID_ARG : rc;
}
