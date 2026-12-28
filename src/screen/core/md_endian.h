#ifndef FASTCONTROL_SCREEN_CORE_MD_ENDIAN_H
#define FASTCONTROL_SCREEN_CORE_MD_ENDIAN_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline void md_put_u16_le(uint8_t *dst, uint16_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8u) & 0xFFu);
}

static inline uint16_t md_get_u16_le(const uint8_t *src) {
    return (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8u));
}

static inline void md_put_u32_le(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8u) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16u) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static inline uint32_t md_get_u32_le(const uint8_t *src) {
    return (uint32_t)src[0]
         | ((uint32_t)src[1] << 8u)
         | ((uint32_t)src[2] << 16u)
         | ((uint32_t)src[3] << 24u);
}

static inline void md_put_i32_le(uint8_t *dst, int32_t v) {
    uint32_t u = 0;
    memcpy(&u, &v, sizeof(u));
    md_put_u32_le(dst, u);
}

static inline int32_t md_get_i32_le(const uint8_t *src) {
    uint32_t u = md_get_u32_le(src);
    int32_t v = 0;
    memcpy(&v, &u, sizeof(v));
    return v;
}

static inline void md_put_u64_le(uint8_t *dst, uint64_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8u) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16u) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24u) & 0xFFu);
    dst[4] = (uint8_t)((v >> 32u) & 0xFFu);
    dst[5] = (uint8_t)((v >> 40u) & 0xFFu);
    dst[6] = (uint8_t)((v >> 48u) & 0xFFu);
    dst[7] = (uint8_t)((v >> 56u) & 0xFFu);
}

static inline uint64_t md_get_u64_le(const uint8_t *src) {
    return (uint64_t)src[0]
         | ((uint64_t)src[1] << 8u)
         | ((uint64_t)src[2] << 16u)
         | ((uint64_t)src[3] << 24u)
         | ((uint64_t)src[4] << 32u)
         | ((uint64_t)src[5] << 40u)
         | ((uint64_t)src[6] << 48u)
         | ((uint64_t)src[7] << 56u);
}

static inline void md_copy_cstr(char *dst, size_t dst_cap, const char *src) {
    if (!dst || dst_cap == 0u) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0u;
    while (i + 1u < dst_cap && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

#endif /* FASTCONTROL_SCREEN_CORE_MD_ENDIAN_H */
