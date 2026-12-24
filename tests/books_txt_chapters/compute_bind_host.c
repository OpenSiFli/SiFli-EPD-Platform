/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef assert
#define assert(e) do { if (!(e)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #e); exit(1); } } while (0)

typedef uintptr_t rt_base_t;
typedef struct { bool cancelled; } epd_service_t;
typedef int epd_memory_region_t;
typedef int epd_app_memory_t;

#define EPD_RESOURCE_OK 0
#define EPD_MEMORY_REGION_HCPU_PSRAM 2
#define EPD_APP_PSRAM 0
#define RT_ASSERT(x) assert(x)
#define RT_ALIGN(n, a) (((n) + (a) - 1u) & ~((size_t)(a) - 1u))

static size_t live_allocs;
static rt_base_t rt_hw_interrupt_disable(void) { return 0; }
static void rt_hw_interrupt_enable(rt_base_t key) { (void)key; }
static bool epd_service_cancelled(epd_service_t *s) { return s && s->cancelled; }
static void epd_service_wake(epd_service_t *s) { (void)s; }
static void epd_service_ui_request(epd_service_t *s, uint32_t d) { (void)s; (void)d; }
static size_t epd_app_allocation_peak(size_t n) { return n; }
static int epd_resource_context_reserve(epd_memory_region_t r, size_t n) { (void)r; (void)n; return EPD_RESOURCE_OK; }
static void *epd_app_alloc(size_t n, epd_app_memory_t m) { (void)m; void *p = malloc(n); if (p) ++live_allocs; return p; }
static void epd_app_free(void *p) { if (p) { assert(live_allocs > 0); --live_allocs; free(p); } }
static void rt_kprintf(const char *fmt, ...) { (void)fmt; }

#include "epd_compute.h"
#include "epd_reader_layout.h"

int epd_compute_query(const char *n, uint32_t v, epd_compute_capability_t *c) { (void)n; (void)v; (void)c; return EPD_COMPUTE_OK; }
int epd_compute_wait_create(epd_compute_wait_t *w) { (void)w; return EPD_COMPUTE_OK; }
void epd_compute_wait_cancel(epd_compute_wait_t w) { (void)w; }
int epd_compute_wait_destroy(epd_compute_wait_t w) { (void)w; return EPD_COMPUTE_OK; }
int epd_compute_open_wait(const epd_compute_capability_t *c, const epd_compute_requirements_t *r,
                          const epd_compute_request_t *req, epd_compute_wait_t w, epd_compute_session_t *s)
{ (void)c; (void)r; (void)req; (void)w; (void)s; return EPD_COMPUTE_UNAVAILABLE; }
int epd_compute_set_purpose(epd_compute_session_t s, epd_compute_purpose_t p) { (void)s; (void)p; return EPD_COMPUTE_OK; }
int epd_compute_step(epd_compute_session_t s, const epd_compute_request_t *r) { (void)s; (void)r; return EPD_COMPUTE_UNAVAILABLE; }
void epd_compute_cancel(epd_compute_session_t s) { (void)s; }
int epd_compute_close(epd_compute_session_t s) { (void)s; return EPD_COMPUTE_OK; }
bool epd_compute_buffer_alloc(epd_compute_buffer_t *b, size_t n) { (void)b; (void)n; return false; }
void epd_compute_buffer_free(epd_compute_buffer_t *b) { (void)b; }
epd_compute_region_t epd_compute_buffer_region(const epd_compute_buffer_t *b, uint32_t len, uint32_t acc)
{ (void)b; epd_compute_region_t r = {0}; r.capacity = len; r.access = acc; return r; }
int epd_reader_layout(epd_reader_batch_t *b) { (void)b; return 0; }
bool epd_reader_batch_copy(epd_reader_batch_t *dst, const epd_reader_batch_t *src) { (void)dst; (void)src; return true; }

#define READER_COMPUTE_LOCAL 1
#define READER_SLOTS 2u
#define READER_SEED_PAGE 1u
#define READER_SEED_RECORD 2u
#define READER_TX_MAX 64u
#define READER_RX_MAX 64u
typedef struct { uint32_t size; } reader_wire_reply_t;
static size_t reader_wire_encode(void *a, size_t b, const epd_reader_batch_t *c, unsigned d, uint32_t e, uint32_t f, uint32_t g)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; return 0; }
static size_t reader_wire_reply_bound(const epd_reader_batch_t *b) { (void)b; return 0; }
static bool reader_wire_apply(epd_reader_batch_t *a, const void *b, const void *c, size_t d) { (void)a; (void)b; (void)c; (void)d; return false; }
static bool reader_page_equal(const epd_reader_page_t *a, const epd_reader_page_t *b) { (void)a; (void)b; return false; }
static bool reader_record_equal(const epd_reader_batch_t *a, const epd_reader_batch_t *b) { (void)a; (void)b; return false; }

#include "../../modules/common/reader/compute/reader_client.c"

int main(void)
{
    epd_service_t active_svc = {.cancelled = false};
    epd_service_t cancelled_svc = {.cancelled = true};
    int status = -99;

    /* 1. Normal lifecycle: create -> stop -> release -> shutdown leaves stopping=true. */
    reader_compute_job_t *j1 = reader_compute_create(&status);
    assert(j1 != NULL && status == EPD_COMPUTE_OK);
    reader_compute_stop();
    assert(reader_compute_create(&status) == NULL && status == EPD_COMPUTE_CANCELLED);
    reader_compute_release(j1);
    assert(reader_compute_shutdown() == EPD_COMPUTE_OK);
    assert(reader_compute_state(NULL) == READER_COMPUTE_STOPPED);

    /* 2. Binding a cancelled service MUST NOT clear stopping. */
    reader_compute_bind(&cancelled_svc);
    assert(reader_compute_create(&status) == NULL && status == EPD_COMPUTE_CANCELLED);

    /* 3. Regression for error=18 on foreground resume: binding the restarted service
     *    MUST clear stale stopping immediately BEFORE reader_compute_worker_step runs. */
    reader_compute_bind(&active_svc);
    assert(reader_compute_state(NULL) == READER_COMPUTE_IDLE);
    reader_compute_job_t *j2 = reader_compute_create(&status);
    assert(j2 != NULL && status == EPD_COMPUTE_OK);
    reader_compute_submit_target(j2, true);
    int run_rc = -99;
    assert(reader_compute_poll(j2, &run_rc) && run_rc == EPD_COMPUTE_OK);
    reader_compute_release(j2);
    assert(reader_compute_shutdown() == EPD_COMPUTE_OK);
    assert(live_allocs == 0);

    puts("PASS reader_compute_bind clears stale stopping on service resume (error=18 regression)");
    return 0;
}
