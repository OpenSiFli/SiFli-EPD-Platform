/* SPDX-License-Identifier: Apache-2.0 */
#include "wallpaper.h"
#include "storage_internal.h"
#include "storage_file.h"
#include "system_reset_guard.h"
#include "epd_memory.h"
#include "epd_image.h"
#include "epd_activity_work.h"
#include "epd_resource_runtime.h"
#include "app_service_internal.h"
#include "platform/epd_app.h"
#include "raster.h"
#define jd_prepare wallpaper_jd_prepare
#define jd_decomp wallpaper_jd_decomp
#include "third_party/tjpgd/epd_tjpgd.h"
#include <dfs_posix.h>
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APP_GALLERY_OWNER 100u
#define DISP_W 64
#define DISP_H 64

/* ---------- Simulated Memory Owner & Allocation Tracking ---------- */

#define MAX_OWNERS 64
#define MAX_ALLOCS 512

typedef struct {
    bool used;
    bool closed;
    epd_memory_owner_t account;
} owner_slot_t;

typedef struct {
    void *ptr;
    epd_memory_owner_t owner;
    epd_memory_owner_t account;
} alloc_slot_t;

static owner_slot_t owners[MAX_OWNERS];
static epd_memory_owner_t current_owner = EPD_MEMORY_OWNER_SYSTEM;
static alloc_slot_t allocs[MAX_ALLOCS];
static epd_memory_owner_t last_scope_parent = EPD_MEMORY_OWNER_INVALID;
static size_t fail_alloc_above = 0;

static epd_memory_owner_t owner_account_of(epd_memory_owner_t tok)
{
    if (tok == EPD_MEMORY_OWNER_SYSTEM) return EPD_MEMORY_OWNER_SYSTEM;
    if (tok == APP_GALLERY_OWNER) return APP_GALLERY_OWNER;
    for (unsigned i = 0; i < MAX_OWNERS; ++i)
        if (owners[i].used && (epd_memory_owner_t)(10u + i) == tok)
            return owners[i].account;
    return EPD_MEMORY_OWNER_INVALID;
}

epd_memory_owner_t epd_memory_owner_current(void) { return current_owner; }

epd_memory_owner_t epd_memory_scope_create_trusted(epd_memory_owner_t parent, epd_memory_scope_kind_t kind)
{
    (void)kind;
    last_scope_parent = parent;
    epd_memory_owner_t acc = owner_account_of(parent);
    if (acc == EPD_MEMORY_OWNER_INVALID) return EPD_MEMORY_OWNER_INVALID;
    for (unsigned i = 0; i < MAX_OWNERS; ++i) {
        if (!owners[i].used) {
            owners[i].used = true;
            owners[i].closed = false;
            owners[i].account = acc;
            return (epd_memory_owner_t)(10u + i);
        }
    }
    return EPD_MEMORY_OWNER_INVALID;
}

epd_memory_owner_t epd_memory_owner_enter_trusted(epd_memory_owner_t owner)
{
    if (owner_account_of(owner) == EPD_MEMORY_OWNER_INVALID) return EPD_MEMORY_OWNER_INVALID;
    epd_memory_owner_t prev = current_owner;
    current_owner = owner;
    return prev;
}

void epd_memory_owner_leave_trusted(epd_memory_owner_t previous)
{
    current_owner = previous;
}

bool epd_memory_owner_close_trusted(epd_memory_owner_t owner)
{
    if (owner >= 10u && owner < 10u + MAX_OWNERS)
        owners[owner - 10u].closed = true;
    return true;
}

void epd_memory_owner_release_trusted(epd_memory_owner_t owner)
{
    if (owner >= 10u && owner < 10u + MAX_OWNERS)
        owners[owner - 10u].used = false;
}

void *epd_app_alloc(size_t size, epd_app_memory_t region)
{
    (void)region;
    if (!size) return NULL;
    if (fail_alloc_above && size >= fail_alloc_above) return NULL;
    void *p = malloc(size);
    if (!p) return NULL;
    for (unsigned i = 0; i < MAX_ALLOCS; ++i) {
        if (!allocs[i].ptr) {
            allocs[i].ptr = p;
            allocs[i].owner = current_owner;
            allocs[i].account = owner_account_of(current_owner);
            return p;
        }
    }
    assert(!"alloc tracking table exhausted");
    return p;
}

void epd_app_free(void *ptr)
{
    if (!ptr) return;
    for (unsigned i = 0; i < MAX_ALLOCS; ++i) {
        if (allocs[i].ptr == ptr) {
            allocs[i].ptr = NULL;
            allocs[i].owner = 0;
            allocs[i].account = 0;
            free(ptr);
            return;
        }
    }
    assert(!"free of untracked pointer");
}

static unsigned count_non_system_live_allocs(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < MAX_ALLOCS; ++i) {
        if (allocs[i].ptr && allocs[i].owner != EPD_MEMORY_OWNER_SYSTEM)
            ++n;
    }
    return n;
}

static unsigned count_all_live_allocs(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < MAX_ALLOCS; ++i)
        if (allocs[i].ptr) ++n;
    return n;
}

size_t epd_app_allocation_peak(size_t bytes) { return bytes; }

/* ---------- Activity Work (strict cross-account enforcement!) ---------- */

struct epd_activity_work {
    epd_memory_owner_t owner;
    epd_memory_owner_t account;
};

epd_activity_work_t *epd_activity_work_queue(epd_resource_kind_t kind, epd_resource_activity_t parent,
                                             size_t psram, size_t sram,
                                             void (*wake)(void *), void *ctx)
{
    (void)kind; (void)parent; (void)psram; (void)sram; (void)wake; (void)ctx;
    epd_activity_work_t *w = calloc(1, sizeof(*w));
    assert(w != NULL);
    w->owner = current_owner;
    w->account = owner_account_of(current_owner);
    return w;
}

int epd_activity_work_ready(epd_activity_work_t *work) { return work ? 1 : -1; }

bool epd_activity_work_enter(epd_activity_work_t *work, epd_activity_guard_t *guard)
{
    if (!work || !guard) return false;
    /* Mirrors real epd_memory_owner_enter(): strictly rejects cross-account enter! */
    if (work->account != owner_account_of(current_owner))
        return false;
    guard->owner = current_owner;
    guard->credit = current_owner;
    current_owner = work->owner;
    return true;
}

void epd_activity_work_leave(epd_activity_guard_t *guard)
{
    if (guard) current_owner = guard->owner;
}

void epd_activity_work_close(epd_activity_work_t *work) { free(work); }

int epd_resource_runtime_page_state(epd_memory_owner_t page, uint64_t generation, bool active)
{
    (void)generation; (void)active;
    return owner_account_of(page) != EPD_MEMORY_OWNER_INVALID ? EPD_RESOURCE_OK : -1;
}
int epd_resource_runtime_close_owner(epd_memory_owner_t owner) { (void)owner; return EPD_RESOURCE_OK; }
int epd_resource_context_reserve(epd_memory_region_t region, size_t bytes) { (void)region; (void)bytes; return EPD_RESOURCE_OK; }
size_t epd_resource_file_io_peak(size_t path_len) { return path_len + 256u; }

/* ---------- Virtual /flash & /sdcard Filesystem with Byte Budget ---------- */

#define MAX_FILES 32
typedef struct {
    bool used;
    char path[STORAGE_PATH_MAX];
    uint8_t *data;
    size_t size;
} vfs_file_t;

typedef struct {
    bool used;
    int file_idx;
    size_t pos;
} vfs_fd_t;

static vfs_file_t vfs_files[MAX_FILES];
static vfs_fd_t vfs_fds[16];
static size_t flash_budget_bytes = 0; /* 0 = unlimited */
static unsigned replace_fail_count = 0;

static void vfs_reset(void)
{
    for (unsigned i = 0; i < MAX_FILES; ++i) {
        free(vfs_files[i].data);
        memset(&vfs_files[i], 0, sizeof(vfs_files[i]));
    }
    memset(vfs_fds, 0, sizeof(vfs_fds));
    flash_budget_bytes = 0;
    replace_fail_count = 0;
}

static int vfs_find(const char *path)
{
    for (int i = 0; i < MAX_FILES; ++i)
        if (vfs_files[i].used && !strcmp(vfs_files[i].path, path))
            return i;
    return -1;
}

static size_t vfs_flash_used(void)
{
    size_t total = 0;
    for (int i = 0; i < MAX_FILES; ++i)
        if (vfs_files[i].used && !strncmp(vfs_files[i].path, "/flash/", 7))
            total += vfs_files[i].size;
    return total;
}

static bool vfs_write_direct(const char *path, const void *data, size_t size)
{
    int idx = vfs_find(path);
    if (idx < 0) {
        for (int i = 0; i < MAX_FILES; ++i)
            if (!vfs_files[i].used) { idx = i; break; }
    }
    if (idx < 0) return false;
    uint8_t *copy = size ? malloc(size) : NULL;
    if (size && !copy) return false;
    if (size) memcpy(copy, data, size);
    free(vfs_files[idx].data);
    vfs_files[idx].used = true;
    snprintf(vfs_files[idx].path, sizeof(vfs_files[idx].path), "%s", path);
    vfs_files[idx].data = copy;
    vfs_files[idx].size = size;
    return true;
}

bool storage_file_recover(const char *path) { (void)path; return true; }

bool storage_file_replace(const char *path, const void *data, size_t size)
{
    if (!path) return false;
    /* Atomic .tmp replacement requires existing used bytes + new temp file <= budget. */
    if (flash_budget_bytes && !strncmp(path, "/flash/", 7)) {
        if (vfs_flash_used() + size > flash_budget_bytes) {
            ++replace_fail_count;
            errno = ENOSPC;
            return false;
        }
    }
    return vfs_write_direct(path, data, size);
}

int host_vfs_open(const char *path, int flags, ...)
{
    (void)flags;
    int idx = vfs_find(path);
    if (idx < 0) { errno = -ENOENT; return -1; }
    for (int i = 0; i < 16; ++i) {
        if (!vfs_fds[i].used) {
            vfs_fds[i].used = true;
            vfs_fds[i].file_idx = idx;
            vfs_fds[i].pos = 0;
            return i + 1;
        }
    }
    return -1;
}

int host_vfs_read(int fd, void *buf, size_t count)
{
    if (fd <= 0 || fd > 16 || !vfs_fds[fd - 1].used) return -1;
    vfs_fd_t *f = &vfs_fds[fd - 1];
    vfs_file_t *file = &vfs_files[f->file_idx];
    if (f->pos >= file->size) return 0;
    size_t n = file->size - f->pos;
    if (n > count) n = count;
    memcpy(buf, file->data + f->pos, n);
    f->pos += n;
    return (int)n;
}

int host_vfs_close(int fd)
{
    if (fd <= 0 || fd > 16 || !vfs_fds[fd - 1].used) return -1;
    vfs_fds[fd - 1].used = false;
    return 0;
}

int host_vfs_fstat(int fd, struct host_stat *st)
{
    if (fd <= 0 || fd > 16 || !vfs_fds[fd - 1].used || !st) return -1;
    st->st_mode = S_IFREG;
    st->st_size = vfs_files[vfs_fds[fd - 1].file_idx].size;
    return 0;
}

int host_stat(const char *path, struct host_stat *st)
{
    int idx = vfs_find(path);
    if (idx < 0 || !st) { errno = -ENOENT; return -1; }
    st->st_mode = S_IFREG;
    st->st_size = vfs_files[idx].size;
    return 0;
}

int host_vfs_unlink(const char *path)
{
    int idx = vfs_find(path);
    if (idx < 0) { errno = -ENOENT; return -1; }
    free(vfs_files[idx].data);
    memset(&vfs_files[idx], 0, sizeof(vfs_files[idx]));
    return 0;
}

int host_vfs_mkdir(const char *path, unsigned mode) { (void)path; (void)mode; return 0; }
HOST_DIR *host_vfs_opendir(const char *path) { (void)path; return NULL; }
struct host_dirent *host_vfs_readdir(HOST_DIR *dir) { (void)dir; return NULL; }
int host_vfs_closedir(HOST_DIR *dir) { (void)dir; return 0; }

/* ---------- Storage / System / Service / LVGL Stubs ---------- */

void storage_lock(void) {}
void storage_unlock(void) {}
bool storage_changing(void) { return false; }
bool storage_available(storage_volume_t volume) { (void)volume; return true; }
bool storage_session_valid(storage_volume_t volume, uint32_t session) { (void)volume; (void)session; return true; }
bool storage_release_requested(void) { return false; }
bool storage_path_available(const char *path) { (void)path; return true; }
const char *storage_path_root(const char *path)
{
    return (path && !strncmp(path, "/sdcard", 7)) ? "/sdcard" : "/flash";
}
uint32_t storage_card_session(void) { return 1u; }
bool system_reset_write_allowed(void) { return true; }
bool system_reset_blocks_apps(void) { return false; }

rt_tick_t rt_tick_get(void) { return 0; }
rt_tick_t rt_tick_from_millisecond(rt_int32_t ms) { return (rt_tick_t)ms; }
rt_base_t rt_hw_interrupt_disable(void) { return 0; }
void rt_hw_interrupt_enable(rt_base_t level) { (void)level; }
int rt_kprintf(const char *fmt, ...) { (void)fmt; return 0; }

struct epd_service {
    const epd_background_t *bg;
    bool running;
    bool woken;
};
static struct epd_service active_service;

epd_service_t *app_service_start(const char *id, const epd_background_t *bg, void *module)
{
    (void)id; (void)module;
    assert(!active_service.running);
    active_service.bg = bg;
    active_service.running = true;
    active_service.woken = false;
    return &active_service;
}
void app_service_stop(const char *id) { (void)id; active_service.running = false; }
bool app_service_running(const char *id) { (void)id; return active_service.running; }
void app_service_ui_signal(uint32_t events) { (void)events; }
uint32_t epd_service_wait(epd_service_t *service, rt_int32_t timeout)
{
    (void)timeout;
    return (service && service->woken) ? EPD_SERVICE_WAKE : 0u;
}
void epd_service_wake(epd_service_t *service) { if (service) service->woken = true; }
bool epd_service_cancelled(epd_service_t *service) { (void)service; return false; }
void epd_service_ui_watch(epd_service_t *service, uint32_t events) { (void)service; (void)events; }
bool epd_service_sleep_acquire(epd_service_t *service) { (void)service; return true; }
void epd_service_sleep_release(epd_service_t *service) { (void)service; }

static void pump_wallpaper_service(void)
{
    assert(active_service.running && active_service.bg);
    /* Run worker under EPD_MEMORY_OWNER_SYSTEM just like real wallpap thread! */
    epd_memory_owner_t saved = current_owner;
    current_owner = EPD_MEMORY_OWNER_SYSTEM;
    active_service.bg->run(&active_service);
    /* Run UI publish on UI thread under SYSTEM. */
    assert(active_service.bg->ui_process(&active_service, true));
    active_service.running = false;
    current_owner = saved;
}

static lv_display_t host_disp = { DISP_W, DISP_H };

lv_display_t *lv_display_get_default(void) { return &host_disp; }
int32_t lv_display_get_horizontal_resolution(lv_display_t *disp) { return disp ? disp->w : 0; }
int32_t lv_display_get_vertical_resolution(lv_display_t *disp) { return disp ? disp->h : 0; }
lv_obj_t *lv_obj_create(lv_obj_t *parent)
{
    lv_obj_t *o = calloc(1, sizeof(*o));
    o->parent = parent;
    if (parent) parent->child = o;
    return o;
}
void lv_obj_delete(lv_obj_t *obj)
{
    if (!obj) return;
    if (obj->child) lv_obj_delete(obj->child);
    if (obj->delete_cb) {
        lv_event_t e = { obj->delete_data };
        obj->delete_cb(&e);
    }
    free(obj);
}
void lv_obj_remove_style_all(lv_obj_t *obj) { (void)obj; }
void lv_obj_remove_flag(lv_obj_t *obj, uint32_t flag) { (void)obj; (void)flag; }
void lv_obj_set_pos(lv_obj_t *obj, int32_t x, int32_t y) { (void)obj; (void)x; (void)y; }
void lv_obj_set_size(lv_obj_t *obj, int32_t w, int32_t h) { (void)obj; (void)w; (void)h; }
void lv_obj_set_style_bg_color(lv_obj_t *obj, lv_color_t c, uint32_t sel) { (void)obj; (void)c; (void)sel; }
void lv_obj_set_style_bg_opa(lv_obj_t *obj, uint32_t opa, uint32_t sel) { (void)obj; (void)opa; (void)sel; }
lv_color_t lv_color_white(void) { return (lv_color_t){255}; }
lv_obj_t *lv_image_create(lv_obj_t *parent) { return lv_obj_create(parent); }
void lv_image_set_src(lv_obj_t *obj, const void *src) { if (obj) obj->src = (const lv_image_dsc_t *)src; }
void lv_image_set_inner_align(lv_obj_t *obj, uint32_t align) { (void)obj; (void)align; }
void lv_obj_center(lv_obj_t *obj) { (void)obj; }
void *lv_obj_add_event_cb(lv_obj_t *obj, lv_event_cb_t cb, uint32_t filter, void *user_data)
{
    (void)filter;
    if (obj) { obj->delete_cb = cb; obj->delete_data = user_data; }
    return obj;
}
void *lv_event_get_user_data(lv_event_t *e) { return e ? e->user_data : NULL; }
void lv_draw_wait_for_finish(void) {}
void lv_image_cache_drop(const void *src) { (void)src; }
void lv_image_header_cache_drop(const void *src) { (void)src; }
bool epd_app_refresh_done(void) { return true; }
void epd_app_clean_draw_buffer(lv_draw_buf_t *buffer) { (void)buffer; }

/* ---------- Raster / EPIC / TJpgDec Stubs ---------- */

bool raster_io_open(raster_decoder_t *decoder)
{
    if (!decoder || !decoder->path) return false;
    return strcmp(decoder->path, "/sdcard/pic/bad.png") != 0;
}

bool raster_decode(raster_decoder_t *decoder)
{
    if (!decoder || !decoder->path) return false;
    if (!strcmp(decoder->path, "/sdcard/pic/bad.png")) {
        snprintf(decoder->error, sizeof(decoder->error), "corrupt");
        return false;
    }
    decoder->width = DISP_W;
    decoder->height = DISP_H;
    size_t sz = (size_t)DISP_W * DISP_H;
    decoder->gray = epd_app_alloc(sz, EPD_APP_PSRAM);
    if (!decoder->gray) return false;
    uint8_t seed = 0x33u;
    if (strstr(decoder->path, "b.jpg")) seed = 0xCCu;
    else if (strstr(decoder->path, "c.png")) seed = 0x88u;
    /* Pseudo-random noisy texture so ELZ4 compressed sizes are realistic (~1.2-2.0 KiB)
     * and distinct between images, exercising tight /flash fallback reliably. */
    uint32_t x = (uint32_t)seed * 2654435761u + 17u;
    for (size_t i = 0; i < sz; ++i) {
        x = x * 1664525u + 1013904223u;
        decoder->gray[i] = (uint8_t)(((x >> 24) & 0x7Fu) | (seed & 0x80u));
    }
    /* Pin top-left pixel to an unmistakable signature (0x00, 0x77, or 0xFF). */
    decoder->gray[0] = (seed == 0x33u) ? 0x00u : (seed == 0xCCu ? 0xFFu : 0x77u);
    return true;
}

void raster_decoder_clear(raster_decoder_t *decoder)
{
    if (decoder && decoder->gray) {
        epd_app_free(decoder->gray);
        decoder->gray = NULL;
    }
}

bool epd_image_epic_gray_transform(const uint8_t *src, unsigned src_stride,
                                   unsigned sx, unsigned sy, unsigned sw, unsigned sh,
                                   uint8_t *dst, unsigned dst_w, unsigned dst_h,
                                   unsigned dst_stride, size_t dst_cap,
                                   bool pack4, bool dither,
                                   bool (*cancel)(void *), void *ctx)
{
    (void)sx; (void)sy; (void)sw; (void)sh; (void)dst_cap; (void)pack4; (void)dither; (void)cancel; (void)ctx;
    for (unsigned y = 0; y < dst_h; ++y) {
        for (unsigned x = 0; x < dst_w; x += 2) {
            uint8_t g0 = (uint8_t)((src[(size_t)y * src_stride + x] + 8u) / 17u);
            uint8_t g1 = (uint8_t)((src[(size_t)y * src_stride + x + 1u] + 8u) / 17u);
            if (g0 > 15u) g0 = 15u;
            if (g1 > 15u) g1 = 15u;
            dst[(size_t)y * dst_stride + x / 2u] = (uint8_t)((g0 << 4) | g1);
        }
    }
    return true;
}

JRESULT wallpaper_jd_prepare(JDEC *jd, size_t (*infunc)(JDEC *, uint8_t *, size_t),
                             void *pool, size_t sz_pool, void *dev)
{
    (void)infunc; (void)pool; (void)sz_pool; (void)dev;
    jd->width = DISP_W;
    jd->height = DISP_H;
    return JDR_OK;
}

JRESULT wallpaper_jd_decomp(JDEC *jd, int (*outfunc)(JDEC *, void *, JRECT *), uint8_t scale)
{
    (void)jd; (void)outfunc; (void)scale;
    return JDR_OK;
}

/* ---------- Result Observer Capture ---------- */

static unsigned obs_calls;
static bool obs_is_cover;
static bool obs_success;
static rt_err_t obs_error;

static void test_observer(bool is_cover, bool success, rt_err_t error)
{
    ++obs_calls;
    obs_is_cover = is_cover;
    obs_success = success;
    obs_error = error;
}

static uint8_t sample_view_first_pixel(void)
{
    lv_obj_t root = {0};
    lv_obj_t *view = wallpaper_view_create(&root);
    assert(view != NULL);
    assert(view->child != NULL);
    assert(view->child->src != NULL);
    assert(view->child->src->data != NULL);
    uint8_t px = view->child->src->data[0];
    lv_obj_delete(view);
    return px;
}

/* ---------- Tests ---------- */

static void test_early_cover_l8_before_init(void)
{
    uint8_t pixels[DISP_W * DISP_H];
    memset(pixels, 0x44u, sizeof(pixels));
    pixels[0] = 0x11u;

    /* Called from a dynamic .sap app BEFORE wallpaper_init()! */
    current_owner = APP_GALLERY_OWNER;
    assert(wallpaper_publish_app_cover_l8("calendr", pixels, DISP_W, DISP_H) == RT_EOK);
    /* Must trigger background JOB_LOAD so state.ready becomes true. */
    assert(active_service.running);
    pump_wallpaper_service();

    char src[32];
    wallpaper_get_cover_source(src, sizeof(src));
    assert(!strcmp(src, "calendr"));
    assert(vfs_find("/flash/system/covers/calendr.elz4") >= 0);
    assert(count_non_system_live_allocs() == 0);
    assert(sample_view_first_pixel() == 0x11u);
}

static void test_gallery_cross_account_cover_and_wallpaper(void)
{
    wallpaper_set_result_observer(test_observer);
    obs_calls = 0;

    /* 1. Publish gallery cover from Gallery's non-SYSTEM owner! */
    current_owner = APP_GALLERY_OWNER;
    assert(wallpaper_publish_app_cover("gallery", "/sdcard/pic/a.png") == RT_EOK);
    assert(last_scope_parent == EPD_MEMORY_OWNER_SYSTEM);
    pump_wallpaper_service();

    assert(obs_calls == 1 && obs_is_cover && obs_success && obs_error == RT_EOK);
    assert(vfs_find("/flash/system/covers/gallery.elz4") >= 0);
    int cs = vfs_find("/flash/system/cover_source.txt");
    assert(cs >= 0 && vfs_files[cs].size == 7 && !memcmp(vfs_files[cs].data, "gallery", 7));
    char src[32];
    wallpaper_get_cover_source(src, sizeof(src));
    assert(!strcmp(src, "gallery"));
    assert(count_non_system_live_allocs() == 0);
    uint8_t cover_px = sample_view_first_pixel();
    assert(cover_px == 0x00u); /* a.png signature */

    /* 2. Set system wallpaper from Gallery -> MUST clear cover_source & show b.jpg! */
    assert(wallpaper_import("/sdcard/pic/b.jpg") == RT_EOK);
    assert(last_scope_parent == EPD_MEMORY_OWNER_SYSTEM);
    pump_wallpaper_service();

    assert(obs_calls == 2 && !obs_is_cover && obs_success && obs_error == RT_EOK);
    assert(vfs_find("/flash/system/wallpaper.bin") >= 0);
    cs = vfs_find("/flash/system/cover_source.txt");
    assert(cs >= 0 && vfs_files[cs].size == 0);
    wallpaper_get_cover_source(src, sizeof(src));
    assert(src[0] == '\0');
    assert(count_non_system_live_allocs() == 0);
    uint8_t wall_px = sample_view_first_pixel();
    assert(wall_px == 0xFFu); /* b.jpg signature, NOT shadowed by a.png cover! */
}

static void test_use_default_and_clear_cover(void)
{
    current_owner = APP_GALLERY_OWNER;
    assert(wallpaper_publish_app_cover("gallery", "/sdcard/pic/a.png") == RT_EOK);
    pump_wallpaper_service();
    char src[32];
    wallpaper_get_cover_source(src, sizeof(src));
    assert(!strcmp(src, "gallery"));

    /* Setting default wallpaper must clear cover_source on disk and in RAM. */
    assert(wallpaper_use_default() == RT_EOK);
    pump_wallpaper_service();
    wallpaper_get_cover_source(src, sizeof(src));
    assert(src[0] == '\0');
    int cs = vfs_find("/flash/system/cover_source.txt");
    assert(cs >= 0 && vfs_files[cs].size == 0);
    wallpaper_status_t st;
    wallpaper_get_status(&st);
    assert(!st.custom && st.ready);

    /* Clearing active app cover must also clear cover_source on disk and in RAM. */
    assert(wallpaper_publish_app_cover("gallery", "/sdcard/pic/a.png") == RT_EOK);
    pump_wallpaper_service();
    assert(wallpaper_clear_app_cover("gallery") == RT_EOK);
    wallpaper_get_cover_source(src, sizeof(src));
    assert(src[0] == '\0');
    assert(vfs_find("/flash/system/covers/gallery.elz4") < 0);
    cs = vfs_find("/flash/system/cover_source.txt");
    assert(cs >= 0 && vfs_files[cs].size == 0);
}

static void test_tight_flash_space_fallback(void)
{
    /* Clear extra cover files and establish baseline sizes. */
    (void)host_vfs_unlink("/flash/system/covers/calendr.elz4");
    (void)host_vfs_unlink("/flash/system/covers/gallery.elz4");
    flash_budget_bytes = 0;

    current_owner = APP_GALLERY_OWNER;
    assert(wallpaper_import("/sdcard/pic/b.jpg") == RT_EOK);
    pump_wallpaper_service();
    int widx = vfs_find("/flash/system/wallpaper.bin");
    assert(widx >= 0);
    size_t wsize = vfs_files[widx].size;
    assert(wsize > 200u);

    /* Case A: Budget fits 1x wallpaper + small headroom, NOT 2x atomic .tmp! */
    flash_budget_bytes = wsize + 256u;
    replace_fail_count = 0;
    assert(wallpaper_import("/sdcard/pic/c.png") == RT_EOK);
    pump_wallpaper_service();
    assert(replace_fail_count >= 1u); /* Proves fallback path actually triggered */
    assert(obs_success && !obs_is_cover);
    uint8_t c_px = sample_view_first_pixel();
    assert(c_px != 0x00u && c_px != 0xFFu); /* c.png mid-gray succeeded! */

    /* Case B: Inactive gallery.elz4 consumes space so even removing old wallpaper.bin
     * isn't enough until inactive gallery.elz4 is pruned. */
    flash_budget_bytes = 0;
    assert(wallpaper_publish_app_cover("gallery", "/sdcard/pic/a.png") == RT_EOK);
    pump_wallpaper_service();
    int gidx = vfs_find("/flash/system/covers/gallery.elz4");
    assert(gidx >= 0);
    flash_budget_bytes = wsize + 256u; /* Less than gallery.elz4 + new wallpaper.bin */
    replace_fail_count = 0;
    assert(wallpaper_import("/sdcard/pic/b.jpg") == RT_EOK);
    pump_wallpaper_service();
    assert(replace_fail_count >= 2u); /* Failed atomic + failed after unlinking old wallpaper */
    assert(obs_success && !obs_is_cover);
    assert(vfs_find("/flash/system/covers/gallery.elz4") < 0); /* Pruned! */
    assert(sample_view_first_pixel() == 0xFFu);

    /* Case C: Tight space replacing existing gallery cover. */
    flash_budget_bytes = 0;
    (void)host_vfs_unlink("/flash/system/wallpaper.bin");
    assert(wallpaper_publish_app_cover("gallery", "/sdcard/pic/a.png") == RT_EOK);
    pump_wallpaper_service();
    gidx = vfs_find("/flash/system/covers/gallery.elz4");
    assert(gidx >= 0);
    flash_budget_bytes = vfs_files[gidx].size + 256u;
    replace_fail_count = 0;
    assert(wallpaper_publish_app_cover("gallery", "/sdcard/pic/c.png") == RT_EOK);
    pump_wallpaper_service();
    assert(replace_fail_count >= 1u);
    assert(obs_success && obs_is_cover);
    assert(sample_view_first_pixel() == c_px);

    flash_budget_bytes = 0;
}

static void test_failed_import_notifies_and_preserves(void)
{
    current_owner = APP_GALLERY_OWNER;
    assert(wallpaper_import("/sdcard/pic/b.jpg") == RT_EOK);
    pump_wallpaper_service();
    assert(sample_view_first_pixel() == 0xFFu);

    unsigned before = obs_calls;
    assert(wallpaper_import("/sdcard/pic/bad.png") == RT_EOK);
    pump_wallpaper_service();
    assert(obs_calls == before + 1u);
    assert(!obs_is_cover && !obs_success && obs_error != RT_EOK);
    /* Previous wallpaper must still be intact! */
    assert(sample_view_first_pixel() == 0xFFu);
    assert(count_non_system_live_allocs() == 0);
}

static bool host_allow_cover(const char *app_id)
{
    return app_id && (!strcmp(app_id, "calendr") || !strcmp(app_id, "music"));
}

static void test_cover_validator_blocks_books_and_purges_stale(void)
{
    /* Seed a stale "books" cover before validator is active (simulates legacy flash). */
    uint8_t pixels[DISP_W * DISP_H];
    memset(pixels, 0x22u, sizeof(pixels));
    wallpaper_set_cover_validator(NULL);
    current_owner = APP_GALLERY_OWNER;
    assert(wallpaper_publish_app_cover_l8("books", pixels, DISP_W, DISP_H) == RT_EOK);
    char src[32];
    wallpaper_get_cover_source(src, sizeof(src));
    assert(!strcmp(src, "books"));
    assert(vfs_find("/flash/system/covers/books.elz4") >= 0);

    /* Enabling the validator immediately purges disallowed "books" from RAM and disk. */
    wallpaper_set_cover_validator(host_allow_cover);
    wallpaper_get_cover_source(src, sizeof(src));
    assert(src[0] == '\0');
    assert(vfs_find("/flash/system/covers/books.elz4") < 0);

    /* Disallowed apps cannot publish or activate covers. */
    assert(wallpaper_publish_app_cover("books", "/sdcard/pic/a.png") == -RT_EINVAL);
    assert(wallpaper_publish_app_cover_l8("books", pixels, DISP_W, DISP_H) == -RT_EINVAL);
    assert(wallpaper_set_cover_source("books") == -RT_EINVAL);

    /* Allowed apps ("calendr") still work normally. */
    assert(wallpaper_publish_app_cover_l8("calendr", pixels, DISP_W, DISP_H) == RT_EOK);
    wallpaper_get_cover_source(src, sizeof(src));
    assert(!strcmp(src, "calendr"));
    wallpaper_set_cover_validator(NULL);
}

static void test_oom_returns_null_no_bookshelf_fallback(void)
{
    /* Switch back to default built-in wallpaper. */
    assert(wallpaper_use_default() == RT_EOK);
    pump_wallpaper_service();

    /* Simulate contiguous PSRAM allocation failure for the full-screen L8 bitmap:
     * wallpaper_view_create MUST return NULL so epd_power triggers memory reclaim
     * instead of displaying a fake bookshelf icon. */
    lv_obj_t root = {0};
    fail_alloc_above = 100000u;
    lv_obj_t *view = wallpaper_view_create(&root);
    fail_alloc_above = 0;
    assert(view == NULL);
    assert(count_non_system_live_allocs() == 0);
}

int main(void)
{
    vfs_reset();
    test_early_cover_l8_before_init();
    test_gallery_cross_account_cover_and_wallpaper();
    test_use_default_and_clear_cover();
    test_tight_flash_space_fallback();
    test_failed_import_notifies_and_preserves();
    test_cover_validator_blocks_books_and_purges_stale();
    test_oom_returns_null_no_bookshelf_fallback();
    /* Release cached wallpaper allocations so LeakSanitizer sees zero live heap. */
    assert(wallpaper_use_default() == RT_EOK);
    pump_wallpaper_service();
    assert(count_all_live_allocs() == 0);
    vfs_reset();
    printf("wallpaper host tests passed!\n");
    return 0;
}
