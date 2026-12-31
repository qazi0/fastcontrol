#ifndef FASTCONTROL_IOS_SPKI_H
#define FASTCONTROL_IOS_SPKI_H

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool fc_ios_cert_der_spki_pin(const uint8_t *cert_der,
                              size_t cert_der_len,
                              char out_pin_hex[65]);

bool fc_ios_cert_der_matches_spki_pin(const uint8_t *cert_der,
                                      size_t cert_der_len,
                                      const char *expected_pin_hex);

bool fc_ios_trust_spki_pin(SecTrustRef trust, char out_pin_hex[65]);

bool fc_ios_trust_matches_spki_pin(SecTrustRef trust, const char *expected_pin_hex);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_IOS_SPKI_H */
