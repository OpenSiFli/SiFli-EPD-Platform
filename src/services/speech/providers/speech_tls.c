/* SPDX-License-Identifier: Apache-2.0 */
#include "speech_wire.h"
#include "mem_section.h"
#include "speech_roots.h"
#include "network.h"
#include "epd_tls_config.h"
#ifdef RT_USING_THREAD_MEM_CONTEXT
#include "epd_memory_manager.h"
#endif
#include <tls_client.h>
#include <lwip/sockets.h>
#include <lwip/dns.h>
#include <lwip/tcpip.h>
#include <errno.h>
#include <string.h>

#define DBG_TAG "speech.tls"
#define DBG_LVL DBG_INFO
#include <rtdbg.h>

#define DNS_SLOT_COUNT 4u
#define TLS_SESSION_SLOTS 4u
#define TLS_SESSION_TTL_MS (10u * 60u * 1000u)

struct sp_transport {
    MbedTLSSession tls;
    network_snapshot_t route;
    speech_failure_t *failure;
};
/* Requests outlive a cancelled caller until lwIP's callback retires them.
 * A fixed pool bounds this detached state even during repeated DNS failures. */
typedef struct {
    bool occupied, abandoned, done;
    int result;
    ip_addr_t address;
    char host[256];
} sp_dns;
typedef struct {
    bool used;
    char host[64];
    uint32_t route_gen;
    uint32_t saved_ms;
    mbedtls_ssl_session session;
} sp_tls_session_slot;

L2_RET_BSS_SECT_BEGIN(speech_dns)
static sp_dns dns_slots[DNS_SLOT_COUNT] L2_RET_BSS_SECT(speech_dns);
static sp_tls_session_slot tls_sessions[TLS_SESSION_SLOTS] L2_RET_BSS_SECT(speech_dns);
L2_RET_BSS_SECT_END

static struct rt_event dns_event;
static bool dns_event_ready;
static struct rt_mutex tls_cache_mutex;
static bool tls_cache_ready;

/* The retained section is not in the startup zero table. No DNS request
 * or TLS session survives a reboot, while sleep/resume preserves them. */
static int speech_dns_slots_init(void)
{
    memset(dns_slots, 0, sizeof(dns_slots));
    memset(tls_sessions, 0, sizeof(tls_sessions));
    for (unsigned i = 0; i < TLS_SESSION_SLOTS; ++i)
        mbedtls_ssl_session_init(&tls_sessions[i].session);
    dns_event_ready = (rt_event_init(&dns_event, "sp_dns", RT_IPC_FLAG_FIFO) == RT_EOK);
    tls_cache_ready = (rt_mutex_init(&tls_cache_mutex, "sp_tls", RT_IPC_FLAG_PRIO) == RT_EOK);
    return RT_EOK;
}
INIT_COMPONENT_EXPORT(speech_dns_slots_init);

static void tls_cache_clear_slot(sp_tls_session_slot *slot)
{
    if (!slot->used) return;
#ifdef RT_USING_THREAD_MEM_CONTEXT
    epd_memory_owner_t prev = epd_memory_owner_enter_trusted(EPD_MEMORY_OWNER_SYSTEM);
    mbedtls_ssl_session_free(&slot->session);
    if (prev != EPD_MEMORY_OWNER_INVALID) epd_memory_owner_leave_trusted(prev);
#else
    mbedtls_ssl_session_free(&slot->session);
#endif
    mbedtls_ssl_session_init(&slot->session);
    slot->used = false;
    slot->host[0] = '\0';
    slot->route_gen = 0;
    slot->saved_ms = 0;
}

static bool tls_cache_try_load(mbedtls_ssl_context *ssl, const char *host,
                               uint32_t route_gen, unsigned char master_out[48])
{
    bool loaded = false;
    if (!tls_cache_ready || !host || strlen(host) >= sizeof(tls_sessions[0].host))
        return false;
    uint32_t now = speech_now_ms();
    if (rt_mutex_take(&tls_cache_mutex, RT_WAITING_FOREVER) != RT_EOK)
        return false;
    for (unsigned i = 0; i < TLS_SESSION_SLOTS; ++i) {
        sp_tls_session_slot *slot = &tls_sessions[i];
        if (!slot->used) continue;
        if (slot->route_gen != route_gen ||
            (uint32_t)(now - slot->saved_ms) >= TLS_SESSION_TTL_MS) {
            tls_cache_clear_slot(slot);
            continue;
        }
        if (strcmp(slot->host, host) == 0) {
            if (mbedtls_ssl_set_session(ssl, &slot->session) == 0) {
                memcpy(master_out, slot->session.master, 48);
                loaded = true;
            } else if (ssl->session_negotiate != NULL) {
                /* mbedtls_ssl_session_copy leaves partial fields on OOM. */
                mbedtls_ssl_session_free(ssl->session_negotiate);
                mbedtls_ssl_session_init(ssl->session_negotiate);
            }
            break;
        }
    }
    rt_mutex_release(&tls_cache_mutex);
    return loaded;
}

static void tls_cache_save(const mbedtls_ssl_context *ssl, const char *host, uint32_t route_gen)
{
    const mbedtls_ssl_session *cur = mbedtls_ssl_get_session_pointer(ssl);
    bool resumable = false;
    if (!tls_cache_ready || !cur || !host || strlen(host) >= sizeof(tls_sessions[0].host))
        return;
    if (cur->id_len >= 16 && cur->id_len <= 32) resumable = true;
#if defined(MBEDTLS_SSL_SESSION_TICKETS) && defined(MBEDTLS_SSL_CLI_C)
    if (cur->ticket != NULL && cur->ticket_len > 0) resumable = true;
#endif
    if (!resumable) return;
    uint32_t now = speech_now_ms();
    if (rt_mutex_take(&tls_cache_mutex, RT_WAITING_FOREVER) != RT_EOK)
        return;
    sp_tls_session_slot *target = NULL;
    sp_tls_session_slot *free_slot = NULL;
    sp_tls_session_slot *oldest = &tls_sessions[0];
    uint32_t oldest_age = 0;
    for (unsigned i = 0; i < TLS_SESSION_SLOTS; ++i) {
        sp_tls_session_slot *slot = &tls_sessions[i];
        if (slot->used && (slot->route_gen != route_gen ||
            (uint32_t)(now - slot->saved_ms) >= TLS_SESSION_TTL_MS)) {
            tls_cache_clear_slot(slot);
        }
        if (!slot->used) {
            if (!free_slot) free_slot = slot;
            continue;
        }
        if (strcmp(slot->host, host) == 0) {
            target = slot;
            break;
        }
        uint32_t age = (uint32_t)(now - slot->saved_ms);
        if (age >= oldest_age) {
            oldest_age = age;
            oldest = slot;
        }
    }
    if (!target) target = free_slot ? free_slot : oldest;
    tls_cache_clear_slot(target);
#ifdef RT_USING_THREAD_MEM_CONTEXT
    epd_memory_owner_t prev = epd_memory_owner_enter_trusted(EPD_MEMORY_OWNER_SYSTEM);
    if (prev != EPD_MEMORY_OWNER_INVALID) {
        if (mbedtls_ssl_get_session(ssl, &target->session) == 0) {
            target->used = true;
            strcpy(target->host, host);
            target->route_gen = route_gen;
            target->saved_ms = now;
        } else {
            mbedtls_ssl_session_free(&target->session);
            mbedtls_ssl_session_init(&target->session);
        }
        epd_memory_owner_leave_trusted(prev);
    }
#else
    if (mbedtls_ssl_get_session(ssl, &target->session) == 0) {
        target->used = true;
        strcpy(target->host, host);
        target->route_gen = route_gen;
        target->saved_ms = now;
    } else {
        mbedtls_ssl_session_free(&target->session);
        mbedtls_ssl_session_init(&target->session);
    }
#endif
    rt_mutex_release(&tls_cache_mutex);
}

static void tls_cache_invalidate(const char *host)
{
    if (!tls_cache_ready || !host || strlen(host) >= sizeof(tls_sessions[0].host))
        return;
    if (rt_mutex_take(&tls_cache_mutex, RT_WAITING_FOREVER) != RT_EOK)
        return;
    for (unsigned i = 0; i < TLS_SESSION_SLOTS; ++i) {
        sp_tls_session_slot *slot = &tls_sessions[i];
        if (slot->used && strcmp(slot->host, host) == 0) {
            tls_cache_clear_slot(slot);
            break;
        }
    }
    rt_mutex_release(&tls_cache_mutex);
}

static void dns_complete(const char *name, const ip_addr_t *address, void *user)
{
    sp_dns *d = user;
    rt_uint32_t bit = 1u << (unsigned)(d - dns_slots);
    bool wake = false;
    rt_base_t level = rt_hw_interrupt_disable();
    (void)name;
    if (d->abandoned) memset(d, 0, sizeof(*d));
    else {
        if (address) d->address = *address;
        d->result = address ? ERR_OK : ERR_VAL;
        d->done = true;
        wake = true;
    }
    rt_hw_interrupt_enable(level);
    if (wake && dns_event_ready) (void)rt_event_send(&dns_event, bit);
}
static void dns_begin(void *user)
{
    sp_dns *d = user;
    ip_addr_t address;
    rt_base_t level = rt_hw_interrupt_disable();
    bool abandoned = d->abandoned;
    if (abandoned) memset(d, 0, sizeof(*d));
    rt_hw_interrupt_enable(level);
    if (abandoned) return;
    err_t r = dns_gethostbyname_addrtype(d->host, &address, dns_complete, d, LWIP_DNS_ADDRTYPE_IPV4);
    if (r != ERR_INPROGRESS) dns_complete(d->host, r == ERR_OK ? &address : NULL, d);
}
static bool resolve(sp_transport *t, const char *host, ip_addr_t *address, sp_guard *g)
{
    sp_dns *d = NULL;
    unsigned idx = 0;
    rt_base_t level = rt_hw_interrupt_disable();
    for (unsigned i = 0; i < DNS_SLOT_COUNT; ++i) {
        if (!dns_slots[i].occupied) {
            d = &dns_slots[i]; idx = i; memset(d, 0, sizeof(*d));
            d->occupied = true; memcpy(d->host, host, strlen(host) + 1); break;
        }
    }
    rt_hw_interrupt_enable(level);
    if (!d) { sp_fail(g->failure, EPD_SPEECH_BUSY, "dns-capacity", 0); return false; }
    rt_uint32_t bit = 1u << idx;
    if (dns_event_ready) {
        rt_uint32_t recvd = 0;
        (void)rt_event_recv(&dns_event, bit, RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR, 0, &recvd);
    }
    err_t r = tcpip_callback_with_block(dns_begin, d, 0);
    if (r != ERR_OK) {
        level = rt_hw_interrupt_disable(); memset(d, 0, sizeof(*d)); rt_hw_interrupt_enable(level);
        sp_fail(g->failure, EPD_SPEECH_CONNECT, "dns-dispatch", r); return false;
    }
    while (sp_check(g) && sp_transport_route(t, g)) {
        level = rt_hw_interrupt_disable();
        bool done = d->done;
        if (done) { *address = d->address; r = (err_t)d->result; memset(d, 0, sizeof(*d)); }
        rt_hw_interrupt_enable(level);
        if (done) {
            if (r != ERR_OK) sp_fail(g->failure, EPD_SPEECH_CONNECT, "dns-result", r);
            return r == ERR_OK;
        }
        int32_t rem = (int32_t)(g->deadline - speech_now_ms());
        if (rem <= 0) continue;
        uint32_t wait_ms = (uint32_t)rem < 20u ? (uint32_t)rem : 20u;
        if (dns_event_ready) {
            rt_uint32_t recvd = 0;
            rt_tick_t ticks = rt_tick_from_millisecond((rt_int32_t)wait_ms);
            if (!ticks) ticks = 1;
            (void)rt_event_recv(&dns_event, bit, RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                                (rt_int32_t)ticks, &recvd);
        } else {
            sp_delay(wait_ms < 10u ? wait_ms : 10u);
        }
    }
    level = rt_hw_interrupt_disable();
    if (d->done) memset(d, 0, sizeof(*d));
    else d->abandoned = true;
    rt_hw_interrupt_enable(level);
    return false;
}
void sp_delay(uint32_t ms) { rt_thread_mdelay((rt_int32_t)ms); }
uint64_t sp_utc(void) { time_t now = epd_tls_time(NULL); return now > 0 ? (uint64_t)now : 0; }
static int socket_result(int r, int retry, int failure)
{
    if (r >= 0) return r;
    if (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR) return retry;
    return failure;
}
static int socket_send(void *context, const unsigned char *data, size_t n)
{
    int fd = ((mbedtls_net_context *)context)->fd;
    if (fd < 0) return MBEDTLS_ERR_NET_INVALID_CONTEXT;
    return socket_result((int)send(fd, data, n, 0), MBEDTLS_ERR_SSL_WANT_WRITE, MBEDTLS_ERR_NET_SEND_FAILED);
}
static int socket_recv(void *context, unsigned char *data, size_t n)
{
    int fd = ((mbedtls_net_context *)context)->fd;
    if (fd < 0) return MBEDTLS_ERR_NET_INVALID_CONTEXT;
    return socket_result((int)recv(fd, data, n, 0), MBEDTLS_ERR_SSL_WANT_READ, MBEDTLS_ERR_NET_RECV_FAILED);
}
bool sp_transport_new(sp_transport **out, sp_guard *g)
{
    *out = NULL;
    if (!sp_check(g)) return false;
    sp_transport *t = speech_alloc(sizeof(*t));
    if (!t) { sp_fail(g->failure, EPD_SPEECH_NO_MEMORY, "tls-alloc", 0); return false; }
    memset(t, 0, sizeof(*t)); t->failure = g->failure;
    network_snapshot(&t->route);
    int r = mbedtls_client_init(&t->tls, "epd-speech", 10);
    *out = t;
    if (r) { sp_fail(g->failure, EPD_SPEECH_TLS, "tls-seed", r); return false; }
    return sp_transport_route(t, g);
}
bool sp_transport_route(sp_transport *t, sp_guard *g)
{
    network_snapshot_t now;
    network_snapshot(&now);
    if (!now.ready || now.generation != t->route.generation || now.address != t->route.address ||
        now.source != t->route.source) {
        sp_fail(g->failure, EPD_SPEECH_NO_NETWORK, "network-route", 0); return false;
    }
    return true;
}
bool sp_transport_random(sp_transport *t, void *data, size_t n)
{
    int r = mbedtls_ctr_drbg_random(&t->tls.ctr_drbg, data, n);
    if (r) sp_fail(t->failure, EPD_SPEECH_TLS, "tls-random", r);
    return !r;
}
bool sp_transport_wait(sp_transport *t, bool want_write, uint32_t timeout_ms, sp_guard *g)
{
    if (!t || !g || !sp_check(g) || !sp_transport_route(t, g)) return false;
    if (!want_write && mbedtls_ssl_get_bytes_avail(&t->tls.ssl) > 0) return true;
    int fd = t->tls.server_fd.fd;
    if (fd < 0) { sp_fail(g->failure, EPD_SPEECH_CONNECT, "tls-wait-fd", 0); return false; }
    int32_t rem = (int32_t)(g->deadline - speech_now_ms());
    if (rem <= 0) return sp_check(g);
    uint32_t wait_ms = timeout_ms > 20u ? 20u : timeout_ms;
    if ((uint32_t)rem < wait_ms) wait_ms = (uint32_t)rem;
    fd_set fds;
    struct timeval tv = {0, (long)(wait_ms * 1000u)};
    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    int selected = select(fd + 1, want_write ? NULL : &fds, want_write ? &fds : NULL, NULL, &tv);
    if (selected < 0 && errno != EINTR) {
        sp_fail(g->failure, EPD_SPEECH_CONNECT, "tls-select", errno);
        return false;
    }
    return sp_check(g) && sp_transport_route(t, g);
}
bool sp_transport_connect(sp_transport *t, const char *host, sp_guard *g)
{
    static const mbedtls_ecp_group_id fast_curves[] = {
        MBEDTLS_ECP_DP_CURVE25519,
        MBEDTLS_ECP_DP_SECP256R1,
#ifdef MBEDTLS_ECP_DP_SECP384R1_ENABLED
        MBEDTLS_ECP_DP_SECP384R1,
#endif
        MBEDTLS_ECP_DP_NONE
    };
    ip_addr_t ip;
    struct sockaddr_in remote = {0}, local = {0};
    int nonblock = 1, nodelay = 1, r, socket_error = 0;
    socklen_t error_size = sizeof(socket_error);
    if (!sp_utc()) { sp_fail(g->failure, EPD_SPEECH_TLS, "clock-invalid", 0); return false; }
    if (!host || strlen(host) >= 256) { sp_fail(g->failure, EPD_SPEECH_INVALID, "tls-host", 0); return false; }
    uint32_t t0 = speech_now_ms();
    r = mbedtls_x509_crt_parse_der_nocopy(&t->tls.cacert,
                                          sp_speech_root_globalsign_r3,
                                          sizeof(sp_speech_root_globalsign_r3));
    if (r) { sp_fail(g->failure, EPD_SPEECH_TLS, "tls-root-r3", r); return false; }
    r = mbedtls_x509_crt_parse_der_nocopy(&t->tls.cacert,
                                          sp_speech_root_digicert_g2,
                                          sizeof(sp_speech_root_digicert_g2));
    if (r) { sp_fail(g->failure, EPD_SPEECH_TLS, "tls-root-g2", r); return false; }
    r = mbedtls_ssl_config_defaults(&t->tls.conf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (r) { sp_fail(g->failure, EPD_SPEECH_TLS, "tls-config", r); return false; }
    mbedtls_ssl_conf_authmode(&t->tls.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&t->tls.conf, &t->tls.cacert, NULL);
    mbedtls_ssl_conf_rng(&t->tls.conf, mbedtls_ctr_drbg_random, &t->tls.ctr_drbg);
    mbedtls_ssl_conf_dbg(&t->tls.conf, NULL, NULL);
    mbedtls_ssl_conf_min_version(&t->tls.conf, MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3);
    mbedtls_ssl_conf_curves(&t->tls.conf, fast_curves);
    r = mbedtls_ssl_setup(&t->tls.ssl, &t->tls.conf);
    if (r) { sp_fail(g->failure, EPD_SPEECH_TLS, "tls-setup", r); return false; }
    if (t->tls.conf.authmode != MBEDTLS_SSL_VERIFY_REQUIRED || !t->tls.cacert.raw.p) {
        sp_fail(g->failure, EPD_SPEECH_TLS, "tls-trust", 0); return false;
    }
    /* Explicitly set both SNI and the certificate-name verification target. */
    r = mbedtls_ssl_set_hostname(&t->tls.ssl, host);
    if (r) { sp_fail(g->failure, EPD_SPEECH_TLS, "tls-hostname", r); return false; }
    uint32_t t_ca = speech_now_ms();
    if (!resolve(t, host, &ip, g)) return false;
    uint32_t t_dns = speech_now_ms();
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) { sp_fail(g->failure, EPD_SPEECH_CONNECT, "socket", errno); return false; }
    t->tls.server_fd.fd = fd;
    if (ioctlsocket(fd, FIONBIO, &nonblock)) { sp_fail(g->failure, EPD_SPEECH_CONNECT, "socket-nonblock", errno); return false; }
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
#if LWIP_SO_SNDRCVTIMEO_NONSTANDARD
    int close_timeout = 50;
#else
    struct timeval close_timeout = {0, 50000};
#endif
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &close_timeout, sizeof(close_timeout))) {
        sp_fail(g->failure, EPD_SPEECH_CONNECT, "socket-close-timeout", errno); return false;
    }
    local.sin_family = AF_INET; local.sin_addr.s_addr = t->route.address;
    if (bind(fd, (struct sockaddr *)&local, sizeof(local))) {
        sp_fail(g->failure, EPD_SPEECH_CONNECT, "socket-bind", errno); return false;
    }
    remote.sin_family = AF_INET; remote.sin_port = htons(443);
    remote.sin_addr.s_addr = ip4_addr_get_u32(ip_2_ip4(&ip));
    r = connect(fd, (struct sockaddr *)&remote, sizeof(remote));
    if (r && errno != EINPROGRESS && errno != EWOULDBLOCK) {
        sp_fail(g->failure, EPD_SPEECH_CONNECT, "tcp-connect", errno); return false;
    }
    while (r) {
        fd_set writefds;
        struct timeval timeout = {0, 20000};
        if (!sp_check(g) || !sp_transport_route(t, g)) return false;
        FD_ZERO(&writefds); FD_SET(fd, &writefds);
        int selected = select(fd + 1, NULL, &writefds, NULL, &timeout);
        if (selected < 0 && errno == EINTR) continue;
        if (selected < 0) { sp_fail(g->failure, EPD_SPEECH_CONNECT, "tcp-select", errno); return false; }
        if (!selected) continue;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_size) || socket_error) {
            sp_fail(g->failure, EPD_SPEECH_CONNECT, "tcp-connect", socket_error ? socket_error : errno); return false;
        }
        break;
    }
    uint32_t t_tcp = speech_now_ms();
    mbedtls_ssl_set_bio(&t->tls.ssl, &t->tls.server_fd, socket_send, socket_recv, NULL);
    unsigned char cached_master[48] = {0};
    bool resume_tried = tls_cache_try_load(&t->tls.ssl, host, t->route.generation, cached_master);
    bool ok = false;
    while (sp_check(g) && sp_transport_route(t, g)) {
        r = mbedtls_ssl_handshake(&t->tls.ssl);
        g->failure->tls_verify_flags = mbedtls_ssl_get_verify_result(&t->tls.ssl);
        if (!r) {
            if (g->failure->tls_verify_flags) {
                if (resume_tried) tls_cache_invalidate(host);
                sp_fail(g->failure, EPD_SPEECH_TLS, "tls-verify", 0);
                break;
            }
            if (!sp_check(g)) break;
            const mbedtls_ssl_session *cur = mbedtls_ssl_get_session_pointer(&t->tls.ssl);
            bool resumed = resume_tried && cur != NULL &&
                           memcmp(cur->master, cached_master, sizeof(cached_master)) == 0;
            tls_cache_save(&t->tls.ssl, host, t->route.generation);
            uint32_t t_end = speech_now_ms();
            LOG_I("connect %s ca_ms=%u dns_ms=%u tcp_ms=%u tls_ms=%u total_ms=%u resumed=%u",
                  host,
                  (unsigned)(t_ca - t0),
                  (unsigned)(t_dns - t_ca),
                  (unsigned)(t_tcp - t_dns),
                  (unsigned)(t_end - t_tcp),
                  (unsigned)(t_end - t0),
                  resumed ? 1u : 0u);
            ok = true;
            break;
        }
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (resume_tried) tls_cache_invalidate(host);
            sp_fail(g->failure, EPD_SPEECH_TLS, g->failure->tls_verify_flags ? "tls-verify" : "tls-handshake", r);
            break;
        }
        if (!sp_transport_wait(t, r == MBEDTLS_ERR_SSL_WANT_WRITE, 20u, g)) {
            if (resume_tried && g->failure->error != EPD_SPEECH_CANCELLED)
                tls_cache_invalidate(host);
            break;
        }
    }
    if (resume_tried) sp_wipe(cached_master, sizeof(cached_master));
    return ok;
}
static int io_result(sp_transport *t, int r, const char *stage)
{
    if (r >= 0) return r;
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) return SP_IO_AGAIN;
    sp_fail(t->failure, EPD_SPEECH_CONNECT, stage, r); return SP_IO_ERROR;
}
int sp_transport_read(sp_transport *t, void *data, size_t n)
{ return io_result(t, mbedtls_ssl_read(&t->tls.ssl, data, n), "tls-read"); }
int sp_transport_write(sp_transport *t, const void *data, size_t n)
{ return io_result(t, mbedtls_ssl_write(&t->tls.ssl, data, n), "tls-write"); }
void sp_transport_free(sp_transport *t)
{
    if (!t) return;
    /* No SDK fallback, implicit reconnection or blocking close-notify loop. */
    mbedtls_net_free(&t->tls.server_fd);
    mbedtls_ssl_free(&t->tls.ssl);
    mbedtls_ssl_config_free(&t->tls.conf);
    mbedtls_x509_crt_free(&t->tls.cacert);
    mbedtls_ctr_drbg_free(&t->tls.ctr_drbg);
    mbedtls_entropy_free(&t->tls.entropy);
    speech_free(t->tls.host); speech_free(t->tls.buffer); speech_free(t->tls.port);
    sp_wipe(t, sizeof(*t)); speech_free(t);
}
