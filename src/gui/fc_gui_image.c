/*
 * fastcontrol: Portable C17 GUI Image Processing, Hashing, Diff, Overlays,
 * Coordinate Transforms, And Key-Combo Parser.
 *
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#include "screen/fc_gui.h"
#include "monocypher.h"

#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Memory Lifecycle Helpers
 * ========================================================================= */

void fc_gui_raw_frame_free(FcGuiRawFrame *frame) {
    if (!frame) {
        return;
    }
    free(frame->bgra);
    memset(frame, 0, sizeof(*frame));
}

void fc_gui_encoded_image_free(FcGuiEncodedImage *img) {
    if (!img) {
        return;
    }
    free(img->bytes);
    memset(img, 0, sizeof(*img));
}

void fc_gui_ax_tree_free(FcGuiAxTree *tree) {
    if (!tree) {
        return;
    }
    if (tree->nodes) {
        for (uint32_t i = 0u; i < tree->count; i++) {
            if (tree->nodes[i].platform_ref) {
                fc_gui_platform_ax_release_ref(tree->nodes[i].platform_ref);
                tree->nodes[i].platform_ref = NULL;
            }
        }
        free(tree->nodes);
    }
    memset(tree, 0, sizeof(*tree));
}

/* =========================================================================
 * Exact Coordinate Mapping Helpers
 * ========================================================================= */

bool fc_gui_transform_to_host(const FcGuiTransform *tr,
                              FcGuiCoordSpace space,
                              double in_x,
                              double in_y,
                              double *out_host_x,
                              double *out_host_y) {
    if (!out_host_x || !out_host_y || !isfinite(in_x) || !isfinite(in_y)) {
        return false;
    }
    if (space == FC_GUI_SPACE_HOST) {
        *out_host_x = in_x;
        *out_host_y = in_y;
        return true;
    }
    if (!tr || !isfinite(tr->origin_x) || !isfinite(tr->origin_y) ||
        !isfinite(tr->source_w) || !isfinite(tr->source_h) ||
        tr->source_w <= 0.0 || tr->source_h <= 0.0) {
        return false;
    }
    if (space == FC_GUI_SPACE_IMAGE) {
        if (tr->image_w == 0u || tr->image_h == 0u) {
            return false;
        }
        *out_host_x = tr->origin_x + (in_x / (double)tr->image_w) * tr->source_w;
        *out_host_y = tr->origin_y + (in_y / (double)tr->image_h) * tr->source_h;
        return true;
    }
    if (space == FC_GUI_SPACE_NORM) {
        *out_host_x = tr->origin_x + in_x * tr->source_w;
        *out_host_y = tr->origin_y + in_y * tr->source_h;
        return true;
    }
    return false;
}

bool fc_gui_transform_host_to_image(const FcGuiTransform *tr,
                                    double host_x,
                                    double host_y,
                                    double *out_img_x,
                                    double *out_img_y) {
    if (!tr || !out_img_x || !out_img_y || !isfinite(host_x) || !isfinite(host_y)) {
        return false;
    }
    if (!isfinite(tr->origin_x) || !isfinite(tr->origin_y) ||
        !isfinite(tr->source_w) || !isfinite(tr->source_h) ||
        tr->source_w <= 0.0 || tr->source_h <= 0.0 ||
        tr->image_w == 0u || tr->image_h == 0u) {
        return false;
    }
    *out_img_x = ((host_x - tr->origin_x) / tr->source_w) * (double)tr->image_w;
    *out_img_y = ((host_y - tr->origin_y) / tr->source_h) * (double)tr->image_h;
    return true;
}

/* =========================================================================
 * Hashing (BLAKE2b-64 Exact Hash + 64-Bit 9x8 dHash)
 * ========================================================================= */

static void format_hex64(uint64_t v, char out[FC_GUI_HASH_HEX_CAP]) {
    (void)snprintf(out, FC_GUI_HASH_HEX_CAP, "%016" PRIx64, v);
}

void fc_gui_image_compute_hashes(FcGuiRawFrame *frame) {
    if (!frame) {
        return;
    }
    frame->exact_hash = 0u;
    frame->dhash = 0u;
    frame->exact_hash_hex[0] = '\0';
    frame->dhash_hex[0] = '\0';

    if (!frame->bgra || frame->width == 0u || frame->height == 0u ||
        frame->stride < frame->width * 4u) {
        return;
    }

    /* 1. BLAKE2b-64 exact hash over dimensions + tightly packed BGRA rows */
    crypto_blake2b_ctx ctx;
    crypto_blake2b_init(&ctx, 8u);
    uint8_t dim_hdr[8];
    dim_hdr[0] = (uint8_t)(frame->width & 0xFFu);
    dim_hdr[1] = (uint8_t)((frame->width >> 8) & 0xFFu);
    dim_hdr[2] = (uint8_t)((frame->width >> 16) & 0xFFu);
    dim_hdr[3] = (uint8_t)((frame->width >> 24) & 0xFFu);
    dim_hdr[4] = (uint8_t)(frame->height & 0xFFu);
    dim_hdr[5] = (uint8_t)((frame->height >> 8) & 0xFFu);
    dim_hdr[6] = (uint8_t)((frame->height >> 16) & 0xFFu);
    dim_hdr[7] = (uint8_t)((frame->height >> 24) & 0xFFu);
    crypto_blake2b_update(&ctx, dim_hdr, sizeof(dim_hdr));

    size_t row_bytes = (size_t)frame->width * 4u;
    for (uint32_t y = 0u; y < frame->height; y++) {
        crypto_blake2b_update(&ctx, frame->bgra + (size_t)y * (size_t)frame->stride, row_bytes);
    }
    uint8_t digest[8];
    crypto_blake2b_final(&ctx, digest);
    uint64_t exact = 0u;
    for (size_t i = 0u; i < 8u; i++) {
        exact = (exact << 8) | (uint64_t)digest[i];
    }
    frame->exact_hash = exact;
    format_hex64(exact, frame->exact_hash_hex);

    /* 2. 64-bit 9x8 perceptual dHash over area-averaged BT.601 luma cells */
    double grid[8][9];
    for (uint32_t gy = 0u; gy < 8u; gy++) {
        uint32_t y0 = (uint32_t)(((uint64_t)gy * (uint64_t)frame->height) / 8u);
        uint32_t y1 = (uint32_t)(((uint64_t)(gy + 1u) * (uint64_t)frame->height) / 8u);
        if (y1 <= y0) {
            y1 = (y0 + 1u <= frame->height) ? (y0 + 1u) : frame->height;
        }
        if (y0 >= frame->height) {
            y0 = frame->height - 1u;
            y1 = frame->height;
        }
        for (uint32_t gx = 0u; gx < 9u; gx++) {
            uint32_t x0 = (uint32_t)(((uint64_t)gx * (uint64_t)frame->width) / 9u);
            uint32_t x1 = (uint32_t)(((uint64_t)(gx + 1u) * (uint64_t)frame->width) / 9u);
            if (x1 <= x0) {
                x1 = (x0 + 1u <= frame->width) ? (x0 + 1u) : frame->width;
            }
            if (x0 >= frame->width) {
                x0 = frame->width - 1u;
                x1 = frame->width;
            }
            uint64_t sum = 0u;
            uint64_t cnt = 0u;
            /* Subsample large cells gently to keep 4K hashing under 1 ms while staying smooth */
            uint32_t step_y = (y1 - y0 > 32u) ? ((y1 - y0) / 32u) : 1u;
            uint32_t step_x = (x1 - x0 > 32u) ? ((x1 - x0) / 32u) : 1u;
            for (uint32_t py = y0; py < y1; py += step_y) {
                const uint8_t *row = frame->bgra + (size_t)py * (size_t)frame->stride;
                for (uint32_t px = x0; px < x1; px += step_x) {
                    const uint8_t *p = row + (size_t)px * 4u;
                    uint32_t luma = (29u * (uint32_t)p[0] +
                                     150u * (uint32_t)p[1] +
                                     77u * (uint32_t)p[2]) >> 8;
                    sum += (uint64_t)luma;
                    cnt++;
                }
            }
            grid[gy][gx] = (cnt > 0u) ? ((double)sum / (double)cnt) : 0.0;
        }
    }

    uint64_t dh = 0u;
    for (uint32_t gy = 0u; gy < 8u; gy++) {
        for (uint32_t gx = 0u; gx < 8u; gx++) {
            uint32_t bit = gy * 8u + gx;
            if (grid[gy][gx] > grid[gy][gx + 1u]) {
                dh |= (1ULL << bit);
            }
        }
    }
    frame->dhash = dh;
    format_hex64(dh, frame->dhash_hex);
}

uint32_t fc_gui_dhash_distance(uint64_t a, uint64_t b) {
    uint64_t x = a ^ b;
    uint32_t count = 0u;
    while (x != 0u) {
        x &= (x - 1u);
        count++;
    }
    return count;
}

/* =========================================================================
 * Crop And High-Quality Area Downscale
 * ========================================================================= */

static uint8_t clamp_u8(double v) {
    if (v <= 0.0) return 0u;
    if (v >= 255.0) return 255u;
    return (uint8_t)(v + 0.5);
}

FcGuiStatus fc_gui_image_crop_and_scale(const FcGuiRawFrame *src,
                                        bool has_region,
                                        FcGuiRect region_host,
                                        uint32_t max_width,
                                        uint32_t max_height,
                                        FcGuiRawFrame *dst) {
    if (!src || !dst || !src->bgra || src->width == 0u || src->height == 0u ||
        src->stride < src->width * 4u) {
        return FC_GUI_ERR_INVALID;
    }

    double src_ox = isfinite(src->transform.origin_x) ? src->transform.origin_x : 0.0;
    double src_oy = isfinite(src->transform.origin_y) ? src->transform.origin_y : 0.0;
    double src_sw = (isfinite(src->transform.source_w) && src->transform.source_w > 0.0)
                        ? src->transform.source_w
                        : (double)src->width;
    double src_sh = (isfinite(src->transform.source_h) && src->transform.source_h > 0.0)
                        ? src->transform.source_h
                        : (double)src->height;

    uint32_t cx = 0u;
    uint32_t cy = 0u;
    uint32_t cw = src->width;
    uint32_t ch = src->height;

    double new_ox = src_ox;
    double new_oy = src_oy;
    double new_sw = src_sw;
    double new_sh = src_sh;

    if (has_region) {
        if (!isfinite(region_host.x) || !isfinite(region_host.y) ||
            !isfinite(region_host.w) || !isfinite(region_host.h) ||
            region_host.w <= 0.0 || region_host.h <= 0.0) {
            return FC_GUI_ERR_INVALID;
        }
        double px0_d = ((region_host.x - src_ox) / src_sw) * (double)src->width;
        double py0_d = ((region_host.y - src_oy) / src_sh) * (double)src->height;
        double px1_d = (((region_host.x + region_host.w) - src_ox) / src_sw) * (double)src->width;
        double py1_d = (((region_host.y + region_host.h) - src_oy) / src_sh) * (double)src->height;

        if (px0_d < 0.0) px0_d = 0.0;
        if (py0_d < 0.0) py0_d = 0.0;
        if (px1_d > (double)src->width) px1_d = (double)src->width;
        if (py1_d > (double)src->height) py1_d = (double)src->height;

        int64_t ix0 = (int64_t)floor(px0_d);
        int64_t iy0 = (int64_t)floor(py0_d);
        int64_t ix1 = (int64_t)ceil(px1_d);
        int64_t iy1 = (int64_t)ceil(py1_d);

        if (ix0 < 0) ix0 = 0;
        if (iy0 < 0) iy0 = 0;
        if (ix1 > (int64_t)src->width) ix1 = (int64_t)src->width;
        if (iy1 > (int64_t)src->height) iy1 = (int64_t)src->height;
        if (ix1 <= ix0 || iy1 <= iy0) {
            return FC_GUI_ERR_INVALID;
        }

        cx = (uint32_t)ix0;
        cy = (uint32_t)iy0;
        cw = (uint32_t)(ix1 - ix0);
        ch = (uint32_t)(iy1 - iy0);

        new_ox = src_ox + ((double)cx / (double)src->width) * src_sw;
        new_oy = src_oy + ((double)cy / (double)src->height) * src_sh;
        new_sw = ((double)cw / (double)src->width) * src_sw;
        new_sh = ((double)ch / (double)src->height) * src_sh;
    }

    /* Aspect-preserving downscale (never upscales) */
    uint32_t eff_max_w = (max_width > 0u && max_width < FC_GUI_MAX_IMAGE_DIM)
                             ? max_width
                             : FC_GUI_MAX_IMAGE_DIM;
    uint32_t eff_max_h = (max_height > 0u && max_height < FC_GUI_MAX_IMAGE_DIM)
                             ? max_height
                             : FC_GUI_MAX_IMAGE_DIM;

    double scale = 1.0;
    if (cw > eff_max_w) {
        double sw_ratio = (double)eff_max_w / (double)cw;
        if (sw_ratio < scale) scale = sw_ratio;
    }
    if (ch > eff_max_h) {
        double sh_ratio = (double)eff_max_h / (double)ch;
        if (sh_ratio < scale) scale = sh_ratio;
    }

    uint32_t out_w = (scale < 1.0) ? (uint32_t)llround((double)cw * scale) : cw;
    uint32_t out_h = (scale < 1.0) ? (uint32_t)llround((double)ch * scale) : ch;
    if (out_w < 1u) out_w = 1u;
    if (out_h < 1u) out_h = 1u;
    if (out_w > eff_max_w) out_w = eff_max_w;
    if (out_h > eff_max_h) out_h = eff_max_h;

    if ((uint64_t)out_w * (uint64_t)out_h > (uint64_t)FC_GUI_MAX_IMAGE_DIM * (uint64_t)FC_GUI_MAX_IMAGE_DIM) {
        return FC_GUI_ERR_INVALID;
    }
    size_t out_stride = (size_t)out_w * 4u;
    size_t out_bytes = out_stride * (size_t)out_h;
    uint8_t *out_buf = (uint8_t *)malloc(out_bytes);
    if (!out_buf) {
        return FC_GUI_ERR_NOMEM;
    }

    if (out_w == cw && out_h == ch) {
        for (uint32_t y = 0u; y < out_h; y++) {
            const uint8_t *srow = src->bgra + (size_t)(cy + y) * (size_t)src->stride + (size_t)cx * 4u;
            memcpy(out_buf + (size_t)y * out_stride, srow, out_stride);
        }
    } else {
        /* Exact fractional area box filter for anti-aliased UI text and crisp edges */
        double scale_x = (double)cw / (double)out_w;
        double scale_y = (double)ch / (double)out_h;
        for (uint32_t dy = 0u; dy < out_h; dy++) {
            double fy0 = (double)dy * scale_y;
            double fy1 = (double)(dy + 1u) * scale_y;
            uint32_t sy0 = (uint32_t)floor(fy0);
            uint32_t sy1 = (uint32_t)ceil(fy1);
            if (sy1 > ch) sy1 = ch;
            if (sy1 <= sy0) sy1 = (sy0 + 1u <= ch) ? (sy0 + 1u) : ch;

            uint8_t *drow = out_buf + (size_t)dy * out_stride;
            for (uint32_t dx = 0u; dx < out_w; dx++) {
                double fx0 = (double)dx * scale_x;
                double fx1 = (double)(dx + 1u) * scale_x;
                uint32_t sx0 = (uint32_t)floor(fx0);
                uint32_t sx1 = (uint32_t)ceil(fx1);
                if (sx1 > cw) sx1 = cw;
                if (sx1 <= sx0) sx1 = (sx0 + 1u <= cw) ? (sx0 + 1u) : cw;

                double sb = 0.0;
                double sg = 0.0;
                double sr = 0.0;
                double sa = 0.0;
                double sw = 0.0;

                for (uint32_t sy = sy0; sy < sy1; sy++) {
                    double wy0 = ((double)sy > fy0) ? (double)sy : fy0;
                    double wy1 = ((double)(sy + 1u) < fy1) ? (double)(sy + 1u) : fy1;
                    double wy = wy1 - wy0;
                    if (wy <= 0.0) wy = 1.0;

                    const uint8_t *srow = src->bgra + (size_t)(cy + sy) * (size_t)src->stride;
                    for (uint32_t sx = sx0; sx < sx1; sx++) {
                        double wx0 = ((double)sx > fx0) ? (double)sx : fx0;
                        double wx1 = ((double)(sx + 1u) < fx1) ? (double)(sx + 1u) : fx1;
                        double wx = wx1 - wx0;
                        if (wx <= 0.0) wx = 1.0;

                        double w = wx * wy;
                        const uint8_t *sp = srow + (size_t)(cx + sx) * 4u;
                        sb += w * (double)sp[0];
                        sg += w * (double)sp[1];
                        sr += w * (double)sp[2];
                        sa += w * (double)sp[3];
                        sw += w;
                    }
                }

                uint8_t *dp = drow + (size_t)dx * 4u;
                if (sw > 0.0) {
                    dp[0] = clamp_u8(sb / sw);
                    dp[1] = clamp_u8(sg / sw);
                    dp[2] = clamp_u8(sr / sw);
                    dp[3] = clamp_u8(sa / sw);
                } else {
                    dp[0] = 0u;
                    dp[1] = 0u;
                    dp[2] = 0u;
                    dp[3] = 255u;
                }
            }
        }
    }

    uint32_t new_bw = cw;
    uint32_t new_bh = ch;
    if (src->transform.backing_w > 0u && src->transform.backing_h > 0u) {
        new_bw = (uint32_t)llround((double)cw * (double)src->transform.backing_w / (double)src->width);
        new_bh = (uint32_t)llround((double)ch * (double)src->transform.backing_h / (double)src->height);
        if (new_bw < 1u) new_bw = 1u;
        if (new_bh < 1u) new_bh = 1u;
    }

    FcGuiRawFrame out;
    memset(&out, 0, sizeof(out));
    out.bgra = out_buf;
    out.width = out_w;
    out.height = out_h;
    out.stride = (uint32_t)out_stride;
    out.transform = src->transform;
    out.transform.origin_x = new_ox;
    out.transform.origin_y = new_oy;
    out.transform.source_w = new_sw;
    out.transform.source_h = new_sh;
    out.transform.backing_w = new_bw;
    out.transform.backing_h = new_bh;
    out.transform.image_w = out_w;
    out.transform.image_h = out_h;
    out.transform.dpi_scale = (new_sw > 0.0) ? ((double)new_bw / new_sw) : 1.0;
    out.transform.cropped = src->transform.cropped || has_region;

    fc_gui_image_compute_hashes(&out);

    if (dst == src) {
        free(dst->bgra);
    }
    *dst = out;
    return FC_GUI_OK;
}

/* =========================================================================
 * 16x16 Tile Diff
 * ========================================================================= */

void fc_gui_image_diff(const FcGuiRawFrame *prev,
                       const FcGuiRawFrame *curr,
                       FcGuiFrameDiff *out_diff) {
    if (!out_diff) {
        return;
    }
    memset(out_diff, 0, sizeof(*out_diff));

    if (!prev || !curr || !prev->bgra || !curr->bgra ||
        prev->width == 0u || prev->height == 0u ||
        curr->width == 0u || curr->height == 0u ||
        prev->stride < prev->width * 4u || curr->stride < curr->width * 4u) {
        return;
    }

    out_diff->compared = true;
    out_diff->dhash_distance = fc_gui_dhash_distance(prev->dhash, curr->dhash);

    if (prev->width == curr->width && prev->height == curr->height &&
        prev->exact_hash != 0u && prev->exact_hash == curr->exact_hash) {
        out_diff->changed = false;
        out_diff->changed_pct = 0.0;
        return;
    }

    const uint32_t tile_sz = 16u;
    uint32_t tiles_x = (curr->width + tile_sz - 1u) / tile_sz;
    uint32_t tiles_y = (curr->height + tile_sz - 1u) / tile_sz;
    uint32_t total_tiles = tiles_x * tiles_y;
    uint32_t changed_tiles = 0u;

    uint32_t min_tx = tiles_x;
    uint32_t min_ty = tiles_y;
    uint32_t max_tx = 0u;
    uint32_t max_ty = 0u;

    bool same_dims = (prev->width == curr->width && prev->height == curr->height);

    for (uint32_t ty = 0u; ty < tiles_y; ty++) {
        uint32_t y0 = ty * tile_sz;
        uint32_t y1 = y0 + tile_sz;
        if (y1 > curr->height) y1 = curr->height;

        for (uint32_t tx = 0u; tx < tiles_x; tx++) {
            uint32_t x0 = tx * tile_sz;
            uint32_t x1 = x0 + tile_sz;
            if (x1 > curr->width) x1 = curr->width;

            uint64_t diff_sum = 0u;
            uint32_t px_count = 0u;
            bool tile_changed = false;

            for (uint32_t y = y0; y < y1 && !tile_changed; y++) {
                uint32_t py = same_dims ? y : (uint32_t)(((uint64_t)y * (uint64_t)prev->height) / curr->height);
                if (py >= prev->height) py = prev->height - 1u;
                const uint8_t *crow = curr->bgra + (size_t)y * (size_t)curr->stride;
                const uint8_t *prow = prev->bgra + (size_t)py * (size_t)prev->stride;

                for (uint32_t x = x0; x < x1; x++) {
                    uint32_t px = same_dims ? x : (uint32_t)(((uint64_t)x * (uint64_t)prev->width) / curr->width);
                    if (px >= prev->width) px = prev->width - 1u;
                    const uint8_t *cp = crow + (size_t)x * 4u;
                    const uint8_t *pp = prow + (size_t)px * 4u;

                    int db = (int)cp[0] - (int)pp[0];
                    int dg = (int)cp[1] - (int)pp[1];
                    int dr = (int)cp[2] - (int)pp[2];
                    if (db < 0) db = -db;
                    if (dg < 0) dg = -dg;
                    if (dr < 0) dr = -dr;
                    uint32_t d = (uint32_t)(db + dg + dr);
                    if (d >= 24u) {
                        tile_changed = true;
                        break;
                    }
                    diff_sum += (uint64_t)d;
                    px_count++;
                }
            }

            if (!tile_changed && px_count > 0u && diff_sum >= (uint64_t)px_count * 4u) {
                tile_changed = true;
            }

            if (tile_changed) {
                changed_tiles++;
                if (tx < min_tx) min_tx = tx;
                if (ty < min_ty) min_ty = ty;
                if (tx > max_tx) max_tx = tx;
                if (ty > max_ty) max_ty = ty;
            }
        }
    }

    if (total_tiles > 0u) {
        out_diff->changed_pct = (100.0 * (double)changed_tiles) / (double)total_tiles;
    }
    out_diff->changed = (changed_tiles > 0u);

    if (changed_tiles > 0u) {
        double ix0 = (double)(min_tx * tile_sz);
        double iy0 = (double)(min_ty * tile_sz);
        double ix1 = (double)((max_tx + 1u) * tile_sz);
        double iy1 = (double)((max_ty + 1u) * tile_sz);
        if (ix1 > (double)curr->width) ix1 = (double)curr->width;
        if (iy1 > (double)curr->height) iy1 = (double)curr->height;

        out_diff->diff_bbox_image.x = ix0;
        out_diff->diff_bbox_image.y = iy0;
        out_diff->diff_bbox_image.w = ix1 - ix0;
        out_diff->diff_bbox_image.h = iy1 - iy0;

        double hx0 = 0.0, hy0 = 0.0, hx1 = 0.0, hy1 = 0.0;
        if (fc_gui_transform_to_host(&curr->transform, FC_GUI_SPACE_IMAGE, ix0, iy0, &hx0, &hy0) &&
            fc_gui_transform_to_host(&curr->transform, FC_GUI_SPACE_IMAGE, ix1, iy1, &hx1, &hy1)) {
            out_diff->diff_bbox_host.x = hx0;
            out_diff->diff_bbox_host.y = hy0;
            out_diff->diff_bbox_host.w = hx1 - hx0;
            out_diff->diff_bbox_host.h = hy1 - hy0;
        }
    }
}

/* =========================================================================
 * Crisp 5x7 Bitmap Font And High-Contrast Pure-C17 Overlay Compositor
 * ========================================================================= */

typedef struct Glyph5x7 {
    char ch;
    uint8_t rows[7]; /* Lower 5 bits, MSB = left pixel (bit 4 .. bit 0) */
} Glyph5x7;

static const Glyph5x7 kFont5x7[] = {
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F}},
    {'3', {0x1F, 0x02, 0x04, 0x06, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
    {'+', {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
    {',', {0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x04}},
    {':', {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}},
    {'e', {0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'x', {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11}},
    {'y', {0x00, 0x00, 0x11, 0x11, 0x0F, 0x01, 0x0E}},
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}
};

static const uint8_t *lookup_glyph5x7(char c) {
    for (size_t i = 0u; i < sizeof(kFont5x7) / sizeof(kFont5x7[0]); i++) {
        if (kFont5x7[i].ch == c) {
            return kFont5x7[i].rows;
        }
    }
    return kFont5x7[sizeof(kFont5x7) / sizeof(kFont5x7[0]) - 1u].rows;
}

static void blend_px(FcGuiRawFrame *f, int32_t x, int32_t y,
                     uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    if (x < 0 || y < 0 || (uint32_t)x >= f->width || (uint32_t)y >= f->height) {
        return;
    }
    uint8_t *p = f->bgra + (size_t)(uint32_t)y * (size_t)f->stride + (size_t)(uint32_t)x * 4u;
    if (a == 255u) {
        p[0] = b;
        p[1] = g;
        p[2] = r;
        p[3] = 255u;
        return;
    }
    uint32_t inv = 255u - (uint32_t)a;
    p[0] = (uint8_t)(((uint32_t)b * (uint32_t)a + (uint32_t)p[0] * inv + 127u) / 255u);
    p[1] = (uint8_t)(((uint32_t)g * (uint32_t)a + (uint32_t)p[1] * inv + 127u) / 255u);
    p[2] = (uint8_t)(((uint32_t)r * (uint32_t)a + (uint32_t)p[2] * inv + 127u) / 255u);
    p[3] = 255u;
}

static void fill_rect(FcGuiRawFrame *f, int32_t x0, int32_t y0, int32_t w, int32_t h,
                      uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    if (w <= 0 || h <= 0) return;
    int32_t x1 = x0 + w;
    int32_t y1 = y0 + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)f->width) x1 = (int32_t)f->width;
    if (y1 > (int32_t)f->height) y1 = (int32_t)f->height;
    for (int32_t y = y0; y < y1; y++) {
        for (int32_t x = x0; x < x1; x++) {
            blend_px(f, x, y, b, g, r, a);
        }
    }
}

static void stroke_rect(FcGuiRawFrame *f, int32_t x0, int32_t y0, int32_t w, int32_t h,
                        int32_t thickness, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    if (w <= 0 || h <= 0 || thickness <= 0) return;
    fill_rect(f, x0, y0, w, thickness, b, g, r, a);
    fill_rect(f, x0, y0 + h - thickness, w, thickness, b, g, r, a);
    fill_rect(f, x0, y0 + thickness, thickness, h - 2 * thickness, b, g, r, a);
    fill_rect(f, x0 + w - thickness, y0 + thickness, thickness, h - 2 * thickness, b, g, r, a);
}

static void draw_text_5x7(FcGuiRawFrame *f, int32_t x, int32_t y, const char *text,
                          uint8_t b, uint8_t g, uint8_t r) {
    if (!text) return;
    int32_t cur_x = x;
    for (size_t i = 0u; text[i] != '\0'; i++) {
        const uint8_t *rows = lookup_glyph5x7(text[i]);
        for (int32_t ry = 0; ry < 7; ry++) {
            uint8_t bits = rows[ry];
            for (int32_t rx = 0; rx < 5; rx++) {
                if ((bits & (1u << (4 - rx))) != 0u) {
                    blend_px(f, cur_x + rx, y + ry, b, g, r, 255u);
                }
            }
        }
        cur_x += 6;
    }
}

static void draw_badge(FcGuiRawFrame *f, int32_t x, int32_t y, const char *label,
                       uint8_t bg_b, uint8_t bg_g, uint8_t bg_r,
                       uint8_t fg_b, uint8_t fg_g, uint8_t fg_r) {
    size_t n = strlen(label);
    if (n == 0u) return;
    int32_t text_w = (int32_t)(n * 6u - 1u);
    int32_t bw = text_w + 6;
    int32_t bh = 11;

    /* Clamp badge inside frame so edge labels are always readable */
    if (x + bw > (int32_t)f->width) x = (int32_t)f->width - bw;
    if (y + bh > (int32_t)f->height) y = (int32_t)f->height - bh;
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    /* 1px dark outer border + high-contrast fill + crisp 5x7 label */
    fill_rect(f, x - 1, y - 1, bw + 2, bh + 2, 0u, 0u, 0u, 220u);
    fill_rect(f, x, y, bw, bh, bg_b, bg_g, bg_r, 240u);
    draw_text_5x7(f, x + 3, y + 2, label, fg_b, fg_g, fg_r);
}

static void draw_grid_overlay(FcGuiRawFrame *f, const FcGuiOverlayOpts *opts) {
    uint32_t step = opts->grid_step;
    if (step == 0u) {
        uint32_t max_dim = (f->width > f->height) ? f->width : f->height;
        step = (max_dim <= 1600u) ? 100u : 200u;
    }
    if (step < 16u) step = 16u;

    if (opts->grid_space == FC_GUI_SPACE_HOST &&
        f->transform.source_w > 0.0 && f->transform.source_h > 0.0) {
        double start_x = floor(f->transform.origin_x / (double)step) * (double)step;
        double end_x = f->transform.origin_x + f->transform.source_w;
        int guard = 0;
        for (double hx = start_x; hx <= end_x && guard < 256; hx += (double)step, guard++) {
            double ix = 0.0, iy = 0.0;
            if (!fc_gui_transform_host_to_image(&f->transform, hx, f->transform.origin_y, &ix, &iy)) {
                break;
            }
            if (!isfinite(ix) || ix <= 0.0 || ix >= (double)f->width) continue;
            int32_t px = (int32_t)llround(ix);
            if (px <= 0 || px >= (int32_t)f->width) continue;
            fill_rect(f, px - 1, 0, 1, (int32_t)f->height, 0u, 0u, 0u, 90u);
            fill_rect(f, px, 0, 1, (int32_t)f->height, 255u, 230u, 0u, 140u);
            char lbl[24];
            (void)snprintf(lbl, sizeof(lbl), "%lld", (long long)llround(hx));
            draw_badge(f, px + 2, 2, lbl, 24u, 24u, 24u, 255u, 255u, 255u);
        }

        double start_y = floor(f->transform.origin_y / (double)step) * (double)step;
        double end_y = f->transform.origin_y + f->transform.source_h;
        guard = 0;
        for (double hy = start_y; hy <= end_y && guard < 256; hy += (double)step, guard++) {
            double ix = 0.0, iy = 0.0;
            if (!fc_gui_transform_host_to_image(&f->transform, f->transform.origin_x, hy, &ix, &iy)) {
                break;
            }
            if (!isfinite(iy) || iy <= 0.0 || iy >= (double)f->height) continue;
            int32_t py = (int32_t)llround(iy);
            if (py <= 0 || py >= (int32_t)f->height) continue;
            fill_rect(f, 0, py - 1, (int32_t)f->width, 1, 0u, 0u, 0u, 90u);
            fill_rect(f, 0, py, (int32_t)f->width, 1, 255u, 230u, 0u, 140u);
            char lbl[24];
            (void)snprintf(lbl, sizeof(lbl), "%lld", (long long)llround(hy));
            draw_badge(f, 2, py + 2, lbl, 24u, 24u, 24u, 255u, 255u, 255u);
        }
        return;
    }

    /* Image pixel coordinate grid */
    for (uint32_t x = step; x < f->width; x += step) {
        fill_rect(f, (int32_t)x - 1, 0, 1, (int32_t)f->height, 0u, 0u, 0u, 90u);
        fill_rect(f, (int32_t)x, 0, 1, (int32_t)f->height, 255u, 230u, 0u, 140u);
        char lbl[24];
        (void)snprintf(lbl, sizeof(lbl), "%u", x);
        draw_badge(f, (int32_t)x + 2, 2, lbl, 24u, 24u, 24u, 255u, 255u, 255u);
    }
    for (uint32_t y = step; y < f->height; y += step) {
        fill_rect(f, 0, (int32_t)y - 1, (int32_t)f->width, 1, 0u, 0u, 0u, 90u);
        fill_rect(f, 0, (int32_t)y, (int32_t)f->width, 1, 255u, 230u, 0u, 140u);
        char lbl[24];
        (void)snprintf(lbl, sizeof(lbl), "%u", y);
        draw_badge(f, 2, (int32_t)y + 2, lbl, 24u, 24u, 24u, 255u, 255u, 255u);
    }
}

static void draw_som_overlay(FcGuiRawFrame *f, const FcGuiAxTree *tree) {
    /* High-contrast BGRA palette: red, blue, green, orange, purple, cyan */
    static const uint8_t kPalette[6][6] = {
        /* bg_b, bg_g, bg_r, fg_b, fg_g, fg_r */
        { 40u,  50u, 225u, 255u, 255u, 255u},
        {230u, 120u,  20u, 255u, 255u, 255u},
        { 50u, 175u,  30u, 255u, 255u, 255u},
        {  0u, 140u, 240u,   0u,   0u,   0u},
        {205u,  45u, 165u, 255u, 255u, 255u},
        {210u, 185u,   0u,   0u,   0u,   0u}
    };

    if (!tree || !tree->nodes || tree->count == 0u) {
        return;
    }

    for (uint32_t i = 0u; i < tree->count; i++) {
        const FcGuiAxNode *n = &tree->nodes[i];
        if (n->som_id == 0u || (n->states & FC_STATE_OFFSCREEN) != 0u) {
            continue;
        }
        if (!isfinite(n->bounds.x) || !isfinite(n->bounds.y) ||
            !isfinite(n->bounds.w) || !isfinite(n->bounds.h) ||
            n->bounds.w <= 0.0 || n->bounds.h <= 0.0) {
            continue;
        }
        double ix0 = 0.0, iy0 = 0.0, ix1 = 0.0, iy1 = 0.0;
        if (!fc_gui_transform_host_to_image(&f->transform, n->bounds.x, n->bounds.y, &ix0, &iy0) ||
            !fc_gui_transform_host_to_image(&f->transform, n->bounds.x + n->bounds.w,
                                            n->bounds.y + n->bounds.h, &ix1, &iy1)) {
            continue;
        }
        if (!isfinite(ix0) || !isfinite(iy0) || !isfinite(ix1) || !isfinite(iy1)) {
            continue;
        }
        if (ix1 <= 0.0 || iy1 <= 0.0 || ix0 >= (double)f->width || iy0 >= (double)f->height) {
            continue;
        }

        double c_x0 = (ix0 < 0.0) ? 0.0 : ((ix0 > (double)f->width) ? (double)f->width : ix0);
        double c_y0 = (iy0 < 0.0) ? 0.0 : ((iy0 > (double)f->height) ? (double)f->height : iy0);
        double c_x1 = (ix1 < 0.0) ? 0.0 : ((ix1 > (double)f->width) ? (double)f->width : ix1);
        double c_y1 = (iy1 < 0.0) ? 0.0 : ((iy1 > (double)f->height) ? (double)f->height : iy1);

        int32_t bx0 = (int32_t)floor(c_x0);
        int32_t by0 = (int32_t)floor(c_y0);
        int32_t bx1 = (int32_t)ceil(c_x1);
        int32_t by1 = (int32_t)ceil(c_y1);
        if (bx0 < 0) bx0 = 0;
        if (by0 < 0) by0 = 0;
        if (bx1 > (int32_t)f->width) bx1 = (int32_t)f->width;
        if (by1 > (int32_t)f->height) by1 = (int32_t)f->height;
        int32_t bw = bx1 - bx0;
        int32_t bh = by1 - by0;
        if (bw < 2 || bh < 2) {
            continue;
        }

        const uint8_t *col = kPalette[n->som_id % 6u];
        stroke_rect(f, bx0, by0, bw, bh, 2, col[0], col[1], col[2], 210u);

        char lbl[16];
        (void)snprintf(lbl, sizeof(lbl), "%u", n->som_id);
        draw_badge(f, bx0, by0 - 11 >= 0 ? by0 - 11 : by0, lbl,
                   col[0], col[1], col[2], col[3], col[4], col[5]);
    }
}

static void draw_cursor_overlay(FcGuiRawFrame *f, double host_x, double host_y) {
    double ix = 0.0, iy = 0.0;
    if (!fc_gui_transform_host_to_image(&f->transform, host_x, host_y, &ix, &iy)) {
        return;
    }
    if (!isfinite(ix) || !isfinite(iy) ||
        ix < -16.0 || iy < -16.0 ||
        ix > (double)f->width + 16.0 || iy > (double)f->height + 16.0) {
        return;
    }
    int32_t cx = (int32_t)llround(ix);
    int32_t cy = (int32_t)llround(iy);

    /* High-contrast black-bordered magenta/yellow crosshair with open center */
    for (int32_t d = 4; d <= 14; d++) {
        /* Horizontal arms */
        fill_rect(f, cx - d, cy - 1, 1, 3, 0u, 0u, 0u, 220u);
        fill_rect(f, cx + d, cy - 1, 1, 3, 0u, 0u, 0u, 220u);
        /* Vertical arms */
        fill_rect(f, cx - 1, cy - d, 3, 1, 0u, 0u, 0u, 220u);
        fill_rect(f, cx - 1, cy + d, 3, 1, 0u, 0u, 0u, 220u);
    }
    for (int32_t d = 5; d <= 13; d++) {
        blend_px(f, cx - d, cy, 255u, 0u, 255u, 255u);
        blend_px(f, cx + d, cy, 255u, 0u, 255u, 255u);
        blend_px(f, cx, cy - d, 255u, 0u, 255u, 255u);
        blend_px(f, cx, cy + d, 255u, 0u, 255u, 255u);
    }
    /* Crisp ring around hotspot */
    stroke_rect(f, cx - 4, cy - 4, 9, 9, 1, 0u, 0u, 0u, 230u);
    stroke_rect(f, cx - 3, cy - 3, 7, 7, 1, 0u, 255u, 255u, 255u);
}

void fc_gui_image_draw_overlays(FcGuiRawFrame *frame,
                                const FcGuiOverlayOpts *opts,
                                const FcGuiAxTree *opt_tree) {
    if (!frame || !opts || !frame->bgra || frame->width == 0u || frame->height == 0u ||
        frame->stride < frame->width * 4u) {
        return;
    }
    if (opts->draw_grid) {
        draw_grid_overlay(frame, opts);
    }
    if (opts->draw_som && opt_tree) {
        draw_som_overlay(frame, opt_tree);
    }
    if (opts->draw_cursor && opts->cursor_valid) {
        draw_cursor_overlay(frame, opts->cursor_host_x, opts->cursor_host_y);
    }
}

/* =========================================================================
 * Key Combo String Parser (Cross-Platform macOS kVK_* Virtual Keycodes)
 * ========================================================================= */

typedef struct KeyNameEntry {
    const char *name;
    uint16_t keycode;
} KeyNameEntry;

static const KeyNameEntry kKeyTable[] = {
    /* Letters */
    {"a", 0x00u}, {"s", 0x01u}, {"d", 0x02u}, {"f", 0x03u}, {"h", 0x04u},
    {"g", 0x05u}, {"z", 0x06u}, {"x", 0x07u}, {"c", 0x08u}, {"v", 0x09u},
    {"b", 0x0Bu}, {"q", 0x0Cu}, {"w", 0x0Du}, {"e", 0x0Eu}, {"r", 0x0Fu},
    {"y", 0x10u}, {"t", 0x11u}, {"o", 0x1Fu}, {"u", 0x20u}, {"i", 0x22u},
    {"p", 0x23u}, {"l", 0x25u}, {"j", 0x26u}, {"k", 0x28u}, {"n", 0x2Du},
    {"m", 0x2Eu},

    /* Digits */
    {"1", 0x12u}, {"2", 0x13u}, {"3", 0x14u}, {"4", 0x15u}, {"6", 0x16u},
    {"5", 0x17u}, {"9", 0x19u}, {"7", 0x1Au}, {"8", 0x1Cu}, {"0", 0x1Du},

    /* Punctuation */
    {"=", 0x18u}, {"equal", 0x18u}, {"equals", 0x18u}, {"plus", 0x18u},
    {"-", 0x1Bu}, {"minus", 0x1Bu}, {"dash", 0x1Bu},
    {"]", 0x1Eu}, {"rbracket", 0x1Eu}, {"bracketright", 0x1Eu},
    {"[", 0x21u}, {"lbracket", 0x21u}, {"bracketleft", 0x21u},
    {"'", 0x27u}, {"quote", 0x27u}, {"apostrophe", 0x27u},
    {";", 0x29u}, {"semicolon", 0x29u},
    {"\\", 0x2Au}, {"backslash", 0x2Au},
    {",", 0x2Bu}, {"comma", 0x2Bu},
    {"/", 0x2Cu}, {"slash", 0x2Cu},
    {".", 0x2Fu}, {"period", 0x2Fu}, {"dot", 0x2Fu},
    {"`", 0x32u}, {"grave", 0x32u}, {"backquote", 0x32u}, {"backtick", 0x32u}, {"tilde", 0x32u},

    /* Editing & Control */
    {"return", 0x24u}, {"enter", 0x24u},
    {"tab", 0x30u},
    {"space", 0x31u}, {"spacebar", 0x31u},
    {"backspace", 0x33u}, {"back", 0x33u},
    {"escape", 0x35u}, {"esc", 0x35u},
    {"capslock", 0x39u},
    {"delete", 0x75u}, {"del", 0x75u}, {"forwarddelete", 0x75u},

    /* Navigation & Arrows */
    {"home", 0x73u},
    {"pageup", 0x74u}, {"pgup", 0x74u},
    {"end", 0x77u},
    {"pagedown", 0x79u}, {"pgdn", 0x79u}, {"pgdown", 0x79u},
    {"left", 0x7Bu}, {"arrowleft", 0x7Bu},
    {"right", 0x7Cu}, {"arrowright", 0x7Cu},
    {"down", 0x7Du}, {"arrowdown", 0x7Du},
    {"up", 0x7Eu}, {"arrowup", 0x7Eu},

    /* Function Keys F1-F20 */
    {"f1", 0x7Au}, {"f2", 0x78u}, {"f3", 0x63u}, {"f4", 0x76u},
    {"f5", 0x60u}, {"f6", 0x61u}, {"f7", 0x62u}, {"f8", 0x64u},
    {"f9", 0x65u}, {"f10", 0x6Du}, {"f11", 0x67u}, {"f12", 0x6Fu},
    {"f13", 0x69u}, {"f14", 0x6Bu}, {"f15", 0x71u}, {"f16", 0x6Au},
    {"f17", 0x40u}, {"f18", 0x4Fu}, {"f19", 0x50u}, {"f20", 0x5Au}
};

static bool lookup_modifier(const char *tok, uint8_t *out_mod) {
    if (strcmp(tok, "primary") == 0) {
        *out_mod = FC_MOD_PRIMARY;
        return true;
    }
    if (strcmp(tok, "cmd") == 0 || strcmp(tok, "command") == 0 ||
        strcmp(tok, "meta") == 0 || strcmp(tok, "super") == 0 ||
        strcmp(tok, "win") == 0 || strcmp(tok, "gui") == 0) {
        *out_mod = MD_MOD_CMD;
        return true;
    }
    if (strcmp(tok, "ctrl") == 0 || strcmp(tok, "control") == 0) {
        *out_mod = MD_MOD_CTRL;
        return true;
    }
    if (strcmp(tok, "alt") == 0 || strcmp(tok, "opt") == 0 || strcmp(tok, "option") == 0) {
        *out_mod = MD_MOD_OPT;
        return true;
    }
    if (strcmp(tok, "shift") == 0) {
        *out_mod = MD_MOD_SHIFT;
        return true;
    }
    if (strcmp(tok, "fn") == 0) {
        *out_mod = MD_MOD_FN;
        return true;
    }
    return false;
}

static bool lookup_keycode(const char *tok, uint16_t *out_kc) {
    for (size_t i = 0u; i < sizeof(kKeyTable) / sizeof(kKeyTable[0]); i++) {
        if (strcmp(tok, kKeyTable[i].name) == 0) {
            *out_kc = kKeyTable[i].keycode;
            return true;
        }
    }
    return false;
}

bool fc_gui_parse_key_combo(const char *combo, uint16_t *out_mac_keycode, uint8_t *out_modifiers) {
    if (!combo || !out_mac_keycode || !out_modifiers) {
        return false;
    }
    *out_mac_keycode = 0u;
    *out_modifiers = 0u;

    /* Trim leading/trailing whitespace */
    while (*combo && isspace((unsigned char)*combo)) {
        combo++;
    }
    size_t len = strlen(combo);
    while (len > 0u && isspace((unsigned char)combo[len - 1u])) {
        len--;
    }
    if (len == 0u || len >= 64u) {
        return false;
    }

    /* Special case: single "+" literal */
    if (len == 1u && combo[0] == '+') {
        *out_mac_keycode = 0x18u;
        *out_modifiers = 0u;
        return true;
    }

    uint8_t mods = 0u;
    bool has_key = false;
    uint16_t keycode = 0u;

    size_t pos = 0u;
    while (pos < len) {
        /* Handle trailing literal '+' after a separator, e.g. "primary++" */
        if (combo[pos] == '+' && pos + 1u == len && !has_key && mods != 0u) {
            keycode = 0x18u;
            has_key = true;
            pos++;
            break;
        }

        size_t start = pos;
        while (pos < len && combo[pos] != '+') {
            pos++;
        }
        size_t tlen = pos - start;
        if (pos < len && combo[pos] == '+') {
            pos++;
            /* Reject trailing '+' like "primary+" unless next char is '+' */
            if (pos == len) {
                return false;
            }
        }

        /* Trim whitespace around token and lowercase */
        while (tlen > 0u && isspace((unsigned char)combo[start])) {
            start++;
            tlen--;
        }
        while (tlen > 0u && isspace((unsigned char)combo[start + tlen - 1u])) {
            tlen--;
        }
        if (tlen == 0u || tlen >= 32u) {
            return false;
        }

        char tok[32];
        for (size_t i = 0u; i < tlen; i++) {
            tok[i] = (char)tolower((unsigned char)combo[start + i]);
        }
        tok[tlen] = '\0';

        uint8_t m = 0u;
        if (lookup_modifier(tok, &m)) {
            mods = (uint8_t)(mods | m);
            continue;
        }

        uint16_t kc = 0u;
        if (!has_key && lookup_keycode(tok, &kc)) {
            keycode = kc;
            has_key = true;
            continue;
        }

        return false;
    }

    if (!has_key) {
        return false;
    }

    *out_mac_keycode = keycode;
    *out_modifiers = mods;
    return true;
}
