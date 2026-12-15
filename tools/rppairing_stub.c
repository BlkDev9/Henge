/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * On-device pairing stand-in (HuskRPPairing.h) for builds without
 * ios/deps/lib/libhusk_rppairing.a: the iOS Simulator, and a device checkout
 * that has not run ios/scripts/fetch_deps.sh. The app links and runs; JITPairing
 * reports that the library is missing instead of leaving the linker short.
 */
#include "HuskRPPairing.h"
#include <stdlib.h>
#include <string.h>

static void stub_error(char **error, const char *message) {
    if (error) *error = strdup(message);
}

HuskRPPairing *husk_rppairing_new(const char *name, char **error) {
    (void)name;
    stub_error(error, "On-device pairing is not in this build. Use an imported pairing file or StikDebug.");
    return NULL;
}

uint16_t husk_rppairing_port(const HuskRPPairing *session) {
    (void)session;
    return 0;
}

const char *husk_rppairing_service_name(const HuskRPPairing *session) {
    (void)session;
    return "";
}

size_t husk_rppairing_txt_count(const HuskRPPairing *session) {
    (void)session;
    return 0;
}

const char *husk_rppairing_txt_key(const HuskRPPairing *session, size_t index) {
    (void)session;
    (void)index;
    return NULL;
}

const char *husk_rppairing_txt_value(const HuskRPPairing *session, size_t index) {
    (void)session;
    (void)index;
    return NULL;
}

int32_t husk_rppairing_accept(const HuskRPPairing *session, HuskRPPairingPinCallback pin_callback, void *pin_context,
                              uint8_t **out_plist, size_t *out_len, char **out_device_name, char **error) {
    (void)session;
    (void)pin_callback;
    (void)pin_context;
    (void)out_plist;
    (void)out_len;
    (void)out_device_name;
    stub_error(error, "On-device pairing is not in this build.");
    return 1;
}

void husk_rppairing_cancel(const HuskRPPairing *session) {
    (void)session;
}

void husk_rppairing_free(HuskRPPairing *session) {
    (void)session;
}

void husk_rppairing_bytes_free(uint8_t *bytes, size_t len) {
    (void)len;
    free(bytes);
}

void husk_rppairing_string_free(char *string) {
    free(string);
}
