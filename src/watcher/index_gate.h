/*
 * index_gate.h — Machine-wide per-project index coordination (#45).
 *
 * Multiple MCP server processes (one per agent session) can watch the same
 * project. Without cross-process coordination, every daemon independently
 * re-indexes on the same change — N sessions in one repo meant N concurrent
 * full-index workers writing the same cache DB. The gate serialises indexing
 * per project across processes and records the last successfully indexed
 * repo state so peers can skip work a sibling already did.
 *
 * Two artifacts per project under <cache_dir>/locks/:
 *   <project>.lock  — flock'd (exclusively) for the duration of an index run.
 *                     Advisory; released automatically if the holder dies.
 *   <project>.state — the state token last committed by a successful index.
 *
 * A state TOKEN identifies an exact repo state: "<HEAD>|<fp>" where fp is a
 * 64-bit FNV-1a hash of `git status --porcelain` output (plus submodule
 * status on POSIX). Same token ⇒ nothing changed since that index run.
 *
 * Depends on: foundation only.
 */
#ifndef CBM_INDEX_GATE_H
#define CBM_INDEX_GATE_H

#include <stdbool.h>
#include <stddef.h>

typedef struct cbm_index_gate cbm_index_gate_t;

/* Compute the current state token for root_path into out.
 * Returns 0 on success; CBM_NOT_FOUND when root_path is not a git repo or
 * cannot be probed (out is set to "" in that case).
 * When is_clean is non-NULL it receives true iff the working tree has no
 * modifications at all — the canonical state a fresh index reflects, which
 * lets a caller distinguish "nothing to do" from "unknown, index once". */
int cbm_index_state_token(const char *root_path, char *out, size_t out_size, bool *is_clean);

/* True when the shared state file for project_name records exactly `token`,
 * i.e. some process already indexed this state. False for empty/invalid
 * inputs, unreadable state files, or mismatch. */
bool cbm_index_gate_is_fresh(const char *project_name, const char *token);

/* Acquire the per-project index lock without blocking.
 * Returns the gate on success. On NULL, *busy (when non-NULL) distinguishes
 * the two failure modes: true means a peer process holds the lock and the
 * caller should skip and retry later; false means the gate is unusable on
 * this machine (no cache dir, invalid name) and the caller should proceed
 * UNGATED rather than stop indexing altogether. */
cbm_index_gate_t *cbm_index_gate_try_acquire(const char *project_name, bool *busy);

/* Record `token` as the last successfully indexed state, then release.
 * Passing a NULL/empty token just releases. NULL-safe. */
void cbm_index_gate_commit(cbm_index_gate_t *g, const char *token);

/* Release without recording (index failed or was skipped). NULL-safe. */
void cbm_index_gate_release(cbm_index_gate_t *g);

/* Forget the recorded state for a project. MUST be called whenever the cached
 * DB is deleted: the token describes the repo, not the cache, so a surviving
 * state file would still read "fresh" against a DB that no longer exists and
 * every session would skip re-indexing it. NULL-safe. */
void cbm_index_gate_forget(const char *project_name);

#endif /* CBM_INDEX_GATE_H */
