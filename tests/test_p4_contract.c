/*
 * AgentOS P4 — public contract tests (INSTRUCTOR-OWNED).
 *
 * Links harness_res.c with a minimal, scripted test double (NOT a resource
 * manager and never src/res_*.c). Each test case explicitly scripts the exact
 * responses (deferrals, witness order, deadlock/victim steps, or injected
 * faults) needed to prove harness_res.c enforces every frozen contract rule.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "harness_res.h"

_Static_assert(RES_MAX_TYPES == 16, "P4 supports up to 16 resource types");
_Static_assert(RES_MAX_AGENTS == 64, "P4 supports up to 64 agents");
_Static_assert(HRES_MAX_LOCKS == 16, "P4 harness exposes 16 P2 mutexes");
_Static_assert(HRES_STATE_SLOTS == 16, "P4 harness exposes 16 state slots");

/* ---------------- Scripted Contract Test Double ---------------- */

#define DOUBLE_MAX_TYPES 2
#define DOUBLE_MAX_TOTAL 5
#define DOUBLE_MAX_SCRIPT 8

enum {
    OK_ENGINE = 0,
    BREAK_CONSERVATION,
    BREAK_ZOMBIE_HOLD,
    BREAK_UNSAFE_GRANT,
    BREAK_STALE_WAIT_REQUEST
};

typedef struct {
    uint32_t             pid;
    res_recover_action_t action;
} scripted_victim_t;

typedef struct {
    bool              in_use;
    uint32_t          pid;
    uint32_t          max_claim[DOUBLE_MAX_TYPES];
    uint32_t          alloc[DOUBLE_MAX_TYPES];
    uint32_t          req[DOUBLE_MAX_TYPES];
    res_agent_state_t state;
} double_slot_t;

static struct {
    pthread_mutex_t   lock;
    bool              init;
    uint32_t          num_types;
    uint32_t          total[DOUBLE_MAX_TYPES];
    uint32_t          avail[DOUBLE_MAX_TYPES];
    double_slot_t     slots[RES_MAX_AGENTS];
    uint32_t          num_slots;

    /* Per-test scripted expectations (zero OS policy or graph logic). */
    bool              armed;
    int               mode;
    uint32_t          defer_pid;
    uint32_t          defer_when_avail0;
    uint32_t          seq_a[DOUBLE_MAX_SCRIPT];
    size_t            seq_a_len;
    uint32_t          seq_b[DOUBLE_MAX_SCRIPT];
    size_t            seq_b_len;
    uint32_t          seq_switch_pid;
    bool              detect_enabled;
    scripted_victim_t victims[DOUBLE_MAX_SCRIPT];
    size_t            victim_len;
    size_t            victim_cursor;
} D = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void double_reset_script(int mode) {
    pthread_mutex_lock(&D.lock);
    D.armed = true;
    D.mode = mode;
    D.defer_pid = 0;
    D.defer_when_avail0 = 0;
    D.seq_a_len = 0;
    D.seq_b_len = 0;
    D.seq_switch_pid = 0;
    D.detect_enabled = false;
    D.victim_len = 0;
    D.victim_cursor = 0;
    pthread_mutex_unlock(&D.lock);
}

static void double_script_seq(const uint32_t *seq, size_t len) {
    pthread_mutex_lock(&D.lock);
    D.seq_a_len = len > DOUBLE_MAX_SCRIPT ? DOUBLE_MAX_SCRIPT : len;
    for (size_t i = 0; i < D.seq_a_len; ++i) D.seq_a[i] = seq[i];
    pthread_mutex_unlock(&D.lock);
}

static void double_script_alt_seq(uint32_t holder_pid,
                                  const uint32_t *when_held, size_t len_a,
                                  const uint32_t *when_free, size_t len_b) {
    pthread_mutex_lock(&D.lock);
    D.seq_switch_pid = holder_pid;
    D.seq_a_len = len_a > DOUBLE_MAX_SCRIPT ? DOUBLE_MAX_SCRIPT : len_a;
    D.seq_b_len = len_b > DOUBLE_MAX_SCRIPT ? DOUBLE_MAX_SCRIPT : len_b;
    for (size_t i = 0; i < D.seq_a_len; ++i) D.seq_a[i] = when_held[i];
    for (size_t i = 0; i < D.seq_b_len; ++i) D.seq_b[i] = when_free[i];
    pthread_mutex_unlock(&D.lock);
}

static void double_script_defer(uint32_t pid, uint32_t when_avail0) {
    pthread_mutex_lock(&D.lock);
    D.defer_pid = pid;
    D.defer_when_avail0 = when_avail0;
    pthread_mutex_unlock(&D.lock);
}

static void double_script_victims(const scripted_victim_t *steps, size_t len) {
    pthread_mutex_lock(&D.lock);
    D.detect_enabled = true;
    D.victim_len = len > DOUBLE_MAX_SCRIPT ? DOUBLE_MAX_SCRIPT : len;
    D.victim_cursor = 0;
    for (size_t i = 0; i < D.victim_len; ++i) D.victims[i] = steps[i];
    pthread_mutex_unlock(&D.lock);
}

static int double_find(uint32_t pid) {
    for (uint32_t i = 0; i < D.num_slots; ++i) {
        if (D.slots[i].in_use && D.slots[i].pid == pid) return (int)i;
    }
    return -1;
}

int res_init(const res_config_t *cfg) {
    if (!D.armed || !cfg || cfg->num_types == 0 || cfg->num_types > DOUBLE_MAX_TYPES) {
        return AGENTOS_ERR_INVALID_ARG;
    }
    for (uint32_t r = 0; r < cfg->num_types; ++r) {
        if (cfg->types[r].total == 0 || cfg->types[r].total > DOUBLE_MAX_TOTAL ||
            cfg->types[r].name[0] != 'R' || cfg->types[r].name[1] != (char)('0' + r) ||
            cfg->types[r].name[2] != '\0') {
            return AGENTOS_ERR_INVALID_ARG;
        }
    }
    pthread_mutex_lock(&D.lock);
    D.num_types = cfg->num_types;
    memset(D.total, 0, sizeof(D.total));
    memset(D.avail, 0, sizeof(D.avail));
    memset(D.slots, 0, sizeof(D.slots));
    D.num_slots = 0;
    for (uint32_t r = 0; r < cfg->num_types; ++r) {
        D.total[r] = cfg->types[r].total;
        D.avail[r] = cfg->types[r].total;
    }
    D.init = true;
    pthread_mutex_unlock(&D.lock);
    return AGENTOS_OK;
}

void res_destroy(void) {
    pthread_mutex_lock(&D.lock);
    D.init = false;
    D.num_slots = 0;
    memset(D.slots, 0, sizeof(D.slots));
    pthread_mutex_unlock(&D.lock);
}

int res_agent_register(const res_agent_spec_t *spec) {
    if (!spec || spec->pid == 0) return AGENTOS_ERR_INVALID_ARG;
    pthread_mutex_lock(&D.lock);
    if (!D.init || D.num_slots >= RES_MAX_AGENTS) {
        pthread_mutex_unlock(&D.lock);
        return AGENTOS_ERR_INVALID_ARG;
    }
    double_slot_t *s = &D.slots[D.num_slots++];
    memset(s, 0, sizeof(*s));
    s->in_use = true;
    s->pid = spec->pid;
    for (uint32_t r = 0; r < D.num_types; ++r) {
        s->max_claim[r] = spec->max_claim[r];
    }
    s->state = RES_AGENT_ACTIVE;
    pthread_mutex_unlock(&D.lock);
    return AGENTOS_OK;
}

int res_agent_declare_max(uint32_t pid, const uint32_t max_claim[RES_MAX_TYPES]) {
    (void)pid;
    (void)max_claim;
    return AGENTOS_ERR_INVALID_ARG;
}

res_decision_t res_request(uint32_t pid, const uint32_t req[RES_MAX_TYPES]) {
    if (!req) return RES_DENIED_INVALID;
    pthread_mutex_lock(&D.lock);
    int idx = double_find(pid);
    if (!D.init || idx < 0 || D.slots[idx].state != RES_AGENT_ACTIVE) {
        pthread_mutex_unlock(&D.lock);
        return RES_DENIED_INVALID;
    }
    double_slot_t *s = &D.slots[idx];

    /* Scripted deferral for the single unsafe-grant contract check. */
    if (D.mode != BREAK_UNSAFE_GRANT && D.defer_pid == pid &&
        D.avail[0] == D.defer_when_avail0 && s->alloc[0] == 0) {
        for (uint32_t r = 0; r < D.num_types; ++r) s->req[r] = req[r];
        s->state = RES_AGENT_WAITING;
        pthread_mutex_unlock(&D.lock);
        return RES_WAIT;
    }

    for (uint32_t r = 0; r < D.num_types; ++r) {
        if (req[r] > D.avail[r]) {
            for (uint32_t k = 0; k < D.num_types; ++k) s->req[k] = req[k];
            s->state = RES_AGENT_WAITING;
            pthread_mutex_unlock(&D.lock);
            return RES_WAIT;
        }
    }
    for (uint32_t r = 0; r < D.num_types; ++r) {
        D.avail[r] -= req[r];
        s->alloc[r] += req[r];
    }
    if (D.mode == BREAK_CONSERVATION) {
        D.avail[0] += 1;
    }
    pthread_mutex_unlock(&D.lock);
    return RES_GRANTED;
}

int res_release(uint32_t pid, const uint32_t rel[RES_MAX_TYPES]) {
    if (!rel) return AGENTOS_ERR_INVALID_ARG;
    pthread_mutex_lock(&D.lock);
    int idx = double_find(pid);
    if (!D.init || idx < 0) {
        pthread_mutex_unlock(&D.lock);
        return AGENTOS_ERR_INVALID_ARG;
    }
    double_slot_t *s = &D.slots[idx];
    for (uint32_t r = 0; r < D.num_types; ++r) {
        uint32_t q = rel[r] <= s->alloc[r] ? rel[r] : s->alloc[r];
        s->alloc[r] -= q;
        D.avail[r] += q;
    }
    pthread_mutex_unlock(&D.lock);
    return AGENTOS_OK;
}

int res_agent_terminate(uint32_t pid, res_term_reason_t reason) {
    (void)reason;
    pthread_mutex_lock(&D.lock);
    int idx = double_find(pid);
    if (!D.init || idx < 0) {
        pthread_mutex_unlock(&D.lock);
        return AGENTOS_ERR_INVALID_ARG;
    }
    double_slot_t *s = &D.slots[idx];
    for (uint32_t r = 0; r < D.num_types; ++r) {
        if (D.mode != BREAK_ZOMBIE_HOLD) {
            D.avail[r] += s->alloc[r];
            s->alloc[r] = 0;
        }
        s->req[r] = 0;
    }
    s->state = RES_AGENT_TERMINATED;
    pthread_mutex_unlock(&D.lock);
    return AGENTOS_OK;
}

int res_agent_rollback(uint32_t pid) {
    pthread_mutex_lock(&D.lock);
    int idx = double_find(pid);
    if (!D.init || idx < 0 || D.slots[idx].state == RES_AGENT_TERMINATED) {
        pthread_mutex_unlock(&D.lock);
        return AGENTOS_ERR_INVALID_ARG;
    }
    double_slot_t *s = &D.slots[idx];
    for (uint32_t r = 0; r < D.num_types; ++r) {
        D.avail[r] += s->alloc[r];
        s->alloc[r] = 0;
        if (D.mode != BREAK_STALE_WAIT_REQUEST) {
            s->req[r] = 0;
        }
    }
    s->state = RES_AGENT_ACTIVE;
    pthread_mutex_unlock(&D.lock);
    return AGENTOS_OK;
}

size_t res_wake_waiters(uint32_t *out_pids, size_t max_out) {
    pthread_mutex_lock(&D.lock);
    size_t woken = 0;
    if (!D.init) {
        pthread_mutex_unlock(&D.lock);
        return 0;
    }
    for (uint32_t i = 0; i < D.num_slots && (!out_pids || woken < max_out); ++i) {
        double_slot_t *s = &D.slots[i];
        if (!s->in_use || s->state != RES_AGENT_WAITING) continue;
        if (D.mode != BREAK_UNSAFE_GRANT && D.defer_pid == s->pid &&
            D.avail[0] == D.defer_when_avail0 && s->alloc[0] == 0) {
            continue;
        }
        bool fits = true;
        for (uint32_t r = 0; r < D.num_types; ++r) {
            if (s->req[r] > D.avail[r]) { fits = false; break; }
        }
        if (!fits) continue;
        for (uint32_t r = 0; r < D.num_types; ++r) {
            D.avail[r] -= s->req[r];
            s->alloc[r] += s->req[r];
            s->req[r] = 0;
        }
        s->state = RES_AGENT_ACTIVE;
        if (out_pids) out_pids[woken] = s->pid;
        woken++;
    }
    pthread_mutex_unlock(&D.lock);
    return woken;
}

bool res_check_safe(uint32_t *out_seq, size_t *out_len) {
    pthread_mutex_lock(&D.lock);
    if (!D.init || D.seq_a_len == 0) {
        pthread_mutex_unlock(&D.lock);
        return false;
    }
    const uint32_t *src = D.seq_a;
    size_t slen = D.seq_a_len;
    if (D.seq_switch_pid != 0 && D.seq_b_len > 0) {
        int hi = double_find(D.seq_switch_pid);
        bool held = (hi >= 0 && D.slots[hi].alloc[0] > 0);
        if (!held) {
            src = D.seq_b;
            slen = D.seq_b_len;
        }
    }
    size_t n = 0;
    for (size_t i = 0; i < slen; ++i) {
        int idx = double_find(src[i]);
        if (idx >= 0 && D.slots[idx].state != RES_AGENT_TERMINATED) {
            if (out_seq) out_seq[n] = src[i];
            n++;
        }
    }
    if (out_len) *out_len = n;
    pthread_mutex_unlock(&D.lock);
    return true;
}

static int double_detect_scripted(uint32_t *out_pids, size_t max_out) {
    pthread_mutex_lock(&D.lock);
    if (!D.init || !D.detect_enabled) {
        pthread_mutex_unlock(&D.lock);
        return 0;
    }
    int count = 0;
    for (uint32_t i = 0; i < D.num_slots; ++i) {
        if (D.slots[i].in_use && D.slots[i].state == RES_AGENT_WAITING) {
            if (out_pids && (size_t)count < max_out) out_pids[count] = D.slots[i].pid;
            count++;
        }
    }
    pthread_mutex_unlock(&D.lock);
    return count >= 2 ? count : 0;
}

int res_detect_wfg(uint32_t *out_pids, size_t max_out) {
    return double_detect_scripted(out_pids, max_out);
}

int res_detect_matrix(uint32_t *out_pids, size_t max_out) {
    return double_detect_scripted(out_pids, max_out);
}

int res_select_victim(const uint32_t *deadlocked_pids, size_t count,
                      const res_agent_meta_t *metas, size_t meta_count,
                      res_victim_plan_t *out_plan) {
    (void)metas;
    (void)meta_count;
    if (!deadlocked_pids || count == 0 || !out_plan) {
        return AGENTOS_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&D.lock);
    while (D.victim_cursor < D.victim_len) {
        scripted_victim_t v = D.victims[D.victim_cursor++];
        bool in_set = false;
        for (size_t i = 0; i < count; ++i) {
            if (deadlocked_pids[i] == v.pid) { in_set = true; break; }
        }
        int idx = double_find(v.pid);
        if (in_set && idx >= 0 && D.slots[idx].state != RES_AGENT_TERMINATED) {
            out_plan->victim_pid = v.pid;
            out_plan->action = v.action;
            out_plan->computed_cost = 0;
            pthread_mutex_unlock(&D.lock);
            return AGENTOS_OK;
        }
    }
    pthread_mutex_unlock(&D.lock);
    return AGENTOS_ERR_INVALID_ARG;
}

int res_snapshot(res_snapshot_t *out) {
    if (!out) return AGENTOS_ERR_INVALID_ARG;
    pthread_mutex_lock(&D.lock);
    if (!D.init) {
        pthread_mutex_unlock(&D.lock);
        return AGENTOS_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->num_types = D.num_types;
    out->num_agents = D.num_slots;
    for (uint32_t r = 0; r < D.num_types; ++r) {
        out->total[r] = D.total[r];
        out->available[r] = D.avail[r];
    }
    for (uint32_t i = 0; i < D.num_slots; ++i) {
        out->pids[i] = D.slots[i].pid;
        out->states[i] = D.slots[i].state;
        for (uint32_t r = 0; r < D.num_types; ++r) {
            out->allocation[i][r] = D.slots[i].alloc[r];
            out->max_claim[i][r] = D.slots[i].max_claim[r];
            out->request[i][r] = D.slots[i].req[r];
        }
    }
    pthread_mutex_unlock(&D.lock);
    return AGENTOS_OK;
}

/* ---------------- Tiny test framework ---------------- */

static int g_failures = 0;

#define CHECK(cond, name, msg) do { \
    if (cond) { \
        printf("PASS: %s\n", name); \
    } else { \
        printf("FAIL: %s: %s (violation: %s)\n", name, msg, \
               hres_last_violation() ? hres_last_violation() : "none"); \
        g_failures++; \
    } \
} while (0)

static res_config_t make_cfg(uint32_t nt, const uint32_t *totals,
                             res_policy_t pol, uint32_t max_rb) {
    res_config_t c;
    memset(&c, 0, sizeof(c));
    c.num_types = nt;
    c.policy = pol;
    c.detect_period = 0;
    c.max_rollbacks_per_agent = max_rb;
    for (uint32_t r = 0; r < nt; ++r) {
        snprintf(c.types[r].name, sizeof(c.types[r].name), "R%u", r);
        c.types[r].total = totals[r];
        c.types[r].order_rank = r;
    }
    return c;
}

/* ---------------- 12 Public Contract Tests ---------------- */

static void test_invalid_inputs_and_bad_scripts(void) {
    uint32_t totals[2] = { 2, 2 };
    res_config_t cfg = make_cfg(2, totals, RES_POLICY_NONE, RES_DEFAULT_MAX_ROLLBACKS);
    hres_agent_spec_t ok_one = { 1, "a1", 50, 0, 0, false, {0}, "R0:1 C1 F*" };
    double_reset_script(OK_ENGINE);

    bool rejected_bounds =
        hres_run_controlled(NULL, &ok_one, 1, 20, NULL) == AGENTOS_ERR_INVALID_ARG &&
        hres_run_controlled(&cfg, NULL, 1, 20, NULL) == AGENTOS_ERR_INVALID_ARG &&
        hres_run_controlled(&cfg, &ok_one, 0, 20, NULL) == AGENTOS_ERR_INVALID_ARG &&
        hres_run_controlled(&cfg, &ok_one, RES_MAX_AGENTS + 1, 20, NULL) == AGENTOS_ERR_INVALID_ARG;

    res_config_t bad_cfg = cfg;
    bad_cfg.num_types = 0;
    rejected_bounds = rejected_bounds &&
        hres_run_controlled(&bad_cfg, &ok_one, 1, 20, NULL) == AGENTOS_ERR_INVALID_ARG;
    bad_cfg.num_types = RES_MAX_TYPES + 1;
    rejected_bounds = rejected_bounds &&
        hres_run_controlled(&bad_cfg, &ok_one, 1, 20, NULL) == AGENTOS_ERR_INVALID_ARG;

    hres_agent_spec_t dup_pid[2] = {
        { 5, "a", 50, 0, 0, false, {0}, "C1" },
        { 5, "b", 50, 0, 0, false, {0}, "C1" }
    };
    hres_agent_spec_t zero_pid = { 0, "z", 50, 0, 0, false, {0}, "C1" };
    hres_agent_spec_t bad_crit_lo = { 1, "c", 0, 0, 0, false, {0}, "C1" };
    hres_agent_spec_t bad_crit_hi = { 1, "c", 101, 0, 0, false, {0}, "C1" };
    hres_agent_spec_t null_script = { 1, "n", 50, 0, 0, false, {0}, NULL };
    rejected_bounds = rejected_bounds &&
        hres_run_controlled(&cfg, dup_pid, 2, 20, NULL) == AGENTOS_ERR_INVALID_ARG &&
        hres_run_controlled(&cfg, &zero_pid, 1, 20, NULL) == AGENTOS_ERR_INVALID_ARG &&
        hres_run_controlled(&cfg, &bad_crit_lo, 1, 20, NULL) == AGENTOS_ERR_INVALID_ARG &&
        hres_run_controlled(&cfg, &bad_crit_hi, 1, 20, NULL) == AGENTOS_ERR_INVALID_ARG &&
        hres_run_controlled(&cfg, &null_script, 1, 20, NULL) == AGENTOS_ERR_INVALID_ARG &&
        hres_last_violation() != NULL;

    static const char *bad_scripts[] = {
        "R0:1 T[ C1 ]",
        "T[ T[ C1 ] ]",
        "T[ C1",
        "C1 ]",
        "W0:5",
        "T[ W16:1 ]",
        "T[ W0:-1 ]",
        "L0 C1",
        "U0",
        "L0 L0 U0",
        "L0 T[ W0:1 U0 ]",
        "R0:0",
        "R0:99",
        "R2:1",
        "B0:1,0:1",
        "F0:1",
        "F*",
        "R0:1 C1",
        "C0",
        "A0",
        "S-1",
        "Q1",
        "T[ C1 X ]"
    };
    bool all_bad_rejected = true;
    for (size_t i = 0; i < sizeof(bad_scripts) / sizeof(bad_scripts[0]); ++i) {
        hres_agent_spec_t s = { 1, "bad", 50, 0, 0, false, {0}, bad_scripts[i] };
        if (hres_run_controlled(&cfg, &s, 1, 20, NULL) != AGENTOS_ERR_INVALID_ARG ||
            hres_last_violation() == NULL) {
            printf("  unexpected accept for bad script: '%s'\n", bad_scripts[i]);
            all_bad_rejected = false;
        }
    }

    hres_agent_spec_t good_scripts[] = {
        { 1, "g1", 50, 0, 0, false, {0}, "R0:1 C1 F*" },
        { 2, "g2", 50, 0, 0, false, {0}, "T[ W0:42 R1:1 ] F1:1" },
        { 3, "g3", 50, 0, 0, false, {0}, "T[ L0 W1:7 ] U0" },
        { 4, "g4", 50, 0, 0, false, {0}, "T[ L1 W2:9 U1 ]" }
    };
    bool good_ok = (hres_run_controlled(&cfg, good_scripts, 4, 50, NULL) == AGENTOS_OK);

    CHECK(rejected_bounds && all_bad_rejected && good_ok,
          "test_invalid_inputs_and_bad_scripts",
          "invalid input/script validation mismatch");
}

static void test_trace_deterministic(void) {
    uint32_t totals[2] = { 5, 4 };
    res_config_t cfg = make_cfg(2, totals, RES_POLICY_AVOID_BANKER, RES_DEFAULT_MAX_ROLLBACKS);
    hres_agent_spec_t specs[3] = {
        { 1, "eng-1", 80, 0, 0, true, { 2, 1 }, "R0:1 C2 B0:1,1:1 C1 F*" },
        { 2, "eng-2", 50, 0, 0, true, { 2, 2 }, "R1:1 S1 R0:1 C2 F*" },
        { 3, "eng-3", 30, 1, 0, true, { 1, 1 }, "T[ W0:5 R0:1 C1 ] F0:1" }
    };
    const uint32_t seq[3] = { 1, 2, 3 };
    double_reset_script(OK_ENGINE);
    double_script_seq(seq, 3);
    hres_run_stats_t s1, s2;
    int rc1 = hres_run_controlled(&cfg, specs, 3, 100, &s1);
    uint64_t h1 = hres_trace_hash();
    int rc2 = hres_run_controlled(&cfg, specs, 3, 100, &s2);
    uint64_t h2 = hres_trace_hash();

    CHECK(rc1 == AGENTOS_OK && rc2 == AGENTOS_OK && h1 != 0 && h1 == h2 &&
          s1.completed == 3 && s2.completed == 3,
          "test_trace_deterministic", "trace hash differed across runs");
}

static void test_violation_conservation(void) {
    uint32_t totals[1] = { 2 };
    res_config_t cfg = make_cfg(1, totals, RES_POLICY_NONE, RES_DEFAULT_MAX_ROLLBACKS);
    hres_agent_spec_t specs[1] = {
        { 1, "eng-1", 50, 0, 0, false, {0}, "R0:1 C2 F*" }
    };
    double_reset_script(OK_ENGINE);
    int good = hres_run_controlled(&cfg, specs, 1, 50, NULL);
    double_reset_script(BREAK_CONSERVATION);
    int bad = hres_run_controlled(&cfg, specs, 1, 50, NULL);
    double_reset_script(OK_ENGINE);
    CHECK(good == AGENTOS_OK && bad == AGENTOS_ERR_INVALID_ARG && hres_last_violation() != NULL,
          "test_violation_conservation", "failed to separate OK vs BREAK_CONSERVATION");
}

static void test_violation_zombie_holds_resource(void) {
    uint32_t totals[1] = { 2 };
    res_config_t cfg = make_cfg(1, totals, RES_POLICY_NONE, RES_DEFAULT_MAX_ROLLBACKS);
    hres_agent_spec_t specs[1] = {
        { 1, "eng-1", 50, 0, 2, false, {0}, "R0:1 C5 F*" }
    };
    double_reset_script(OK_ENGINE);
    int good = hres_run_controlled(&cfg, specs, 1, 50, NULL);
    double_reset_script(BREAK_ZOMBIE_HOLD);
    int bad = hres_run_controlled(&cfg, specs, 1, 50, NULL);
    double_reset_script(OK_ENGINE);
    CHECK(good == AGENTOS_OK && bad == AGENTOS_ERR_INVALID_ARG && hres_last_violation() != NULL,
          "test_violation_zombie_holds_resource", "failed to catch BREAK_ZOMBIE_HOLD");
}

static void test_violation_unsafe_grant_under_banker(void) {
    /* total=3, both need max 3. After pid 1 gets 1 (avail=2, need1=2, need2=3),
     * granting pid 2 its 1 leaves avail=1, need1=2, need2=2 -> UNSAFE. */
    uint32_t totals[1] = { 3 };
    res_config_t cfg = make_cfg(1, totals, RES_POLICY_AVOID_BANKER, RES_DEFAULT_MAX_ROLLBACKS);
    hres_agent_spec_t specs[2] = {
        { 1, "p1", 80, 0, 0, true, { 3 }, "R0:1 C2 R0:2 C1 F*" },
        { 2, "p2", 50, 0, 0, true, { 3 }, "R0:1 C1 R0:2 C1 F*" }
    };
    const uint32_t seq12[2] = { 1, 2 };
    const uint32_t seq21[2] = { 2, 1 };

    double_reset_script(OK_ENGINE);
    double_script_alt_seq(1, seq12, 2, seq21, 2);
    double_script_defer(2, 2);
    int good = hres_run_controlled(&cfg, specs, 2, 100, NULL);

    double_reset_script(BREAK_UNSAFE_GRANT);
    double_script_alt_seq(1, seq12, 2, seq21, 2);
    int bad = hres_run_controlled(&cfg, specs, 2, 100, NULL);
    double_reset_script(OK_ENGINE);
    CHECK(good == AGENTOS_OK && bad == AGENTOS_ERR_INVALID_ARG && hres_last_violation() != NULL,
          "test_violation_unsafe_grant_under_banker", "failed to catch BREAK_UNSAFE_GRANT");
}

static void test_contract_tx_taint_and_rollback_cap(void) {
    uint32_t totals[2] = { 1, 1 };

    /* 6a: Cancel mid-TX restores final_mem[0] == 0 via real P2 LIFO undo. */
    res_config_t cfg_cancel = make_cfg(2, totals, RES_POLICY_NONE, 2);
    hres_agent_spec_t sp_cancel[1] = {
        { 2, "tx-cancel", 20, 0, 2, false, {0}, "T[ W0:42 L0 R0:1 C5 F* ] U0" }
    };
    double_reset_script(OK_ENGINE);
    hres_run_stats_t st_cancel;
    int rc_cancel = hres_run_controlled(&cfg_cancel, sp_cancel, 1, 50, &st_cancel);
    bool cancel_restored = (rc_cancel == AGENTOS_OK && st_cancel.canceled == 1 &&
                            st_cancel.final_mem[0] == 0);

    /* 6b: Rollback once, then hit cap=1 on 2nd deadlock -> terminate restores final_mem[0] == 0. */
    res_config_t cfg_cap = make_cfg(2, totals, RES_POLICY_DETECT_RECOVER, 1);
    hres_agent_spec_t sp_cap[3] = {
        { 1, "hi-1", 90, 0, 0, false, {0}, "R1:1 C2 R0:1 C1 F*" },
        { 2, "lo-tx", 20, 0, 0, false, {0}, "T[ W0:42 L0 R0:1 C2 R1:1 C1 F* ] U0" },
        { 3, "hi-2", 90, 4, 0, false, {0}, "R1:1 C2 R0:1 C1 F*" }
    };
    const scripted_victim_t cap_steps[2] = {
        { 2, RES_RECOVER_ROLLBACK },
        { 2, RES_RECOVER_TERMINATE }
    };
    double_reset_script(OK_ENGINE);
    double_script_victims(cap_steps, 2);
    hres_run_stats_t st_cap;
    int rc_cap = hres_run_controlled(&cfg_cap, sp_cap, 3, 100, &st_cap);
    bool cap_ok = (rc_cap == AGENTOS_OK && st_cap.victims_rolled_back == 1 &&
                   st_cap.victims_terminated == 1 && st_cap.final_mem[0] == 0);

    /* 6c: Requesting ROLLBACK on an AI-tainted TX must be caught by the harness! */
    res_config_t cfg_rb2 = make_cfg(2, totals, RES_POLICY_DETECT_RECOVER, 2);
    hres_agent_spec_t sp_taint[2] = {
        { 1, "hi", 90, 0, 0, false, {0}, "R1:1 C3 R0:1 C1 F*" },
        { 2, "ai-tx", 20, 0, 0, false, {0}, "T[ W0:42 R0:1 A1 R1:1 C1 F* ]" }
    };
    const scripted_victim_t term2[1] = { { 2, RES_RECOVER_TERMINATE } };
    const scripted_victim_t rb2[1] = { { 2, RES_RECOVER_ROLLBACK } };
    double_reset_script(OK_ENGINE);
    double_script_victims(term2, 1);
    int rc_taint_good = hres_run_controlled(&cfg_rb2, sp_taint, 2, 100, NULL);
    double_reset_script(OK_ENGINE);
    double_script_victims(rb2, 1);
    int rc_taint_bad = hres_run_controlled(&cfg_rb2, sp_taint, 2, 100, NULL);
    bool taint_caught = (rc_taint_good == AGENTOS_OK &&
                         rc_taint_bad == AGENTOS_ERR_INVALID_ARG &&
                         hres_last_violation() != NULL);

    /* 6d: Requesting ROLLBACK when max_rollbacks_per_agent == 0 must be caught! */
    res_config_t cfg_rb0 = make_cfg(2, totals, RES_POLICY_DETECT_RECOVER, 0);
    hres_agent_spec_t sp_rb0[2] = {
        { 1, "hi", 90, 0, 0, false, {0}, "R1:1 C2 R0:1 C1 F*" },
        { 2, "tx0", 20, 0, 0, false, {0}, "T[ W0:42 R0:1 C2 R1:1 C1 F* ]" }
    };
    double_reset_script(OK_ENGINE);
    double_script_victims(term2, 1);
    int rc_cap_good = hres_run_controlled(&cfg_rb0, sp_rb0, 2, 100, NULL);
    double_reset_script(OK_ENGINE);
    double_script_victims(rb2, 1);
    int rc_cap_bad = hres_run_controlled(&cfg_rb0, sp_rb0, 2, 100, NULL);
    double_reset_script(OK_ENGINE);
    bool zero_cap_caught = (rc_cap_good == AGENTOS_OK &&
                            rc_cap_bad == AGENTOS_ERR_INVALID_ARG &&
                            hres_last_violation() != NULL);

    CHECK(cancel_restored && cap_ok && taint_caught && zero_cap_caught,
          "test_contract_tx_taint_and_rollback_cap",
          "TX rollback restore / taint / rollback-cap check failed");
}

static void test_violation_stale_request_after_rollback(void) {
    uint32_t totals[2] = { 1, 1 };
    res_config_t cfg = make_cfg(2, totals, RES_POLICY_DETECT_RECOVER, 2);
    hres_agent_spec_t specs[2] = {
        { 1, "hi", 90, 0, 0, false, {0}, "R1:1 C2 R0:1 C1 F*" },
        { 2, "lo-tx", 20, 0, 0, false, {0}, "T[ W0:42 R0:1 C2 R1:1 C1 F* ]" }
    };
    const scripted_victim_t rb2[1] = { { 2, RES_RECOVER_ROLLBACK } };
    double_reset_script(OK_ENGINE);
    double_script_victims(rb2, 1);
    hres_run_stats_t st;
    int good = hres_run_controlled(&cfg, specs, 2, 100, &st);
    double_reset_script(BREAK_STALE_WAIT_REQUEST);
    double_script_victims(rb2, 1);
    int bad = hres_run_controlled(&cfg, specs, 2, 100, NULL);
    double_reset_script(OK_ENGINE);
    CHECK(good == AGENTOS_OK && st.victims_rolled_back == 1 &&
          bad == AGENTOS_ERR_INVALID_ARG && hres_last_violation() != NULL,
          "test_violation_stale_request_after_rollback",
          "failed to catch BREAK_STALE_WAIT_REQUEST");
}

static void test_contract_live_cancel_storm(void) {
    uint32_t totals[2] = { 4, 4 };
    res_config_t cfg = make_cfg(2, totals, RES_POLICY_NONE, RES_DEFAULT_MAX_ROLLBACKS);
    hres_agent_spec_t specs[24];
    for (uint32_t i = 0; i < 24; ++i) {
        specs[i].pid = i + 1;
        specs[i].name = "worker";
        specs[i].criticality = (int32_t)(20 + (i % 70));
        specs[i].arrival = i % 3;
        specs[i].kill_tick = (i % 2 == 0) ? (uint64_t)(2 + (i % 10)) : 0;
        specs[i].has_max_claim = false;
        memset(specs[i].max_claim, 0, sizeof(specs[i].max_claim));
        specs[i].script = (i % 2 == 0)
            ? "T[ W0:7 R0:1 C40 F* ]"
            : "T[ W1:3 R1:1 C5 F* ]";
    }
    double_reset_script(OK_ENGINE);
    hres_run_stats_t st;
    int rc = hres_run_live(&cfg, specs, 24, 5000, &st);
    CHECK(rc == AGENTOS_OK && st.canceled > 0 && st.completed > 0 &&
          st.completed + st.canceled == 24 && hres_last_violation() == NULL,
          "test_contract_live_cancel_storm",
          "24-thread live cancel storm failed");
}

static bool json_brackets_balanced(const char *buf) {
    int braces = 0, brackets = 0;
    bool in_str = false, esc = false;
    for (const char *p = buf; *p; ++p) {
        if (esc) { esc = false; continue; }
        if (in_str) {
            if (*p == '\\') esc = true;
            else if (*p == '"') in_str = false;
            continue;
        }
        if (*p == '"') in_str = true;
        else if (*p == '{') braces++;
        else if (*p == '}') { if (--braces < 0) return false; }
        else if (*p == '[') brackets++;
        else if (*p == ']') { if (--brackets < 0) return false; }
    }
    return !in_str && braces == 0 && brackets == 0;
}

static void test_json_trace_dump(void) {
    const char *path = "tmp_p4_contract_trace.json";
    uint32_t totals[2] = { 3, 3 };
    res_config_t cfg = make_cfg(2, totals, RES_POLICY_AVOID_BANKER, RES_DEFAULT_MAX_ROLLBACKS);
    hres_agent_spec_t specs[2] = {
        { 1, "eng-1", 80, 0, 0, true, { 2, 1 }, "R0:1 C1 F*" },
        { 2, "eng-2", 50, 0, 0, true, { 1, 2 }, "R1:1 C1 F*" }
    };
    const uint32_t seq[2] = { 1, 2 };

    double_reset_script(OK_ENGINE);
    double_script_seq(seq, 2);
    hres_set_trace_file(NULL, NULL);
    hres_set_trace_file(path, "p4_contract_smoke");
    int rc = hres_run_controlled(&cfg, specs, 2, 50, NULL);

    FILE *fp = fopen(path, "rb");
    bool ok = false;
    if (rc == AGENTOS_OK && fp) {
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (sz > 0) {
            char *buf = malloc((size_t)sz + 1);
            if (buf) {
                size_t nr = fread(buf, 1, (size_t)sz, fp);
                buf[nr] = '\0';
                ok = strstr(buf, "\"schema_version\": 1") != NULL &&
                     strstr(buf, "\"source\": \"student_c_harness\"") != NULL &&
                     strstr(buf, "\"scenario\": \"p4_contract_smoke\"") != NULL &&
                     strstr(buf, "\"policy\": \"AVOID_BANKER\"") != NULL &&
                     strstr(buf, "\"frames\"") != NULL &&
                     strstr(buf, "\"stats\"") != NULL &&
                     json_brackets_balanced(buf);
                free(buf);
            }
        }
        fclose(fp);
    }
    (void)remove(path);

    CHECK(ok, "test_json_trace_dump", "JSON trace dump missing expected schema fields");
}

static void test_cancel_blocked_on_p2_lock(void) {
    uint32_t totals[1] = { 1 };
    res_config_t cfg = make_cfg(1, totals, RES_POLICY_NONE, RES_DEFAULT_MAX_ROLLBACKS);
    hres_agent_spec_t specs[3] = {
        { 1, "holder", 80, 0, 0, false, {0}, "L0 C4 U0" },
        { 2, "mid-tx", 50, 0, 2, false, {0}, "T[ W0:42 L0 R0:1 C2 F* ] U0" },
        { 3, "waiter", 40, 1, 0, false, {0}, "L0 C1 U0" }
    };
    double_reset_script(OK_ENGINE);
    hres_run_stats_t st;
    int rc = hres_run_controlled(&cfg, specs, 3, 50, &st);
    CHECK(rc == AGENTOS_OK && st.completed == 2 && st.canceled == 1 &&
          st.final_mem[0] == 0 && hres_last_violation() == NULL,
          "test_cancel_blocked_on_p2_lock",
          "canceling agent blocked on P2 lock leaked lock or left TX dirty");
}

static void test_live_detect_recover_rollback_and_cancel(void) {
    uint32_t totals[2] = { 1, 1 };
    res_config_t cfg = make_cfg(2, totals, RES_POLICY_DETECT_RECOVER, 1);
    hres_agent_spec_t specs[4] = {
        { 1, "hi",     90, 0, 0,  false, {0}, "R1:1 C20 R0:1 C5 F*" },
        { 2, "lo-tx",  20, 0, 0,  false, {0}, "T[ W0:42 R0:1 C20 R1:1 C5 F* ]" },
        { 3, "tainted",30, 5, 0,  false, {0}, "T[ W1:7 A6 R0:1 C10 F* ]" },
        { 4, "cancel", 40, 2, 10, false, {0}, "T[ W2:99 C100 ]" }
    };
    const scripted_victim_t live_steps[4] = {
        { 2, RES_RECOVER_ROLLBACK },
        { 2, RES_RECOVER_TERMINATE },
        { 3, RES_RECOVER_TERMINATE },
        { 1, RES_RECOVER_TERMINATE }
    };
    double_reset_script(OK_ENGINE);
    double_script_victims(live_steps, 4);
    hres_run_stats_t st;
    int rc = hres_run_live(&cfg, specs, 4, 5000, &st);
    double_reset_script(OK_ENGINE);
    CHECK(rc == AGENTOS_OK && st.canceled >= 1 && st.completed >= 1 &&
          st.final_mem[2] == 0 && hres_last_violation() == NULL,
          "test_live_detect_recover_rollback_and_cancel",
          "live DETECT_RECOVER rollback/cancel race failed");
}

static bool g_lock_held_during_pass1 = false;
static agentos_mutex_t *g_pass1_check_lock = NULL;
static agentos_mutex_t *g_pass1_check_lock2 = NULL;
static agentos_thread_node_t *g_pass1_check_node = NULL;

static void check_lock_held_cb(void *arg) {
    (void)arg;
    agentos_lockdep_engine_t *eng = agentos_get_engine();
    agentos_wfg_lock(eng);
    g_lock_held_during_pass1 =
        (g_pass1_check_lock->owner == g_pass1_check_node) &&
        (g_pass1_check_lock2->owner == g_pass1_check_node);
    agentos_wfg_unlock(eng);
}

static void test_tx_two_pass_unwind_invariant(void) {
    agentos_engine_init(NULL);
    agentos_thread_node_t *node = NULL;
    agentos_err_t rreg = agentos_thread_register("tx-2pass", 50, &node);
    agentos_mutex_t m;
    agentos_mutex_init(&m, "L_2PASS", 0);
    agentos_tx_journal_t tx;
    memset(&tx, 0, sizeof(tx));
    uint32_t slot = 0, val = 77;
    bool ok = false;

    if (rreg == AGENTOS_OK && node) {
        g_lock_held_during_pass1 = false;
        g_pass1_check_lock = &m;
        g_pass1_check_node = node;

        agentos_tx_begin_internal(&tx);
        bool locked = (agentos_mutex_trylock(&m) == AGENTOS_OK);
        bool wrote = (agentos_tx_write(&tx, &slot, &val, sizeof(val)) == AGENTOS_OK);
        bool pushed = (tx.record_count < AGENTOS_TX_MAX_UNDO_RECORDS);
        if (pushed) {
            agentos_undo_record_t *rec = &tx.records[tx.record_count++];
            rec->type = AGENTOS_UNDO_CUSTOM;
            rec->disarmed = false;
            rec->data.custom_rec.fn = check_lock_held_cb;
            rec->data.custom_rec.arg = NULL;
        }
        agentos_mutex_t m2;
        agentos_mutex_init(&m2, "L_2PASS_2", 1);
        g_pass1_check_lock2 = &m2;
        bool locked2 = (agentos_mutex_trylock(&m2) == AGENTOS_OK);

        agentos_tx_cleanup_handler(&tx);

        agentos_lockdep_engine_t *eng = agentos_get_engine();
        agentos_wfg_lock(eng);
        bool both_unlocked = (m.owner == NULL && m2.owner == NULL);
        agentos_wfg_unlock(eng);

        ok = locked && locked2 && wrote && pushed &&
             g_lock_held_during_pass1 && slot == 0 && both_unlocked;
        agentos_mutex_destroy(&m2);
    }
    agentos_mutex_destroy(&m);
    if (node) agentos_thread_unregister(node);
    agentos_engine_destroy(NULL);

    CHECK(ok, "test_tx_two_pass_unwind_invariant",
          "TX cleanup did not preserve strict two-pass (state before lock unlock) unwind");
}

int main(void) {
    printf("=== AgentOS P4 public contract tests ===\n");
    test_invalid_inputs_and_bad_scripts();
    test_trace_deterministic();
    test_violation_conservation();
    test_violation_zombie_holds_resource();
    test_violation_unsafe_grant_under_banker();
    test_contract_tx_taint_and_rollback_cap();
    test_violation_stale_request_after_rollback();
    test_contract_live_cancel_storm();
    test_json_trace_dump();
    test_cancel_blocked_on_p2_lock();
    test_live_detect_recover_rollback_and_cancel();
    test_tx_two_pass_unwind_invariant();
    printf("=== %s (%d failure%s) ===\n", g_failures ? "FAILED" : "ALL PASSED",
           g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
