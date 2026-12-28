#ifndef FASTCONTROL_SCREEN_MD_AGENT_H
#define FASTCONTROL_SCREEN_MD_AGENT_H

#include "screen/md_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MD_MAX_WINDOWS 64u
#define MD_MAX_AGENTS  32u

typedef struct MdWindowInfo {
    uint32_t window_id;
    int32_t pid;
    int32_t x;
    int32_t y;
    uint16_t width;
    uint16_t height;
    uint8_t is_onscreen;
    uint8_t is_focused;
    uint8_t is_coding_app;
    uint8_t reserved;
    char app_name[MD_MAX_NAME_LEN];
    char title[MD_MAX_TITLE_LEN];
} MdWindowInfo;

typedef struct MdWindowList {
    MdWindowInfo items[MD_MAX_WINDOWS];
    uint16_t count;
    uint32_t active_window_id;
    uint16_t display_width;
    uint16_t display_height;
} MdWindowList;

typedef enum MdAgentKind {
    MD_AGENT_ANTIGRAVITY = 1,
    MD_AGENT_CLAUDE_CODE = 2,
    MD_AGENT_CODEX       = 3,
    MD_AGENT_TERMINAL    = 4,
    MD_AGENT_IDE         = 5,
    MD_AGENT_FREEFALL    = 6
} MdAgentKind;

typedef enum MdAgentState {
    MD_AGENT_IDLE           = 0,
    MD_AGENT_RUNNING        = 1,
    MD_AGENT_NEEDS_APPROVAL = 2,
    MD_AGENT_FINISHED       = 3
} MdAgentState;

typedef struct MdAgentSession {
    uint8_t kind;
    uint8_t state;
    uint32_t window_id;
    int32_t pid;
    uint64_t updated_at_unix;
    char session_id[MD_MAX_NAME_LEN];
    char title[96];
    char detail[MD_MAX_TITLE_LEN];
} MdAgentSession;

typedef struct MdAgentList {
    MdAgentSession items[MD_MAX_AGENTS];
    uint16_t count;
    uint64_t sampled_at_unix;
} MdAgentList;

MdStatus md_agent_encode_window_list(const MdWindowList *list,
                                     uint8_t *out,
                                     size_t out_cap,
                                     size_t *out_len);
MdStatus md_agent_decode_window_list(const uint8_t *in,
                                     size_t in_len,
                                     MdWindowList *list);

MdStatus md_agent_encode_agent_list(const MdAgentList *list,
                                    uint8_t *out,
                                    size_t out_cap,
                                    size_t *out_len);
MdStatus md_agent_decode_agent_list(const uint8_t *in,
                                    size_t in_len,
                                    MdAgentList *list);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_MD_AGENT_H */
