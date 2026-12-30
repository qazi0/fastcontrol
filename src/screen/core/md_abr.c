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
        /* LAN or Direct path: allow full crisp native Retina/5K/6K HEVC 4:4:4 text up to 65 Mbps
         * (full uint16_t range), clamped by client cfg_max_kbps when explicitly set lower. */
        if (abr->preset == MD_QUALITY_CRISP_TEXT) {
            ceil_kbps = 65000u;
            floor_kbps = 2500u;
        } else if (abr->preset == MD_QUALITY_BALANCED) {
            ceil_kbps = 55000u;
            floor_kbps = 1500u;
        } else {
            ceil_kbps = 25000u;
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
    } else if (preset == MD_QUALITY_CRISP_TEXT) {
        /* Start Crisp Text LAN at 24 Mbps so native 3.5K/5K/6K HEVC 4:4:4 opens sharp
         * and ramps smoothly up to 65 Mbps without starving initial keyframes. */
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
    abr->congestion_ceiling_kbps = 0u;
    abr->congestion_ceiling_set_us = 0u;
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
    if (cfg->max_bitrate_kbps > 0u && abr->congestion_ceiling_kbps > (uint32_t)cfg->max_bitrate_kbps) {
        abr->congestion_ceiling_kbps = (uint32_t)cfg->max_bitrate_kbps;
    }
    if (cfg->target_fps >= 15u && cfg->target_fps <= 144u) {
        abr->base_fps = cfg->target_fps;
        if (abr->target_fps > abr->base_fps || abr->congested_streak == 0u) {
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

    /* Classify LAN paths by baseline RTT: wired Ethernet (< 2.5 ms) and clean Wi-Fi 6/6E/7
     * (2.5-12 ms) scale smoothly up to abr->max_kbps (up to 65 Mbps for Crisp Text) while
     * active RTT-spike and loss feedback prevents bufferbloat; only high-baseline noisy Wi-Fi
     * (>= 12 ms baseline RTT) applies a protective ceiling. */
    bool is_tailscale = (abr->path_kind == MD_PATH_TAILSCALE || abr->path_kind == MD_PATH_UNKNOWN);
    bool is_wired_lan = (!is_tailscale && (abr->min_rtt_us == 0u || abr->min_rtt_us < 2500u));
    bool is_noisy_wifi = (!is_tailscale && abr->min_rtt_us >= 12000u);
    uint32_t eff_max_kbps = abr->max_kbps;
    if (is_noisy_wifi) {
        uint32_t noisy_cap = (abr->preset == MD_QUALITY_CRISP_TEXT) ? 28000u : 22000u;
        if (eff_max_kbps > noisy_cap) {
            eff_max_kbps = noisy_cap;
        }
    }
    if (abr->target_kbps > eff_max_kbps) {
        abr->target_kbps = eff_max_kbps;
        abr->ceiling_clamped = true;
    }

    /* Detect AP queuing delay early on LAN (>= 65 ms absolute or > 2x baseline + 20 ms)
     * so shared Wi-Fi links drain immediately instead of spiraling into multi-second bloat.
     * Keep target_fps locked at base_fps across RTT jitter, stepping FPS down only under
     * sustained severe packet loss (>= 15%). */
    uint32_t abs_bloat_us = is_tailscale ? 220000u : 65000u;
    uint32_t rel_slack_us = is_tailscale ? 50000u : 20000u;
    bool rtt_spike = (rtt_us >= abs_bloat_us) ||
                     (abr->min_rtt_us > 0u && rtt_us > abr->min_rtt_us * 2u + rel_slack_us);
    bool severe_bloat = (rtt_us >= (is_tailscale ? 260000u : 150000u)) || (loss_permille >= 150u);
    bool congested = (loss_permille >= 40u) || rtt_spike;
    uint64_t cong_cooldown_us = severe_bloat ? 500000u : 700000u;

    if (congested) {
        abr->clean_streak = 0u;
        if (abr->last_congestion_us == 0u || now_us >= abr->last_congestion_us + cong_cooldown_us) {
            uint32_t pre_cut_kbps = abr->target_kbps;
            uint32_t learned = (pre_cut_kbps * 85u) / 100u;
            if (learned < abr->min_kbps) {
                learned = abr->min_kbps;
            }
            if (learned > eff_max_kbps) {
                learned = eff_max_kbps;
            }
            if (abr->congestion_ceiling_kbps == 0u || learned < abr->congestion_ceiling_kbps) {
                abr->congestion_ceiling_kbps = learned;
            } else {
                abr->congestion_ceiling_kbps = (abr->congestion_ceiling_kbps + learned) / 2u;
            }
            abr->congestion_ceiling_set_us = now_us;

            if (loss_permille >= 150u) {
                if (abr->congested_streak < 255u) {
                    abr->congested_streak++;
                }
            } else {
                abr->congested_streak = 0u;
            }
            uint32_t drop_pct = severe_bloat ? 35u : 25u;
            uint32_t reduced = abr->target_kbps - (abr->target_kbps * drop_pct) / 100u;
            if (reduced < abr->min_kbps) {
                reduced = abr->min_kbps;
            }
            abr->target_kbps = reduced;
            /* Step capture FPS only under sustained severe RF loss (>= 15% for >= 2s),
             * never on Wi-Fi RTT jitter alone so high FPS stays fluid. */
            if (loss_permille >= 150u && abr->congested_streak >= 4u && abr->base_fps >= 60u) {
                abr->target_fps = (abr->base_fps > 60u && abr->target_fps > 60u) ? 60u : 30u;
            }
            abr->last_congestion_us = now_us;
        }
    } else if (loss_permille < 20u &&
               rtt_us < (is_tailscale ? 110000u : 45000u) &&
               !(abr->min_rtt_us > 0u && !is_tailscale && rtt_us > abr->min_rtt_us + 12000u) &&
               (abr->last_congestion_us == 0u || now_us >= abr->last_congestion_us + 2000000ULL) &&
               now_us >= abr->last_update_us + 350000u) {
        abr->congested_streak = 0u;
        if (abr->clean_streak < 255u) {
            abr->clean_streak++;
        }

        /* Decay learned congestion ceiling slowly after >= 12 s of clean zero-congestion link. */
        if (abr->congestion_ceiling_kbps > 0u &&
            now_us >= abr->congestion_ceiling_set_us + 12000000ULL) {
            uint32_t lifted = abr->congestion_ceiling_kbps +
                              (abr->congestion_ceiling_kbps * 15u + 99u) / 100u;
            if (lifted >= eff_max_kbps) {
                abr->congestion_ceiling_kbps = 0u;
                abr->congestion_ceiling_set_us = 0u;
            } else {
                abr->congestion_ceiling_kbps = lifted;
                abr->congestion_ceiling_set_us = now_us;
            }
        }

        uint32_t probe_cap = eff_max_kbps;
        if (abr->congestion_ceiling_kbps > 0u && abr->congestion_ceiling_kbps < probe_cap) {
            probe_cap = abr->congestion_ceiling_kbps;
        }

        uint32_t step = is_tailscale
                          ? 600u
                          : ((is_wired_lan && rtt_us > 0u && rtt_us < 2500u && loss_permille < 10u)
                                 ? 6000u
                                 : (!is_noisy_wifi ? 2500u : 1500u));
        /* Damp probe steps when approaching a learned congestion ceiling to prevent sawtooth. */
        if (abr->congestion_ceiling_kbps > 0u &&
            abr->target_kbps * 4u >= probe_cap * 3u) {
            step = (step >= 1500u) ? (step / 3u) : 500u;
        }

        uint32_t grown = abr->target_kbps + step;
        if (grown > probe_cap) {
            grown = probe_cap;
        }
        if (grown > abr->target_kbps) {
            abr->target_kbps = grown;
        }
        /* Restore user-selected capture FPS quickly (~0.7s of clean link) once loss clears. */
        if (abr->target_fps < abr->base_fps && abr->clean_streak >= 2u) {
            abr->clean_streak = 0u;
            abr->target_fps = abr->base_fps;
        }
        abr->last_update_us = now_us;
    }

    bool fps_changed = (abr->target_fps != abr->last_notified_fps);
    bool clamped_down = abr->ceiling_clamped || (abr->last_notified_kbps > eff_max_kbps);
    bool is_cut = (abr->target_kbps < abr->last_notified_kbps);
    bool is_rise = (abr->target_kbps > abr->last_notified_kbps);
    uint32_t diff_kbps = is_rise ? (abr->target_kbps - abr->last_notified_kbps)
                                 : (abr->last_notified_kbps - abr->target_kbps);

    /* Asymmetric notification hysteresis: apply cuts, clamps, and FPS changes immediately,
     * while rate-limiting upward encoder bitrate reconfigs (>= 1.5 s and >= 12% delta) to
     * prevent codec reconfig storms (e.g. Qualcomm CCodecConfig coded.init-data stalls). */
    bool should_notify = false;
    if (clamped_down || fps_changed || abr->last_notified_kbps == 0u) {
        should_notify = true;
    } else if (is_cut) {
        if (diff_kbps * 20u >= abr->last_notified_kbps &&
            (abr->last_notify_us == 0u || now_us >= abr->last_notify_us + 250000u)) {
            should_notify = true;
        }
    } else if (is_rise) {
        bool hit_top = (abr->target_kbps == eff_max_kbps && diff_kbps * 20u >= abr->last_notified_kbps);
        bool big_step = (diff_kbps * 100u >= abr->last_notified_kbps * 12u);
        if ((big_step || hit_top) &&
            (abr->last_notify_us == 0u || now_us >= abr->last_notify_us + 1500000ULL)) {
            should_notify = true;
        }
    }

    if (should_notify) {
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
