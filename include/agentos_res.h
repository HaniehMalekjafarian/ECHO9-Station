#ifndef AGENTOS_RES_H
#define AGENTOS_RES_H

/*
=========================================================================
* AgentOS P4 — Resource Manager & Deadlock Contract (INSTRUCTOR-OWNED,
* DO NOT MODIFY)
*
* The harness owns the logical clock, worker threads, P2 mutexes
* (agentos_mutex_t), and P2 transactional journals (agentos_tx_journal_t).
* It calls the res_* hooks below; students implement them in src/res_*.c.
*
* Thread-safety / locking boundary:
*   All res_* hooks must synchronize internal state using ONLY a leaf
*   pthread_mutex_t (rm_lock). While holding rm_lock, student code must
*   NEVER sleep, block on a condition variable, invoke P2 agentos_mutex_t
*   or agentos_tx_journal_t APIs, or perform I/O or AI work. Blocking
*   waits and P2 sync/TX operations belong exclusively to harness_res.c.
*   (No sleep(), usleep(), nanosleep(), or TSan suppressions are allowed.)
=========================================================================
*/

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "agentos_sync.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RES_MAX_TYPES             16
#define RES_MAX_AGENTS            64
#define RES_MAX_INSTANCES         1000
#define RES_NAME_MAX              32
#define RES_DEFAULT_MAX_ROLLBACKS 2

typedef enum {
    RES_POLICY_NONE                = 0, /* Naive grant if <= Available; observe deadlock */
    RES_POLICY_PREVENT_ORDER       = 1, /* Strict ascending order_rank across held types */
    RES_POLICY_PREVENT_ALL_OR_NONE = 2, /* Atomic claim only when currently holding 0 */
    RES_POLICY_AVOID_BANKER        = 3, /* Multi-instance Banker's safety check */
    RES_POLICY_AVOID_CLAIM_RAG     = 4, /* Single-instance Claim-Edge RAG avoidance */
    RES_POLICY_DETECT_RECOVER      = 5  /* Optimistic grant + detection + victim recovery */
} res_policy_t;

typedef enum {
    RES_GRANTED            = 0,  /* Full request vector atomically granted */
    RES_WAIT               = 1,  /* Deferred with Request[pid] recorded; zero partial grant */
    RES_DENIED_ORDER       = -1, /* Violates PREVENT_ORDER strict ascending order_rank */
    RES_DENIED_HOLD_WAIT   = -2, /* Violates PREVENT_ALL_OR_NONE (already holding units) */
    RES_DENIED_EXCEEDS_MAX = -3, /* Request > Need (or undeclared max under AVOID_*) */
    RES_DENIED_INVALID     = -4  /* Unknown/terminated PID, zero/overflow, or > Total */
} res_decision_t;

typedef enum {
    RES_AGENT_ACTIVE     = 0,
    RES_AGENT_WAITING    = 1,
    RES_AGENT_TERMINATED = 2 /* Zombie: visible in snapshot, must hold 0 units & 0 request */
} res_agent_state_t;

typedef enum {
    RES_TERM_NORMAL   = 0, /* Completed script normally */
    RES_TERM_CANCELED = 1, /* External kill/cancel fault injection */
    RES_TERM_VICTIM   = 2, /* Terminated by deadlock recovery */
    RES_TERM_DENIED   = 3  /* Terminated after denied request */
} res_term_reason_t;

typedef enum {
    RES_RECOVER_TERMINATE = 0, /* Terminate victim and release all held resources */
    RES_RECOVER_ROLLBACK  = 1  /* Rewind reversible TX victim and release its resources */
} res_recover_action_t;

typedef struct {
    char     name[RES_NAME_MAX];
    uint32_t total;      /* 1 .. RES_MAX_INSTANCES */
    uint32_t order_rank; /* Unique global rank for RES_POLICY_PREVENT_ORDER */
} res_type_spec_t;

typedef struct {
    uint32_t        num_types; /* 1 .. RES_MAX_TYPES */
    res_type_spec_t types[RES_MAX_TYPES];
    res_policy_t    policy;
    uint32_t        detect_period;           /* Ticks between scans (0 = stall-only) */
    uint32_t        max_rollbacks_per_agent; /* 0 means strictly 0 rollbacks allowed; default helper is RES_DEFAULT_MAX_ROLLBACKS */
} res_config_t;

typedef struct {
    uint32_t pid; /* Unique nonzero logical PID */
    char     name[RES_NAME_MAX];
    int32_t  criticality;
    bool     has_max_claim;
    uint32_t max_claim[RES_MAX_TYPES];
} res_agent_spec_t;

typedef struct {
    uint32_t pid;
    int32_t  criticality;
    uint64_t work_done;            /* CPU ticks completed since start or last rollback */
    uint32_t victim_count;         /* Previous victimizations (rollbacks/restarts) */
    bool     reversible;           /* True only inside open TX with no irreversible ops */
    bool     irreversible_tainted; /* True if irreversible op (e.g., AI Core) ran in scope */
} res_agent_meta_t;

typedef struct {
    uint32_t             victim_pid;
    res_recover_action_t action;
    int64_t              computed_cost;
} res_victim_plan_t;

typedef struct {
    uint32_t          num_types;
    uint32_t          num_agents;
    uint32_t          total[RES_MAX_TYPES];
    uint32_t          available[RES_MAX_TYPES];
    uint32_t          pids[RES_MAX_AGENTS];
    res_agent_state_t states[RES_MAX_AGENTS];
    uint32_t          allocation[RES_MAX_AGENTS][RES_MAX_TYPES];
    uint32_t          max_claim[RES_MAX_AGENTS][RES_MAX_TYPES];
    uint32_t          request[RES_MAX_AGENTS][RES_MAX_TYPES];
} res_snapshot_t;

/*
-------------------------------------------------------------------------
* Student hooks — implemented in src/res_*.c.
*
* Key semantics:
* - res_init/res_destroy: initialize/reset internal state under rm_lock.
*   For RES_POLICY_AVOID_CLAIM_RAG, every type must have total == 1.
* - res_agent_rollback(pid): clears Allocation[pid] (returning all held
*   units to Available) and Request[pid], restores RES_AGENT_ACTIVE, and
*   keeps Max[pid] intact.
* - res_check_safe(out_seq, out_len): Banker's safety check. When multiple
*   unfinished live agents satisfy Need[i] <= Work, always pick the one
*   with the LOWEST pid so out_seq is unique and deterministic.
* - res_detect_wfg vs res_detect_matrix:
*     * res_detect_wfg: single-instance Wait-For Graph (edge Pi -> Pj iff
*       Pi waits for a resource held by Pj); reports agents in nontrivial
*       SCCs (size >= 2 or self-loop), in ascending pid order.
*     * res_detect_matrix: multi-instance Silberschatz §7.6.2 algorithm.
*       Set Work = Available; for live agents (ACTIVE/WAITING), set
*       Finish[i] = true iff Allocation[i] == 0 (TERMINATED ignored).
*       Repeat while a live agent satisfies Finish[i] == false &&
*       Request[i] <= Work: Work += Allocation[i]; Finish[i] = true.
*       Remaining live agents with Finish[i] == false are deadlocked and
*       are written in ascending pid order.
* - res_select_victim: drop duplicate/terminated pids from deadlocked_pids (D),
*   then restrict D to D_contrib: agents p in D holding at least one unit of
*   some type r that ANOTHER agent q in D (q != p) is currently requesting
*   (Allocation[p][r] > 0 && Request[q][r] > 0). Merely holding units is not
*   enough: a bystander whose units nobody in D wants is never a victim.
*   Fallback if D_contrib is empty: agents in D with held_units > 0; if that
*   is empty too, every live agent in D.
*   Let can_rollback(p) = 1 iff meta.reversible &&
*   !meta.irreversible_tainted &&
*   meta.victim_count < cfg.max_rollbacks_per_agent, else 0.
*   Cost formula:
*     cost(p) = 100*criticality + 10*work_done + 500*victim_count
*               - 25*held_units - 150*can_rollback
*   Choose the candidate in D_contrib with minimum cost(p).
*   Tie-breakers: (1) lower criticality, (2) higher pid.
*   Set action = RES_RECOVER_ROLLBACK iff can_rollback(victim) == 1,
*   else RES_RECOVER_TERMINATE.
-------------------------------------------------------------------------
*/

/* Lifecycle & registration */
int            res_init(const res_config_t *cfg);
void           res_destroy(void);
int            res_agent_register(const res_agent_spec_t *spec);
int            res_agent_declare_max(uint32_t pid, const uint32_t max_claim[RES_MAX_TYPES]);

/* Core allocation, prevention, avoidance, and recovery state transitions */
res_decision_t res_request(uint32_t pid, const uint32_t req[RES_MAX_TYPES]);
int            res_release(uint32_t pid, const uint32_t rel[RES_MAX_TYPES]);
int            res_agent_terminate(uint32_t pid, res_term_reason_t reason);
int            res_agent_rollback(uint32_t pid);
size_t         res_wake_waiters(uint32_t *out_pids, size_t max_out);

/* Safety, deadlock detection, and victim selection */
bool           res_check_safe(uint32_t *out_seq, size_t *out_len);
int            res_detect_wfg(uint32_t *out_pids, size_t max_out);
int            res_detect_matrix(uint32_t *out_pids, size_t max_out);
int            res_select_victim(const uint32_t *deadlocked_pids, size_t count,
                                 const res_agent_meta_t *metas, size_t meta_count,
                                 res_victim_plan_t *out_plan);

/* Read-only snapshot for invariant verification and tracing */
int            res_snapshot(res_snapshot_t *out);

/*
-------------------------------------------------------------------------
* Harness services students may call (from inside their hooks).
-------------------------------------------------------------------------
*/

/* Current logical tick in controlled mode (or harness tick counter in live mode). */
uint64_t       hres_now(void);

#ifdef __cplusplus
}
#endif

#endif /* AGENTOS_RES_H */
