#ifndef HARNESS_RES_H
#define HARNESS_RES_H

/* AgentOS P4 — instructor resource harness driver API (INSTRUCTOR-OWNED). */

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "agentos_res.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HRES_MAX_LOCKS   16
#define HRES_STATE_SLOTS 16

typedef enum {
    OUTCOME_COMPLETED     = 0,
    OUTCOME_DENIED        = 1,
    OUTCOME_VICTIM_KILLED = 2,
    OUTCOME_CANCELED      = 3,
    OUTCOME_STALLED       = 4
} hres_outcome_t;

/*
 * One agent in a Phase 4 workload. `script` is a space-separated token list
 * executed by the agent's P2 thread:
 *   C<n>                compute for n ticks (n >= 1)
 *   S<n>                sleep for n ticks (n >= 0)
 *   A<n>                AI Core inference for n ticks (n >= 1); irreversible —
 *                       if executed inside T[...], marks irreversible_tainted
 *                       so RES_RECOVER_ROLLBACK is forbidden
 *   L<id>               lock harness-owned P2 agentos_mutex_t id (0..HRES_MAX_LOCKS-1)
 *   U<id>               unlock P2 agentos_mutex_t id (0..HRES_MAX_LOCKS-1)
 *   R<t>:<q>            request q units of resource type t via res_request
 *   B<t1>:<q1>,...      atomic multi-resource batch request in one req vector
 *   F<t>:<q>            release q units of resource type t via res_release,
 *                       then invoke res_wake_waiters
 *   F*                  release all currently held resource units, then
 *                       invoke res_wake_waiters
 *   T[ ... ]            open/commit a P2 agentos_tx_journal_t transaction block;
 *                       on RES_RECOVER_ROLLBACK before ']', LIFO undo restores
 *                       modified state slots and res_agent_rollback rewinds
 *   W<slot>:<val>       write val into shared state slot (0..HRES_STATE_SLOTS-1);
 *                       logged via agentos_tx_write when inside T[...]
 *   X                   explicit normal exit (implicit at end of script)
 *
 * `kill_tick`: if nonzero, the harness externally cancels the agent at that
 * tick via res_agent_terminate(pid, RES_TERM_CANCELED) whether active or waiting.
 */
typedef struct {
    uint32_t    pid;
    const char *name;
    int32_t     criticality;
    uint64_t    arrival;
    uint64_t    kill_tick;
    bool        has_max_claim;
    uint32_t    max_claim[RES_MAX_TYPES];
    const char *script;
} hres_agent_spec_t;

typedef struct {
    uint64_t       ticks;
    uint32_t       completed;
    uint32_t       critical_completed;
    uint32_t       critical_total;
    uint32_t       denied;
    uint32_t       victims_terminated;
    uint32_t       victims_rolled_back;
    uint32_t       canceled;
    uint32_t       deadlocks_detected;
    int64_t        total_victim_cost;
    uint64_t       max_wait_ticks;
    uint64_t       p99_wait_ticks;
    hres_outcome_t outcomes[RES_MAX_AGENTS];
    uint32_t       final_mem[HRES_STATE_SLOTS];
} hres_run_stats_t;

/* Deterministic logical-clock execution mode. */
int         hres_run_controlled(const res_config_t *cfg,
                                const hres_agent_spec_t *specs,
                                size_t n, uint64_t max_ticks,
                                hres_run_stats_t *out_stats);

/* Concurrent real-pthread execution mode on top of P2 threads. */
int         hres_run_live(const res_config_t *cfg,
                          const hres_agent_spec_t *specs,
                          size_t n, uint32_t max_ms,
                          hres_run_stats_t *out_stats);

/* Deterministic hash over events of the last run. */
uint64_t    hres_trace_hash(void);

/* Human-readable reason the last run failed or violated the contract, or NULL. */
const char *hres_last_violation(void);

/* Optional JSON trace output path and scenario label (pass NULL to disable). */
void        hres_set_trace_file(const char *path, const char *scenario_name);

#ifdef __cplusplus
}
#endif

#endif /* HARNESS_RES_H */
