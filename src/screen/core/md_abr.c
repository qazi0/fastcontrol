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
        /* LAN or Direct path: allow full crisp Retina and 4:4:4 text up to 55 Mbps (clamped
         * by client cfg_max_kbps so mobile clients keep their exact ceiling). */
        ceil_kbps = 55000u;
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
    abr->base_fps = (target_fps >= 15u && target_fps <= 144u) ? (uint32_t)target_fps : 60u;
    abr->target_fps = abr->base_fps;
    if (path_kind == MD_PATH_TAILSCALE || path_kind == MD_PATH_UNKNOWN) {
        abr->target_kbps = 6000u;
    } else if (max_bitrate_kbps >= 24000u) {
        abr->target_kbps = 24000u;
    } else {
        abr->target_kbps = 14000u;
    }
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
    if (cfg->target_fps >= 15u && cfg->target_fps <= 144u) {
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

    /* Normal home Wi-Fi fluctuates 5-60 ms; treat sustained AP bufferbloat (RTT >= 140 ms on LAN
     * or > 3x baseline + 50 ms) or packet loss >= 4% as congestion for bitrate adaptation.
     * Keep target_fps locked at base_fps (120 FPS) across RTT jitter (matching LightDesk),
     * stepping FPS down only under sustained severe packet loss (>= 15%). */
    uint32_t abs_bloat_us = (abr->path_kind == MD_PATH_TAILSCALE || abr->path_kind == MD_PATH_UNKNOWN)
                                ? 220000u
                                : 140000u;
    bool rtt_spike = (rtt_us >= abs_bloat_us) ||
                     (abr->min_rtt_us > 0u && rtt_us > abr->min_rtt_us * 3u + 50000u);
    bool severe_bloat = (rtt_us >= 260000u) || (loss_permille >= 150u);
    bool congested = (loss_permille >= 40u) || rtt_spike;

    if (congested) {
        abr->clean_streak = 0u;
        if (now_us >= abr->last_congestion_us + 500000u) {
            if (loss_permille >= 150u) {
                if (abr->congested_streak < 255u) {
                    abr->congested_streak++;
                }
            } else {
                abr->congested_streak = 0u;
            }
            uint32_t drop_pct = severe_bloat ? 30u : 20u;
            uint32_t reduced = abr->target_kbps - (abr->target_kbps * drop_pct) / 100u;
            if (reduced < abr->min_kbps) {
                reduced = abr->min_kbps;
            }
            abr->target_kbps = reduced;
            /* Step capture FPS only under sustained severe RF loss (>= 15% for >= 2s),
             * never on Wi-Fi RTT jitter alone so 120 FPS stays fluid. */
            if (loss_permille >= 150u && abr->congested_streak >= 4u && abr->base_fps >= 60u) {
                abr->target_fps = (abr->base_fps > 60u && abr->target_fps > 60u) ? 60u : 30u;
            }
            abr->last_congestion_us = now_us;
        }
    } else if (loss_permille < 20u && rtt_us < 110000u &&
               now_us >= abr->last_congestion_us + 650000u &&
               now_us >= abr->last_update_us + 350000u) {
        abr->congested_streak = 0u;
        if (abr->clean_streak < 255u) {
            abr->clean_streak++;
        }
        uint32_t step = (abr->path_kind == MD_PATH_TAILSCALE || abr->path_kind == MD_PATH_UNKNOWN)
                          ? 600u
                          : ((rtt_us > 0u && rtt_us < 30000u && loss_permille < 10u) ? 4000u : 2000u);
        uint32_t grown = abr->target_kbps + step;
        if (grown > abr->max_kbps) {
            grown = abr->max_kbps;
        }
        abr->target_kbps = grown;
        /* Restore user-selected capture FPS quickly (~0.7s of clean link) once loss clears. */
        if (abr->target_fps < abr->base_fps && abr->clean_streak >= 2u) {
            abr->clean_streak = 0u;
            abr->target_fps = abr->base_fps;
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
