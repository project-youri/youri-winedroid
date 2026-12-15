/*
 * Android audio driver for mmdevapi, built directly on AAudio (NDK).
 *
 * No glibc/ALSA/Pulse layers: AAudio is the only thing between Wine and the
 * Android audio HAL.  Shared mode only (Android mixes for us); exclusive mode
 * is refused so applications fall back to shared.
 *
 * Model: a ring buffer owned by the driver is filled by the application
 * through GetBuffer/ReleaseBuffer.  The timer thread (a Wine thread blocked
 * in the unix call, so it may signal Wine events) pushes ring data into the
 * AAudio stream with non-blocking writes every period, and for capture pulls
 * from AAudio into the ring.  AAudio's own callback threads are not used,
 * because they are not Wine threads and could not call NtSetEvent.
 *
 * Copyright 2026 ProtonDroid contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <aaudio/AAudio.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "initguid.h"
#include "mmdeviceapi.h"
#include "audioclient.h"
#include "ksmedia.h"
#include "wine/debug.h"
#include "wine/unixlib.h"

#include "../mmdevapi/unixlib.h"

WINE_DEFAULT_DEBUG_CHANNEL(aaudio);

#define MAX_CHANNELS 8

static const REFERENCE_TIME def_period = 100000;  /* 10 ms */
static const REFERENCE_TIME min_period = 50000;   /* 5 ms  */

static ULONG_PTR zero_bits = 0;

struct aa_stream
{
    AAudioStream *aa;
    WAVEFORMATEX *fmt;
    DWORD flags;
    EDataFlow flow;
    HANDLE event;
    BOOL started, please_quit;
    REFERENCE_TIME period_rt;
    UINT32 period_frames, bufsize_frames, aa_bufsize_frames;
    UINT32 queued;              /* render: frames in ring not yet pushed; capture: frames ready to read */
    UINT32 rd_offs, wr_offs;    /* ring offsets in frames */
    UINT64 written_frames;      /* render: frames given by app; capture: frames consumed by app */
    UINT64 last_pos;
    UINT64 aa_pushed;           /* render: frames handed to AAudio since reset */
    int64_t aa_base_read;       /* AAudio framesRead at reset time */
    BYTE *ring, *tmp, *scratch;
    UINT32 tmp_frames;
    LONG32 getbuf_last;         /* <0 when tmp is used */
    float *vols;
    BOOL vols_set;
    pthread_mutex_t lock;
};

static inline struct aa_stream *handle_get_stream(stream_handle h)
{
    return (struct aa_stream *)(UINT_PTR)h;
}

static NTSTATUS aa_not_implemented(void *args)
{
    return STATUS_SUCCESS;
}

static inline NTSTATUS unlock_result(struct aa_stream *s, HRESULT *result, HRESULT value)
{
    *result = value;
    pthread_mutex_unlock(&s->lock);
    return STATUS_SUCCESS;
}

static inline INT64 muldiv64(INT64 a, INT64 b, INT64 c)
{
    return (a * b + c / 2) / c;
}

static BOOL is_float_fmt(const WAVEFORMATEX *fmt)
{
    const WAVEFORMATEXTENSIBLE *ex = (const WAVEFORMATEXTENSIBLE *)fmt;
    return fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
        (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && IsEqualGUID(&ex->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));
}

static BOOL is_pcm_fmt(const WAVEFORMATEX *fmt)
{
    const WAVEFORMATEXTENSIBLE *ex = (const WAVEFORMATEXTENSIBLE *)fmt;
    return fmt->wFormatTag == WAVE_FORMAT_PCM ||
        (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && IsEqualGUID(&ex->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM));
}

/* Returns AAUDIO_FORMAT_INVALID if AAudio cannot take this format. */
static aaudio_format_t aaudio_format_for(const WAVEFORMATEX *fmt)
{
    if (is_float_fmt(fmt)) return fmt->wBitsPerSample == 32 ? AAUDIO_FORMAT_PCM_FLOAT : AAUDIO_FORMAT_INVALID;
    if (is_pcm_fmt(fmt))
    {
        switch (fmt->wBitsPerSample)
        {
        case 16: return AAUDIO_FORMAT_PCM_I16;
        case 24: return AAUDIO_FORMAT_PCM_I24_PACKED;
        case 32: return AAUDIO_FORMAT_PCM_I32;
        }
    }
    return AAUDIO_FORMAT_INVALID;
}

static BOOL format_ok(const WAVEFORMATEX *fmt)
{
    if (!fmt) return FALSE;
    if (aaudio_format_for(fmt) == AAUDIO_FORMAT_INVALID) return FALSE;
    if (!fmt->nChannels || fmt->nChannels > MAX_CHANNELS) return FALSE;
    if (fmt->nSamplesPerSec < 8000 || fmt->nSamplesPerSec > 192000) return FALSE;
    return TRUE;
}

static NTSTATUS aa_process_attach(void *args)
{
#ifdef _WIN64
    if (NtCurrentTeb()->WowTebOffset)
    {
        SYSTEM_BASIC_INFORMATION info;
        NtQuerySystemInformation(SystemEmulationBasicInformation, &info, sizeof(info), NULL);
        zero_bits = (ULONG_PTR)info.HighestUserAddress | 0x7fffffff;
    }
#endif
    return STATUS_SUCCESS;
}

static NTSTATUS aa_main_loop(void *args)
{
    struct main_loop_params *params = args;
    NtSetEvent(params->event, NULL);
    return STATUS_SUCCESS;
}

static NTSTATUS aa_test_connect(void *args)
{
    struct test_connect_params *params = args;
    params->priority = Priority_Preferred;
    return STATUS_SUCCESS;
}

/* One virtual "default" endpoint per direction: Android does the routing. */
static NTSTATUS aa_get_endpoint_ids(void *args)
{
    static const WCHAR namesR[] = u"Android Speaker";
    static const WCHAR namesC[] = u"Android Microphone";
    struct get_endpoint_ids_params *params = args;
    const WCHAR *name = params->flow == eRender ? namesR : namesC;
    unsigned int name_len = (params->flow == eRender ? ARRAYSIZE(namesR) : ARRAYSIZE(namesC)), device_len = sizeof("default");
    unsigned int offset = sizeof(*params->endpoints);
    unsigned int needed = offset + name_len * sizeof(WCHAR) + ((device_len + 1) & ~1);

    params->num = 1;
    params->default_idx = 0;
    if (needed > params->size)
    {
        params->size = needed;
        params->result = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        return STATUS_SUCCESS;
    }
    params->endpoints[0].name = offset;
    memcpy((char *)params->endpoints + offset, name, name_len * sizeof(WCHAR));
    offset += name_len * sizeof(WCHAR);
    params->endpoints[0].device = offset;
    memcpy((char *)params->endpoints + offset, "default", device_len);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static WAVEFORMATEX *clone_format(const WAVEFORMATEX *fmt)
{
    WAVEFORMATEX *ret;
    size_t size;

    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) size = sizeof(WAVEFORMATEXTENSIBLE);
    else size = sizeof(WAVEFORMATEX);
    if (!(ret = malloc(size))) return NULL;
    memcpy(ret, fmt, size);
    ret->cbSize = size - sizeof(WAVEFORMATEX);
    return ret;
}

static void silence(struct aa_stream *s, BYTE *buf, UINT32 frames)
{
    memset(buf, s->fmt->wBitsPerSample == 8 ? 128 : 0, (size_t)frames * s->fmt->nBlockAlign);
}

static void free_vm(BYTE **p)
{
    SIZE_T size = 0;
    if (!*p) return;
    NtFreeVirtualMemory(GetCurrentProcess(), (void **)p, &size, MEM_RELEASE);
    *p = NULL;
}

static BYTE *alloc_vm(SIZE_T size)
{
    BYTE *p = NULL;
    if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&p, zero_bits, &size, MEM_COMMIT, PAGE_READWRITE))
        return NULL;
    return p;
}

static NTSTATUS aa_create_stream(void *args)
{
    struct create_stream_params *params = args;
    const WAVEFORMATEX *fmt = params->fmt;
    AAudioStreamBuilder *builder = NULL;
    struct aa_stream *s;
    aaudio_result_t r;
    REFERENCE_TIME duration;

    *params->stream = 0;
    if (params->share != AUDCLNT_SHAREMODE_SHARED)
    {
        params->result = AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED;
        return STATUS_SUCCESS;
    }
    if (!format_ok(fmt))
    {
        params->result = AUDCLNT_E_UNSUPPORTED_FORMAT;
        return STATUS_SUCCESS;
    }
    if (!(s = calloc(1, sizeof(*s))))
    {
        params->result = E_OUTOFMEMORY;
        return STATUS_SUCCESS;
    }
    pthread_mutex_init(&s->lock, NULL);
    s->flow = params->flow;
    s->flags = params->flags;

    if (!(s->fmt = clone_format(fmt)) || !(s->vols = malloc(fmt->nChannels * sizeof(float))))
    {
        params->result = E_OUTOFMEMORY;
        goto fail;
    }
    for (UINT32 i = 0; i < fmt->nChannels; i++) s->vols[i] = 1.0f;

    s->period_rt = params->period ? max(params->period, min_period) : def_period;
    duration = max(params->duration, s->period_rt * 2);
    s->period_frames = muldiv64(fmt->nSamplesPerSec, s->period_rt, 10000000);
    s->bufsize_frames = muldiv64(fmt->nSamplesPerSec, duration, 10000000);

    if ((r = AAudio_createStreamBuilder(&builder)) != AAUDIO_OK)
    {
        ERR("AAudio_createStreamBuilder: %s\n", AAudio_convertResultToText(r));
        params->result = AUDCLNT_E_ENDPOINT_CREATE_FAILED;
        goto fail;
    }
    AAudioStreamBuilder_setDirection(builder, params->flow == eRender ? AAUDIO_DIRECTION_OUTPUT : AAUDIO_DIRECTION_INPUT);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setSampleRate(builder, fmt->nSamplesPerSec);
    AAudioStreamBuilder_setChannelCount(builder, fmt->nChannels);
    AAudioStreamBuilder_setFormat(builder, aaudio_format_for(fmt));
    if (params->flow == eRender) AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_GAME);

    r = AAudioStreamBuilder_openStream(builder, &s->aa);
    AAudioStreamBuilder_delete(builder);
    if (r != AAUDIO_OK)
    {
        ERR("openStream failed: %s\n", AAudio_convertResultToText(r));
        params->result = r == AAUDIO_ERROR_NO_SERVICE ? AUDCLNT_E_SERVICE_NOT_RUNNING : AUDCLNT_E_ENDPOINT_CREATE_FAILED;
        s->aa = NULL;
        goto fail;
    }
    if (params->flow == eRender)
    {
        /* Two bursts: the smallest buffer that does not underrun on a busy CPU. */
        int32_t burst = AAudioStream_getFramesPerBurst(s->aa);
        AAudioStream_setBufferSizeInFrames(s->aa, burst * 2);
    }
    s->aa_bufsize_frames = AAudioStream_getBufferSizeInFrames(s->aa);

    if (!(s->ring = alloc_vm((SIZE_T)s->bufsize_frames * fmt->nBlockAlign)) ||
        !(s->scratch = alloc_vm((SIZE_T)s->bufsize_frames * fmt->nBlockAlign)))
    {
        params->result = E_OUTOFMEMORY;
        goto fail;
    }
    silence(s, s->ring, s->bufsize_frames);

    *params->channel_count = fmt->nChannels;
    *params->stream = (UINT_PTR)s;
    params->result = S_OK;
    return STATUS_SUCCESS;

fail:
    if (s->aa) AAudioStream_close(s->aa);
    free_vm(&s->ring);
    free_vm(&s->scratch);
    free(s->fmt);
    free(s->vols);
    pthread_mutex_destroy(&s->lock);
    free(s);
    return STATUS_SUCCESS;
}

static NTSTATUS aa_release_stream(void *args)
{
    struct release_stream_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);

    if (params->timer_thread)
    {
        s->please_quit = TRUE;
        NtWaitForSingleObject(params->timer_thread, FALSE, NULL);
        NtClose(params->timer_thread);
    }
    AAudioStream_requestStop(s->aa);
    AAudioStream_close(s->aa);
    free_vm(&s->ring);
    free_vm(&s->tmp);
    free_vm(&s->scratch);
    free(s->fmt);
    free(s->vols);
    pthread_mutex_destroy(&s->lock);
    free(s);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

/* Frames given to AAudio but not yet played. */
static UINT32 inflight_frames(struct aa_stream *s)
{
    int64_t played = AAudioStream_getFramesRead(s->aa) - s->aa_base_read;
    if (played < 0) played = 0;
    if (played > (int64_t)s->aa_pushed) played = s->aa_pushed;
    return s->aa_pushed - played;
}

static UINT32 held_frames(struct aa_stream *s)
{
    return s->flow == eRender ? s->queued + inflight_frames(s) : s->queued;
}

static void apply_volume(struct aa_stream *s, BYTE *buf, UINT32 frames)
{
    UINT32 ch = s->fmt->nChannels, i, c;
    BOOL unity = TRUE;

    for (c = 0; c < ch; c++) if (s->vols[c] != 1.0f) { unity = FALSE; break; }
    if (unity) return;

    if (is_float_fmt(s->fmt))
    {
        float *p = (float *)buf;
        for (i = 0; i < frames; i++) for (c = 0; c < ch; c++) *p++ *= s->vols[c];
    }
    else if (s->fmt->wBitsPerSample == 16)
    {
        short *p = (short *)buf;
        for (i = 0; i < frames; i++) for (c = 0; c < ch; c++, p++) *p = (short)(*p * s->vols[c]);
    }
    else if (s->fmt->wBitsPerSample == 32)
    {
        INT32 *p = (INT32 *)buf;
        for (i = 0; i < frames; i++) for (c = 0; c < ch; c++, p++) *p = (INT32)(*p * (double)s->vols[c]);
    }
    else if (s->fmt->wBitsPerSample == 24)
    {
        BYTE *p = buf;
        for (i = 0; i < frames; i++) for (c = 0; c < ch; c++, p += 3)
        {
            INT32 v = (p[0] | (p[1] << 8) | ((INT8)p[2] << 16));
            v = (INT32)(v * (double)s->vols[c]);
            p[0] = v; p[1] = v >> 8; p[2] = v >> 16;
        }
    }
}

/* Push queued ring data to AAudio, never blocking. */
static void render_push(struct aa_stream *s)
{
    UINT32 bpf = s->fmt->nBlockAlign;

    while (s->queued)
    {
        UINT32 n = min(s->queued, s->bufsize_frames - s->rd_offs);
        const void *src = s->ring + (size_t)s->rd_offs * bpf;
        aaudio_result_t r;

        if (s->vols_set)
        {
            memcpy(s->scratch, src, (size_t)n * bpf);
            apply_volume(s, s->scratch, n);
            src = s->scratch;
        }
        r = AAudioStream_write(s->aa, src, n, 0);
        if (r <= 0) break;   /* full (0) or error (<0): retry next period */
        s->rd_offs = (s->rd_offs + r) % s->bufsize_frames;
        s->queued -= r;
        s->aa_pushed += r;
        if ((UINT32)r < n) break;
    }
}

static void capture_pull(struct aa_stream *s)
{
    UINT32 bpf = s->fmt->nBlockAlign;

    for (;;)
    {
        UINT32 space = s->bufsize_frames - s->queued;
        UINT32 n = min(space, s->bufsize_frames - s->wr_offs);
        aaudio_result_t r;

        if (!n) break;
        r = AAudioStream_read(s->aa, s->ring + (size_t)s->wr_offs * bpf, n, 0);
        if (r <= 0) break;
        s->wr_offs = (s->wr_offs + r) % s->bufsize_frames;
        s->queued += r;
        if ((UINT32)r < n) break;
    }
}

static NTSTATUS aa_start(void *args)
{
    struct start_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    aaudio_result_t r;

    pthread_mutex_lock(&s->lock);
    if ((s->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) && !s->event)
        return unlock_result(s, &params->result, AUDCLNT_E_EVENTHANDLE_NOT_SET);
    if (s->started)
        return unlock_result(s, &params->result, AUDCLNT_E_NOT_STOPPED);

    if (s->flow == eRender) render_push(s);
    if ((r = AAudioStream_requestStart(s->aa)) != AAUDIO_OK)
    {
        ERR("requestStart: %s\n", AAudio_convertResultToText(r));
        return unlock_result(s, &params->result, r == AAUDIO_ERROR_DISCONNECTED ?
                             AUDCLNT_E_DEVICE_INVALIDATED : E_FAIL);
    }
    s->started = TRUE;
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_stop(void *args)
{
    struct stop_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);

    pthread_mutex_lock(&s->lock);
    if (!s->started)
        return unlock_result(s, &params->result, S_FALSE);
    /* Pause (not stop) so in-flight render data resumes on the next Start. */
    if (s->flow == eRender) AAudioStream_requestPause(s->aa);
    else AAudioStream_requestStop(s->aa);
    s->started = FALSE;
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_reset(void *args)
{
    struct reset_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);

    pthread_mutex_lock(&s->lock);
    if (s->started)
        return unlock_result(s, &params->result, AUDCLNT_E_NOT_STOPPED);
    if (s->getbuf_last)
        return unlock_result(s, &params->result, AUDCLNT_E_BUFFER_OPERATION_PENDING);

    if (s->flow == eRender)
    {
        /* Best effort: flush is only legal when paused.  Whatever AAudio keeps
         * is excluded from our accounting by moving the base to framesWritten. */
        AAudioStream_requestFlush(s->aa);
        s->aa_base_read = AAudioStream_getFramesWritten(s->aa);
        s->aa_pushed = 0;
        s->written_frames = 0;
        s->last_pos = 0;
    }
    else
        s->written_frames += s->queued;
    s->queued = 0;
    s->rd_offs = s->wr_offs = 0;
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_timer_loop(void *args)
{
    struct timer_loop_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    LARGE_INTEGER delay, next, now;
    int adjust;
    unsigned int ticks = 0;

    pthread_mutex_lock(&s->lock);
    delay.QuadPart = -s->period_rt;
    NtQueryPerformanceCounter(&now, NULL);
    next.QuadPart = now.QuadPart + s->period_rt;

    while (!s->please_quit)
    {
        if (s->started)
        {
            if (s->flow == eRender) render_push(s);
            else capture_pull(s);
            if (s->event) NtSetEvent(s->event, NULL);
            /* about once a second: lets a +aaudio log show whether AAudio is really consuming the data */
            if (!(++ticks % 100))
                TRACE("%s: state %d, read %lld, written %lld, pushed %llu, queued %u, xruns %d\n",
                      s->flow == eRender ? "render" : "capture", (int)AAudioStream_getState(s->aa),
                      (long long)AAudioStream_getFramesRead(s->aa), (long long)AAudioStream_getFramesWritten(s->aa),
                      (unsigned long long)s->aa_pushed, (unsigned)s->queued, (int)AAudioStream_getXRunCount(s->aa));
        }
        pthread_mutex_unlock(&s->lock);
        NtDelayExecution(FALSE, &delay);
        pthread_mutex_lock(&s->lock);

        NtQueryPerformanceCounter(&now, NULL);
        adjust = next.QuadPart - now.QuadPart;
        if (adjust > s->period_rt / 2) adjust = s->period_rt / 2;
        else if (adjust < -s->period_rt / 2) adjust = -s->period_rt / 2;
        delay.QuadPart = -(s->period_rt + adjust);
        next.QuadPart += s->period_rt;
    }
    pthread_mutex_unlock(&s->lock);
    return STATUS_SUCCESS;
}

static BYTE *get_tmp(struct aa_stream *s, UINT32 frames)
{
    if (s->tmp_frames < frames)
    {
        free_vm(&s->tmp);
        s->tmp_frames = 0;
        if (!(s->tmp = alloc_vm((SIZE_T)frames * s->fmt->nBlockAlign))) return NULL;
        s->tmp_frames = frames;
    }
    return s->tmp;
}

static NTSTATUS aa_get_render_buffer(void *args)
{
    struct get_render_buffer_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    UINT32 frames = params->frames;

    pthread_mutex_lock(&s->lock);
    if (s->getbuf_last)
        return unlock_result(s, &params->result, AUDCLNT_E_OUT_OF_ORDER);
    if (!frames)
        return unlock_result(s, &params->result, S_OK);
    if (held_frames(s) + frames > s->bufsize_frames)
        return unlock_result(s, &params->result, AUDCLNT_E_BUFFER_TOO_LARGE);

    if (s->wr_offs + frames > s->bufsize_frames)
    {
        if (!(*params->data = get_tmp(s, frames)))
            return unlock_result(s, &params->result, E_OUTOFMEMORY);
        s->getbuf_last = -(LONG32)frames;
    }
    else
    {
        *params->data = s->ring + (size_t)s->wr_offs * s->fmt->nBlockAlign;
        s->getbuf_last = frames;
    }
    silence(s, *params->data, frames);
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_release_render_buffer(void *args)
{
    struct release_render_buffer_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    UINT32 frames = params->written_frames, bpf, chunk;
    BYTE *buf;

    pthread_mutex_lock(&s->lock);
    if (!frames)
    {
        s->getbuf_last = 0;
        return unlock_result(s, &params->result, S_OK);
    }
    if (!s->getbuf_last)
        return unlock_result(s, &params->result, AUDCLNT_E_OUT_OF_ORDER);
    if (frames > (UINT32)(s->getbuf_last >= 0 ? s->getbuf_last : -s->getbuf_last))
        return unlock_result(s, &params->result, AUDCLNT_E_INVALID_SIZE);

    bpf = s->fmt->nBlockAlign;
    buf = s->getbuf_last >= 0 ? s->ring + (size_t)s->wr_offs * bpf : s->tmp;
    if (params->flags & AUDCLNT_BUFFERFLAGS_SILENT) silence(s, buf, frames);
    if (s->getbuf_last < 0)
    {
        chunk = s->bufsize_frames - s->wr_offs;
        if (chunk > frames) chunk = frames;
        memcpy(s->ring + (size_t)s->wr_offs * bpf, buf, (size_t)chunk * bpf);
        if (frames > chunk) memcpy(s->ring, buf + (size_t)chunk * bpf, (size_t)(frames - chunk) * bpf);
    }
    s->wr_offs = (s->wr_offs + frames) % s->bufsize_frames;
    s->queued += frames;
    s->written_frames += frames;
    s->getbuf_last = 0;
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_get_capture_buffer(void *args)
{
    struct get_capture_buffer_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    UINT32 *frames = params->frames, bpf = s->fmt->nBlockAlign;

    pthread_mutex_lock(&s->lock);
    if (s->getbuf_last)
        return unlock_result(s, &params->result, AUDCLNT_E_OUT_OF_ORDER);
    if (s->queued < s->period_frames)
    {
        *frames = 0;
        return unlock_result(s, &params->result, AUDCLNT_S_BUFFER_EMPTY);
    }
    *frames = s->period_frames;
    if (s->rd_offs + *frames > s->bufsize_frames)
    {
        UINT32 first = s->bufsize_frames - s->rd_offs;
        if (!(*params->data = get_tmp(s, *frames)))
            return unlock_result(s, &params->result, E_OUTOFMEMORY);
        memcpy(s->tmp, s->ring + (size_t)s->rd_offs * bpf, (size_t)first * bpf);
        memcpy(s->tmp + (size_t)first * bpf, s->ring, (size_t)(*frames - first) * bpf);
    }
    else
        *params->data = s->ring + (size_t)s->rd_offs * bpf;
    s->getbuf_last = *frames;
    *params->flags = 0;
    if (params->devpos) *params->devpos = s->written_frames;
    if (params->qpcpos)
    {
        LARGE_INTEGER stamp, freq;
        NtQueryPerformanceCounter(&stamp, &freq);
        *params->qpcpos = (stamp.QuadPart * (INT64)10000000) / freq.QuadPart;
    }
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_release_capture_buffer(void *args)
{
    struct release_capture_buffer_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    UINT32 done = params->done;

    pthread_mutex_lock(&s->lock);
    if (!done)
    {
        s->getbuf_last = 0;
        return unlock_result(s, &params->result, S_OK);
    }
    if (!s->getbuf_last)
        return unlock_result(s, &params->result, AUDCLNT_E_OUT_OF_ORDER);
    if ((UINT32)s->getbuf_last != done)
        return unlock_result(s, &params->result, AUDCLNT_E_INVALID_SIZE);
    s->written_frames += done;
    s->queued -= done;
    s->rd_offs = (s->rd_offs + done) % s->bufsize_frames;
    s->getbuf_last = 0;
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_is_format_supported(void *args)
{
    struct is_format_supported_params *params = args;

    if (params->share != AUDCLNT_SHAREMODE_SHARED) params->result = AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED;
    else params->result = format_ok(params->fmt_in) ? S_OK : AUDCLNT_E_UNSUPPORTED_FORMAT;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_get_mix_format(void *args)
{
    struct get_mix_format_params *params = args;
    WAVEFORMATEXTENSIBLE *fmt = params->fmt;

    fmt->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt->Format.nChannels = 2;
    fmt->Format.nSamplesPerSec = 48000;
    fmt->Format.wBitsPerSample = 32;
    fmt->Format.nBlockAlign = 8;
    fmt->Format.nAvgBytesPerSec = 48000 * 8;
    fmt->Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    fmt->Samples.wValidBitsPerSample = 32;
    fmt->dwChannelMask = params->flow == eRender ? KSAUDIO_SPEAKER_STEREO : KSAUDIO_SPEAKER_MONO;
    fmt->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    if (params->flow == eCapture)
    {
        fmt->Format.nChannels = 1;
        fmt->Format.nBlockAlign = 4;
        fmt->Format.nAvgBytesPerSec = 48000 * 4;
    }
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_get_device_period(void *args)
{
    struct get_device_period_params *params = args;
    if (params->def_period) *params->def_period = def_period;
    if (params->min_period) *params->min_period = min_period;
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_get_buffer_size(void *args)
{
    struct get_buffer_size_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    pthread_mutex_lock(&s->lock);
    *params->frames = s->bufsize_frames;
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_get_latency(void *args)
{
    struct get_latency_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    pthread_mutex_lock(&s->lock);
    *params->latency = muldiv64(s->aa_bufsize_frames, 10000000, s->fmt->nSamplesPerSec) + s->period_rt;
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_get_current_padding(void *args)
{
    struct get_current_padding_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    pthread_mutex_lock(&s->lock);
    *params->padding = held_frames(s);
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_get_next_packet_size(void *args)
{
    struct get_next_packet_size_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    pthread_mutex_lock(&s->lock);
    *params->frames = s->queued < s->period_frames ? 0 : s->period_frames;
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_get_frequency(void *args)
{
    struct get_frequency_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    pthread_mutex_lock(&s->lock);
    *params->freq = (UINT64)s->fmt->nSamplesPerSec * s->fmt->nBlockAlign; /* shared mode: bytes */
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_get_position(void *args)
{
    struct get_position_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    UINT64 pos;

    if (params->device)
    {
        params->result = E_NOTIMPL;
        return STATUS_SUCCESS;
    }
    pthread_mutex_lock(&s->lock);
    if (s->flow == eRender)
        pos = s->written_frames - held_frames(s);   /* frames actually played, from AAudio's own clock */
    else
        pos = s->written_frames + s->queued;
    if (pos < s->last_pos) pos = s->last_pos;       /* monotonic */
    else s->last_pos = pos;
    *params->pos = pos * s->fmt->nBlockAlign;
    if (params->qpctime)
    {
        LARGE_INTEGER stamp, freq;
        NtQueryPerformanceCounter(&stamp, &freq);
        *params->qpctime = (stamp.QuadPart * (INT64)10000000) / freq.QuadPart;
    }
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_set_volumes(void *args)
{
    struct set_volumes_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    unsigned int i;

    pthread_mutex_lock(&s->lock);
    for (i = 0; i < s->fmt->nChannels; i++)
        s->vols[i] = params->volumes[i] * params->session_volumes[i] * params->master_volume;
    s->vols_set = TRUE;
    pthread_mutex_unlock(&s->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS aa_set_event_handle(void *args)
{
    struct set_event_handle_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);

    pthread_mutex_lock(&s->lock);
    if (!(s->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK))
        return unlock_result(s, &params->result, AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED);
    if (s->event)
        return unlock_result(s, &params->result, HRESULT_FROM_WIN32(ERROR_INVALID_NAME));
    s->event = params->event;
    return unlock_result(s, &params->result, S_OK);
}

static NTSTATUS aa_is_started(void *args)
{
    struct is_started_params *params = args;
    struct aa_stream *s = handle_get_stream(params->stream);
    pthread_mutex_lock(&s->lock);
    return unlock_result(s, &params->result, s->started ? S_OK : S_FALSE);
}

static NTSTATUS aa_get_prop_value(void *args)
{
    struct get_prop_value_params *params = args;
    static const PROPERTYKEY devicepath_key =
    {
        {0xb3f8fa53, 0x0004, 0x438e, {0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc}}, 2
    };

    if (params->flow == eRender && IsEqualPropertyKey(*params->prop, devicepath_key))
    {
        /* PKEY_AudioEndpoint_PhysicalSpeakers is a different key; this one asks the
         * speaker mask for Android's default output: stereo. */
        params->value->vt = VT_UI4;
        params->value->ulVal = KSAUDIO_SPEAKER_STEREO;
        params->result = S_OK;
        return STATUS_SUCCESS;
    }
    params->result = E_NOTIMPL;
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    aa_process_attach,
    aa_not_implemented,
    aa_main_loop,
    aa_get_endpoint_ids,
    aa_create_stream,
    aa_release_stream,
    aa_start,
    aa_stop,
    aa_reset,
    aa_timer_loop,
    aa_get_render_buffer,
    aa_release_render_buffer,
    aa_get_capture_buffer,
    aa_release_capture_buffer,
    aa_is_format_supported,
    aa_not_implemented,   /* get_loopback_capture_device */
    aa_get_mix_format,
    aa_get_device_period,
    aa_get_buffer_size,
    aa_get_latency,
    aa_get_current_padding,
    aa_get_next_packet_size,
    aa_get_frequency,
    aa_get_position,
    aa_set_volumes,
    aa_set_event_handle,
    aa_not_implemented,   /* set_sample_rate */
    aa_test_connect,
    aa_is_started,
    aa_get_prop_value,
    aa_not_implemented,   /* midi_get_driver */
    aa_not_implemented,   /* midi_init */
    aa_not_implemented,   /* midi_release */
    aa_not_implemented,   /* midi_out_message */
    aa_not_implemented,   /* midi_in_message */
    aa_not_implemented,   /* midi_notify_wait */
    aa_not_implemented,   /* aux_message */
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == funcs_count);

#ifdef _WIN64

typedef UINT PTR32;

static NTSTATUS aa_wow64_main_loop(void *args)
{
    struct { PTR32 event; } *params32 = args;
    struct main_loop_params params = { .event = ULongToHandle(params32->event) };
    return aa_main_loop(&params);
}

static NTSTATUS aa_wow64_test_connect(void *args)
{
    struct { PTR32 name; enum driver_priority priority; } *params32 = args;
    struct test_connect_params params = { .name = ULongToPtr(params32->name) };
    aa_test_connect(&params);
    params32->priority = params.priority;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_get_endpoint_ids(void *args)
{
    struct
    {
        EDataFlow flow;
        PTR32 endpoints;
        unsigned int size;
        HRESULT result;
        unsigned int num;
        unsigned int default_idx;
    } *params32 = args;
    struct get_endpoint_ids_params params =
    {
        .flow = params32->flow,
        .endpoints = ULongToPtr(params32->endpoints),
        .size = params32->size
    };
    aa_get_endpoint_ids(&params);
    params32->size = params.size;
    params32->result = params.result;
    params32->num = params.num;
    params32->default_idx = params.default_idx;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_create_stream(void *args)
{
    struct
    {
        PTR32 name;
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        DWORD flags;
        REFERENCE_TIME duration;
        REFERENCE_TIME period;
        PTR32 fmt;
        HRESULT result;
        PTR32 channel_count;
        PTR32 stream;
    } *params32 = args;
    struct create_stream_params params =
    {
        .name = ULongToPtr(params32->name),
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .flags = params32->flags,
        .duration = params32->duration,
        .period = params32->period,
        .fmt = ULongToPtr(params32->fmt),
        .channel_count = ULongToPtr(params32->channel_count),
        .stream = ULongToPtr(params32->stream)
    };
    aa_create_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_release_stream(void *args)
{
    struct { stream_handle stream; PTR32 timer_thread; HRESULT result; } *params32 = args;
    struct release_stream_params params =
    {
        .stream = params32->stream,
        .timer_thread = ULongToHandle(params32->timer_thread)
    };
    aa_release_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_get_render_buffer(void *args)
{
    struct { stream_handle stream; UINT32 frames; HRESULT result; PTR32 data; } *params32 = args;
    BYTE *data = NULL;
    struct get_render_buffer_params params =
    {
        .stream = params32->stream,
        .frames = params32->frames,
        .data = &data
    };
    aa_get_render_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_get_capture_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 data;
        PTR32 frames;
        PTR32 flags;
        PTR32 devpos;
        PTR32 qpcpos;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_capture_buffer_params params =
    {
        .stream = params32->stream,
        .data = &data,
        .frames = ULongToPtr(params32->frames),
        .flags = ULongToPtr(params32->flags),
        .devpos = ULongToPtr(params32->devpos),
        .qpcpos = ULongToPtr(params32->qpcpos)
    };
    aa_get_capture_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_is_format_supported(void *args)
{
    struct { PTR32 device; EDataFlow flow; AUDCLNT_SHAREMODE share; PTR32 fmt_in; HRESULT result; } *params32 = args;
    struct is_format_supported_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .fmt_in = ULongToPtr(params32->fmt_in),
    };
    aa_is_format_supported(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_get_mix_format(void *args)
{
    struct { PTR32 device; EDataFlow flow; PTR32 fmt; HRESULT result; } *params32 = args;
    struct get_mix_format_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .fmt = ULongToPtr(params32->fmt)
    };
    aa_get_mix_format(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_get_device_period(void *args)
{
    struct { PTR32 device; EDataFlow flow; HRESULT result; PTR32 def_period; PTR32 min_period; } *params32 = args;
    struct get_device_period_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .def_period = ULongToPtr(params32->def_period),
        .min_period = ULongToPtr(params32->min_period),
    };
    aa_get_device_period(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_get_buffer_size(void *args)
{
    struct { stream_handle stream; HRESULT result; PTR32 frames; } *params32 = args;
    struct get_buffer_size_params params = { .stream = params32->stream, .frames = ULongToPtr(params32->frames) };
    aa_get_buffer_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_get_latency(void *args)
{
    struct { stream_handle stream; HRESULT result; PTR32 latency; } *params32 = args;
    struct get_latency_params params = { .stream = params32->stream, .latency = ULongToPtr(params32->latency) };
    aa_get_latency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_get_current_padding(void *args)
{
    struct { stream_handle stream; HRESULT result; PTR32 padding; } *params32 = args;
    struct get_current_padding_params params = { .stream = params32->stream, .padding = ULongToPtr(params32->padding) };
    aa_get_current_padding(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_get_next_packet_size(void *args)
{
    struct { stream_handle stream; HRESULT result; PTR32 frames; } *params32 = args;
    struct get_next_packet_size_params params = { .stream = params32->stream, .frames = ULongToPtr(params32->frames) };
    aa_get_next_packet_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_get_frequency(void *args)
{
    struct { stream_handle stream; HRESULT result; PTR32 freq; } *params32 = args;
    struct get_frequency_params params = { .stream = params32->stream, .freq = ULongToPtr(params32->freq) };
    aa_get_frequency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_get_position(void *args)
{
    struct { stream_handle stream; BOOL device; HRESULT result; PTR32 pos; PTR32 qpctime; } *params32 = args;
    struct get_position_params params =
    {
        .stream = params32->stream,
        .device = params32->device,
        .pos = ULongToPtr(params32->pos),
        .qpctime = ULongToPtr(params32->qpctime)
    };
    aa_get_position(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_set_volumes(void *args)
{
    struct { stream_handle stream; float master_volume; PTR32 volumes; PTR32 session_volumes; } *params32 = args;
    struct set_volumes_params params =
    {
        .stream = params32->stream,
        .master_volume = params32->master_volume,
        .volumes = ULongToPtr(params32->volumes),
        .session_volumes = ULongToPtr(params32->session_volumes),
    };
    return aa_set_volumes(&params);
}

static NTSTATUS aa_wow64_set_event_handle(void *args)
{
    struct { stream_handle stream; PTR32 event; HRESULT result; } *params32 = args;
    struct set_event_handle_params params =
    {
        .stream = params32->stream,
        .event = ULongToHandle(params32->event)
    };
    aa_set_event_handle(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aa_wow64_get_prop_value(void *args)
{
    struct propvariant32
    {
        WORD vt;
        WORD pad1, pad2, pad3;
        union { ULONG ulVal; PTR32 ptr; ULARGE_INTEGER uhVal; };
    } *value32;
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 guid;
        PTR32 prop;
        HRESULT result;
        PTR32 value;
        PTR32 buffer;
        PTR32 buffer_size;
    } *params32 = args;
    PROPVARIANT value;
    struct get_prop_value_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .guid = ULongToPtr(params32->guid),
        .prop = ULongToPtr(params32->prop),
        .value = &value,
        .buffer = ULongToPtr(params32->buffer),
        .buffer_size = ULongToPtr(params32->buffer_size)
    };
    aa_get_prop_value(&params);
    params32->result = params.result;
    if (SUCCEEDED(params.result))
    {
        value32 = ULongToPtr(params32->value);
        value32->vt = value.vt;
        if (value.vt == VT_UI4) value32->ulVal = value.ulVal;
    }
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    aa_process_attach,
    aa_not_implemented,
    aa_wow64_main_loop,
    aa_wow64_get_endpoint_ids,
    aa_wow64_create_stream,
    aa_wow64_release_stream,
    aa_start,
    aa_stop,
    aa_reset,
    aa_timer_loop,
    aa_wow64_get_render_buffer,
    aa_release_render_buffer,
    aa_wow64_get_capture_buffer,
    aa_release_capture_buffer,
    aa_wow64_is_format_supported,
    aa_not_implemented,
    aa_wow64_get_mix_format,
    aa_wow64_get_device_period,
    aa_wow64_get_buffer_size,
    aa_wow64_get_latency,
    aa_wow64_get_current_padding,
    aa_wow64_get_next_packet_size,
    aa_wow64_get_frequency,
    aa_wow64_get_position,
    aa_wow64_set_volumes,
    aa_wow64_set_event_handle,
    aa_not_implemented,
    aa_wow64_test_connect,
    aa_is_started,
    aa_wow64_get_prop_value,
    aa_not_implemented,
    aa_not_implemented,
    aa_not_implemented,
    aa_not_implemented,
    aa_not_implemented,
    aa_not_implemented,
    aa_not_implemented,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == funcs_count);

#endif /* _WIN64 */
