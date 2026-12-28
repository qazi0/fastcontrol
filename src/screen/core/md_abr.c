#include "md_internal.h"

#include <string.h>

static void md_abr_apply_bounds(MdAbrController *abr, uint16_t cfg_max_kbps) {
    uint32_t floor_kbps = 4000u;
    uint32_t ceil_kbps = 25000u;

    if (abr->path_kind == MD_PATH_TAILSCALE || abr->path_kind == MD_PATH_UNKNOWN) {
        ceil_kbps = 12000u;
        if (abr->preset == MD_QUALITY_CRISP_TEXT) {
            floor_kbps = 2000u;
        } else if (abr->preset == MD_QUALITY_BALANCED) {
            floor_kbps = 1200u;
        } else {
            floor_kbps = 800u;
        }
    } else {
        /* LAN or Direct path: allow full crisp Retina text up to 25-28 Mbps while keeping
         * VideoToolbox above its frame-drop floor (2.5 Mbps for 2048x1328 Crisp Text). */
        ceil_kbps = 28000u;
        if (abr->preset == MD_QUALITY_CRISP_TEXT) {
            floor_kbps = 2500u;
        } else if (abr->preset == MD_QUALITY_BALANCED) {
            floor_kbps = 1500u;
        } else {
            floor_kbps = 1000u;
        }
    }

    if (cfg_max_kbps > 0u && (uint32_t)cfg_max_kbps < ceil_kbps) {
        ceil_kbps = (uint32_t)cfg_max_kbps;
    }
    if (ceil_kbps < floor_kbps) {
        floor_kbps = ceil_kbps;
    }

    abr->min_kbps = floor_kbps;
    abr->max_kbps = ceil_kbps;
    if (abr->target_kbps < abr->min_kbps) {
        abr->target_kbps = abr->min_kbps;
    } else if (abr->target_kbps > abr->max_kbps) {
        abr->target_kbps = abr->max_kbps;
        abr->ceiling_clamped = true;
    }
}

void md_abr_init(MdAbrController *abr,
                 MdPathKind path_kind,
                 MdQualityPreset preset,
                 uint16_t max_bitrate_kbps,
                 uint16_t target_fps) {
    if (!abr) {
        return;
    }
    memset(abr, 0, sizeof(*abr));
    abr->path_kind = path_kind;
    abr->preset = preset;
    abr->configured_max_kbps = max_bitrate_kbps;
    abr->base_fps = (target_fps >= 15u && target_fps <= 120u) ? (uint32_t)target_fps : 60u;
    abr->target_fps = abr->base_fps;
    abr->target_kbps = (path_kind == MD_PATH_TAILSCALE || path_kind == MD_PATH_UNKNOWN)
                         ? 6000u
                         : 10000u;
    md_abr_apply_bounds(abr, abr->configured_max_kbps);
    abr->ceiling_clamped = false;
    abr->last_notified_kbps = abr->target_kbps;
    abr->last_notified_fps = abr->target_fps;
    abr->initialized = true;
}

void md_abr_set_path(MdAbrController *abr, MdPathKind path_kind) {
    if (!abr || !abr->initialized) {
        return;
    }
    if (abr->path_kind == path_kind) {
        return;
    }
    abr->path_kind = path_kind;
    abr->srtt_us = 0u;
    abr->min_rtt_us = 0u;
    abr->congested_streak = 0u;
    abr->clean_streak = 0u;
    md_abr_apply_bounds(abr, abr->configured_max_kbps);
}

void md_abr_set_stream_config(MdAbrController *abr, const MdStreamConfig *cfg) {
    if (!abr || !cfg) {
        return;
    }
    if (!abr->initialized) {
        md_abr_init(abr, MD_PATH_LAN, cfg->preset, cfg->max_bitrate_kbps, cfg->target_fps);
        return;
    }
    abr->preset = cfg->preset;
    abr->configured_max_kbps = cfg->max_bitrate_kbps;
    if (cfg->target_fps >= 15u && cfg->target_fps <= 120u) {
        abr->base_fps = cfg->target_fps;
        if (abr->target_fps > abr->base_fps) {
            abr->target_fps = abr->base_fps;
        }
    }
    md_abr_apply_bounds(abr, abr->configured_max_kbps);
}

bool md_abr_on_feedback(MdAbrController *abr,
                        uint32_t rtt_us,
                        uint32_t loss_permille,
                        uint64_t now_us,
                        uint32_t *out_target_kbps,
                        uint32_t *out_target_fps) {
    if (!abr || !abr->initialized || !out_target_kbps || !out_target_fps) {
        return false;
    }
    if (rtt_us > 0u) {
        if (abr->srtt_us == 0u) {
            abr->srtt_us = rtt_us;
            abr->min_rtt_us = rtt_us;
        } else {
            abr->srtt_us = (abr->srtt_us * 3u + rtt_us) / 4u;
            if (rtt_us < abr->min_rtt_us) {
                abr->min_rtt_us = rtt_us;
            }
        }
    }
    abr->loss_permille = loss_permille;

    /* Normal home Wi-Fi fluctuates 5-60 ms; treat sustained AP bufferbloat (RTT >= 160 ms on LAN
     * or > 3x baseline + 70 ms) or packet loss >= 4% as congestion with calm damped backoff. */
    uint32_t abs_bloat_us = (abr->path_kind == MD_PATH_TAILSCALE || abr->path_kind == MD_PATH_UNKNOWN)
                                ? 240000u
                                : 160000u;
    bool rtt_spike = (rtt_us >= abs_bloat_us) ||
                     (abr->min_rtt_us > 0u && rtt_us > abr->min_rtt_us * 3u + 70000u);
    bool severe_bloat = (rtt_us >= 300000u) || (loss_permille >= 150u);
    bool congested = (loss_permille >= 40u) || rtt_spike;

    if (congested) {
        abr->clean_streak = 0u;
        if (now_us >= abr->last_congestion_us + 500000u) {
            if (abr->congested_streak < 255u) {
                abr->congested_streak++;
            }
            uint32_t drop_pct = severe_bloat ? 30u : 20u;
            uint32_t reduced = abr->target_kbps - (abr->target_kbps * drop_pct) / 100u;
            if (reduced < abr->min_kbps) {
                reduced = abr->min_kbps;
            }
            abr->target_kbps = reduced;
            /* Require sustained congestion (>= 3 intervals = 1.5s) before stepping capture FPS
             * so SCStream updateConfiguration never flaps on momentary Wi-Fi jitter. */
            if (abr->congested_streak >= 3u) {
                if ((loss_permille >= 150u || rtt_us >= 350000u) && abr->base_fps >= 60u) {
                    abr->target_fps = 30u;
                } else if ((loss_permille >= 80u || rtt_us >= 200000u) && abr->base_fps > 60u &&
                           abr->target_fps > 60u) {
                    abr->target_fps = 60u;
                }
            }
            abr->last_congestion_us = now_us;
        }
    } else if (loss_permille < 15u && rtt_us < 100000u &&
               now_us >= abr->last_congestion_us + 800000u &&
               now_us >= abr->last_update_us + 400000u) {
        abr->congested_streak = 0u;
        if (abr->clean_streak < 255u) {
            abr->clean_streak++;
        }
        uint32_t step = (abr->path_kind == MD_PATH_TAILSCALE || abr->path_kind == MD_PATH_UNKNOWN)
                          ? 600u
                          : 1800u;
        uint32_t grown = abr->target_kbps + step;
        if (grown > abr->max_kbps) {
            grown = abr->max_kbps;
        }
        abr->target_kbps = grown;
        /* Hysteresis (>= 6 clean intervals ~2.4s) before stepping capture FPS back up. */
        if (abr->target_fps < abr->base_fps && abr->clean_streak >= 6u) {
            abr->clean_streak = 0u;
            if (abr->target_fps < 60u && abr->base_fps >= 60u) {
                abr->target_fps = 60u;
            } else {
                abr->target_fps = abr->base_fps;
            }
        }
        abr->last_update_us = now_us;
    }

    uint32_t diff_kbps = (abr->target_kbps > abr->last_notified_kbps)
                           ? (abr->target_kbps - abr->last_notified_kbps)
                           : (abr->last_notified_kbps - abr->target_kbps);
    bool clamped_down = abr->ceiling_clamped || (abr->last_notified_kbps > abr->max_kbps);
    bool meaningful = clamped_down ||
                      (abr->target_fps != abr->last_notified_fps) ||
                      (abr->last_notified_kbps == 0u) ||
                      (diff_kbps * 20u >= abr->last_notified_kbps);

    if (meaningful &&
        (clamped_down || abr->last_notify_us == 0u || now_us >= abr->last_notify_us + 250000u)) {
        abr->last_notified_kbps = abr->target_kbps;
        abr->last_notified_fps = abr->target_fps;
        abr->last_notify_us = now_us;
        abr->ceiling_clamped = false;
        *out_target_kbps = abr->target_kbps;
        *out_target_fps = abr->target_fps;
        return true;
    }
    return false;
}
