/* SPDX-License-Identifier: Apache-2.0 */
#include "usb_card_reader.h"
#include "epd_usb_cdc.h"
#include "system_reset_guard.h"
#include "oobe_store.h"
#include <rtthread.h>
#include <string.h>

#ifdef EPD_USB_CARD_READER
#include "boards/board_service.h"
#include "epd_memory.h"
#include "epd_shared_service.h"
#include "sleep_guard.h"
#include "platform/epd_power.h"
#include "platform/epd_device_id.h"
#include <rtdevice.h>
#include <rthw.h>
#include "bf0_hal.h"
#include "mem_section.h"
#include "sdcard.h"
#include "storage.h"
#include "usbd_core.h"
#include "usbd_msc.h"
#ifdef PKG_CHERRYUSB_DEVICE_CDC_ACM
#include "usbd_cdc_acm.h"
#endif

/* Generic SF32LB57 USB Device Manager:
 *   OFF      : USB controller powered down / disconnected
 *   MSC      : VID 0x38F4 PID 0xFFFF (TF Card Reader, legacy compatible)
 *   CDC      : VID 0x38F4 PID 0x5701 (Generic USB CDC-ACM serial stream)
 *   CDC+MSC  : VID 0x38F4 PID 0x5702 (On-demand Composite CDC-ACM + MSC)
 *
 * Non-overlapping Full-Speed endpoints (64 B Bulk MPS, 8 HW EPs total):
 *   CDC_OUT = 0x01, CDC_IN = 0x81, CDC_INT = 0x82
 *   MSC_OUT = 0x02, MSC_IN = 0x85
 */
#define USB_VID_SIFLI        0x38F4u
#define USB_PID_MSC          0xFFFFu
#define USB_PID_CDC          0x5701u
#define USB_PID_CDC_MSC      0x5702u
#define USB_FS_MPS           64u
#define USB_SE0_REENUM_MS    350u

/* Non-overlapping SF32LB57 MUSB endpoints (single-FIFO per EP index, 8 HW EPs):
 *   CDC_INT = 0x81, MSC_OUT = 0x02, CDC_OUT = 0x03, MSC_IN = 0x85, CDC_IN = 0x87
 * Matches SiFli SDK cdc_hid_msc silicon FIFO allocation so TX/RX never collide.
 */
#define CDC_INT              0x81u
#define MSC_OUT              0x02u
#define CDC_OUT              0x03u
#define MSC_IN               0x85u
#define CDC_IN               0x87u

#define CDC_RX_RING_SIZE     4096u
#define CDC_TX_CHUNK_SIZE    256u

typedef enum
{
    USB_MODE_OFF = 0,
    USB_MODE_MSC,
    USB_MODE_CDC,
    USB_MODE_CDC_MSC
} usb_dev_mode_t;

struct epd_usb_cdc
{
    uint32_t generation;
};

/* SDK MSC callbacks are exported by usbd_msc.c, but not its header. */
extern void mass_storage_bulk_out(uint8_t busid, uint8_t ep, uint32_t nbytes);
extern void mass_storage_bulk_in(uint8_t busid, uint8_t ep, uint32_t nbytes);

/* --- Mode 1: Pure MSC (PID 0xFFFF, identical to legacy card reader) --- */
static uint8_t msc_dev_desc[] = {
    USB_DEVICE_DESCRIPTOR_INIT(USB_2_0, 0x00, 0x00, 0x00, USB_VID_SIFLI, USB_PID_MSC, 0x0100, 1)
};
static const uint8_t msc_cfg_desc[] = {
    USB_CONFIG_DESCRIPTOR_INIT(9 + MSC_DESCRIPTOR_LEN, 1, 1, USB_CONFIG_BUS_POWERED, 100),
    MSC_DESCRIPTOR_INIT(0, MSC_OUT, MSC_IN, USB_FS_MPS, 2)
};
static const uint8_t *msc_device_desc_cb(uint8_t speed) { (void)speed; return msc_dev_desc; }
static const uint8_t *msc_config_desc_cb(uint8_t speed) { (void)speed; return msc_cfg_desc; }
static const char *msc_string_desc_cb(uint8_t speed, uint8_t index)
{
    (void)speed;
    static const char *const strings[] = {"\x09\x04", "SiFli", "EPD TF Card Reader"};
    return index < sizeof(strings) / sizeof(strings[0]) ? strings[index] : NULL;
}
static const struct usb_descriptor desc_msc = {
    .device_descriptor_callback = msc_device_desc_cb,
    .config_descriptor_callback = msc_config_desc_cb,
    .string_descriptor_callback = msc_string_desc_cb
};

#ifdef PKG_CHERRYUSB_DEVICE_CDC_ACM
static char usb_serial_str[20] = "SF32EPD00000000";

static void usb_refresh_serial_string(void)
{
    const char *uid = epd_device_id_get();
    if (uid && uid[0])
    {
        size_t i = 0;
        while (i < 16u && uid[i])
        {
            char c = uid[i];
            if (c >= 'a' && c <= 'f') c = (char)(c - 'a' + 'A');
            usb_serial_str[i] = c;
            ++i;
        }
        usb_serial_str[i] = '\0';
    }
}

/* --- Mode 2: Pure CDC-ACM (PID 0x5701) --- */
static const uint8_t cdc_dev_desc[] = {
    USB_DEVICE_DESCRIPTOR_INIT(USB_2_0, 0xEF, 0x02, 0x01, USB_VID_SIFLI, USB_PID_CDC, 0x0100, 1)
};
static const uint8_t cdc_cfg_desc[] = {
    USB_CONFIG_DESCRIPTOR_INIT(9 + CDC_ACM_DESCRIPTOR_LEN, 2, 1, USB_CONFIG_BUS_POWERED, 100),
    CDC_ACM_DESCRIPTOR_INIT(0x00, CDC_INT, CDC_OUT, CDC_IN, USB_FS_MPS, 0x02)
};
static const uint8_t *cdc_device_desc_cb(uint8_t speed) { (void)speed; return cdc_dev_desc; }
static const uint8_t *cdc_config_desc_cb(uint8_t speed) { (void)speed; return cdc_cfg_desc; }
static const char *cdc_string_desc_cb(uint8_t speed, uint8_t index)
{
    (void)speed;
    switch (index)
    {
    case 0: return "\x09\x04";
    case 1: return "SiFli";
    case 2: return "SiFli EPD USB Serial";
    case 3: return usb_serial_str;
    default: return NULL;
    }
}
static const struct usb_descriptor desc_cdc = {
    .device_descriptor_callback = cdc_device_desc_cb,
    .config_descriptor_callback = cdc_config_desc_cb,
    .string_descriptor_callback = cdc_string_desc_cb
};

/* --- Mode 3: Composite CDC-ACM + MSC (PID 0x5702) --- */
static const uint8_t comp_dev_desc[] = {
    USB_DEVICE_DESCRIPTOR_INIT(USB_2_0, 0xEF, 0x02, 0x01, USB_VID_SIFLI, USB_PID_CDC_MSC, 0x0100, 1)
};
static const uint8_t comp_cfg_desc[] = {
    USB_CONFIG_DESCRIPTOR_INIT(9 + CDC_ACM_DESCRIPTOR_LEN + MSC_DESCRIPTOR_LEN, 3, 1, USB_CONFIG_BUS_POWERED, 100),
    CDC_ACM_DESCRIPTOR_INIT(0x00, CDC_INT, CDC_OUT, CDC_IN, USB_FS_MPS, 0x02),
    MSC_DESCRIPTOR_INIT(0x02, MSC_OUT, MSC_IN, USB_FS_MPS, 0x00)
};
static const uint8_t *comp_device_desc_cb(uint8_t speed) { (void)speed; return comp_dev_desc; }
static const uint8_t *comp_config_desc_cb(uint8_t speed) { (void)speed; return comp_cfg_desc; }
static const char *comp_string_desc_cb(uint8_t speed, uint8_t index)
{
    (void)speed;
    switch (index)
    {
    case 0: return "\x09\x04";
    case 1: return "SiFli";
    case 2: return "SiFli EPD USB Composite";
    case 3: return usb_serial_str;
    default: return NULL;
    }
}
static const struct usb_descriptor desc_cdc_msc = {
    .device_descriptor_callback = comp_device_desc_cb,
    .config_descriptor_callback = comp_config_desc_cb,
    .string_descriptor_callback = comp_string_desc_cb
};
#endif

static struct usbd_interface msc_interface;
#ifdef PKG_CHERRYUSB_DEVICE_CDC_ACM
static struct usbd_interface cdc_intf0;
static struct usbd_interface cdc_intf1;
#endif

static rt_thread_t worker;
static struct rt_semaphore wake;
static struct rt_mutex cdc_cb_lock;
static struct rt_mutex cdc_tx_lock;
static struct rt_semaphore cdc_tx_done;
static bool sync_inited;

/* Shared device state */
static volatile usb_dev_mode_t active_mode;
static volatile bool configured;
static volatile bool disconnected;
static volatile bool pm_usb_held;

/* MSC state */
static volatile bool msc_requested;
static volatile int msc_init_error;
static volatile bool msc_data_pending;
static volatile bool popup_csw_sent;
static rt_tick_t popup_seen_tick;
static sleep_guard_owner_t reader_hold = {.id = "usb-card-reader"};
static volatile bool reader_changing;
static sdcard_export_info_t media;
static bool msc_media_bound;

/* Generic CDC state */
static struct epd_usb_cdc cdc_slot;
static volatile bool cdc_requested;
static volatile bool cdc_open_flag;
static volatile bool cdc_dtr;
static volatile bool cdc_tx_busy;
static volatile bool cdc_rx_armed;
static volatile bool cdc_notified_conn;
static volatile uint32_t cdc_evt_bits;
static epd_usb_cdc_cb_t cdc_cb;
static void *cdc_user;
static sleep_guard_owner_t cdc_hold = {.id = "usb-cdc"};

#define CDC_EVT_BIT_CONN    (1u << 0)
#define CDC_EVT_BIT_DISC    (1u << 1)
#define CDC_EVT_BIT_RX      (1u << 2)

static USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX uint8_t cdc_rx_pkt[USB_FS_MPS];
static USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX uint8_t cdc_tx_pkt[CDC_TX_CHUNK_SIZE];
L2_NON_RET_BSS_SECT_BEGIN(usb_cdc_ring)
L2_NON_RET_BSS_SECT(usb_cdc_ring, static uint8_t cdc_rx_ring[CDC_RX_RING_SIZE]);
L2_NON_RET_BSS_SECT_END
static volatile uint32_t cdc_rx_head;
static volatile uint32_t cdc_rx_tail;

static inline bool mode_has_msc(usb_dev_mode_t m)
{
    return m == USB_MODE_MSC || m == USB_MODE_CDC_MSC;
}

static inline bool mode_has_cdc(usb_dev_mode_t m)
{
    return m == USB_MODE_CDC || m == USB_MODE_CDC_MSC;
}

static inline uint32_t cdc_rx_used_locked(void)
{
    return (cdc_rx_head - cdc_rx_tail) & (CDC_RX_RING_SIZE - 1u);
}

static inline uint32_t cdc_rx_free_locked(void)
{
    return (CDC_RX_RING_SIZE - 1u) - cdc_rx_used_locked();
}

static void cdc_rx_reset_locked(void)
{
    cdc_rx_head = 0u;
    cdc_rx_tail = 0u;
    cdc_rx_armed = false;
}

void usb_card_reader_notify(void)
{
    if (worker) rt_sem_release(&wake);
}

static void msc_bulk_out_cb(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    mass_storage_bulk_out(busid, ep, nbytes);
    msc_data_pending = true;
    usb_card_reader_notify();
}

static void msc_bulk_in_cb(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    mass_storage_bulk_in(busid, ep, nbytes);
    if (usbd_msc_get_popup(busid)) popup_csw_sent = true;
    msc_data_pending = true;
    usb_card_reader_notify();
}

static struct usbd_endpoint reader_out = {.ep_addr = MSC_OUT, .ep_cb = msc_bulk_out_cb};
static struct usbd_endpoint reader_in  = {.ep_addr = MSC_IN,  .ep_cb = msc_bulk_in_cb};

#ifdef PKG_CHERRYUSB_DEVICE_CDC_ACM
static void cdc_bulk_out_cb(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    (void)ep;
    if (!mode_has_cdc(active_mode)) return;
    uint32_t n = nbytes > USB_FS_MPS ? USB_FS_MPS : nbytes;
    uint32_t free_sp = cdc_rx_free_locked();
    if (n > free_sp) n = free_sp;
    uint32_t h = cdc_rx_head;
    for (uint32_t i = 0; i < n; ++i)
    {
        cdc_rx_ring[h] = cdc_rx_pkt[i];
        h = (h + 1u) & (CDC_RX_RING_SIZE - 1u);
    }
    cdc_rx_head = h;
    if (cdc_rx_free_locked() >= USB_FS_MPS)
    {
        cdc_rx_armed = true;
        usbd_ep_start_read(busid, CDC_OUT, cdc_rx_pkt, USB_FS_MPS);
    }
    else
    {
        /* Bulk NAK backpressure until consumer drains via usb_cdc_read(). */
        cdc_rx_armed = false;
    }
    if (n > 0u)
    {
        cdc_evt_bits |= CDC_EVT_BIT_RX;
        usb_card_reader_notify();
    }
}

static void cdc_bulk_in_cb(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    (void)ep;
    if (nbytes > 0u && (nbytes % USB_FS_MPS) == 0u)
    {
        /* Zero-Length Packet terminates exact-MPS bulk transfers. */
        usbd_ep_start_write(busid, CDC_IN, NULL, 0);
        return;
    }
    cdc_tx_busy = false;
    rt_sem_release(&cdc_tx_done);
}

static struct usbd_endpoint cdc_out_ep = {.ep_addr = CDC_OUT, .ep_cb = cdc_bulk_out_cb};
static struct usbd_endpoint cdc_in_ep  = {.ep_addr = CDC_IN,  .ep_cb = cdc_bulk_in_cb};

void usbd_cdc_acm_set_dtr(uint8_t busid, uint8_t intf, bool dtr)
{
    (void)busid; (void)intf;
    cdc_dtr = dtr;
    if (dtr && mode_has_cdc(active_mode) && configured)
        cdc_evt_bits |= CDC_EVT_BIT_CONN;
    usb_card_reader_notify();
}

void usbd_cdc_acm_set_rts(uint8_t busid, uint8_t intf, bool rts)
{
    (void)busid; (void)intf; (void)rts;
}
#endif

static bool cable_present(void)
{
    return rt_pin_read(EPD_USB_DETECT_PIN) == PIN_HIGH;
}

static bool release_if_returned(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    sdcard_snapshot_t card;
    sdcard_get_snapshot(&card);
    if (!reader_changing && !msc_requested && !mode_has_msc(active_mode) && !card.export_requested &&
        (card.state == SDCARD_READY || card.state == SDCARD_ABSENT ||
         (card.state == SDCARD_FAULT && card.error_stage != SDCARD_ERROR_EXPORT_CLOSE)))
        sleep_guard_release(&reader_hold);
    if (!cdc_requested && !mode_has_cdc(active_mode))
        sleep_guard_release(&cdc_hold);
    bool returned = !reader_hold.held;
    rt_hw_interrupt_enable(level);
    return returned;
}

void usb_card_reader_status(usb_card_reader_status_t *out)
{
    release_if_returned();
    sdcard_snapshot_t card;
    sdcard_get_snapshot(&card);
    bool msc_on = mode_has_msc(active_mode);
    *out = (usb_card_reader_status_t){
        .supported = true,
        .connected = cable_present(),
        .enabled = msc_requested,
        .ready = msc_requested && msc_on && configured && cable_present() &&
                 card.state == SDCARD_EXPORTED && card.export_requested,
        .busy = (msc_requested && !msc_on) || (!msc_requested && reader_hold.held) ||
                card.state == SDCARD_DRAINING || card.state == SDCARD_UNMOUNTING,
        .error = msc_init_error ? msc_init_error : card.error
    };
}

static void usb_event(uint8_t busid, uint8_t event)
{
    if (event == USBD_EVENT_DISCONNECTED) disconnected = true;
    if (event == USBD_EVENT_CONFIGURED)
    {
        configured = true;
#ifdef PKG_CHERRYUSB_DEVICE_CDC_ACM
        if (mode_has_cdc(active_mode))
        {
            cdc_tx_busy = false;
            cdc_rx_armed = true;
            usbd_ep_start_read(busid, CDC_OUT, cdc_rx_pkt, USB_FS_MPS);
            cdc_evt_bits |= CDC_EVT_BIT_CONN;
        }
#else
        (void)busid;
#endif
    }
    if (event == USBD_EVENT_RESET || event == USBD_EVENT_DISCONNECTED ||
        event == USBD_EVENT_DEINIT)
    {
        bool was_conf = configured;
        configured = false;
        msc_data_pending = false;
        cdc_dtr = false;
        if (cdc_tx_busy)
        {
            cdc_tx_busy = false;
            rt_sem_release(&cdc_tx_done);
        }
        cdc_rx_armed = false;
        if (was_conf && mode_has_cdc(active_mode))
            cdc_evt_bits |= CDC_EVT_BIT_DISC;
    }
    usb_card_reader_notify();
    epd_power_notify();
}

static void release_msc_media(void)
{
    if (msc_media_bound)
    {
        storage_lock();
        sdcard_export_info_t current;
        if (sdcard_export_info(&current) == RT_EOK && current.session == media.session)
        {
            int result = sdcard_export_sync();
            if (result)
            {
                msc_init_error = result;
                rt_kprintf("usb_dev: sd sync failed (%d)\n", result);
            }
        }
        storage_unlock();
        msc_media_bound = false;
    }
    memset(&media, 0, sizeof(media));
    sdcard_snapshot_t card;
    sdcard_get_snapshot(&card);
    if (card.export_requested)
    {
        int result = sdcard_set_export(RT_FALSE);
        if (result) msc_init_error = result;
    }
}

static bool bind_msc_media(void)
{
    if (msc_media_bound) return true;
    storage_lock();
    int result = sdcard_export_info(&media);
    storage_unlock();
    if (result)
    {
        sdcard_snapshot_t card;
        sdcard_get_snapshot(&card);
        if (result != -RT_EBUSY || (card.state == SDCARD_EXPORTED && card.export_requested))
        {
            msc_init_error = result;
            msc_requested = false;
            rt_kprintf("usb_dev: export info failed (%d)\n", result);
        }
        return false;
    }
    if (!media.ready || !media.block_count || !media.block_size ||
        CONFIG_USBDEV_MSC_MAX_BUFSIZE % media.block_size)
    {
        msc_init_error = -RT_EINVAL;
        msc_requested = false;
        return false;
    }
    msc_media_bound = true;
    return true;
}

static void stop_usb_controller(bool keep_msc_media)
{
    usb_dev_mode_t prev = active_mode;
    if (prev != USB_MODE_OFF)
    {
        bool had_cdc = mode_has_cdc(prev);
        active_mode = USB_MODE_OFF;
        usbd_deinitialize(0);
#ifdef RT_USING_PM
        if (pm_usb_held)
        {
            rt_pm_release(PM_SLEEP_MODE_IDLE);
            pm_usb_held = false;
        }
#endif
        configured = false;
        msc_data_pending = false;
        popup_csw_sent = false;
        popup_seen_tick = 0;
        cdc_dtr = false;
        rt_base_t level = rt_hw_interrupt_disable();
        cdc_rx_reset_locked();
        bool wake_tx = cdc_tx_busy;
        cdc_tx_busy = false;
        if (had_cdc && cdc_notified_conn)
            cdc_evt_bits |= CDC_EVT_BIT_DISC;
        rt_hw_interrupt_enable(level);
        if (wake_tx) rt_sem_release(&cdc_tx_done);
        rt_kprintf("usb_dev: stopped (prev=%d)\n", (int)prev);
    }
    if (!keep_msc_media)
        release_msc_media();
}

static bool start_usb_mode(usb_dev_mode_t target)
{
    if (target == USB_MODE_OFF) return true;
    if (mode_has_msc(target) && !bind_msc_media())
        return false;

    disconnected = false;
    configured = false;
    msc_data_pending = false;
    popup_csw_sent = false;
    popup_seen_tick = 0;
    cdc_dtr = false;
    rt_base_t level = rt_hw_interrupt_disable();
    cdc_rx_reset_locked();
    cdc_tx_busy = false;
    rt_hw_interrupt_enable(level);

    memset(&msc_interface, 0, sizeof(msc_interface));
#ifdef PKG_CHERRYUSB_DEVICE_CDC_ACM
    memset(&cdc_intf0, 0, sizeof(cdc_intf0));
    memset(&cdc_intf1, 0, sizeof(cdc_intf1));
    if (mode_has_cdc(target)) usb_refresh_serial_string();
#endif

    if (target == USB_MODE_MSC)
    {
        msc_dev_desc[16] = 0; /* Preserve legacy no-serial MSC behavior. */
        usbd_desc_register(0, &desc_msc);
        usbd_add_interface(0, usbd_msc_init_intf(0, &msc_interface, MSC_OUT, MSC_IN));
        usbd_add_endpoint(0, &reader_out);
        usbd_add_endpoint(0, &reader_in);
    }
#ifdef PKG_CHERRYUSB_DEVICE_CDC_ACM
    else if (target == USB_MODE_CDC)
    {
        usbd_desc_register(0, &desc_cdc);
        usbd_add_interface(0, usbd_cdc_acm_init_intf(0, &cdc_intf0));
        usbd_add_interface(0, usbd_cdc_acm_init_intf(0, &cdc_intf1));
        usbd_add_endpoint(0, &cdc_out_ep);
        usbd_add_endpoint(0, &cdc_in_ep);
    }
    else if (target == USB_MODE_CDC_MSC)
    {
        usbd_desc_register(0, &desc_cdc_msc);
        usbd_add_interface(0, usbd_cdc_acm_init_intf(0, &cdc_intf0));
        usbd_add_interface(0, usbd_cdc_acm_init_intf(0, &cdc_intf1));
        usbd_add_endpoint(0, &cdc_out_ep);
        usbd_add_endpoint(0, &cdc_in_ep);
        usbd_add_interface(0, usbd_msc_init_intf(0, &msc_interface, MSC_OUT, MSC_IN));
        usbd_add_endpoint(0, &reader_out);
        usbd_add_endpoint(0, &reader_in);
    }
#endif
    else
    {
        return false;
    }

#ifdef RT_USING_PM
    if (!pm_usb_held)
    {
        rt_pm_request(PM_SLEEP_MODE_IDLE);
        pm_usb_held = true;
    }
#endif
    active_mode = target;
    int result = usbd_initialize(0, (uintptr_t)USBC_BASE, usb_event);
    if (result)
    {
        active_mode = USB_MODE_OFF;
        usbd_deinitialize(0);
#ifdef RT_USING_PM
        if (pm_usb_held)
        {
            rt_pm_release(PM_SLEEP_MODE_IDLE);
            pm_usb_held = false;
        }
#endif
        if (mode_has_msc(target))
        {
            msc_init_error = result;
            msc_requested = false;
        }
        rt_kprintf("usb_dev: err %d\n", result);
        return false;
    }
    rt_kprintf("usb_dev: m=%d pid=%04x\n", (int)target,
               target == USB_MODE_MSC ? USB_PID_MSC :
               target == USB_MODE_CDC ? USB_PID_CDC : USB_PID_CDC_MSC);
    return true;
}

static void dispatch_cdc_events(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    uint32_t bits = cdc_evt_bits;
    cdc_evt_bits = 0u;
    rt_hw_interrupt_enable(level);
    if (!bits) return;

    rt_mutex_take(&cdc_cb_lock, RT_WAITING_FOREVER);
    epd_usb_cdc_cb_t cb = cdc_cb;
    void *user = cdc_user;
    epd_usb_cdc_t handle = cdc_open_flag ? &cdc_slot : NULL;
    if (cb && handle)
    {
        if (bits & CDC_EVT_BIT_DISC)
        {
            cdc_notified_conn = false;
            cb(handle, EPD_USB_CDC_EVT_DISCONNECTED, user);
        }
        if ((bits & CDC_EVT_BIT_CONN) && mode_has_cdc(active_mode) && configured && cable_present())
        {
            cdc_notified_conn = true;
            cb(handle, EPD_USB_CDC_EVT_CONNECTED, user);
        }
        if ((bits & CDC_EVT_BIT_RX) && cdc_rx_used_locked() > 0u)
        {
            cb(handle, EPD_USB_CDC_EVT_RX_READY, user);
        }
    }
    rt_mutex_release(&cdc_cb_lock);
}

static void usb_dev_worker(void *arg)
{
    (void)arg;
    for (;;)
    {
        if (reader_changing)
        {
            rt_sem_take(&wake, rt_tick_from_millisecond(10));
            continue;
        }

        bool cable = cable_present();
        bool sys_block = system_reset_blocks_apps() || oobe_blocks_apps() || board_power_pending();
        sdcard_snapshot_t card;
        sdcard_get_snapshot(&card);

        bool popup_done = false;
        if (mode_has_msc(active_mode) && usbd_msc_get_popup(0))
        {
            if (popup_csw_sent) popup_done = true;
            else if (!popup_seen_tick)
            {
                rt_tick_t now = rt_tick_get();
                popup_seen_tick = now ? now : 1u;
            }
            else if ((rt_tick_t)(rt_tick_get() - popup_seen_tick) >= rt_tick_from_millisecond(200))
                popup_done = true;
        }

        if (disconnected || !cable || sys_block || !card.export_requested ||
            card.state == SDCARD_FAULT || card.state == SDCARD_ABSENT ||
            popup_done)
        {
            if (msc_requested) msc_requested = false;
        }

        bool want_msc = msc_requested && cable && !sys_block &&
                        card.state == SDCARD_EXPORTED && card.export_requested;
#ifdef PKG_CHERRYUSB_DEVICE_CDC_ACM
        bool want_cdc = cdc_requested && cable && !sys_block && !disconnected;
#else
        bool want_cdc = false;
#endif
        usb_dev_mode_t target = USB_MODE_OFF;
        if (want_cdc && want_msc) target = USB_MODE_CDC_MSC;
        else if (want_cdc)        target = USB_MODE_CDC;
        else if (want_msc)        target = USB_MODE_MSC;

        /* Manage cdc_hold sleep guard dynamically: only hold while cable is
         * connected and CDC is actively requested without system power block. */
        if (want_cdc && !cdc_hold.held)
            (void)sleep_guard_acquire(&cdc_hold);
        else if (!want_cdc && cdc_hold.held && !mode_has_cdc(active_mode))
            sleep_guard_release(&cdc_hold);

        if (target != active_mode)
        {
            bool was_on = (active_mode != USB_MODE_OFF);
            bool keep_media = mode_has_msc(target);
            stop_usb_controller(keep_media);
            dispatch_cdc_events();
            if (was_on && target != USB_MODE_OFF)
            {
                /* Mandatory SE0 soft-disconnect window for clean Windows PID switch. */
                rt_thread_mdelay(USB_SE0_REENUM_MS);
            }
            if (target != USB_MODE_OFF)
            {
                /* Re-check cable after 350 ms window before re-enumerating. */
                if (cable_present() && !system_reset_blocks_apps() && !board_power_pending())
                    (void)start_usb_mode(target);
            }
        }
        else if (!msc_requested && !mode_has_msc(active_mode) &&
                 (msc_media_bound || card.export_requested))
        {
            release_msc_media();
        }

        if (disconnected && !cable) disconnected = false;
        if (disconnected && active_mode == USB_MODE_OFF) disconnected = false;

        rt_base_t level = rt_hw_interrupt_disable();
        bool dispatch_msc = msc_data_pending;
        msc_data_pending = false;
        rt_hw_interrupt_enable(level);
        if (mode_has_msc(active_mode) && dispatch_msc)
            usbd_msc_polling(0);

        dispatch_cdc_events();
        release_if_returned();

        bool need_poll = reader_hold.held || cdc_requested || active_mode != USB_MODE_OFF;
        rt_sem_take(&wake, need_poll ? rt_tick_from_millisecond(100) : RT_WAITING_FOREVER);
    }
}

static bool ensure_worker_started(void)
{
    if (worker) return true;
    epd_shared_service_guard_t guard = {0};
    if (!epd_shared_service_enter(&guard))
    {
        rt_kprintf("usb_dev: worker rejected: shared_service\n");
        return false;
    }
    bool ok = false;
    if (!sync_inited)
    {
        if (rt_sem_init(&wake, "usb_dev", 0, RT_IPC_FLAG_FIFO) != RT_EOK) goto done;
        if (rt_sem_init(&cdc_tx_done, "usb_tx", 0, RT_IPC_FLAG_FIFO) != RT_EOK)
        {
            rt_sem_detach(&wake);
            goto done;
        }
        if (rt_mutex_init(&cdc_cb_lock, "usb_cb", RT_IPC_FLAG_PRIO) != RT_EOK)
        {
            rt_sem_detach(&cdc_tx_done);
            rt_sem_detach(&wake);
            goto done;
        }
        if (rt_mutex_init(&cdc_tx_lock, "usb_txl", RT_IPC_FLAG_PRIO) != RT_EOK)
        {
            rt_mutex_detach(&cdc_cb_lock);
            rt_sem_detach(&cdc_tx_done);
            rt_sem_detach(&wake);
            goto done;
        }
        sync_inited = true;
    }
    worker = epd_thread_create_psram("usb_dev", usb_dev_worker, NULL, 6144, 4, 10);
    if (!worker)
    {
        rt_kprintf("usb_dev: thread_create failed\n");
        goto done;
    }
    if (rt_thread_startup(worker) != RT_EOK)
    {
        rt_kprintf("usb_dev: thread_startup failed\n");
        rt_thread_delete(worker);
        worker = NULL;
        goto done;
    }
    ok = true;
done:
    epd_shared_service_leave(&guard);
    return ok;
}

static bool set_msc_enabled(bool enabled)
{
    if (!enabled)
    {
        msc_requested = false;
        return true;
    }
    if (system_reset_blocks_apps() || oobe_blocks_apps() || board_power_pending())
        return false;
    if (msc_requested) return true;
    if (!cable_present() || reader_hold.held)
        return false;
    if (!sleep_guard_acquire(&reader_hold))
        return false;
    if (!ensure_worker_started())
    {
        sleep_guard_release(&reader_hold);
        return false;
    }
    msc_init_error = 0;
    disconnected = false;
    msc_requested = true;
    rt_err_t err = sdcard_set_export(RT_TRUE);
    if (err != RT_EOK)
    {
        msc_requested = false;
        rt_kprintf("usb_card: enable rejected: sdcard_export (%d)\n", (int)err);
        sleep_guard_release(&reader_hold);
        return false;
    }
    return true;
}

bool usb_card_reader_set_enabled(bool enabled)
{
    rt_base_t level = rt_hw_interrupt_disable();
    reader_changing = true;
    rt_hw_interrupt_enable(level);
    bool accepted = set_msc_enabled(enabled);
    level = rt_hw_interrupt_disable();
    reader_changing = false;
    rt_hw_interrupt_enable(level);
    release_if_returned();
    if (accepted) usb_card_reader_notify();
    epd_power_notify();
    return accepted;
}

/* --- Generic USB CDC-ACM Public API --- */
#ifdef PKG_CHERRYUSB_DEVICE_CDC_ACM
epd_usb_cdc_t usb_cdc_open(epd_usb_cdc_cb_t cb, void *user)
{
    if (system_reset_blocks_apps() || oobe_blocks_apps() || board_power_pending())
        return NULL;
    if (!ensure_worker_started())
        return NULL;

    rt_mutex_take(&cdc_cb_lock, RT_WAITING_FOREVER);
    if (cdc_open_flag)
    {
        rt_mutex_release(&cdc_cb_lock);
        return NULL;
    }
    cdc_slot.generation++;
    cdc_cb = cb;
    cdc_user = user;
    cdc_open_flag = true;
    cdc_notified_conn = false;
    rt_base_t level = rt_hw_interrupt_disable();
    cdc_rx_reset_locked();
    cdc_evt_bits = 0u;
    disconnected = false;
    cdc_requested = true;
    rt_hw_interrupt_enable(level);
    rt_mutex_release(&cdc_cb_lock);

    usb_card_reader_notify();
    epd_power_notify();
    return &cdc_slot;
}

void usb_cdc_close(epd_usb_cdc_t handle)
{
    if (!handle || handle != &cdc_slot || !sync_inited) return;

    /* Synchronous fence: once cdc_cb_lock is released below, no callback can
     * ever fire into the caller again (safe before .so dlmodule unload). */
    rt_mutex_take(&cdc_cb_lock, RT_WAITING_FOREVER);
    cdc_cb = NULL;
    cdc_user = NULL;
    cdc_open_flag = false;
    cdc_notified_conn = false;
    rt_base_t level = rt_hw_interrupt_disable();
    cdc_requested = false;
    cdc_evt_bits = 0u;
    bool wake_tx = cdc_tx_busy;
    cdc_tx_busy = false;
    rt_hw_interrupt_enable(level);
    rt_mutex_release(&cdc_cb_lock);

    if (wake_tx) rt_sem_release(&cdc_tx_done);
    usb_card_reader_notify();
    epd_power_notify();
}

bool usb_cdc_connected(epd_usb_cdc_t handle)
{
    if (!handle || handle != &cdc_slot || !cdc_open_flag) return false;
    return mode_has_cdc(active_mode) && configured && cable_present();
}

int usb_cdc_read(epd_usb_cdc_t handle, void *buf, size_t cap)
{
    if (!handle || handle != &cdc_slot || !cdc_open_flag || !buf || !cap) return 0;

    uint8_t *dst = (uint8_t *)buf;
    size_t count = 0;
    rt_base_t level = rt_hw_interrupt_disable();
    uint32_t t = cdc_rx_tail;
    uint32_t h = cdc_rx_head;
    while (count < cap && t != h)
    {
        dst[count++] = cdc_rx_ring[t];
        t = (t + 1u) & (CDC_RX_RING_SIZE - 1u);
    }
    cdc_rx_tail = t;
    if (!cdc_rx_armed && mode_has_cdc(active_mode) && configured &&
        cdc_rx_free_locked() >= USB_FS_MPS)
    {
        cdc_rx_armed = true;
        usbd_ep_start_read(0, CDC_OUT, cdc_rx_pkt, USB_FS_MPS);
    }
    rt_hw_interrupt_enable(level);
    return (int)count;
}

int usb_cdc_write(epd_usb_cdc_t handle, const void *data, size_t len, uint32_t timeout_ms)
{
    if (!handle || handle != &cdc_slot || !cdc_open_flag || !data) return -RT_EINVAL;
    if (!len) return 0;
    if (!usb_cdc_connected(handle)) return -RT_EIO;

    rt_tick_t wait_ticks = timeout_ms ? rt_tick_from_millisecond(timeout_ms)
                                      : rt_tick_from_millisecond(50);
    if (rt_mutex_take(&cdc_tx_lock, wait_ticks) != RT_EOK)
        return -RT_ETIMEOUT;

    const uint8_t *src = (const uint8_t *)data;
    size_t sent = 0;
    int rc = 0;
    while (sent < len)
    {
        if (!usb_cdc_connected(handle))
        {
            rc = -RT_EIO;
            break;
        }
        size_t chunk = len - sent;
        if (chunk > CDC_TX_CHUNK_SIZE) chunk = CDC_TX_CHUNK_SIZE;
        memcpy(cdc_tx_pkt, src + sent, chunk);

        /* Drain any stale semaphore token before arming TX. */
        while (rt_sem_trytake(&cdc_tx_done) == RT_EOK) {}
        cdc_tx_busy = true;
        int werr = usbd_ep_start_write(0, CDC_IN, cdc_tx_pkt, (uint32_t)chunk);
        if (werr != 0)
        {
            cdc_tx_busy = false;
            rc = -RT_EIO;
            break;
        }
        if (rt_sem_take(&cdc_tx_done, wait_ticks) != RT_EOK)
        {
            cdc_tx_busy = false;
            rc = -RT_ETIMEOUT;
            break;
        }
        if (!usb_cdc_connected(handle))
        {
            rc = -RT_EIO;
            break;
        }
        sent += chunk;
    }

    rt_mutex_release(&cdc_tx_lock);
    return sent > 0 ? (int)sent : rc;
}

bool usb_cdc_active(void)
{
    return cdc_open_flag || mode_has_cdc(active_mode);
}
#else
epd_usb_cdc_t usb_cdc_open(epd_usb_cdc_cb_t cb, void *user) { (void)cb; (void)user; return NULL; }
void usb_cdc_close(epd_usb_cdc_t handle) { (void)handle; }
bool usb_cdc_connected(epd_usb_cdc_t handle) { (void)handle; return false; }
int usb_cdc_read(epd_usb_cdc_t handle, void *buf, size_t cap) { (void)handle; (void)buf; (void)cap; return 0; }
int usb_cdc_write(epd_usb_cdc_t handle, const void *data, size_t len, uint32_t timeout_ms)
{ (void)handle; (void)data; (void)len; (void)timeout_ms; return -RT_ENOSYS; }
bool usb_cdc_active(void) { return false; }
#endif

/* --- CherryUSB MSC Block Callbacks --- */
void usbd_msc_get_cap(uint8_t bus, uint8_t lun, uint32_t *count, uint32_t *size)
{
    *count = bus || lun ? 0 : media.block_count;
    *size = bus || lun ? 0 : media.block_size;
}

static int msc_transfer(uint8_t bus, uint8_t lun, uint32_t sector,
                        uint8_t *data, uint32_t size, bool write)
{
    if (bus || lun || !msc_requested || !mode_has_msc(active_mode) || !cable_present()) return -1;
    storage_lock();
    sdcard_export_info_t current;
    int result = sdcard_export_info(&current);
    if (result == RT_EOK && current.session != media.session) result = -RT_EBUSY;
    if (result == RT_EOK)
        result = write ? sdcard_export_write(sector, data, size) :
                         sdcard_export_read(sector, data, size);
    storage_unlock();
    return result;
}
int usbd_msc_sector_read(uint8_t bus, uint8_t lun, uint32_t sector, uint8_t *data, uint32_t size)
{ return msc_transfer(bus, lun, sector, data, size, false); }
int usbd_msc_sector_write(uint8_t bus, uint8_t lun, uint32_t sector, uint8_t *data, uint32_t size)
{ return msc_transfer(bus, lun, sector, data, size, true); }

#else
void usb_card_reader_status(usb_card_reader_status_t *status)
{ memset(status, 0, sizeof(*status)); }
bool usb_card_reader_set_enabled(bool enabled) { return !enabled; }
void usb_card_reader_notify(void) {}
epd_usb_cdc_t usb_cdc_open(epd_usb_cdc_cb_t cb, void *user) { (void)cb; (void)user; return NULL; }
void usb_cdc_close(epd_usb_cdc_t handle) { (void)handle; }
bool usb_cdc_connected(epd_usb_cdc_t handle) { (void)handle; return false; }
int usb_cdc_read(epd_usb_cdc_t handle, void *buf, size_t cap) { (void)handle; (void)buf; (void)cap; return 0; }
int usb_cdc_write(epd_usb_cdc_t handle, const void *data, size_t len, uint32_t timeout_ms)
{ (void)handle; (void)data; (void)len; (void)timeout_ms; return -RT_ENOSYS; }
bool usb_cdc_active(void) { return false; }
#endif

bool usb_card_reader_active(void)
{
    usb_card_reader_status_t status;
    usb_card_reader_status(&status);
    return status.enabled || status.busy;
}
