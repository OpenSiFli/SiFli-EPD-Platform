/* SPDX-License-Identifier: Apache-2.0 */
#include "epd_http_internal.h"
#include <miniz.h>
#include <string.h>

static bool gzip_decode(http_reader_t *reader, char **body, size_t *size)
{
    const unsigned char *src = (const unsigned char *)*body;
    size_t offset = 10, end, expected, output_used = 0;
    uint32_t expected_crc = 0, expected_size = 0;
    char *output = NULL;
    tinfl_decompressor *decoder = NULL;
    bool ok = false;
    reader->response->stage = "gzip-header";
    if (*size < 18 || src[0] != 0x1f || src[1] != 0x8b || src[2] != 8 || (src[3] & 0xe0))
        return fail(reader, "gzip-header", -RT_EINVAL);
    end = *size - 8;
    if (src[3] & 4)
    {
        if (end < 12) return fail(reader, "gzip-header", -RT_EINVAL);
        offset = 12 + src[10] + ((size_t)src[11] << 8);
    }
    for (unsigned flag = 8; flag <= 16; flag *= 2)
    {
        if (!(src[3] & flag)) continue;
        while (offset < end && src[offset])
        {
            if (expired(reader)) return false;
            ++offset;
        }
        if (offset >= end) return fail(reader, "gzip-header", -RT_EINVAL);
        ++offset;
    }
    if (offset >= end || ((src[3] & 2) && end - offset < 2))
        return fail(reader, "gzip-header", -RT_EINVAL);
    if (src[3] & 2)
    {
        uint32_t crc = 0;
        for (size_t i = 0; i < offset;)
        {
            size_t count = offset - i > IO_SLICE ? IO_SLICE : offset - i;
            if (expired(reader)) return false;
            crc = (uint32_t)mz_crc32(crc, src + i, count);
            i += count;
        }
        if ((crc & 0xffffu) != (src[offset] | ((uint32_t)src[offset + 1] << 8)))
            return fail(reader, "gzip-header-crc", -RT_EINVAL);
        offset += 2;
    }
    for (unsigned i = 0; i < 4; ++i)
    {
        expected_crc |= (uint32_t)src[end + i] << (8 * i);
        expected_size |= (uint32_t)src[end + 4 + i] << (8 * i);
    }
    expected = (size_t)expected_size;
    if (expected > reader->limit) return fail(reader, "body-limit", -RT_EFULL);
    if (expired(reader)) return false;
    if (expected > SIZE_MAX - sizeof(*decoder) - 257u ||
        !epd_activity_work_reserve(reader->memory_work, EPD_APP_PSRAM,
                                   expected + 1 + sizeof(*decoder) + 256u))
        return fail(reader, "gzip-memory-admission", -RT_ENOMEM);
    output = epd_app_alloc(expected + 1, EPD_APP_PSRAM);
    if (!output) return fail(reader, "gzip-output-alloc", -RT_ENOMEM);
    decoder = epd_app_alloc(sizeof(*decoder), EPD_APP_PSRAM);
    if (!decoder) { fail(reader, "gzip-decoder-alloc", -RT_ENOMEM); goto finish; }
    tinfl_init(decoder);
    reader->response->stage = "gzip-inflate";
    uint32_t crc = 0;
    for (;;)
    {
        size_t input_size = end - offset;
        size_t output_size = expected + 1 - output_used;
        if (expired(reader)) goto finish;
        if (input_size > IO_SLICE) input_size = IO_SLICE;
        if (output_size > IO_SLICE) output_size = IO_SLICE;
        unsigned flags = TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF;
        if (input_size < end - offset) flags |= TINFL_FLAG_HAS_MORE_INPUT;
        tinfl_status result = tinfl_decompress(decoder, src + offset, &input_size,
            (unsigned char *)output, (unsigned char *)output + output_used, &output_size,
            flags);
        crc = (uint32_t)mz_crc32(crc, (unsigned char *)output + output_used, output_size);
        output_used += output_size;
        offset += input_size;
        if (output_used > expected) { fail(reader, "gzip-length", -RT_EINVAL); goto finish; }
        if (result == TINFL_STATUS_DONE) break;
        if ((result != TINFL_STATUS_HAS_MORE_OUTPUT && result != TINFL_STATUS_NEEDS_MORE_INPUT) ||
            (!input_size && !output_size))
        { fail(reader, "gzip-inflate", (int)result); goto finish; }
    }
    if (output_used != expected || offset != end) { fail(reader, "gzip-length", -RT_EINVAL); goto finish; }
    if (crc != expected_crc) { fail(reader, "gzip-crc", -RT_EINVAL); goto finish; }
    if (expired(reader)) goto finish;
    output[output_used] = '\0';
    epd_app_free(*body);
    *body = output;
    *size = output_used;
    output = NULL;
    ok = true;
finish:
    epd_app_free(decoder);
    epd_app_free(output);
    return ok;
}

void epd_http_response_clear(epd_http_response_t *response)
{
    if (!response) return;
    epd_app_free(response->body);
    memset(response, 0, sizeof(*response));
}

bool epd_http_perform(const epd_http_request_t *request, epd_http_response_t *response)
{
    return epd_http_session_perform(NULL, request, response);
}

#define SESSION_IDLE_MS 15000u

struct epd_http_session
{
    MbedTLSSession *tls;
    epd_activity_work_t *memory_work;
    char host[128];
    unsigned network_generation;
    network_source_t route_source;
    uint32_t route_address;
    rt_tick_t last_used;
};

static void session_close_tls(epd_http_session_t *session)
{
    if (!session || !session->tls) return;
    if (session->memory_work)
    {
        epd_activity_guard_t guard;
        if (epd_activity_work_enter(session->memory_work, &guard))
        {
            mbedtls_client_close(session->tls);
            epd_activity_work_leave(&guard);
        }
        else
        {
            mbedtls_client_close(session->tls);
        }
    }
    else
    {
        mbedtls_client_close(session->tls);
    }
    session->tls = NULL;
    session->host[0] = '\0';
}

epd_http_session_t *epd_http_session_create(void)
{
    epd_http_session_t *session = epd_app_alloc(sizeof(*session), EPD_APP_PSRAM);
    if (session) memset(session, 0, sizeof(*session));
    return session;
}

void epd_http_session_destroy(epd_http_session_t *session)
{
    if (!session) return;
    session_close_tls(session);
    if (session->memory_work)
    {
        epd_activity_work_close(session->memory_work);
        session->memory_work = NULL;
    }
    epd_app_free(session);
}

bool epd_http_session_perform(epd_http_session_t *session,
                              const epd_http_request_t *request,
                              epd_http_response_t *response)
{
    http_reader_t reader = {0};
    char *body = NULL;
    size_t used = 0;
    bool gzip = false, complete = false;
    bool own_work = false;
    epd_activity_work_t *work = NULL;
#if defined(RT_USING_MEMHEAP_OWNER) && defined(RT_USING_THREAD_MEM_CONTEXT)
    epd_memory_owner_t caller_owner = rt_thread_mem_context_get(RT_NULL);
#endif
    if (!response) return false;
    memset(response, 0, sizeof(*response));
    reader.response = response;
    reader.request = request;
#if defined(RT_USING_MEMHEAP_OWNER) && defined(RT_USING_THREAD_MEM_CONTEXT)
    reader.callback_owner = caller_owner;
#endif
    if (!request) return fail(&reader, "request-invalid", -RT_EINVAL);
    if (request->cancelled && request->cancelled(request->user))
        return fail(&reader, "cancelled", -RT_EINTR);

    if (session)
    {
        if (!session->memory_work)
            session->memory_work = epd_activity_work_open(256u * 1024u, 4096u);
        work = session->memory_work;
    }
    else
    {
        work = epd_activity_work_open(256u * 1024u, 4096u);
        own_work = true;
    }
    if (!work) return fail(&reader, "memory-admission", -RT_ENOMEM);

    epd_activity_guard_t memory_guard;
    if (!epd_activity_work_enter(work, &memory_guard))
    {
        if (own_work) epd_activity_work_close(work);
        return fail(&reader, "memory-stopped", -RT_ENOMEM);
    }

    for (unsigned attempt = 0; attempt < 2; ++attempt)
    {
        memset(&reader, 0, sizeof(reader));
        memset(response, 0, sizeof(*response));
        body = NULL;
        used = 0;
        gzip = false;
        reader.response = response;
        reader.request = request;
        reader.memory_work = work;
#if defined(RT_USING_MEMHEAP_OWNER) && defined(RT_USING_THREAD_MEM_CONTEXT)
        reader.callback_owner = caller_owner;
#endif
        bool attempted_reuse = false;
        if (session && request->host)
        {
            reader.keep_alive = true;
            if (session->tls && attempt == 0)
            {
                network_snapshot_t net;
                network_snapshot(&net);
                rt_tick_t idle = rt_tick_get() - session->last_used;
                bool same_host = !strcmp(session->host, request->host);
                bool same_route = net.ready &&
                                  net.generation == session->network_generation &&
                                  net.source == session->route_source &&
                                  net.address == session->route_address;
                if (same_host && same_route &&
                    idle < rt_tick_from_millisecond(SESSION_IDLE_MS))
                {
                    reader.tls = session->tls;
                    session->tls = NULL;
                    reader.reused_tls = true;
                    attempted_reuse = true;
                }
                else
                {
                    mbedtls_client_close(session->tls);
                    session->tls = NULL;
                    session->host[0] = '\0';
                }
            }
        }

        complete = epd_http_core_perform(&reader, &body, &used, &gzip);
        if (complete)
        {
            if (session && reader.tls && request->host && strlen(request->host) < sizeof(session->host))
            {
                session->tls = reader.tls;
                reader.tls = NULL;
                strcpy(session->host, request->host);
                session->network_generation = reader.route.generation;
                session->route_source = reader.route.source;
                session->route_address = reader.route.address;
                session->last_used = rt_tick_get();
            }
            else if (reader.tls)
            {
                mbedtls_client_close(reader.tls);
                reader.tls = NULL;
            }
            break;
        }

        epd_app_free(body);
        body = NULL;
        used = 0;
        if (reader.tls)
        {
            mbedtls_client_close(reader.tls);
            reader.tls = NULL;
        }
        /* If a reused keep-alive connection was closed by the peer before
         * sending any status line, retry transparently once on a fresh TLS
         * handshake unless the caller cancelled. */
        if (attempted_reuse && response->status == 0 &&
            !(request->cancelled && request->cancelled(request->user)))
            continue;
        break;
    }

    if (complete)
    {
        body[used] = '\0';
        if (gzip || (used >= 2 && (unsigned char)body[0] == 0x1f && (unsigned char)body[1] == 0x8b))
            complete = gzip_decode(&reader, &body, &used);
        if (complete) complete = !expired(&reader);
    }
    if (!complete)
    {
        epd_app_free(body);
        epd_activity_work_leave(&memory_guard);
        if (own_work) epd_activity_work_close(work);
        if (!response->detail) response->detail = -RT_ERROR;
        return false;
    }
    response->body = body;
    response->size = used;
    response->stage = "complete";
    response->detail = 0;
    epd_activity_work_leave(&memory_guard);
    if (own_work) epd_activity_work_close(work);
    return true;
}
