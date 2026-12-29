#ifndef FASTCONTROL_CLAUDE_REGISTRY_H
#define FASTCONTROL_CLAUDE_REGISTRY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum ClaudeOwnerKind {
    CLAUDE_OWNER_NONE = 0,
    CLAUDE_OWNER_SELF = 1,
    CLAUDE_OWNER_BG = 2,
    CLAUDE_OWNER_INTERACTIVE = 3
} ClaudeOwnerKind;

typedef enum ClaudeHandoffAction {
    CLAUDE_HANDOFF_PROCEED = 0,
    CLAUDE_HANDOFF_STOP_BG = 1,
    CLAUDE_HANDOFF_STOP_DESKTOP_CHILD = 2,
    CLAUDE_HANDOFF_OWNER_BUSY = 3,
    CLAUDE_HANDOFF_FORCE_TAKEOVER = 4
} ClaudeHandoffAction;

typedef struct ClaudeOwner {
    ClaudeOwnerKind kind;
    char session_id[64];
    char bg_id[64];
    char cwd[1024];
    char entrypoint[64];
    char status[32];
    char host_session_id[64];
    pid_t pid;
    int64_t started_at_ms;
    int64_t proc_start_sec;
    bool has_active_helpers;
} ClaudeOwner;

typedef struct ClaudeRegistry {
    ClaudeOwner *owners;
    size_t count;
    size_t cap;
} ClaudeRegistry;

/* Parse procStart string (ctime UTC/local, RFC3339, or numeric epoch) */
bool claude_parse_proc_start(const char *s, int64_t *out_utc_sec, int64_t *out_local_sec);

/* Query live OS process start time (Unix seconds) and process name via sysctl */
bool claude_pid_info(pid_t pid, int64_t *out_start_sec, char *out_comm, size_t comm_cap);

/* Validate PID liveness and procStart match (+/- 2s tolerance) to reject recycled PIDs */
bool claude_pid_matches(pid_t pid, const char *proc_start_str, int64_t started_at_ms);

/*
 * Scan sessions_dir for .json session records, strictly skipping .key and
 * non-.json files without ever opening or reading .key files. If verify_pids
 * is true, filters out dead and recycled PIDs via kill(pid, 0) and sysctl
 * KERN_PROC_PID start-time comparison.
 */
bool claude_registry_scan_dir(const char *sessions_dir, bool verify_pids, ClaudeRegistry *out);

/* Merge `claude agents --json` background/interactive agent entries into registry */
void claude_registry_merge_agents_json(ClaudeRegistry *reg, const char *json, size_t len);

/* Lookup owner for a session_id (returns NULL if unowned) */
const ClaudeOwner *claude_registry_find(const ClaudeRegistry *reg, const char *session_id);

/* Check whether a Claude session has recently active in-flight subagent helpers */
bool claude_session_has_active_helpers(const char *session_jsonl_path,
                                       int64_t owner_started_sec,
                                       int64_t now_sec);

/* Decide single-writer handoff action for op: "send" / "wake" */
ClaudeHandoffAction claude_decide_handoff(const ClaudeOwner *owner, bool takeover);

/* Check if PID is a safe Claude child to signal (never Claude GUI app or PID <= 1) */
bool claude_pid_safe_to_signal(pid_t pid);

/* Free registry heap allocations */
void claude_registry_free(ClaudeRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_CLAUDE_REGISTRY_H */
