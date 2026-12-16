#include "music_decoder.h"

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>
#include <dfs_posix.h>
#include <rtthread.h>
#include <rthw.h>
#include "epd_memory.h"
#include <audio_server.h>
#include <FLAC/stream_decoder.h>
#include "epd_pcm_output.h"
#include "music_resample.h"

enum {
    EVENT_SUSPEND = 1u << 1,
    EVENT_RESUME = 1u << 2
};

enum {
    PF_EV_WAKE   = 1u << 0,
    PF_EV_DATA   = 1u << 1,
    PF_EV_ACK    = 1u << 2,
    PF_EV_EXITED = 1u << 3
};

#define FLAC_IO_BUF_BYTES         (384u * 1024u)
#define FLAC_IO_READ_CHUNK        (32u * 1024u)
#define FLAC_IO_TRANSIENT_RETRIES (4u)
#define FLAC_PF_STACK_BYTES       (4096u)
#define FLAC_PF_PRIORITY          (RT_THREAD_PRIORITY_HIGH + 4)

struct music_decoder {
    music_backend_wake_fn wake;
    void *wake_userdata;
    music_backend_snapshot_t snapshot;
    char *filename;
    FLAC__StreamDecoder *decoder;
    int file_fd;
    bool file_eof;
    bool io_eof;
    uint64_t file_bytes;
    uint8_t *io_buf;
    size_t io_cap;
    uint64_t io_offset;
    size_t io_pos;
    size_t io_len;
    /* Async PSRAM ring prefetcher state (runs at prio 16 to decouple FatFS/SDIO
     * from the prio-12 flacaudio decode/write thread). */
    bool pf_running;
    bool pf_want_pause;
    bool pf_is_paused;
    bool pf_stop;
    bool pf_eof;
    int pf_err;
    uint64_t pf_base;
    uint64_t pf_rpos;
    uint64_t pf_wpos;
    struct rt_event pf_event;
    struct rt_thread pf_thread;
    void *pf_stack;
    epd_pcm_output_t *output;
    int16_t *pcm;
    size_t pcm_capacity;
    size_t pcm_bytes;
    size_t pcm_offset;
    uint64_t total_samples;
    uint64_t base_sample;
    uint64_t resume_sample;
    unsigned max_blocksize;
    uint32_t output_rate;
    music_resample_t resample[2];
    bool metadata_seen;
    bool eof;
    bool draining;
    bool suspended;
    rt_tick_t drain_start, drain_ticks;
    uint32_t tail_bytes;
    bool resume_seek;
    bool accepting_callbacks;
    bool cancelled;
    unsigned events;
};

static bool cancelled(music_decoder_t *b)
{
    rt_base_t level = rt_hw_interrupt_disable();
    bool value = b->cancelled;
    rt_hw_interrupt_enable(level);
    return value;
}

static void wake_service(music_decoder_t *b)
{
    if (b->wake) b->wake(b->wake_userdata);
}

static int fail(music_decoder_t *b, music_backend_error_t error, int detail)
{
    if (b->snapshot.state != MUSIC_BACKEND_ERROR) {
        b->snapshot.error = error;
        b->snapshot.error_detail = detail;
        b->snapshot.state = MUSIC_BACKEND_ERROR;
        wake_service(b);
    }
    return -(int)b->snapshot.error;
}

static bool supported_rate(uint32_t rate)
{
    static const uint32_t rates[] = {
        8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000, 96000
    };
    size_t i;
    for (i = 0; i < sizeof(rates) / sizeof(rates[0]); ++i)
        if (rates[i] == rate) return true;
    return false;
}

static uint64_t samples_to_ms(uint64_t samples, uint32_t rate)
{
    return samples / rate * 1000 + samples % rate * 1000 / rate;
}

static bool pcm_size(size_t frames, unsigned channels, size_t *bytes)
{
    if (!channels || channels > 2u) return false;
    size_t frame_bytes = (size_t)channels * sizeof(int16_t);
    if (frames > SIZE_MAX / frame_bytes) return false;
    *bytes = frames * frame_bytes;
    return true;
}

/* Audio Manager callbacks wake the worker; only the worker touches files,
 * decoders and output buffers. */
static int audio_callback(audio_server_callback_cmt_t command, void *userdata,
                          uint32_t reserved)
{
    music_decoder_t *b = userdata;
    (void)reserved;
    rt_base_t level = rt_hw_interrupt_disable();
    bool accepted = b->accepting_callbacks && !b->cancelled;
    if (accepted) {
        switch (command) {
        case as_callback_cmd_suspended:
            b->events = (b->events & ~EVENT_RESUME) | EVENT_SUSPEND;
            break;
        case as_callback_cmd_resumed:
            b->events = (b->events & ~EVENT_SUSPEND) | EVENT_RESUME;
            break;
        default: break;
        }
    }
    rt_hw_interrupt_enable(level);
    if (accepted) wake_service(b);
    return 0;
}

static void callback_gate(music_decoder_t *b, bool accepting)
{
    rt_base_t level = rt_hw_interrupt_disable();
    b->accepting_callbacks = accepting;
    b->events = 0;
    rt_hw_interrupt_enable(level);
}

static void update_state(music_decoder_t *b)
{
    if (b->snapshot.state == MUSIC_BACKEND_ERROR ||
        b->snapshot.state == MUSIC_BACKEND_ENDED ||
        b->snapshot.state == MUSIC_BACKEND_IDLE) return;
    if (!b->snapshot.want_play) {
        if (b->snapshot.state != MUSIC_BACKEND_PREPARED)
            b->snapshot.state = MUSIC_BACKEND_PAUSED;
    } else if (b->suspended) b->snapshot.state = MUSIC_BACKEND_SUSPENDED;
    else if (b->draining) b->snapshot.state = MUSIC_BACKEND_DRAINING;
    else b->snapshot.state = MUSIC_BACKEND_PLAYING;
}

static int close_output(music_decoder_t *b);

static void cancel_close_output(music_decoder_t *b)
{
    if (b && b->output) {
        epd_pcm_output_set_draining(b->output);
        (void)close_output(b);
    }
}

static bool pf_async_active(music_decoder_t *b)
{
    rt_base_t level = rt_hw_interrupt_disable();
    bool active = b->pf_running && !b->pf_is_paused;
    rt_hw_interrupt_enable(level);
    return active;
}

static bool flac_is_transient_io_err(int err)
{
    int abs_err = err < 0 ? -err : err;
    return abs_err == ETIMEDOUT || abs_err == EAGAIN || abs_err == EINTR;
}

static bool flac_pf_aborted(music_decoder_t *b)
{
    rt_base_t level = rt_hw_interrupt_disable();
    bool aborted = b->pf_stop || b->pf_want_pause;
    rt_hw_interrupt_enable(level);
    return aborted;
}

/* FatFS volume lock timeout (FR_TIMEOUT -> -ETIMEDOUT) can happen transiently
 * when another thread holds the TF volume mutex across an SDIO recovery.
 * Retry with a short yield and explicit re-seek rather than aborting playback. */
static ssize_t flac_io_read_retry(music_decoder_t *b, void *buf, size_t req,
                                  uint64_t expected_off, bool seek_on_retry,
                                  bool is_pf, int *err_out)
{
    for (unsigned attempt = 0; attempt <= FLAC_IO_TRANSIENT_RETRIES; ++attempt) {
        if (is_pf ? flac_pf_aborted(b) : cancelled(b)) {
            if (err_out) *err_out = 0;
            return -2;
        }
        if (attempt > 0 && seek_on_retry) {
            errno = 0;
            if (lseek(b->file_fd, (off_t)expected_off, SEEK_SET) != (off_t)expected_off) {
                int lerr = errno;
                if (flac_is_transient_io_err(lerr) && attempt < FLAC_IO_TRANSIENT_RETRIES) {
                    rt_thread_mdelay(15);
                    continue;
                }
                if (err_out) *err_out = lerr ? lerr : EIO;
                return -1;
            }
        }
        errno = 0;
        ssize_t n = read(b->file_fd, buf, req);
        if (n >= 0) return n;
        int saved = errno;
        if (!flac_is_transient_io_err(saved) || attempt == FLAC_IO_TRANSIENT_RETRIES) {
            if (err_out) *err_out = saved ? saved : EIO;
            return -1;
        }
        rt_thread_mdelay(15);
    }
    if (err_out) *err_out = EIO;
    return -1;
}

static off_t flac_io_lseek_retry(music_decoder_t *b, off_t target, int whence, int *err_out)
{
    for (unsigned attempt = 0; attempt <= FLAC_IO_TRANSIENT_RETRIES; ++attempt) {
        if (cancelled(b)) {
            if (err_out) *err_out = 0;
            return (off_t)-1;
        }
        errno = 0;
        off_t pos = lseek(b->file_fd, target, whence);
        if (pos >= 0) return pos;
        int saved = errno;
        if (!flac_is_transient_io_err(saved) || attempt == FLAC_IO_TRANSIENT_RETRIES) {
            if (err_out) *err_out = saved ? saved : EIO;
            return (off_t)-1;
        }
        rt_thread_mdelay(15);
    }
    if (err_out) *err_out = EIO;
    return (off_t)-1;
}

static void pf_thread_entry(void *param)
{
    music_decoder_t *b = param;
    for (;;) {
        rt_base_t level = rt_hw_interrupt_disable();
        bool stop = b->pf_stop;
        bool want_pause = b->pf_want_pause;
        bool eof = b->pf_eof;
        int err = b->pf_err;
        uint64_t r = b->pf_rpos;
        uint64_t w = b->pf_wpos;
        size_t cap = b->io_cap;
        if (!stop && want_pause) {
            b->pf_is_paused = true;
            rt_hw_interrupt_enable(level);
            rt_event_send(&b->pf_event, PF_EV_ACK);
            rt_uint32_t recvd = 0;
            (void)rt_event_recv(&b->pf_event, PF_EV_WAKE,
                RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR, RT_WAITING_FOREVER, &recvd);
            continue;
        }
        if (b->pf_is_paused && !want_pause) {
            b->pf_is_paused = false;
        }
        rt_hw_interrupt_enable(level);
        if (stop) break;

        size_t used = (size_t)(w - r);
        size_t space = cap > used ? cap - used : 0u;
        if (!eof && err == 0 && space >= 4096u) {
            size_t tail = (size_t)(w % cap);
            size_t contig = cap - tail;
            size_t req = space < contig ? space : contig;
            if (req > FLAC_IO_READ_CHUNK) req = FLAC_IO_READ_CHUNK;
            int saved_errno = 0;
            ssize_t n = flac_io_read_retry(b, b->io_buf + tail, req, w, true, true, &saved_errno);
            if (n == -2) continue;
            level = rt_hw_interrupt_disable();
            bool abort_commit = b->pf_stop || b->pf_want_pause;
            if (!abort_commit) {
                if (n > 0) {
                    b->pf_wpos += (uint64_t)n;
                    if (b->pf_wpos - b->pf_base > (uint64_t)cap)
                        b->pf_base = b->pf_wpos - (uint64_t)cap;
                } else if (n == 0) {
                    b->pf_eof = true;
                } else {
                    b->pf_err = saved_errno ? saved_errno : EIO;
                }
            }
            rt_hw_interrupt_enable(level);
            rt_event_send(&b->pf_event, PF_EV_DATA);
            continue;
        }

        rt_uint32_t recvd = 0;
        (void)rt_event_recv(&b->pf_event, PF_EV_WAKE,
            RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
            (rt_int32_t)rt_tick_from_millisecond(50), &recvd);
    }
    rt_event_send(&b->pf_event, PF_EV_EXITED);
}

static void pf_start_thread(music_decoder_t *b, uint64_t start_offset)
{
    if (!b || !b->io_buf || b->io_cap < FLAC_IO_READ_CHUNK || b->pf_running) return;
    b->pf_stack = epd_app_alloc(FLAC_PF_STACK_BYTES, EPD_APP_PSRAM);
    if (!b->pf_stack) return;
    if (rt_event_init(&b->pf_event, "flacpf", RT_IPC_FLAG_PRIO) != RT_EOK) {
        epd_app_free(b->pf_stack);
        b->pf_stack = NULL;
        return;
    }
    b->pf_base = start_offset;
    b->pf_rpos = start_offset;
    b->pf_wpos = start_offset;
    b->pf_want_pause = true;
    b->pf_is_paused = true;
    b->pf_stop = false;
    b->pf_eof = false;
    b->pf_err = 0;
    if (rt_thread_init(&b->pf_thread, "flacread", pf_thread_entry, b, b->pf_stack,
                       FLAC_PF_STACK_BYTES, FLAC_PF_PRIORITY, 10) != RT_EOK) {
        rt_event_detach(&b->pf_event);
        epd_app_free(b->pf_stack);
        b->pf_stack = NULL;
        return;
    }
    b->pf_running = true;
    if (rt_thread_startup(&b->pf_thread) != RT_EOK) {
        b->pf_running = false;
        rt_thread_detach(&b->pf_thread);
        rt_event_detach(&b->pf_event);
        epd_app_free(b->pf_stack);
        b->pf_stack = NULL;
    }
}

static void pf_set_paused(music_decoder_t *b, bool pause)
{
    if (!b || !b->pf_running) return;
    if (pause) {
        rt_base_t level = rt_hw_interrupt_disable();
        bool already = b->pf_is_paused && b->pf_want_pause;
        b->pf_want_pause = true;
        rt_hw_interrupt_enable(level);
        if (!already) {
            rt_event_send(&b->pf_event, PF_EV_WAKE);
            for (;;) {
                level = rt_hw_interrupt_disable();
                bool parked = b->pf_is_paused;
                rt_hw_interrupt_enable(level);
                if (parked) break;
                rt_uint32_t recvd = 0;
                (void)rt_event_recv(&b->pf_event, PF_EV_ACK,
                    RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                    (rt_int32_t)rt_tick_from_millisecond(10), &recvd);
            }
        }
        /* Synchronize fd and linear io_buf state to exact logical consumer offset. */
        b->io_offset = b->pf_rpos;
        b->io_pos = b->io_len = 0u;
        b->io_eof = false;
        if (b->file_fd >= 0) (void)lseek(b->file_fd, (off_t)b->pf_rpos, SEEK_SET);
    } else {
        uint64_t pos = b->io_offset + (uint64_t)b->io_pos;
        if (b->file_fd >= 0) (void)lseek(b->file_fd, (off_t)pos, SEEK_SET);
        rt_base_t level = rt_hw_interrupt_disable();
        b->pf_base = pos;
        b->pf_rpos = pos;
        b->pf_wpos = pos;
        b->pf_eof = false;
        b->pf_err = 0;
        b->pf_want_pause = false;
        b->pf_is_paused = false;
        rt_hw_interrupt_enable(level);
        rt_event_send(&b->pf_event, PF_EV_WAKE);
    }
}

static void pf_stop_thread(music_decoder_t *b)
{
    if (!b || !b->pf_running) return;
    rt_base_t level = rt_hw_interrupt_disable();
    b->pf_stop = true;
    b->pf_want_pause = false;
    rt_hw_interrupt_enable(level);
    rt_event_send(&b->pf_event, PF_EV_WAKE);
    for (;;) {
        level = rt_hw_interrupt_disable();
        bool exited = (b->pf_thread.stat & RT_THREAD_STAT_MASK) == RT_THREAD_CLOSE;
        rt_hw_interrupt_enable(level);
        if (exited) break;
        rt_uint32_t recvd = 0;
        (void)rt_event_recv(&b->pf_event, PF_EV_EXITED,
            RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
            (rt_int32_t)rt_tick_from_millisecond(5), &recvd);
        rt_thread_mdelay(1);
    }
    b->pf_running = false;
    rt_event_detach(&b->pf_event);
    epd_app_free(b->pf_stack);
    b->pf_stack = NULL;
}

static int consume_events(music_decoder_t *b)
{
    unsigned events;
    rt_base_t level = rt_hw_interrupt_disable();
    events = b->events;
    b->events = 0;
    rt_hw_interrupt_enable(level);
    if (cancelled(b)) {
        cancel_close_output(b);
        return fail(b, MUSIC_BACKEND_CANCELLED, 0);
    }
    if (b->snapshot.state == MUSIC_BACKEND_ERROR) return -(int)b->snapshot.error;
    if (b->snapshot.state == MUSIC_BACKEND_ENDED) return 0;
    if (events & EVENT_SUSPEND) b->suspended = true;
    if (events & EVENT_RESUME) {
        b->suspended = false;
        if (b->draining && b->output) {
            b->drain_start = rt_tick_get();
            b->drain_ticks = rt_tick_from_millisecond(
                epd_pcm_output_cached_ms(b->output) + 20);
        }
    }
    update_state(b);
    return 0;
}

static FLAC__StreamDecoderReadStatus flac_read(const FLAC__StreamDecoder *decoder,
    FLAC__byte buffer[], size_t *bytes, void *userdata)
{
    music_decoder_t *b = userdata;
    ssize_t count;
    (void)decoder;
    if (!*bytes || cancelled(b)) return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
    if (*bytes > INT_MAX) *bytes = INT_MAX;
    if (pf_async_active(b)) {
        size_t want = *bytes;
        size_t copied = 0;
        size_t cap = b->io_cap;
        while (copied < want) {
            if (cancelled(b)) return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
            rt_base_t level = rt_hw_interrupt_disable();
            uint64_t r = b->pf_rpos;
            uint64_t w = b->pf_wpos;
            bool eof = b->pf_eof;
            int err = b->pf_err;
            rt_hw_interrupt_enable(level);
            if (w > r) {
                size_t avail = (size_t)(w - r);
                size_t take = want - copied;
                if (take > avail) take = avail;
                size_t idx = (size_t)(r % cap);
                size_t first = cap - idx;
                if (first > take) first = take;
                memcpy(buffer + copied, b->io_buf + idx, first);
                if (take > first) memcpy(buffer + copied + first, b->io_buf, take - first);
                level = rt_hw_interrupt_disable();
                b->pf_rpos += (uint64_t)take;
                size_t free_after = cap - (size_t)(b->pf_wpos - b->pf_rpos);
                rt_hw_interrupt_enable(level);
                if (free_after >= FLAC_IO_READ_CHUNK)
                    rt_event_send(&b->pf_event, PF_EV_WAKE);
                copied += take;
                continue;
            }
            if (copied > 0) break;
            if (err) {
                fail(b, MUSIC_BACKEND_IO, err);
                return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
            }
            if (eof) {
                b->file_eof = true;
                *bytes = 0;
                return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
            }
            rt_event_send(&b->pf_event, PF_EV_WAKE);
            rt_uint32_t recvd = 0;
            (void)rt_event_recv(&b->pf_event, PF_EV_DATA,
                RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                (rt_int32_t)rt_tick_from_millisecond(10), &recvd);
        }
        *bytes = copied;
        b->file_eof = false;
        return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
    }
    if (!b->io_buf) {
        int saved_errno = 0;
        count = flac_io_read_retry(b, buffer, *bytes, 0, false, false, &saved_errno);
        if (count == -2) return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
        if (count < 0) {
            fail(b, MUSIC_BACKEND_IO, saved_errno);
            return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
        }
        *bytes = (size_t)count;
        b->file_eof = count == 0;
        if (cancelled(b)) return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
        return count ? FLAC__STREAM_DECODER_READ_STATUS_CONTINUE :
                       FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
    }
    size_t want = *bytes;
    size_t copied = 0;
    while (copied < want) {
        if (b->io_pos < b->io_len) {
            size_t avail = b->io_len - b->io_pos;
            size_t take = want - copied;
            if (take > avail) take = avail;
            memcpy(buffer + copied, b->io_buf + b->io_pos, take);
            b->io_pos += take;
            copied += take;
            continue;
        }
        if (copied > 0) break;
        if (b->io_eof) {
            b->file_eof = true;
            *bytes = 0;
            return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
        }
        b->io_offset += (uint64_t)b->io_len;
        b->io_pos = b->io_len = 0;
        size_t req = b->io_cap > FLAC_IO_READ_CHUNK ? FLAC_IO_READ_CHUNK : b->io_cap;
        int saved_errno = 0;
        count = flac_io_read_retry(b, b->io_buf, req, b->io_offset, true, false, &saved_errno);
        if (count == -2) return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
        if (count < 0) {
            fail(b, MUSIC_BACKEND_IO, saved_errno);
            return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
        }
        if (count == 0) {
            b->io_eof = true;
            b->file_eof = true;
            *bytes = 0;
            return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
        }
        b->io_len = (size_t)count;
        if (cancelled(b)) return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
    }
    *bytes = copied;
    b->file_eof = false;
    return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
}

/* Opportunistically fill the already-allocated 128 KB PSRAM read-ahead buffer
 * while the audio output ring buffer is full, insulating playback from brief
 * TF card FTL/contention stalls without adding PSRAM footprint. */
static void flac_prefetch(music_decoder_t *b)
{
    if (!b || !b->io_buf || b->eof || cancelled(b)) return;
    if (pf_async_active(b)) {
        rt_event_send(&b->pf_event, PF_EV_WAKE);
        return;
    }
    if (b->io_eof) return;
    size_t avail = b->io_len - b->io_pos;
    if (b->io_cap < FLAC_IO_READ_CHUNK || avail > b->io_cap - FLAC_IO_READ_CHUNK) return;
    if (b->io_pos > 0) {
        if (avail > 0) memmove(b->io_buf, b->io_buf + b->io_pos, avail);
        b->io_offset += (uint64_t)b->io_pos;
        b->io_pos = 0;
        b->io_len = avail;
    }
    size_t room = b->io_cap - b->io_len;
    size_t req = room > FLAC_IO_READ_CHUNK ? FLAC_IO_READ_CHUNK : room;
    ssize_t count = read(b->file_fd, b->io_buf + b->io_len, req);
    if (count > 0) b->io_len += (size_t)count;
    else if (count == 0) b->io_eof = true;
}

static FLAC__StreamDecoderSeekStatus flac_file_seek(const FLAC__StreamDecoder *decoder,
    FLAC__uint64 offset, void *userdata)
{
    music_decoder_t *b = userdata;
    off_t target = (off_t)offset;
    (void)decoder;
    if (cancelled(b)) return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
    if (target < 0 || (uint64_t)target != offset || offset > b->file_bytes) {
        fail(b, MUSIC_BACKEND_SEEK, EOVERFLOW);
        return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
    }
    if (pf_async_active(b)) {
        rt_base_t level = rt_hw_interrupt_disable();
        bool hit = offset >= b->pf_base && offset <= b->pf_wpos;
        if (hit) b->pf_rpos = offset;
        rt_hw_interrupt_enable(level);
        if (hit) {
            b->file_eof = false;
            return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
        }
        pf_set_paused(b, true);
    }
    if (b->io_buf && offset >= b->io_offset && offset <= b->io_offset + (uint64_t)b->io_len) {
        b->io_pos = (size_t)(offset - b->io_offset);
        b->file_eof = false;
        return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
    }
    {
        int seek_err = 0;
        if (flac_io_lseek_retry(b, target, SEEK_SET, &seek_err) != target) {
            if (!cancelled(b)) fail(b, MUSIC_BACKEND_IO, seek_err);
            return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
        }
    }
    b->io_offset = offset;
    b->io_pos = b->io_len = 0;
    b->io_eof = false;
    b->file_eof = false;
    return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
}

static FLAC__StreamDecoderTellStatus flac_tell(const FLAC__StreamDecoder *decoder,
    FLAC__uint64 *offset, void *userdata)
{
    music_decoder_t *b = userdata;
    off_t position;
    (void)decoder;
    if (cancelled(b)) return FLAC__STREAM_DECODER_TELL_STATUS_ERROR;
    if (pf_async_active(b)) {
        rt_base_t level = rt_hw_interrupt_disable();
        *offset = b->pf_rpos;
        rt_hw_interrupt_enable(level);
        return FLAC__STREAM_DECODER_TELL_STATUS_OK;
    }
    if (b->io_buf) {
        *offset = b->io_offset + (uint64_t)b->io_pos;
        return FLAC__STREAM_DECODER_TELL_STATUS_OK;
    }
    position = lseek(b->file_fd, 0, SEEK_CUR);
    if (position < 0) {
        fail(b, MUSIC_BACKEND_IO, errno);
        return FLAC__STREAM_DECODER_TELL_STATUS_ERROR;
    }
    *offset = (uint64_t)position;
    return FLAC__STREAM_DECODER_TELL_STATUS_OK;
}

static FLAC__StreamDecoderLengthStatus flac_length(const FLAC__StreamDecoder *decoder,
    FLAC__uint64 *length, void *userdata)
{
    music_decoder_t *b = userdata;
    (void)decoder;
    if (cancelled(b)) return FLAC__STREAM_DECODER_LENGTH_STATUS_ERROR;
    *length = b->file_bytes;
    return FLAC__STREAM_DECODER_LENGTH_STATUS_OK;
}

static FLAC__bool flac_eof(const FLAC__StreamDecoder *decoder, void *userdata)
{
    (void)decoder;
    return ((music_decoder_t *)userdata)->file_eof;
}

/* Quantize one channel to signed 16-bit PCM, rounding ties away from zero and clamping.
 * The wide intermediate also handles the positive 24-bit full-scale round-up. */
static int16_t quantize_sample(FLAC__int32 sample, unsigned bits)
{
    int64_t value = sample;
    if (bits == 24) {
        value = value < 0 ? -((-value + 128) / 256) : (value + 128) / 256;
    }
    if (value > INT16_MAX) value = INT16_MAX;
    if (value < INT16_MIN) value = INT16_MIN;
    return (int16_t)value;
}

static FLAC__StreamDecoderWriteStatus flac_write(const FLAC__StreamDecoder *decoder,
    const FLAC__Frame *frame, const FLAC__int32 *const input[], void *userdata)
{
    music_decoder_t *b = userdata;
    size_t bytes;
    size_t frame_bytes;
    unsigned i;
    (void)decoder;
    if (cancelled(b)) return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    if (!b->metadata_seen || !frame->header.blocksize ||
        frame->header.blocksize > b->max_blocksize ||
        frame->header.sample_rate != b->snapshot.sample_rate ||
        frame->header.channels != b->snapshot.channels ||
        frame->header.bits_per_sample != b->snapshot.bits_per_sample ||
        b->pcm_offset != b->pcm_bytes) {
        fail(b, MUSIC_BACKEND_DECODE, 0);
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    frame_bytes = (size_t)frame->header.channels * sizeof(int16_t);
    if (!pcm_size(frame->header.blocksize, frame->header.channels, &bytes)) {
        fail(b, MUSIC_BACKEND_NO_MEMORY, EOVERFLOW);
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    if (bytes > b->pcm_capacity) {
        int16_t *pcm = epd_app_realloc(b->pcm, bytes, EPD_APP_PSRAM);
        if (!pcm) {
            fail(b, MUSIC_BACKEND_NO_MEMORY, 0);
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        }
        b->pcm = pcm;
        b->pcm_capacity = bytes;
    }
    if (frame->header.channels == 2) {
        for (i = 0; i < frame->header.blocksize; ++i) {
            b->pcm[i * 2] = quantize_sample(input[0][i], frame->header.bits_per_sample);
            b->pcm[i * 2 + 1] = quantize_sample(input[1][i], frame->header.bits_per_sample);
        }
    } else {
        for (i = 0; i < frame->header.blocksize; ++i)
            b->pcm[i] = quantize_sample(input[0][i], frame->header.bits_per_sample);
    }
    b->pcm_offset = 0;
    if (b->snapshot.sample_rate == 96000) {
        size_t out_frames = frame->header.channels == 2 ?
            music_resample_by2_stereo(b->resample, b->pcm, frame->header.blocksize) :
            music_resample_by2(&b->resample[0], b->pcm, frame->header.blocksize);
        b->pcm_bytes = out_frames * frame_bytes;
    } else {
        b->pcm_bytes = bytes;
    }
    b->snapshot.decoded_samples += frame->header.blocksize;
    b->snapshot.pending_samples = b->snapshot.decoded_samples - b->snapshot.submitted_samples;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void flac_metadata(const FLAC__StreamDecoder *decoder,
    const FLAC__StreamMetadata *metadata, void *userdata)
{
    music_decoder_t *b = userdata;
    const FLAC__StreamMetadata_StreamInfo *info;
    (void)decoder;
    if (metadata->type != FLAC__METADATA_TYPE_STREAMINFO) return;
    info = &metadata->data.stream_info;
    if (!supported_rate(info->sample_rate) ||
        (info->channels != 1 && info->channels != 2) ||
        (info->bits_per_sample != 16 && info->bits_per_sample != 24) ||
        !info->max_blocksize || info->min_blocksize > info->max_blocksize) {
        fail(b, MUSIC_BACKEND_UNSUPPORTED, 0);
        return;
    }
    b->snapshot.sample_rate = info->sample_rate;
    b->output_rate = info->sample_rate == 96000 ? 48000 : info->sample_rate;
    b->snapshot.channels = (uint8_t)info->channels;
    b->snapshot.bits_per_sample = (uint8_t)info->bits_per_sample;
    b->total_samples = info->total_samples;
    b->max_blocksize = info->max_blocksize;
    b->snapshot.duration_known = info->total_samples != 0;
    b->snapshot.duration_ms = samples_to_ms(info->total_samples, info->sample_rate);
    b->metadata_seen = true;
}

static void flac_error(const FLAC__StreamDecoder *decoder,
    FLAC__StreamDecoderErrorStatus error, void *userdata)
{
    (void)decoder;
    fail(userdata, MUSIC_BACKEND_DECODE, (int)error);
}

static int close_output(music_decoder_t *b)
{
    int rc = 0;
    callback_gate(b, false);
    if (b->output) {
        rc = epd_pcm_output_close(b->output);
        if (rc == 0) b->output = NULL;
    }
    b->draining = false;
    b->tail_bytes = 0;
    b->drain_ticks = 0;
    b->suspended = false;
    return rc ? fail(b, MUSIC_BACKEND_OUTPUT, rc) : 0;
}

static int open_output(music_decoder_t *b)
{
    callback_gate(b, true);
    b->output = epd_pcm_output_open_channels(AUDIO_TYPE_LOCAL_MUSIC, b->output_rate,
                                             b->snapshot.channels, audio_callback, b);
    if (!b->output) {
        callback_gate(b, false);
        return fail(b, MUSIC_BACKEND_OUTPUT, 0);
    }
    return consume_events(b);
}

static int update_flac_position(music_decoder_t *b)
{
    uint32_t cached_ms = 0;
    uint64_t cached_samples;
    uint32_t frame_bytes;
    if (!b->output || b->snapshot.state == MUSIC_BACKEND_ENDED ||
        b->snapshot.state == MUSIC_BACKEND_ERROR) return 0;
    cached_ms = epd_pcm_output_cached_ms(b->output);
    frame_bytes = (uint32_t)b->snapshot.channels * sizeof(int16_t);
    uint32_t silence_ms = (uint32_t)((uint64_t)b->tail_bytes * 1000 /
                         ((uint64_t)b->output_rate * frame_bytes));
    cached_ms = cached_ms > silence_ms ? cached_ms - silence_ms : 0;
    cached_samples = (uint64_t)cached_ms * b->snapshot.sample_rate / 1000;
    if (cached_samples > b->snapshot.submitted_samples)
        cached_samples = b->snapshot.submitted_samples;
    /* Cache time remains in media units when the selected output resamples.
     * Hardware and remote-headset playback latency are not exposed here. */
    b->resume_sample = b->base_sample + b->snapshot.submitted_samples - cached_samples;
    b->snapshot.position_ms = samples_to_ms(b->resume_sample, b->snapshot.sample_rate);
    return 0;
}

static int seek_flac_samples(music_decoder_t *b, uint64_t sample)
{
    bool ok;
    if (close_output(b) < 0) return -(int)b->snapshot.error;
    pf_set_paused(b, true);
    b->pcm_bytes = b->pcm_offset = 0;
    b->snapshot.pending_samples = 0;
    b->snapshot.decoded_samples = b->snapshot.submitted_samples = 0;
    /* seek_absolute may deliver target PCM synchronously. */
    memset(b->resample, 0, sizeof(b->resample));
    b->eof = false;
    b->resume_seek = false;
    if (cancelled(b)) return fail(b, MUSIC_BACKEND_CANCELLED, 0);
    /* libFLAC rejects total_samples as a seek target. End is a valid prepared
     * media position and requires no target audio. */
    if (b->snapshot.duration_known && sample == b->total_samples) {
        b->eof = true;
        ok = true;
    } else {
        ok = FLAC__stream_decoder_seek_absolute(b->decoder, sample) != 0;
    }
    if (cancelled(b)) return fail(b, MUSIC_BACKEND_CANCELLED, 0);
    if (b->snapshot.state == MUSIC_BACKEND_ERROR) return -(int)b->snapshot.error;
    if (!ok) return fail(b, MUSIC_BACKEND_SEEK,
                         b->decoder ? (int)FLAC__stream_decoder_get_state(b->decoder) : 0);
    b->base_sample = b->resume_sample = sample;
    b->snapshot.position_ms = samples_to_ms(sample, b->snapshot.sample_rate);
    if (b->snapshot.want_play && !b->eof) pf_set_paused(b, false);
    return 0;
}

music_decoder_t *music_decoder_create(music_backend_wake_fn wake, void *userdata)
{
    music_decoder_t *b = epd_app_alloc(sizeof(*b), EPD_APP_PSRAM);
    if (b) {
        memset(b, 0, sizeof(*b));
        b->file_fd = -1;
        b->wake = wake;
        b->wake_userdata = userdata;
    }
    return b;
}

void music_decoder_request_cancel(music_decoder_t *b)
{
    rt_base_t level;
    bool running;
    if (!b) return;
    level = rt_hw_interrupt_disable();
    b->cancelled = true;
    running = b->pf_running;
    rt_hw_interrupt_enable(level);
    if (running) rt_event_send(&b->pf_event, PF_EV_DATA | PF_EV_WAKE);
    wake_service(b);
}

int music_decoder_close(music_decoder_t *b)
{
    uint64_t session;
    rt_base_t level;
    if (!b) return -MUSIC_BACKEND_INVALID;
    music_decoder_request_cancel(b);
    callback_gate(b, false);
    if (b->output) epd_pcm_output_set_draining(b->output);
    if (close_output(b) < 0) return -(int)b->snapshot.error;
    pf_stop_thread(b);
    if (b->decoder) {
        FLAC__stream_decoder_finish(b->decoder);
        FLAC__stream_decoder_delete(b->decoder);
        b->decoder = NULL;
    }
    if (b->file_fd >= 0) close(b->file_fd);
    epd_app_free(b->io_buf);
    epd_app_free(b->pcm);
    epd_app_free(b->filename);
    session = b->snapshot.session_id;
    level = rt_hw_interrupt_disable();
    /* Cancellation may signal while close resets the session. The wake target
     * remains immutable until all producers and the worker have stopped. */
    memset(&b->snapshot, 0, sizeof(*b) - offsetof(music_decoder_t, snapshot));
    b->file_fd = -1;
    b->snapshot.session_id = session;
    rt_hw_interrupt_enable(level);
    return 0;
}

void music_decoder_destroy(music_decoder_t *b)
{
    if (b && music_decoder_close(b) == 0) epd_app_free(b);
}

int music_decoder_open(music_decoder_t *b, const char *path)
{
    unsigned char signature[12];
    size_t length;
    ssize_t count;
    int rc;
    off_t file_bytes;
    FLAC__StreamDecoderInitStatus init;
    if (!b || !path || !*path) return -MUSIC_BACKEND_INVALID;
    if (b->filename || b->decoder || b->output || b->file_fd >= 0) {
        rc = music_decoder_close(b);
        if (rc < 0) return rc;
    }
    if (cancelled(b)) return fail(b, MUSIC_BACKEND_CANCELLED, 0);
    {
        uint64_t session = b->snapshot.session_id + 1;
        memset(&b->snapshot, 0, sizeof(b->snapshot));
        b->snapshot.session_id = session;
    }
    b->snapshot.state = MUSIC_BACKEND_PREPARED;
    length = strlen(path);
    b->filename = epd_app_alloc(length + 1, EPD_APP_PSRAM);
    if (!b->filename) return fail(b, MUSIC_BACKEND_NO_MEMORY, 0);
    memcpy(b->filename, path, length + 1);
    b->file_fd = open(b->filename, O_RDONLY | O_BINARY);
    if (b->file_fd < 0) return fail(b, MUSIC_BACKEND_IO, errno);
    {
        int io_err = 0;
        count = flac_io_read_retry(b, signature, sizeof(signature), 0, true, false, &io_err);
        if (count == -2) return fail(b, MUSIC_BACKEND_CANCELLED, 0);
        if (count < 0) return fail(b, MUSIC_BACKEND_IO, io_err);
    }
    if (count < 4) return fail(b, MUSIC_BACKEND_UNSUPPORTED, 0);
    if (memcmp(signature, "fLaC", 4) != 0)
        return fail(b, MUSIC_BACKEND_UNSUPPORTED, 0);
    b->snapshot.format = MUSIC_BACKEND_FORMAT_FLAC;
    {
        int seek_err = 0;
        file_bytes = flac_io_lseek_retry(b, 0, SEEK_END, &seek_err);
        if (file_bytes < 0 || flac_io_lseek_retry(b, 0, SEEK_SET, &seek_err) != 0)
            return fail(b, cancelled(b) ? MUSIC_BACKEND_CANCELLED : MUSIC_BACKEND_IO, seek_err);
    }
    b->file_bytes = (uint64_t)file_bytes;
    b->io_buf = epd_app_alloc(FLAC_IO_BUF_BYTES, EPD_APP_PSRAM);
    b->io_cap = b->io_buf ? FLAC_IO_BUF_BYTES : 0u;
    b->io_offset = 0u;
    b->io_pos = b->io_len = 0u;
    b->decoder = FLAC__stream_decoder_new();
    if (!b->decoder) return fail(b, MUSIC_BACKEND_NO_MEMORY, 0);
    init = FLAC__stream_decoder_init_stream(b->decoder, flac_read, flac_file_seek,
        flac_tell, flac_length, flac_eof, flac_write, flac_metadata, flac_error, b);
    if (init != FLAC__STREAM_DECODER_INIT_STATUS_OK)
        return fail(b, MUSIC_BACKEND_DECODE, (int)init);
    rc = FLAC__stream_decoder_process_until_end_of_metadata(b->decoder);
    if (cancelled(b)) return fail(b, MUSIC_BACKEND_CANCELLED, 0);
    if (b->snapshot.state == MUSIC_BACKEND_ERROR) return -(int)b->snapshot.error;
    if (!rc || !b->metadata_seen)
        return fail(b, MUSIC_BACKEND_DECODE, (int)FLAC__stream_decoder_get_state(b->decoder));
    pf_start_thread(b, b->io_offset + (uint64_t)b->io_pos);
    return 0;
}

int music_decoder_play(music_decoder_t *b)
{
    int rc;
    if (!b || (!b->decoder)) return -MUSIC_BACKEND_INVALID;
    if (consume_events(b) < 0) return -(int)b->snapshot.error;
    if (b->snapshot.state == MUSIC_BACKEND_ENDED) return -MUSIC_BACKEND_INVALID;
    if (b->snapshot.want_play) return 0;
    if (b->resume_seek) {
        rc = seek_flac_samples(b, b->resume_sample);
        if (rc < 0) return rc;
    }
    if (cancelled(b)) {
        cancel_close_output(b);
        return fail(b, MUSIC_BACKEND_CANCELLED, 0);
    }
    b->snapshot.want_play = true;
    if (!b->eof) pf_set_paused(b, false);
    update_state(b);
    wake_service(b);
    return consume_events(b);
}

int music_decoder_pause(music_decoder_t *b)
{
    if (!b || (!b->decoder)) return -MUSIC_BACKEND_INVALID;
    if (consume_events(b) < 0) return -(int)b->snapshot.error;
    pf_set_paused(b, true);
    if (b->snapshot.state == MUSIC_BACKEND_ENDED) return b->output ? close_output(b) : 0;
    b->snapshot.want_play = false;
    if (b->output) {
        if (update_flac_position(b) < 0) return -(int)b->snapshot.error;
        /* Keep the decoded frame while paused. If closing drops queued samples,
         * rebuild from the confirmed cache-adjusted position on explicit play. */
        b->resume_seek = b->resume_sample != b->base_sample + b->snapshot.submitted_samples;
        if (close_output(b) < 0) return -(int)b->snapshot.error;
    }
    b->snapshot.state = MUSIC_BACKEND_PAUSED;
    return consume_events(b);
}

int music_decoder_seek(music_decoder_t *b, uint64_t position_ms)
{
    int rc;
    uint64_t sample;
    if (!b || (!b->decoder)) return -MUSIC_BACKEND_INVALID;
    if (consume_events(b) < 0) return -(int)b->snapshot.error;
    {
        if (b->snapshot.duration_known && !b->snapshot.duration_estimated &&
            position_ms > b->snapshot.duration_ms) {
            sample = b->total_samples;
        } else {
            if (position_ms / 1000 > UINT64_MAX / b->snapshot.sample_rate)
                return fail(b, MUSIC_BACKEND_SEEK, EOVERFLOW);
            sample = position_ms / 1000 * b->snapshot.sample_rate;
            if (UINT64_MAX - sample < position_ms % 1000 * b->snapshot.sample_rate / 1000)
                return fail(b, MUSIC_BACKEND_SEEK, EOVERFLOW);
            sample += position_ms % 1000 * b->snapshot.sample_rate / 1000;
        }
        rc = seek_flac_samples(b, sample);
    }
    if (rc < 0) return rc;
    if (b->snapshot.state == MUSIC_BACKEND_ENDED) b->snapshot.state = MUSIC_BACKEND_PAUSED;
    update_state(b);
    return 0;
}

int music_decoder_pump(music_decoder_t *b)
{
    int rc;
    size_t bytes;
    FLAC__StreamDecoderState state;
    if (!b) return -MUSIC_BACKEND_INVALID;
    if (consume_events(b) < 0) return -(int)b->snapshot.error;
    if ((!b->decoder) || !b->snapshot.want_play ||
        b->suspended || b->snapshot.state == MUSIC_BACKEND_ENDED) return 0;
    if (!b->output) {
        if (open_output(b) < 0) return -(int)b->snapshot.error;
        return b->suspended ? 0 : 1;
    }
    if (update_flac_position(b) < 0) return -(int)b->snapshot.error;
    if (b->draining) {
        if ((rt_tick_t)(rt_tick_get() - b->drain_start) < b->drain_ticks) return 0;
        b->snapshot.position_ms = samples_to_ms(b->base_sample +
            b->snapshot.submitted_samples, b->snapshot.sample_rate);
        b->snapshot.state = MUSIC_BACKEND_ENDED;
        b->snapshot.want_play = false;
        return 0;
    }
    size_t frame_bytes = (size_t)b->snapshot.channels * sizeof(int16_t);
    if (b->pcm_offset < b->pcm_bytes) {
        size_t max_chunk = 512u * frame_bytes;
        bytes = b->pcm_bytes - b->pcm_offset;
        /* SDK FLAC example feeds small PCM blocks and retries when full. */
        if (bytes > max_chunk) bytes = max_chunk;
        bytes -= bytes % frame_bytes;
        if (!bytes) return 0;
        if (cancelled(b)) {
            cancel_close_output(b);
            return fail(b, MUSIC_BACKEND_CANCELLED, 0);
        }
        rc = epd_pcm_output_write(b->output, (uint8_t *)b->pcm + b->pcm_offset, (uint32_t)bytes);
        if (rc == -1) {
            b->suspended = true;
            update_state(b);
            return 0;
        }
        if (rc < 0) return fail(b, MUSIC_BACKEND_OUTPUT, rc);
        if ((size_t)rc > bytes || (size_t)rc % frame_bytes)
            return fail(b, MUSIC_BACKEND_OUTPUT, EINVAL);
        b->pcm_offset += (size_t)rc;
        b->snapshot.submitted_samples += ((size_t)rc / frame_bytes) *
            (b->snapshot.sample_rate / b->output_rate);
        /* The last downsampled output can contain one repeated padding input. */
        if (b->snapshot.submitted_samples > b->snapshot.decoded_samples)
            b->snapshot.submitted_samples = b->snapshot.decoded_samples;
        b->snapshot.pending_samples = b->snapshot.decoded_samples - b->snapshot.submitted_samples;
        if (rc == 0) flac_prefetch(b);
        return rc ? 1 : 0;
    }
    if (b->eof) {
        /* Push the last short block through the SDK cache with silence. This
         * is not media data and does not advance the saved playback position. */
        uint32_t tail = (b->output_rate / 10u) * (uint32_t)frame_bytes;
        if (b->tail_bytes < tail) {
            int16_t silence[320] = {0};
            uint32_t count = tail - b->tail_bytes;
            if (count > sizeof(silence)) count = sizeof(silence);
            rc = epd_pcm_output_write(b->output, silence, count);
            if (rc == -1) { b->suspended = true; update_state(b); return 0; }
            if (rc < 0 || (uint32_t)rc > count || ((uint32_t)rc % frame_bytes))
                return fail(b, MUSIC_BACKEND_OUTPUT, rc);
            b->tail_bytes += (uint32_t)rc;
            return rc ? 1 : 0;
        }
        uint32_t cached_ms = epd_pcm_output_cached_ms(b->output);
        epd_pcm_output_set_draining(b->output);
        b->drain_start = rt_tick_get();
        b->drain_ticks = rt_tick_from_millisecond(cached_ms + 20);
        b->draining = true;
        update_state(b);
        return 0;
    }
    b->pcm_offset = b->pcm_bytes = 0;
    /* STREAMINFO bounds the audio; bytes after its final sample may be tags.
     * Pending PCM has already been submitted above. Keep the normal resampler
     * finish, output padding and drain path for this logical end of stream. */
    if (b->snapshot.duration_known &&
        b->base_sample + b->snapshot.decoded_samples == b->total_samples) {
        state = FLAC__STREAM_DECODER_END_OF_STREAM;
    } else {
        rc = FLAC__stream_decoder_process_single(b->decoder);
        if (cancelled(b)) {
            cancel_close_output(b);
            return fail(b, MUSIC_BACKEND_CANCELLED, 0);
        }
        if (b->snapshot.state == MUSIC_BACKEND_ERROR) return -(int)b->snapshot.error;
        state = FLAC__stream_decoder_get_state(b->decoder);
        if (!rc) return fail(b, MUSIC_BACKEND_DECODE, (int)state);
    }
    if (state == FLAC__STREAM_DECODER_END_OF_STREAM) {
        if (b->snapshot.duration_known &&
            b->base_sample + b->snapshot.decoded_samples != b->total_samples)
            return fail(b, MUSIC_BACKEND_IO, 0);
        if (b->snapshot.sample_rate == 96000) {
            size_t out_frames = b->snapshot.channels == 2 ?
                music_resample_finish_stereo(b->resample, b->pcm) :
                music_resample_finish(&b->resample[0], b->pcm);
            b->pcm_bytes = out_frames * frame_bytes;
        }
        b->eof = true;
        b->snapshot.state = MUSIC_BACKEND_DRAINING;
    }
    return 1;
}

void music_decoder_snapshot(music_decoder_t *b, music_backend_snapshot_t *snapshot)
{
    if (!b || !snapshot) return;
    consume_events(b);
    if ((b->decoder) && b->snapshot.want_play)
        update_flac_position(b);
    *snapshot = b->snapshot;
}
