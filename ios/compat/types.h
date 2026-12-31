#ifndef FASTCONTROL_IOS_WEBFS_COMPAT_H
#define FASTCONTROL_IOS_WEBFS_COMPAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RELAY_VERSION_STR "0.8.4"

#ifdef __cplusplus
extern "C" {
#endif

bool webfs_lookup(const char *url_path,
                  const uint8_t **out_bytes,
                  size_t *out_len,
                  const char **out_mime);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_IOS_WEBFS_COMPAT_H */
