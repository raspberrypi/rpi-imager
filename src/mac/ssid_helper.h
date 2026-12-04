/*
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RPI_IMAGER_SSID_HELPER_H
#define RPI_IMAGER_SSID_HELPER_H

#ifdef __cplusplus
extern "C" {
#endif

/* Returns a heap-allocated UTF-8 C string with the current WiFi SSID, or NULL if unavailable.
 * Caller must free() the returned pointer.
 */
const char *rpiimager_current_ssid_cstr();

/* rpi_wlan::AkmFlag bits advertised by networks named ssid_utf8; 0 if none seen. */
unsigned rpiimager_akms_for_ssid(const char *ssid_utf8);

#ifdef __cplusplus
}
#endif

#endif /* RPI_IMAGER_SSID_HELPER_H */


