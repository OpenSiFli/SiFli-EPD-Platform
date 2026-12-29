/* SPDX-License-Identifier: Apache-2.0 */
#ifndef EPD_USB_CDC_H
#define EPD_USB_CDC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct epd_usb_cdc *epd_usb_cdc_t;

typedef enum
{
    EPD_USB_CDC_EVT_RX_READY     = 1,
    EPD_USB_CDC_EVT_CONNECTED    = 2,
    EPD_USB_CDC_EVT_DISCONNECTED = 3
} epd_usb_cdc_evt_t;

typedef void (*epd_usb_cdc_cb_t)(epd_usb_cdc_t handle, epd_usb_cdc_evt_t evt, void *user);

/* Generic on-demand USB CDC-ACM stream transport (VID 0x38F4, PID 0x5701 pure
 * CDC or PID 0x5702 CDC+MSC composite when TF Card Reader is simultaneously active).
 * Exclusive single-owner channel; returns NULL if already open or unsupported. */
epd_usb_cdc_t usb_cdc_open(epd_usb_cdc_cb_t cb, void *user);
/* Synchronous close fence: once this returns, cb will never be invoked again. */
void          usb_cdc_close(epd_usb_cdc_t handle);
bool          usb_cdc_connected(epd_usb_cdc_t handle);
int           usb_cdc_read(epd_usb_cdc_t handle, void *buf, size_t cap);
int           usb_cdc_write(epd_usb_cdc_t handle, const void *data, size_t len, uint32_t timeout_ms);
bool          usb_cdc_active(void);

#ifdef __cplusplus
}
#endif

#endif /* EPD_USB_CDC_H */
