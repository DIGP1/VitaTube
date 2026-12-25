#include "video_player.h"
#include "http.h"
#include "log.h"
#include "../audio.h"
#include "../youtube/youtube.h"

#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gxm.h>
#include <mpv/stream_cb.h>

#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/sysmodule.h>
#include <psp2/gxm.h>
#include <psp2/io/fcntl.h>
#include <vita2d.h>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <locale.h>
#include <malloc.h>
#include <pthread.h>
#include <sys/stat.h>

/* ============================================================================
 * Topologia SMP de 3 nucleos para reproduccion fluida (Shorts + 720p 60fps Live/VOD):
 *   - Core 0 (prio 160): Exclusivo para UI + GXM + vita2d_swap_buffers (60 FPS)
 *   - Core 1 (prio 138): Hilo DMA de audio ao_vita (preempta cualquier decodificacion)
 *   - Core 1|2 (prio 154): Hilos de libmpv (vdec SceVideodec 60fps, adec AAC, demux)
 *   - Core 2 (prio 171..178): Descarga TLS libcurl, muxer MPEG-TS, JSON y JPEG
 * ============================================================================ */
int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                          void *(*start_routine)(void *), void *arg);
int __real_sceAudioOutOutput(int port, const void *buf);

int __wrap_sceAudioOutOutput(int port, const void *buf)
{
    static volatile SceUID s_boosted_audio_tid = -1;
    SceUID tid = sceKernelGetThreadId();
    if (tid >= 0 && tid != s_boosted_audio_tid) {
        s_boosted_audio_tid = tid;
        sceKernelChangeThreadPriority(tid, 138);
        sceKernelChangeThreadCpuAffinityMask(tid, SCE_KERNEL_CPU_MASK_USER_1);
    }
    return __real_sceAudioOutOutput(port, buf);
}

typedef struct {
    void *(*start_routine)(void *);
    void *arg;
} VitaPthreadTrampolineCtx;

static void *vita_pthread_trampoline(void *raw)
{
    VitaPthreadTrampolineCtx ctx = *(VitaPthreadTrampolineCtx *)raw;
    free(raw);

    SceUID tid = sceKernelGetThreadId();
    if (tid >= 0) {
        sceKernelChangeThreadPriority(tid, 154);
        if (sceKernelChangeThreadCpuAffinityMask(tid,
                SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2) < 0) {
            sceKernelChangeThreadCpuAffinityMask(tid, SCE_KERNEL_CPU_MASK_USER_1);
        }
    }
    return ctx.start_routine(ctx.arg);
}

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                          void *(*start_routine)(void *), void *arg)
{
    VitaPthreadTrampolineCtx *ctx =
        (VitaPthreadTrampolineCtx *)malloc(sizeof(VitaPthreadTrampolineCtx));
    if (!ctx) {
        return __real_pthread_create(thread, attr, start_routine, arg);
    }
    ctx->start_routine = start_routine;
    ctx->arg = arg;
    int rc = __real_pthread_create(thread, attr, vita_pthread_trampoline, ctx);
    if (rc != 0) {
        free(ctx);
    }
    return rc;
}

#define CACHE_STREAM_PATH "ux0:data/VitaTube/stream.mp4"
#define CACHE_AUDIO_PATH  "ux0:data/VitaTube/audio.m4a"
#define INITIAL_BUFFER_BYTES (512 * 1024)            /* 512 KB para MP4 progresivo */
#define INITIAL_BUFFER_BYTES_DASH (384 * 1024)       /* 384 KB para video DASH ftypdash */
#define INITIAL_BUFFER_BYTES_HLS (192 * 1024)        /* 192 KB para VOD <=720p30 desde RAM */
#define INITIAL_BUFFER_BYTES_HLS_SHORT (192 * 1024)  /* 192 KB en RAM (~0.1s) con IDR + PES de audio completos */
#define INITIAL_BUFFER_BYTES_HLS_LIVE (320 * 1024)   /* 320 KB (> probesize 192 KB) para arranque instantaneo en directos <=480p/720p30 */
#define INITIAL_BUFFER_BYTES_HLS_LIVE_720P60 (960 * 1024) /* 960 KB (~2 segs IDR+audio) cargados en <1s por 3 workers paralelos */
#define INITIAL_BUFFER_BYTES_HLS_720P60 (768 * 1024) /* 768 KB (~1 seg IDR+audio) en RAM sin contencion ux0: */
#define INITIAL_AUDIO_BUFFER_BYTES (128 * 1024)      /* 128 KB para audio AAC separado */

#define VTS_RAM_RING_SIZE   (24U * 1024U * 1024U)    /* Ventana circular de 24 MiB en RAM */
#define VTS_SPILL_THRESHOLD (18U * 1024U * 1024U)    /* Volcar a ux0: recien al superar 18 MiB en VOD largos */
#define VTS_SPILL_STEP      (256U * 1024U)           /* Bloques secuenciales de 256 KiB fuera del mutex */

typedef enum PlayerStage {
    PLAYER_STAGE_IDLE = 0,
    PLAYER_STAGE_DOWNLOADING,
    PLAYER_STAGE_PLAYING,
    PLAYER_STAGE_PAUSED,
    PLAYER_STAGE_FAILED,
    PLAYER_STAGE_FINISHED
} PlayerStage;

/* Instancias de libmpv y render GXM */
static mpv_handle *s_mpv = NULL;
static mpv_render_context *s_mpv_context = NULL;
static vita2d_texture *s_render_texture = NULL;
static mpv_gxm_fbo s_fbo;
static int s_flip_y = 1;
static mpv_render_param s_render_params[3];

/* Estados de control */
static VideoPlayerStatus s_status = VPLAYER_IDLE;
static PlayerStage s_stage = PLAYER_STAGE_IDLE;
static char s_current_url[4096] = {0};
static char s_current_audio_url[4096] = {0};
static int s_has_separate_audio = 0;
static char s_current_video_id[32] = {0};
static char s_error_msg[160] = {0};
static char s_mpv_fatal_err[160] = {0};
static char s_notice_msg[96] = {0};
static unsigned int s_notice_timer = 0;
static volatile int s_redraw_needed = 0;
static volatile int s_has_rendered_frame = 0;
static volatile int s_first_frame_logged = 0;
static volatile int s_file_loaded = 0;
static volatile int s_ui_audio_suspended = 0;
static unsigned int s_seek_grace_frames = 0;
static int s_has_queued_seek = 0;
static uint64_t s_queued_seek_ms = 0;
static unsigned int s_seek_debounce_frames = 0;

static uint64_t s_current_time_ms = 0;
static uint64_t s_duration_ms = 0;
static uint64_t s_pending_seek_ms = 0;
static unsigned int s_current_volume = 80;
static int s_loop_enabled = 0;
static int s_obs_seeking = 0;
static int s_obs_eof = 0;
static int s_obs_paused = 0;
static int s_obs_paused_for_cache = 0;
static int s_obs_core_idle = 0;
static volatile int s_vts_waiting_buffer = 0;
static volatile uint64_t s_vts_read_pos = 0;
static unsigned int s_frames_without_render = 0;

/* Hilos de descarga progresiva (video + audio opcional DASH) */
static SceUID s_download_thread_id = -1;
static volatile int s_download_stop = 0;
static volatile int s_download_completed = 0;
static volatile int s_download_result = 0;
static volatile unsigned int s_bytes_downloaded = 0;

static SceUID s_audio_thread_id = -1;
static volatile int s_audio_completed = 0;
static volatile int s_audio_result = 0;
static volatile unsigned int s_audio_bytes_downloaded = 0;

/* Contexto por instancia abierta de protocolo vts:// (soporta vts://stream y vts://audio en paralelo) */
typedef struct VtsHandle {
    int is_audio;
    SceUID fd;
    int64_t pos;
    int64_t fd_pos;
    uint32_t gen;
    volatile int cancelled;
} VtsHandle;

static SceUID s_io_mutex = -1;
static volatile uint32_t s_vts_gen = 1;
static int s_keep_paused_on_reload = 0;

typedef struct {
    uint8_t *mem;
    uint8_t *spill_scratch;
    uint64_t total_written;
    uint64_t ring_start;
    uint64_t disk_spilled;
    SceUID   spill_fd;
    int      is_live;
    int      spill_failed;
} VtsRamRing;

static VtsRamRing s_vts_ring = { NULL, NULL, 0, 0, 0, -1, 0, 0 };

static void vts_ring_copy_out(uint64_t offset, void *dst, size_t len)
{
    size_t phys = (size_t)(offset % (uint64_t)VTS_RAM_RING_SIZE);
    size_t first = (size_t)VTS_RAM_RING_SIZE - phys;
    if (len <= first) {
        memcpy(dst, s_vts_ring.mem + phys, len);
    } else {
        memcpy(dst, s_vts_ring.mem + phys, first);
        memcpy((uint8_t *)dst + first, s_vts_ring.mem, len - first);
    }
}

static void vts_ring_copy_in(uint64_t offset, const void *src, size_t len)
{
    size_t phys = (size_t)(offset % (uint64_t)VTS_RAM_RING_SIZE);
    size_t first = (size_t)VTS_RAM_RING_SIZE - phys;
    if (len <= first) {
        memcpy(s_vts_ring.mem + phys, src, len);
    } else {
        memcpy(s_vts_ring.mem + phys, src, first);
        memcpy(s_vts_ring.mem, (const uint8_t *)src + first, len - first);
    }
}

static void vts_ring_reset(void)
{
    SceUID old_fd = -1;
    if (s_io_mutex >= 0) sceKernelLockMutex(s_io_mutex, 1, NULL);
    s_vts_ring.total_written = 0;
    s_vts_ring.ring_start = 0;
    s_vts_ring.disk_spilled = 0;
    s_vts_ring.is_live = 0;
    s_vts_ring.spill_failed = 0;
    old_fd = s_vts_ring.spill_fd;
    s_vts_ring.spill_fd = -1;
    if (s_io_mutex >= 0) sceKernelUnlockMutex(s_io_mutex, 1);
    if (old_fd >= 0) {
        sceIoClose(old_fd);
    }
}

static size_t vts_ring_write_cb(void *userp, const void *data, size_t len, int is_live)
{
    (void)userp;
    if (!data || len == 0 || !s_vts_ring.mem) return 0;
    if (s_download_stop) return 0;

    const uint8_t *src = (const uint8_t *)data;
    size_t remaining = len;

    while (remaining > 0) {
        if (s_download_stop) return 0;
        size_t chunk = (remaining > (size_t)VTS_SPILL_STEP) ? (size_t)VTS_SPILL_STEP : remaining;

        /* En VODs largos (> 18 MiB), volcar gradualmente los bloques mas viejos a ux0:
         * fuera de s_io_mutex antes de que la ventana circular de 24 MiB los sobreescriba.
         * Shorts (< 18 MiB), directos en vivo y los primeros ~30s de 720p60 hacen 0 I/O en ux0:. */
        if (!is_live && !s_vts_ring.spill_failed && s_vts_ring.spill_scratch) {
            uint64_t cur_total = 0;
            uint64_t cur_spilled = 0;
            if (s_io_mutex >= 0) sceKernelLockMutex(s_io_mutex, 1, NULL);
            cur_total = s_vts_ring.total_written;
            cur_spilled = s_vts_ring.disk_spilled;
            if (s_io_mutex >= 0) sceKernelUnlockMutex(s_io_mutex, 1);

            uint64_t after_write = cur_total + (uint64_t)chunk;
            uint64_t target_spilled = 0;
            if (after_write > (uint64_t)VTS_RAM_RING_SIZE) {
                target_spilled = after_write - (12ULL * 1024ULL * 1024ULL);
            } else if (after_write > (uint64_t)VTS_SPILL_THRESHOLD) {
                target_spilled = (after_write - (uint64_t)VTS_SPILL_THRESHOLD) * 2ULL;
            }
            if (target_spilled > cur_total) {
                target_spilled = cur_total;
            }

            if (cur_spilled < target_spilled && s_vts_ring.spill_fd < 0) {
                mkdir("ux0:data/VitaTube", 0777);
                s_vts_ring.spill_fd = sceIoOpen(CACHE_STREAM_PATH,
                                                SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
                if (s_vts_ring.spill_fd < 0) {
                    s_vts_ring.spill_failed = 1;
                }
            }

            while (!s_download_stop && !s_vts_ring.spill_failed && s_vts_ring.spill_fd >= 0) {
                size_t to_spill = 0;
                if (s_io_mutex >= 0) sceKernelLockMutex(s_io_mutex, 1, NULL);
                if (s_vts_ring.disk_spilled < target_spilled &&
                    s_vts_ring.disk_spilled >= s_vts_ring.ring_start &&
                    s_vts_ring.disk_spilled < s_vts_ring.total_written) {
                    uint64_t diff = target_spilled - s_vts_ring.disk_spilled;
                    to_spill = (diff > (uint64_t)VTS_SPILL_STEP) ? (size_t)VTS_SPILL_STEP : (size_t)diff;
                    uint64_t avail_ram = s_vts_ring.total_written - s_vts_ring.disk_spilled;
                    if ((uint64_t)to_spill > avail_ram) to_spill = (size_t)avail_ram;
                    if (to_spill > 0) {
                        vts_ring_copy_out(s_vts_ring.disk_spilled, s_vts_ring.spill_scratch, to_spill);
                    }
                }
                if (s_io_mutex >= 0) sceKernelUnlockMutex(s_io_mutex, 1);

                if (to_spill == 0) break;

                int wr = sceIoWrite(s_vts_ring.spill_fd, s_vts_ring.spill_scratch, to_spill);
                if (wr <= 0) {
                    s_vts_ring.spill_failed = 1;
                    break;
                }
                if (s_io_mutex >= 0) sceKernelLockMutex(s_io_mutex, 1, NULL);
                s_vts_ring.disk_spilled += (uint64_t)wr;
                if (s_io_mutex >= 0) sceKernelUnlockMutex(s_io_mutex, 1);
            }
        }

        if (s_io_mutex >= 0) sceKernelLockMutex(s_io_mutex, 1, NULL);
        s_vts_ring.is_live = is_live ? 1 : 0;
        uint64_t new_total = s_vts_ring.total_written + (uint64_t)chunk;
        uint64_t new_start = (new_total > (uint64_t)VTS_RAM_RING_SIZE)
            ? (new_total - (uint64_t)VTS_RAM_RING_SIZE) : 0;
        s_vts_ring.ring_start = new_start;
        vts_ring_copy_in(s_vts_ring.total_written, src, chunk);
        s_vts_ring.total_written = new_total;
        s_bytes_downloaded = (new_total > 0xFFFFFF00ULL) ? 0xFFFFFF00U : (unsigned int)new_total;
        if (s_io_mutex >= 0) sceKernelUnlockMutex(s_io_mutex, 1);

        src += chunk;
        remaining -= chunk;
    }

    return len;
}

static void set_player_error(const char *msg)
{
    if (msg && msg[0]) {
        strncpy(s_error_msg, msg, sizeof(s_error_msg) - 1);
        s_error_msg[sizeof(s_error_msg) - 1] = '\0';
    } else {
        snprintf(s_error_msg, sizeof(s_error_msg), "Error al reproducir el video");
    }
    s_stage = PLAYER_STAGE_FAILED;
    s_status = VPLAYER_ERROR;
}

static void set_player_notice(const char *msg, unsigned int frames)
{
    if (msg && msg[0]) {
        strncpy(s_notice_msg, msg, sizeof(s_notice_msg) - 1);
        s_notice_msg[sizeof(s_notice_msg) - 1] = '\0';
        s_notice_timer = frames;
    } else {
        s_notice_msg[0] = '\0';
        s_notice_timer = 0;
    }
}

static void log_mem_stats(const char *tag)
{
    struct mallinfo mi = mallinfo();
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetFreeMemorySize(&info) < 0) {
        memset(&info, 0, sizeof(info));
    }
    vt_log(VT_LOG_DEBUG,
           "[Mem:%s] arena=%u used=%u free=%u | user=%d cdram=%d",
           tag ? tag : "?",
           (unsigned int)mi.arena,
           (unsigned int)mi.uordblks,
           (unsigned int)mi.fordblks,
           info.size_user,
           info.size_cdram);
}

static int64_t vts_read_fn(void *cookie, char *buf, uint64_t nbytes)
{
    VtsHandle *h = (VtsHandle *)cookie;
    if (!h || !buf || nbytes == 0) return 0;
    if (s_download_stop || h->cancelled || h->gen != s_vts_gen) return 0;

    /* Ruta principal zero-disk: lectura directa desde el Ring Buffer en RAM de 24 MiB */
    if (!h->is_audio && s_vts_ring.mem) {
        int wait_loops = 0;
        while (!s_download_stop && !h->cancelled && h->gen == s_vts_gen) {
            uint64_t total_w = 0;
            uint64_t r_start = 0;
            uint64_t d_spill = 0;
            int is_live = 0;
            int spill_failed = 0;

            if (s_io_mutex >= 0) sceKernelLockMutex(s_io_mutex, 1, NULL);
            total_w = s_vts_ring.total_written;
            r_start = s_vts_ring.ring_start;
            d_spill = s_vts_ring.disk_spilled;
            is_live = s_vts_ring.is_live;
            spill_failed = s_vts_ring.spill_failed;

            if (h->pos >= 0 && (uint64_t)h->pos < total_w) {
                uint64_t upos = (uint64_t)h->pos;
                if (upos >= r_start) {
                    uint64_t avail = total_w - upos;
                    size_t to_read = (nbytes < avail) ? (size_t)nbytes : (size_t)avail;
                    vts_ring_copy_out(upos, buf, to_read);
                    if (s_io_mutex >= 0) sceKernelUnlockMutex(s_io_mutex, 1);

                    s_vts_waiting_buffer = 0;
                    h->pos += (int64_t)to_read;
                    s_vts_read_pos = (uint64_t)h->pos;
                    return (int64_t)to_read;
                }

                if (!is_live && !spill_failed && upos < d_spill) {
                    uint64_t disk_avail = d_spill - upos;
                    size_t to_read = (nbytes < disk_avail) ? (size_t)nbytes : (size_t)disk_avail;
                    if (s_io_mutex >= 0) sceKernelUnlockMutex(s_io_mutex, 1);

                    if (h->fd < 0) {
                        h->fd = sceIoOpen(CACHE_STREAM_PATH, SCE_O_RDONLY, 0);
                        if (h->fd < 0) {
                            s_vts_waiting_buffer = 0;
                            return -1;
                        }
                        h->fd_pos = 0;
                    }
                    if (h->fd_pos != h->pos) {
                        if (sceIoLseek(h->fd, (SceOff)h->pos, SCE_SEEK_SET) < 0) {
                            s_vts_waiting_buffer = 0;
                            return -1;
                        }
                        h->fd_pos = h->pos;
                    }
                    int r = sceIoRead(h->fd, buf, to_read);
                    if (r > 0) {
                        s_vts_waiting_buffer = 0;
                        h->pos += (int64_t)r;
                        h->fd_pos += (int64_t)r;
                        s_vts_read_pos = (uint64_t)h->pos;
                        return (int64_t)r;
                    }
                    if (r < 0) {
                        s_vts_waiting_buffer = 0;
                        return -1;
                    }
                } else {
                    /* En directos continuos tras pausa larga, re-sincronizar al paquete TS (0x47) mas antiguo en RAM */
                    uint64_t sync_pos = r_start;
                    while (sync_pos + 188ULL <= total_w &&
                           s_vts_ring.mem[sync_pos % (uint64_t)VTS_RAM_RING_SIZE] != 0x47) {
                        sync_pos++;
                    }
                    h->pos = (int64_t)sync_pos;
                    if (s_io_mutex >= 0) sceKernelUnlockMutex(s_io_mutex, 1);
                    continue;
                }
            } else {
                if (s_io_mutex >= 0) sceKernelUnlockMutex(s_io_mutex, 1);
            }

            if (s_download_completed) {
                s_vts_waiting_buffer = 0;
                if (s_download_result <= 0 || total_w == 0) {
                    return -1;
                }
                return 0;
            }
            if (s_download_stop || h->cancelled || h->gen != s_vts_gen) {
                s_vts_waiting_buffer = 0;
                return 0;
            }
            wait_loops++;
            if (wait_loops >= 6) s_vts_waiting_buffer = 1;
            sceKernelDelayThread(8 * 1000); /* 8 ms */
        }
        s_vts_waiting_buffer = 0;
        return 0;
    }

    const char *path = h->is_audio ? CACHE_AUDIO_PATH : CACHE_STREAM_PATH;
    volatile unsigned int *bytes_ptr = h->is_audio ? &s_audio_bytes_downloaded : &s_bytes_downloaded;
    volatile int *completed_ptr = h->is_audio ? &s_audio_completed : &s_download_completed;
    volatile int *result_ptr = h->is_audio ? &s_audio_result : &s_download_result;

    /* Si el lector alcanza el frente de bytes descargados, esperar datos nuevos */
    int wait_loops = 0;
    while (1) {
        unsigned int avail_bytes = *bytes_ptr;
        if (h->pos < (int64_t)avail_bytes) {
            if (h->fd < 0) {
                h->fd = sceIoOpen(path, SCE_O_RDONLY, 0);
                if (h->fd < 0) {
                    if (!h->is_audio) s_vts_waiting_buffer = 0;
                    return -1;
                }
                h->fd_pos = 0;
            }

            int64_t avail = (int64_t)(*bytes_ptr) - h->pos;
            if (avail > 0) {
                size_t to_read = (nbytes < (uint64_t)avail) ? (size_t)nbytes : (size_t)avail;
                if (h->fd_pos != h->pos) {
                    if (sceIoLseek(h->fd, (SceOff)h->pos, SCE_SEEK_SET) < 0) {
                        if (!h->is_audio) s_vts_waiting_buffer = 0;
                        return -1;
                    }
                    h->fd_pos = h->pos;
                }
                int r = sceIoRead(h->fd, buf, to_read);
                if (r > 0) {
                    if (!h->is_audio) s_vts_waiting_buffer = 0;
                    h->pos += (int64_t)r;
                    h->fd_pos += (int64_t)r;
                    if (!h->is_audio) s_vts_read_pos = (uint64_t)h->pos;
                    return (int64_t)r;
                }
                if (r < 0) {
                    if (!h->is_audio) s_vts_waiting_buffer = 0;
                    return -1;
                }
                if (*completed_ptr) {
                    if (!h->is_audio) s_vts_waiting_buffer = 0;
                    return 0;
                }
                if (s_download_stop || h->cancelled || h->gen != s_vts_gen) {
                    if (!h->is_audio) s_vts_waiting_buffer = 0;
                    return 0;
                }
                wait_loops++;
                if (!h->is_audio && wait_loops >= 4) s_vts_waiting_buffer = 1;
                sceKernelDelayThread(10 * 1000);
                continue;
            }
        }
        if (*completed_ptr) {
            if (!h->is_audio) s_vts_waiting_buffer = 0;
            if (*result_ptr <= 0 || avail_bytes == 0) {
                return -1;
            }
            return 0; /* Fin de archivo real */
        }
        if (s_download_stop || h->cancelled || h->gen != s_vts_gen) {
            if (!h->is_audio) s_vts_waiting_buffer = 0;
            return 0;
        }
        wait_loops++;
        if (!h->is_audio && wait_loops >= 4) s_vts_waiting_buffer = 1;
        sceKernelDelayThread(10 * 1000);
    }
}

static int64_t vts_seek_fn(void *cookie, int64_t offset)
{
    VtsHandle *h = (VtsHandle *)cookie;
    if (!h || offset < 0) return MPV_ERROR_UNSUPPORTED;

    if (!h->is_audio && s_vts_ring.mem) {
        uint64_t total_w = 0;
        uint64_t r_start = 0;
        uint64_t d_spill = 0;
        if (s_io_mutex >= 0) sceKernelLockMutex(s_io_mutex, 1, NULL);
        total_w = s_vts_ring.total_written;
        r_start = s_vts_ring.ring_start;
        d_spill = s_vts_ring.disk_spilled;
        if (s_io_mutex >= 0) sceKernelUnlockMutex(s_io_mutex, 1);

        uint64_t uoff = (uint64_t)offset;
        if (uoff <= total_w && (uoff >= r_start || uoff < d_spill || uoff == 0)) {
            h->pos = offset;
            return offset;
        }
        return MPV_ERROR_UNSUPPORTED;
    }

    volatile unsigned int *bytes_ptr = h->is_audio ? &s_audio_bytes_downloaded : &s_bytes_downloaded;
    if (offset == 0) {
        h->pos = 0;
        return 0;
    }
    if (offset <= (int64_t)(*bytes_ptr)) {
        h->pos = offset;
        return offset;
    }
    return MPV_ERROR_UNSUPPORTED;
}

static int64_t vts_size_fn(void *cookie)
{
    VtsHandle *h = (VtsHandle *)cookie;
    if (!h) return MPV_ERROR_UNSUPPORTED;

    if (!h->is_audio && s_vts_ring.mem) {
        if (s_download_completed) {
            uint64_t total_w = 0;
            if (s_io_mutex >= 0) sceKernelLockMutex(s_io_mutex, 1, NULL);
            total_w = s_vts_ring.total_written;
            if (s_io_mutex >= 0) sceKernelUnlockMutex(s_io_mutex, 1);
            if (total_w > 0) return (int64_t)total_w;
        }
        return MPV_ERROR_UNSUPPORTED;
    }

    volatile unsigned int *bytes_ptr = h->is_audio ? &s_audio_bytes_downloaded : &s_bytes_downloaded;
    volatile int *completed_ptr = h->is_audio ? &s_audio_completed : &s_download_completed;
    if (*completed_ptr && *bytes_ptr > 0) {
        return (int64_t)(*bytes_ptr);
    }
    return MPV_ERROR_UNSUPPORTED;
}

static void vts_cancel_fn(void *cookie)
{
    VtsHandle *h = (VtsHandle *)cookie;
    if (h) {
        h->cancelled = 1;
    }
}

static void vts_close_fn(void *cookie)
{
    VtsHandle *h = (VtsHandle *)cookie;
    if (!h) return;
    if (h->fd >= 0) {
        sceIoClose(h->fd);
        h->fd = -1;
    }
    free(h);
}

static int vts_open_fn(void *user_data, char *uri, mpv_stream_cb_info *info)
{
    (void)user_data;
    VtsHandle *h = (VtsHandle *)calloc(1, sizeof(VtsHandle));
    if (!h) return MPV_ERROR_NOMEM;

    h->is_audio = (uri && strstr(uri, "audio") != NULL) ? 1 : 0;
    h->fd = -1;
    h->pos = 0;
    h->fd_pos = 0;
    h->gen = s_vts_gen;
    h->cancelled = 0;

    int completed = h->is_audio ? s_audio_completed : s_download_completed;

    info->cookie = h;
    info->read_fn = vts_read_fn;
    /*
     * Mientras la descarga progresiva sigue en curso, declarar el stream como
     * NO-seekable (seek_fn = NULL) para que libavformat/mov empiece a reproducir
     * inmediatamente tras leer 'moov' sin intentar saltar al final de 'mdat'.
     * Cuando la descarga ya termino (ej. loop local o video corto), habilitamos seek completo.
     */
    info->seek_fn = completed ? vts_seek_fn : NULL;
    info->size_fn = vts_size_fn;
    info->close_fn = vts_close_fn;
    info->cancel_fn = vts_cancel_fn;
    return 0;
}

static void set_mpv_external_audio(int enable)
{
    /* Deshabilitado: los streams HLS VOD ahora se muxean a un unico MPEG-TS en http.c,
     * evitando mpv_set_property("audio-files", MPV_FORMAT_NODE) que provocaba C2-12828-1. */
    (void)enable;
}

/* Callback de actualización de cuadro invocado por libmpv */
static void on_mpv_render_update(void *ctx)
{
    (void)ctx;
    s_redraw_needed = 1;
}

static int downloader_thread(SceSize args, void *arg)
{
    (void)args;
    (void)arg;

    s_vts_read_pos = 0;
    http_set_stream_read_pos(&s_vts_read_pos, &s_vts_waiting_buffer);
    int total = http_download_stream(s_current_url, vts_ring_write_cb, NULL,
                                     &s_download_stop, &s_bytes_downloaded);
    http_set_stream_read_pos(NULL, NULL);

    /* Cerrar descriptor de derrame diferido si el VOD supero los 18 MiB */
    SceUID sfd = -1;
    if (s_io_mutex >= 0) sceKernelLockMutex(s_io_mutex, 1, NULL);
    sfd = s_vts_ring.spill_fd;
    s_vts_ring.spill_fd = -1;
    if (s_io_mutex >= 0) sceKernelUnlockMutex(s_io_mutex, 1);
    if (sfd >= 0) {
        sceIoClose(sfd);
    }

    s_download_result = total;
    s_download_completed = 1;

    vt_log(VT_LOG_INFO, "[VideoPlayer] Descarga de video completada (%d bytes)", total);
    return 0;
}

static int audio_downloader_thread(SceSize args, void *arg)
{
    (void)args;
    (void)arg;

    mkdir("ux0:data/VitaTube", 0777);
    remove(CACHE_AUDIO_PATH);

    int total = http_download_file(s_current_audio_url, CACHE_AUDIO_PATH,
                                   &s_download_stop, &s_audio_bytes_downloaded);

    s_audio_result = total;
    s_audio_completed = 1;

    vt_log(VT_LOG_INFO, "[VideoPlayer] Descarga de audio completada (%d bytes)", total);
    return 0;
}

static int ensure_mpv_initialized(void)
{
    if (!s_vts_ring.mem) {
        s_vts_ring.mem = (uint8_t *)memalign(64, VTS_RAM_RING_SIZE);
        if (!s_vts_ring.mem) {
            s_vts_ring.mem = (uint8_t *)malloc(VTS_RAM_RING_SIZE);
        }
    }
    if (!s_vts_ring.spill_scratch) {
        s_vts_ring.spill_scratch = (uint8_t *)memalign(64, VTS_SPILL_STEP);
        if (!s_vts_ring.spill_scratch) {
            s_vts_ring.spill_scratch = (uint8_t *)malloc(VTS_SPILL_STEP);
        }
    }
    if (s_mpv && s_mpv_context && s_render_texture) {
        return 0;
    }

    setlocale(LC_ALL, "C");
    setlocale(LC_NUMERIC, "C");

    vt_log(VT_LOG_INFO, "[VideoPlayer] Paso 1: Inicializando libmpv...");
    log_mem_stats("mpv_init_before");

    if (!s_mpv) {
        vt_log(VT_LOG_INFO, "[VideoPlayer] Paso 1.1: mpv_create()...");
        s_mpv = mpv_create();
        if (!s_mpv) {
            vt_log(VT_LOG_ERROR, "[VideoPlayer] Fallo al crear contexto mpv");
            return -1;
        }
        vt_log(VT_LOG_INFO, "[VideoPlayer] Paso 1.2: mpv_create() OK: %p", s_mpv);

        /* Decodificacion por hardware nativa de PS Vita (SceVideodec + GXM zero-copy)
         * con respaldo limpio a software (2 hilos para no saturar Nucleo 0 de UI) */
        mpv_set_option_string(s_mpv, "hwdec", "auto");
        mpv_set_option_string(s_mpv, "hwdec-codecs", "h264");
        mpv_set_option_string(s_mpv, "vd-lavc-dr", "yes");
        mpv_set_option_string(s_mpv, "vd-lavc-threads", "2");
        mpv_set_option_string(s_mpv, "framedrop", "vo");
        mpv_set_option_string(s_mpv, "video-sync", "audio");
        /* Nuestro muxer TS inyecta PAT+PMT en byte 0 y primer PES de audio en <=12 KB:
         * 192 KB / 0.4s detecta ambos codecs al instante sin bloquear 20s en directos live */
        mpv_set_option_string(s_mpv, "demuxer-lavf-probesize", "196608");
        mpv_set_option_string(s_mpv, "demuxer-lavf-analyzeduration", "0.4");
        mpv_set_option_string(s_mpv, "demuxer-lavf-probescore", "24");
        mpv_set_option_string(s_mpv, "keep-open", "yes");
        mpv_set_option_string(s_mpv, "keepaspect", "no");
        /* Desactivar OSD y subtitulos internos de libmpv (evita crash GXM/libass al hacer seek) */
        mpv_set_option_string(s_mpv, "osd-level", "0");
        mpv_set_option_string(s_mpv, "osd-bar", "no");
        mpv_set_option_string(s_mpv, "sub", "no");
        /* Demuxer ligero (4 MiB / 4s readahead): el Ring Buffer de 24 MiB en RAM ya retiene el stream
         * completo sin generar decenas de miles de malloc() de AVPacket durante el arranque */
        mpv_set_option_string(s_mpv, "cache", "yes");
        mpv_set_option_string(s_mpv, "demuxer-max-bytes", "4MiB");
        mpv_set_option_string(s_mpv, "demuxer-max-back-bytes", "4MiB");
        mpv_set_option_string(s_mpv, "cache-secs", "30");
        mpv_set_option_string(s_mpv, "demuxer-readahead-secs", "4");
        mpv_set_option_string(s_mpv, "video-reversal-buffer", "0");
        mpv_set_option_string(s_mpv, "audio-reversal-buffer", "0");
        mpv_set_option_string(s_mpv, "hr-seek", "no");
        vt_log(VT_LOG_INFO, "[VideoPlayer] Paso 1.3: opciones configuradas");

        vt_log(VT_LOG_INFO, "[VideoPlayer] Paso 1.4: mpv_initialize()...");
        int r = mpv_initialize(s_mpv);
        if (r < 0) {
            vt_log(VT_LOG_ERROR, "[VideoPlayer] Fallo mpv_initialize: %d (%s)",
                   r, mpv_error_string(r));
            mpv_destroy(s_mpv);
            s_mpv = NULL;
            return -1;
        }
        mpv_request_log_messages(s_mpv, "warn");
        /* Observar propiedades de forma asincrona para evitar bloqueos de mpv_get_property en cada frame */
        mpv_observe_property(s_mpv, 1, "time-pos", MPV_FORMAT_DOUBLE);
        mpv_observe_property(s_mpv, 2, "duration", MPV_FORMAT_DOUBLE);
        mpv_observe_property(s_mpv, 3, "pause", MPV_FORMAT_FLAG);
        mpv_observe_property(s_mpv, 4, "eof-reached", MPV_FORMAT_FLAG);
        mpv_observe_property(s_mpv, 5, "seeking", MPV_FORMAT_FLAG);
        mpv_observe_property(s_mpv, 6, "paused-for-cache", MPV_FORMAT_FLAG);
        mpv_observe_property(s_mpv, 7, "core-idle", MPV_FORMAT_FLAG);
        vt_log(VT_LOG_INFO, "[VideoPlayer] Paso 1.4: mpv_initialize() OK");

        int cb_ret = mpv_stream_cb_add_ro(s_mpv, "vts", NULL, vts_open_fn);
        if (cb_ret < 0) {
            vt_log(VT_LOG_WARN, "[VideoPlayer] mpv_stream_cb_add_ro: %d (%s)",
                   cb_ret, mpv_error_string(cb_ret));
        } else {
            vt_log(VT_LOG_INFO, "[VideoPlayer] Protocolo vts:// registrado con exito");
        }

        SceGxmContext *gxm_ctx = vita2d_get_context();
        SceGxmShaderPatcher *gxm_sp = vita2d_get_shader_patcher();
        vt_log(VT_LOG_INFO, "[VideoPlayer] Paso 1.5: vita2d context=%p, sp=%p", gxm_ctx, gxm_sp);

        static mpv_gxm_init_params gxm_params;
        memset(&gxm_params, 0, sizeof(gxm_params));
        gxm_params.context = gxm_ctx;
        gxm_params.shader_patcher = gxm_sp;
        gxm_params.buffer_index = 0;
        gxm_params.msaa = SCE_GXM_MULTISAMPLE_NONE;

        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void *)MPV_RENDER_API_TYPE_GXM},
            {MPV_RENDER_PARAM_GXM_INIT_PARAMS, &gxm_params},
            {MPV_RENDER_PARAM_INVALID, NULL}
        };

        vt_log(VT_LOG_INFO, "[VideoPlayer] Paso 1.6: mpv_render_context_create()...");
        r = mpv_render_context_create(&s_mpv_context, s_mpv, params);
        if (r < 0) {
            vt_log(VT_LOG_ERROR, "[VideoPlayer] Fallo mpv_render_context_create: %d (%s)",
                   r, mpv_error_string(r));
            mpv_destroy(s_mpv);
            s_mpv = NULL;
            return -1;
        }
        vt_log(VT_LOG_INFO, "[VideoPlayer] Paso 1.6: mpv_render_context_create OK: %p", s_mpv_context);

        mpv_render_context_set_update_callback(s_mpv_context, on_mpv_render_update, NULL);
        vt_log(VT_LOG_INFO, "[VideoPlayer] Paso 1.7: callback de render configurado");
    }

    if (!s_render_texture) {
        vt_log(VT_LOG_INFO, "[VideoPlayer] Paso 2: creando render target texture 960x544...");
        s_render_texture = vita2d_create_empty_texture_rendertarget(960, 544, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
        if (!s_render_texture) {
            vt_log(VT_LOG_ERROR, "[VideoPlayer] Fallo al crear render target texture vita2d");
            return -1;
        }
        vita2d_texture_set_filters(s_render_texture, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
        vt_log(VT_LOG_INFO, "[VideoPlayer] Paso 2.1: render target texture OK: %p (rtgt=%p, sfc=%p, sfd=%p)",
               s_render_texture, s_render_texture->gxm_rtgt, &s_render_texture->gxm_sfc, &s_render_texture->gxm_sfd);

        s_fbo.render_target = s_render_texture->gxm_rtgt;
        s_fbo.color_surface = &s_render_texture->gxm_sfc;
        s_fbo.depth_stencil_surface = &s_render_texture->gxm_sfd;
        s_fbo.w = 960;
        s_fbo.h = 544;
        s_fbo.format = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_RGBA;

        s_render_params[0].type = MPV_RENDER_PARAM_FLIP_Y;
        s_render_params[0].data = &s_flip_y;
        s_render_params[1].type = MPV_RENDER_PARAM_GXM_FBO;
        s_render_params[1].data = &s_fbo;
        s_render_params[2].type = MPV_RENDER_PARAM_INVALID;
        s_render_params[2].data = NULL;
    }

    vt_log(VT_LOG_INFO, "[VideoPlayer] libmpv GXM inicializado correctamente");
    log_mem_stats("mpv_init_after");
    return 0;
}

int video_player_init(void)
{
    int ret = sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);
    if (ret < 0) {
        vt_log(VT_LOG_WARN, "[VideoPlayer] Modulo AVCDEC ya cargado o ret=0x%08X", (unsigned int)ret);
    }
    ret = sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
    if (ret < 0) {
        vt_log(VT_LOG_WARN, "[VideoPlayer] Modulo AVPLAYER ya cargado o ret=0x%08X", (unsigned int)ret);
    }
    ret = sceSysmoduleLoadModule(SCE_SYSMODULE_AUDIOCODEC);
    if (ret < 0) {
        vt_log(VT_LOG_WARN, "[VideoPlayer] Modulo AUDIOCODEC ya cargado o ret=0x%08X", (unsigned int)ret);
    }

    if (s_io_mutex < 0) {
        s_io_mutex = sceKernelCreateMutex("VitaTubeVtsMutex", 0, 0, NULL);
    }

    s_status = VPLAYER_IDLE;
    s_stage = PLAYER_STAGE_IDLE;
    s_error_msg[0] = '\0';
    s_mpv_fatal_err[0] = '\0';
    s_notice_msg[0] = '\0';
    s_notice_timer = 0;
    s_has_queued_seek = 0;
    s_queued_seek_ms = 0;
    s_seek_debounce_frames = 0;
    ensure_mpv_initialized();
    vt_log(VT_LOG_INFO, "[VideoPlayer] video_player_init completado (mpv + GXM + 24MB RAM ring listos)");
    log_mem_stats("init");
    return 0;
}

void video_player_shutdown(void)
{
    video_player_close();

    if (s_mpv_context) {
        mpv_render_context_free(s_mpv_context);
        s_mpv_context = NULL;
    }
    if (s_mpv) {
        mpv_terminate_destroy(s_mpv);
        s_mpv = NULL;
    }
    if (s_render_texture) {
        vita2d_free_texture(s_render_texture);
        s_render_texture = NULL;
    }
    free(s_vts_ring.mem);
    s_vts_ring.mem = NULL;
    free(s_vts_ring.spill_scratch);
    s_vts_ring.spill_scratch = NULL;
    if (s_io_mutex >= 0) {
        sceKernelDeleteMutex(s_io_mutex);
        s_io_mutex = -1;
    }

    sceSysmoduleUnloadModule(SCE_SYSMODULE_AUDIOCODEC);
    sceSysmoduleUnloadModule(SCE_SYSMODULE_AVPLAYER);
    sceSysmoduleUnloadModule(SCE_SYSMODULE_AVCDEC);
    vt_log(VT_LOG_INFO, "[VideoPlayer] Shutdown completado");
}

int video_player_open_av(const char *video_url, const char *audio_url)
{
    if (!video_url || !video_url[0]) {
        set_player_error("URL de stream vacia o invalida");
        return -1;
    }

    video_player_close();

    if (ensure_mpv_initialized() < 0) {
        set_player_error("No se pudo inicializar el motor de video");
        return -1;
    }

    s_download_stop = 0;
    s_download_completed = 0;
    s_download_result = 0;
    s_bytes_downloaded = 0;
    s_audio_completed = 0;
    s_audio_result = 0;
    s_audio_bytes_downloaded = 0;
    s_has_separate_audio = (audio_url && audio_url[0] != '\0') ? 1 : 0;

    s_status = VPLAYER_BUFFERING;
    s_stage = PLAYER_STAGE_DOWNLOADING;
    s_current_time_ms = 0;
    s_duration_ms = 0;
    s_obs_seeking = 0;
    s_obs_eof = 0;
    s_obs_paused = 0;
    s_keep_paused_on_reload = 0;
    s_has_rendered_frame = 0;
    s_first_frame_logged = 0;
    s_file_loaded = 0;
    s_seek_grace_frames = 0;
    s_has_queued_seek = 0;
    s_queued_seek_ms = 0;
    s_seek_debounce_frames = 0;
    s_error_msg[0] = '\0';
    s_mpv_fatal_err[0] = '\0';
    s_notice_msg[0] = '\0';
    s_notice_timer = 0;

    strncpy(s_current_url, video_url, sizeof(s_current_url) - 1);
    s_current_url[sizeof(s_current_url) - 1] = '\0';

    if (s_has_separate_audio) {
        strncpy(s_current_audio_url, audio_url, sizeof(s_current_audio_url) - 1);
        s_current_audio_url[sizeof(s_current_audio_url) - 1] = '\0';
        vt_log(VT_LOG_INFO, "[VideoPlayer] Abriendo stream DASH (video + audio separados)...");
    } else {
        s_current_audio_url[0] = '\0';
        vt_log(VT_LOG_INFO, "[VideoPlayer] Abriendo stream URL (buffer progresivo)...");
    }

    /* Fijar el hilo de descarga/muxing al Nucleo 2 con prioridad 171 (debajo de ao_vita de libmpv y encima de workers UI) */
    s_download_thread_id = sceKernelCreateThread("VitaTubeDownloader",
                                                 downloader_thread,
                                                 171,
                                                 256 * 1024,
                                                 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (s_download_thread_id < 0) {
        s_download_thread_id = sceKernelCreateThread("VitaTubeDownloader",
                                                     downloader_thread,
                                                     171,
                                                     256 * 1024,
                                                     0, 0, NULL);
    }
    if (s_download_thread_id >= 0) {
        sceKernelStartThread(s_download_thread_id, 0, NULL);
    } else {
        vt_log(VT_LOG_ERROR, "[VideoPlayer] Error al crear hilo de descarga de video");
        set_player_error("No se pudo iniciar el hilo de descarga");
        return -1;
    }

    if (s_has_separate_audio) {
        s_audio_thread_id = sceKernelCreateThread("VitaTubeAudioDL",
                                                  audio_downloader_thread,
                                                  171,
                                                  192 * 1024,
                                                  0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
        if (s_audio_thread_id < 0) {
            s_audio_thread_id = sceKernelCreateThread("VitaTubeAudioDL",
                                                      audio_downloader_thread,
                                                      171,
                                                      192 * 1024,
                                                      0, 0, NULL);
        }
        if (s_audio_thread_id >= 0) {
            sceKernelStartThread(s_audio_thread_id, 0, NULL);
        } else {
            vt_log(VT_LOG_WARN, "[VideoPlayer] Error al crear hilo de descarga de audio");
            s_has_separate_audio = 0;
            s_audio_completed = 1;
        }
    }

    return 0;
}

int video_player_open(const char *stream_url)
{
    return video_player_open_av(stream_url, NULL);
}

void video_player_close(void)
{
    s_download_stop = 1;
    s_vts_gen++;

    if (s_mpv) {
        int was_active = (s_stage == PLAYER_STAGE_PLAYING || s_stage == PLAYER_STAGE_PAUSED);
        int pause_flag = 0;
        mpv_set_property_async(s_mpv, 0, "pause", MPV_FORMAT_FLAG, &pause_flag);
        const char *cmd[] = {"stop", NULL};
        mpv_command_async(s_mpv, 0, cmd);
        set_mpv_external_audio(0);
        /* Esperar de forma acotada (max ~200 ms) a que libmpv libere el stream/audio sin congelar Core 0 */
        if (was_active) {
            for (int w = 0; w < 20; w++) {
                mpv_event *ev = mpv_wait_event(s_mpv, 0.01);
                if (!ev) break;
                if (ev->event_id == MPV_EVENT_END_FILE) break;
                if (ev->event_id == MPV_EVENT_PROPERTY_CHANGE) {
                    mpv_event_property *prop = (mpv_event_property *)ev->data;
                    if (ev->reply_userdata == 7 && prop && prop->data &&
                        prop->format == MPV_FORMAT_FLAG && (*(int *)prop->data)) {
                        break;
                    }
                }
            }
        }
    }

    if (s_download_thread_id >= 0) {
        sceKernelWaitThreadEnd(s_download_thread_id, NULL, NULL);
        sceKernelDeleteThread(s_download_thread_id);
        s_download_thread_id = -1;
    }

    if (s_audio_thread_id >= 0) {
        sceKernelWaitThreadEnd(s_audio_thread_id, NULL, NULL);
        sceKernelDeleteThread(s_audio_thread_id);
        s_audio_thread_id = -1;
    }

    vts_ring_reset();

    if (s_ui_audio_suspended) {
        s_ui_audio_suspended = 0;
        audio_init();
    }

    s_status = VPLAYER_IDLE;
    s_stage = PLAYER_STAGE_IDLE;
    s_has_rendered_frame = 0;
    s_first_frame_logged = 0;
    s_file_loaded = 0;
    s_seek_grace_frames = 0;
    s_has_queued_seek = 0;
    s_queued_seek_ms = 0;
    s_seek_debounce_frames = 0;
    s_current_time_ms = 0;
    s_duration_ms = 0;
    s_pending_seek_ms = 0;
    s_obs_seeking = 0;
    s_obs_eof = 0;
    s_obs_paused = 0;
    s_keep_paused_on_reload = 0;
    s_obs_paused_for_cache = 0;
    s_obs_core_idle = 0;
    s_vts_waiting_buffer = 0;
    s_vts_read_pos = 0;
    s_frames_without_render = 0;
    s_bytes_downloaded = 0;
    s_download_completed = 0;
    s_audio_bytes_downloaded = 0;
    s_audio_completed = 0;
    s_audio_result = 0;
    s_has_separate_audio = 0;
    s_current_audio_url[0] = '\0';
    s_redraw_needed = 0;
    s_error_msg[0] = '\0';
    s_mpv_fatal_err[0] = '\0';
    s_notice_msg[0] = '\0';
    s_notice_timer = 0;
}

static void video_player_restart_from_buffer_ex(int keep_paused)
{
    if (!s_mpv || s_bytes_downloaded == 0) return;

    vt_log(VT_LOG_INFO, "[VideoPlayer] Reiniciando reproduccion desde 0:00 (buffer=%u bytes paused=%d)...",
           s_bytes_downloaded, keep_paused);

    s_current_time_ms = 0;
    s_has_queued_seek = 0;
    s_seek_debounce_frames = 0;
    s_obs_seeking = 0;
    s_obs_eof = 0;
    s_obs_paused = keep_paused ? 1 : 0;
    s_obs_paused_for_cache = 0;
    s_obs_core_idle = 0;
    s_vts_waiting_buffer = 0;
    s_vts_read_pos = 0;
    s_frames_without_render = 0;
    s_seek_grace_frames = 35;
    s_keep_paused_on_reload = keep_paused ? 1 : 0;

    int pause_flag = keep_paused ? 1 : 0;
    mpv_set_property_async(s_mpv, 0, "pause", MPV_FORMAT_FLAG, &pause_flag);
    set_mpv_external_audio(s_has_separate_audio && s_audio_bytes_downloaded > 0);

    const char *cmd[] = {"loadfile", "vts://stream", "replace", NULL};
    if (mpv_command_async(s_mpv, 0, cmd) >= 0) {
        s_status = keep_paused ? VPLAYER_PAUSED : VPLAYER_PLAYING;
        s_stage = keep_paused ? PLAYER_STAGE_PAUSED : PLAYER_STAGE_PLAYING;
    }
}

void video_player_play(void)
{
    if (s_mpv && (s_stage == PLAYER_STAGE_PLAYING || s_stage == PLAYER_STAGE_PAUSED)) {
        if (s_has_queued_seek) {
            /* Aplicar inmediatamente cualquier seek pendiente antes de reanudar */
            s_seek_debounce_frames = 0;
        }
        s_keep_paused_on_reload = 0;
        s_obs_paused = 0;
        int pause_flag = 0;
        mpv_set_property_async(s_mpv, 0, "pause", MPV_FORMAT_FLAG, &pause_flag);
        s_status = VPLAYER_PLAYING;
        s_stage = PLAYER_STAGE_PLAYING;
    }
}

void video_player_pause(void)
{
    if (s_mpv && (s_stage == PLAYER_STAGE_PLAYING || s_stage == PLAYER_STAGE_PAUSED)) {
        int pause_flag = 1;
        mpv_set_property_async(s_mpv, 0, "pause", MPV_FORMAT_FLAG, &pause_flag);
        s_status = VPLAYER_PAUSED;
        s_stage = PLAYER_STAGE_PAUSED;
    }
}

void video_player_toggle_pause(void)
{
    if (s_status == VPLAYER_PLAYING) {
        video_player_pause();
    } else if (s_status == VPLAYER_PAUSED) {
        video_player_play();
    } else if (s_status == VPLAYER_COMPLETED && s_bytes_downloaded > 0) {
        video_player_restart_from_buffer();
    }
}

static void perform_safe_seek_to_sec(double target_sec, const char *mode_label, unsigned int debounce_frames)
{
    if (!s_mpv || !s_file_loaded ||
        (s_stage != PLAYER_STAGE_PLAYING && s_stage != PLAYER_STAGE_PAUSED)) {
        vt_log(VT_LOG_INFO, "[VideoPlayer] Seek %s ignorado (aun cargando)", mode_label);
        set_player_notice("Espera a que inicie el video...", 90);
        return;
    }

    double real_cur_sec = (double)s_current_time_ms / 1000.0;
    double prop_pos = -1.0;
    if (mpv_get_property(s_mpv, "time-pos", MPV_FORMAT_DOUBLE, &prop_pos) >= 0 && prop_pos >= 0.0) {
        real_cur_sec = prop_pos;
    }

    if (target_sec < 0.0) {
        target_sec = 0.0;
    }

    if (!s_download_completed && target_sec > real_cur_sec) {
        double cache_end_sec = -1.0;
        if (mpv_get_property(s_mpv, "demuxer-cache-time", MPV_FORMAT_DOUBLE, &cache_end_sec) < 0 ||
            cache_end_sec < 0.0) {
            double cache_dur = 0.0;
            if (mpv_get_property(s_mpv, "demuxer-cache-duration", MPV_FORMAT_DOUBLE, &cache_dur) >= 0 &&
                cache_dur > 0.0) {
                cache_end_sec = real_cur_sec + cache_dur;
            }
        }

        double max_safe_sec = (cache_end_sec > 1.5) ? (cache_end_sec - 1.5) : real_cur_sec;
        if (max_safe_sec < real_cur_sec) {
            max_safe_sec = real_cur_sec;
        }
        if (target_sec > max_safe_sec) {
            if (max_safe_sec > real_cur_sec + 1.0) {
                target_sec = max_safe_sec;
                set_player_notice("Adelantando hasta el buffer disponible", 90);
            } else {
                vt_log(VT_LOG_INFO, "[VideoPlayer] Seek %s bloqueado: en el limite del buffer (%.1fs)",
                       mode_label, cache_end_sec);
                set_player_notice("Aun descargando esa parte del video...", 90);
                return;
            }
        }
    } else if (s_download_completed) {
        double dur_sec = (double)s_duration_ms / 1000.0;
        if (dur_sec > 1.0 && target_sec > dur_sec - 1.0) {
            target_sec = dur_sec - 1.0;
        }
    }

    int64_t target_ms = (int64_t)(target_sec * 1000.0);
    if (target_ms < 0) target_ms = 0;

    s_queued_seek_ms = (uint64_t)target_ms;
    s_has_queued_seek = 1;
    s_seek_debounce_frames = debounce_frames;
    s_current_time_ms = (uint64_t)target_ms;
    s_seek_grace_frames = 45;
}

void video_player_seek(int64_t delta_seconds)
{
    if (!s_mpv || !s_file_loaded ||
        (s_stage != PLAYER_STAGE_PLAYING && s_stage != PLAYER_STAGE_PAUSED)) {
        vt_log(VT_LOG_INFO, "[VideoPlayer] Seek relativo ignorado (aun cargando)");
        set_player_notice("Espera a que inicie el video...", 90);
        return;
    }

    double base_sec = s_has_queued_seek
                          ? ((double)s_queued_seek_ms / 1000.0)
                          : ((double)s_current_time_ms / 1000.0);
    if (s_seek_grace_frames == 0 && !s_has_queued_seek) {
        double prop_pos = 0.0;
        if (mpv_get_property(s_mpv, "time-pos", MPV_FORMAT_DOUBLE, &prop_pos) >= 0 && prop_pos >= 0.0) {
            base_sec = prop_pos;
        }
    }

    perform_safe_seek_to_sec(base_sec + (double)delta_seconds, "relativo", 10);
}

void video_player_seek_to(uint64_t target_ms)
{
    perform_safe_seek_to_sec((double)target_ms / 1000.0, "directo", 2);
}

void video_player_set_volume(unsigned int volume)
{
    if (volume > 100) volume = 100;
    s_current_volume = volume;
    if (s_mpv) {
        char vol_str[32];
        snprintf(vol_str, sizeof(vol_str), "%u", volume);
        mpv_set_property_string(s_mpv, "volume", vol_str);
    }
}

void video_player_set_loop(int loop_enabled)
{
    s_loop_enabled = (loop_enabled != 0);
}

void video_player_set_video_id(const char *video_id)
{
    if (video_id && video_id[0]) {
        snprintf(s_current_video_id, sizeof(s_current_video_id), "%s", video_id);
    } else {
        s_current_video_id[0] = '\0';
    }
}

void video_player_restart_from_buffer(void)
{
    video_player_restart_from_buffer_ex(0);
}

VideoPlayerStatus video_player_get_status(void)
{
    return s_status;
}

const char *video_player_get_error(void)
{
    return s_error_msg;
}

const char *video_player_get_notice(void)
{
    return (s_notice_timer > 0) ? s_notice_msg : "";
}

uint64_t video_player_get_current_time(void)
{
    return s_current_time_ms;
}

uint64_t video_player_get_duration(void)
{
    return s_duration_ms;
}

uint32_t video_player_get_buffered_bytes(void)
{
    return s_bytes_downloaded;
}

int video_player_has_frame(void)
{
    return (s_has_rendered_frame && (s_status == VPLAYER_PLAYING || s_status == VPLAYER_PAUSED));
}

int video_player_is_rebuffering(void)
{
    if (s_status == VPLAYER_BUFFERING) return 1;
    if (s_status == VPLAYER_PLAYING && !s_obs_paused && !s_obs_eof) {
        if (!s_has_rendered_frame) return 1;
        if (s_obs_paused_for_cache) return 1;
        if (s_vts_waiting_buffer && !s_download_completed &&
            (s_obs_core_idle || s_frames_without_render >= 18)) {
            return 1;
        }
    }
    return 0;
}

int video_player_is_download_complete(void)
{
    return s_download_completed ? 1 : 0;
}

void video_player_update(void)
{
    if (s_notice_timer > 0) {
        s_notice_timer--;
        if (s_notice_timer == 0) {
            s_notice_msg[0] = '\0';
        }
    }
    if (s_seek_grace_frames > 0) {
        s_seek_grace_frames--;
    }
    if (s_seek_debounce_frames > 0) {
        s_seek_debounce_frames--;
    }

    /* Prevenir que la pantalla se apague, se atenue o entre en suspension durante la reproduccion o buffering */
    if (s_status == VPLAYER_PLAYING || s_stage == PLAYER_STAGE_PLAYING || s_stage == PLAYER_STAGE_DOWNLOADING || s_status == VPLAYER_BUFFERING) {
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF);
    }

    /* 1. Comprobar si alcanzamos el buffer inicial o fin de descarga para iniciar reproducción */
    unsigned int start_threshold = s_has_separate_audio ? INITIAL_BUFFER_BYTES_DASH : INITIAL_BUFFER_BYTES;
    if (strstr(s_current_url, ".m3u8") != NULL ||
        strstr(s_current_url, "/hls_variant/") != NULL ||
        strstr(s_current_url, "/hls_playlist/") != NULL ||
        strstr(s_current_url, "/hls_manifest/") != NULL) {
        if (http_is_live_stream()) {
            start_threshold = http_is_high_bitrate_stream()
                ? INITIAL_BUFFER_BYTES_HLS_LIVE_720P60 : INITIAL_BUFFER_BYTES_HLS_LIVE;
        } else if (s_loop_enabled) {
            start_threshold = INITIAL_BUFFER_BYTES_HLS_SHORT;
        } else if (http_is_high_bitrate_stream()) {
            start_threshold = INITIAL_BUFFER_BYTES_HLS_720P60;
        } else {
            start_threshold = INITIAL_BUFFER_BYTES_HLS;
        }
    }

    int video_ready = (s_bytes_downloaded >= start_threshold || s_download_completed);
    int audio_ready = !s_has_separate_audio ||
                      (s_audio_bytes_downloaded >= INITIAL_AUDIO_BUFFER_BYTES || s_audio_completed);

    if (s_stage == PLAYER_STAGE_DOWNLOADING && video_ready && audio_ready) {

        if (s_download_completed && (s_download_result <= 0 || s_bytes_downloaded < 4096)) {
            vt_log(VT_LOG_ERROR, "[VideoPlayer] Fallo en descarga de video: ret=%d bytes=%u",
                   s_download_result, s_bytes_downloaded);
            set_player_error("No se pudo descargar el stream de YouTube");
            return;
        }

        int use_ext_audio = s_has_separate_audio;
        if (use_ext_audio && s_audio_completed && (s_audio_result <= 0 || s_audio_bytes_downloaded < 1024)) {
            vt_log(VT_LOG_WARN, "[VideoPlayer] Fallo descarga de audio separado (ret=%d bytes=%u); reproduciendo solo video",
                   s_audio_result, s_audio_bytes_downloaded);
            use_ext_audio = 0;
        }

        vt_log(VT_LOG_INFO,
               "[VideoPlayer] Buffer inicial alcanzado (video=%u audio=%u bytes). Arrancando vts://...",
               s_bytes_downloaded, use_ext_audio ? s_audio_bytes_downloaded : 0);
        log_mem_stats("before_loadfile");

        if (!s_ui_audio_suspended) {
            audio_shutdown();
            s_ui_audio_suspended = 1;
        }

        double vol_val = (double)s_current_volume;
        int pause_flag = 0;
        mpv_set_property_async(s_mpv, 0, "volume", MPV_FORMAT_DOUBLE, &vol_val);
        mpv_set_property_async(s_mpv, 0, "pause", MPV_FORMAT_FLAG, &pause_flag);
        set_mpv_external_audio(use_ext_audio);

        const char *cmd[] = {"loadfile", "vts://stream", "replace", NULL};
        int err = mpv_command_async(s_mpv, 0, cmd);
        if (err < 0) {
            vt_log(VT_LOG_ERROR, "[VideoPlayer] Error loadfile vts: %s", mpv_error_string(err));
            set_player_error("No se pudo abrir el flujo de video");
            return;
        }

        s_stage = PLAYER_STAGE_PLAYING;
        s_status = VPLAYER_PLAYING;
    }

    if (!s_mpv || !s_mpv_context) return;

    /* 2. Procesar eventos asíncronos de MPV */
    while (1) {
        mpv_event *event = mpv_wait_event(s_mpv, 0);
        if (!event || event->event_id == MPV_EVENT_NONE) break;

        switch (event->event_id) {
            case MPV_EVENT_LOG_MESSAGE: {
                mpv_event_log_message *msg = (mpv_event_log_message *)event->data;
                if (msg && msg->text && msg->text[0]) {
                    char clean[256];
                    strncpy(clean, msg->text, sizeof(clean) - 1);
                    clean[sizeof(clean) - 1] = '\0';
                    clean[strcspn(clean, "\r\n")] = '\0';
                    if (clean[0]) {
                        /* Evitar escribir avisos benignos repetitivos de B-frames al log de ux0:
                         * desde el hilo principal de render (Core 0) durante reproduccion 60fps */
                        int is_benign_pts_spam = (strncmp(clean, "Invalid video timestamp:", 24) == 0 ||
                                                  strncmp(clean, "No video PTS!", 13) == 0);
                        if (!is_benign_pts_spam) {
                            vt_log(VT_LOG_WARN, "[MPV:%s] %s",
                                   msg->prefix ? msg->prefix : "core", clean);
                        }
                        if (strstr(clean, "Not enough space")) {
                            snprintf(s_mpv_fatal_err, sizeof(s_mpv_fatal_err),
                                     "Sin memoria suficiente para continuar el video");
                            log_mem_stats("oom_err");
                        } else if (strstr(clean, "treating it as fatal error")) {
                            if (!s_mpv_fatal_err[0]) {
                                snprintf(s_mpv_fatal_err, sizeof(s_mpv_fatal_err),
                                         "Error al leer paquetes del stream");
                            }
                            log_mem_stats("fatal_demux");
                        } else if (strstr(clean, "Failed to initialize a decoder") ||
                                   strstr(clean, "Error on resampling")) {
                            snprintf(s_mpv_fatal_err, sizeof(s_mpv_fatal_err),
                                     "Error al decodificar el formato del video");
                            log_mem_stats("decode_err");
                        }
                    }
                }
                break;
            }
            case MPV_EVENT_FILE_LOADED: {
                char *hw_cur = mpv_get_property_string(s_mpv, "hwdec-current");
                char *vcodec = mpv_get_property_string(s_mpv, "video-codec");
                vt_log(VT_LOG_INFO, "[VideoPlayer] MPV_EVENT_FILE_LOADED exitoso (hwdec=%s codec=%s)",
                       hw_cur ? hw_cur : "no", vcodec ? vcodec : "?");
                if (hw_cur) mpv_free(hw_cur);
                if (vcodec) mpv_free(vcodec);
                log_mem_stats("file_loaded");
                int pause_flag = s_keep_paused_on_reload ? 1 : 0;
                mpv_set_property_string(s_mpv, "pause", pause_flag ? "yes" : "no");
                mpv_set_property_async(s_mpv, 0, "pause", MPV_FORMAT_FLAG, &pause_flag);
                s_file_loaded = 1;
                s_obs_eof = 0;
                s_obs_seeking = 0;
                s_obs_paused = pause_flag;
                s_stage = pause_flag ? PLAYER_STAGE_PAUSED : PLAYER_STAGE_PLAYING;
                s_status = pause_flag ? VPLAYER_PAUSED : VPLAYER_PLAYING;
                s_keep_paused_on_reload = 0;
                s_pending_seek_ms = 0;
                break;
            }
            case MPV_EVENT_PROPERTY_CHANGE: {
                mpv_event_property *prop = (mpv_event_property *)event->data;
                if (!prop || !prop->data) break;
                if (event->reply_userdata == 1 && prop->format == MPV_FORMAT_DOUBLE) {
                    double t = *(double *)prop->data;
                    if (t >= 0.0 && !s_obs_seeking && s_seek_grace_frames == 0 && !s_has_queued_seek) {
                        s_current_time_ms = (uint64_t)(t * 1000.0);
                    }
                } else if (event->reply_userdata == 2 && prop->format == MPV_FORMAT_DOUBLE) {
                    double d = *(double *)prop->data;
                    if (d > 0.0) {
                        s_duration_ms = (uint64_t)(d * 1000.0);
                    }
                } else if (event->reply_userdata == 3 && prop->format == MPV_FORMAT_FLAG) {
                    s_obs_paused = (*(int *)prop->data) ? 1 : 0;
                } else if (event->reply_userdata == 4 && prop->format == MPV_FORMAT_FLAG) {
                    s_obs_eof = (*(int *)prop->data) ? 1 : 0;
                } else if (event->reply_userdata == 5 && prop->format == MPV_FORMAT_FLAG) {
                    s_obs_seeking = (*(int *)prop->data) ? 1 : 0;
                } else if (event->reply_userdata == 6 && prop->format == MPV_FORMAT_FLAG) {
                    s_obs_paused_for_cache = (*(int *)prop->data) ? 1 : 0;
                } else if (event->reply_userdata == 7 && prop->format == MPV_FORMAT_FLAG) {
                    s_obs_core_idle = (*(int *)prop->data) ? 1 : 0;
                }
                break;
            }
            case MPV_EVENT_END_FILE: {
                mpv_event_end_file *end_event = (mpv_event_end_file *)event->data;
                vt_log(VT_LOG_INFO, "[VideoPlayer] MPV_EVENT_END_FILE (reason=%d, error=%d)",
                       end_event ? end_event->reason : -1,
                       end_event ? end_event->error : 0);
                if (end_event && end_event->reason == MPV_END_FILE_REASON_EOF) {
                    if (s_mpv_fatal_err[0]) {
                        set_player_error(s_mpv_fatal_err);
                    } else if (!s_file_loaded || !s_has_rendered_frame) {
                        set_player_error("El stream no contiene video valido o se corto");
                    } else if (s_loop_enabled && s_bytes_downloaded > 0) {
                        video_player_restart_from_buffer();
                    } else {
                        s_status = VPLAYER_COMPLETED;
                        s_stage = PLAYER_STAGE_FINISHED;
                    }
                } else if (end_event && end_event->reason == MPV_END_FILE_REASON_ERROR) {
                    if (s_mpv_fatal_err[0]) {
                        set_player_error(s_mpv_fatal_err);
                    } else {
                        char msg_buf[160];
                        snprintf(msg_buf, sizeof(msg_buf), "Error al reproducir el video (%s)",
                                 mpv_error_string(end_event->error));
                        set_player_error(msg_buf);
                    }
                }
                break;
            }
            default:
                break;
        }
    }

    /* 3. Actualizar tiempo, despachar seek coalescido y verificar estado (sin bloqueos por frame) */
    if (s_stage == PLAYER_STAGE_PLAYING || s_stage == PLAYER_STAGE_PAUSED) {
        if (s_has_queued_seek && s_seek_debounce_frames == 0 && !s_obs_seeking && s_file_loaded) {
            uint64_t target_ms = s_queued_seek_ms;
            s_has_queued_seek = 0;

            /* En streams vts:// progresivos (HLS MPEG-TS), buscar exactamente a 0:00 puede fallar
             * porque el primer keyframe tiene PTS > 0 o el cache trasero ya descarto el inicio.
             * Reabrir vts://stream desde el buffer local en disco siempre lleva a 0:00 al instante. */
            if (target_ms <= 500 && s_bytes_downloaded > 0) {
                int keep_paused = (s_status == VPLAYER_PAUSED) ? 1 : 0;
                video_player_restart_from_buffer_ex(keep_paused);
            } else {
                char pos_str[32];
                snprintf(pos_str, sizeof(pos_str), "%llu.%03u",
                         (unsigned long long)(target_ms / 1000), (unsigned int)(target_ms % 1000));
                const char *cmd[] = {"seek", pos_str, "absolute", NULL};
                int r = mpv_command_async(s_mpv, 0, cmd);
                if (r < 0) {
                    vt_log(VT_LOG_WARN, "[VideoPlayer] Error al enviar seek (%s): %s",
                           pos_str, mpv_error_string(r));
                } else {
                    s_seek_grace_frames = 35;
                    vt_log(VT_LOG_INFO, "[VideoPlayer] Seek -> %s s", pos_str);
                    log_mem_stats("seek");
                }
            }
        }

        if (s_obs_eof) {
            s_obs_eof = 0;
            if (s_mpv_fatal_err[0]) {
                set_player_error(s_mpv_fatal_err);
                return;
            } else if (!s_has_rendered_frame || (s_download_completed && s_download_result <= 0)) {
                set_player_error("El stream no contiene video valido o se corto");
                return;
            } else if (s_loop_enabled && s_bytes_downloaded > 0) {
                video_player_restart_from_buffer();
                return;
            } else {
                s_status = VPLAYER_COMPLETED;
                s_stage = PLAYER_STAGE_FINISHED;
                return;
            }
        }

        if (s_obs_paused && s_status == VPLAYER_PLAYING) {
            s_status = VPLAYER_PAUSED;
            s_stage = PLAYER_STAGE_PAUSED;
        } else if (!s_obs_paused && s_status == VPLAYER_PAUSED) {
            s_status = VPLAYER_PLAYING;
            s_stage = PLAYER_STAGE_PLAYING;
        }
    }

    /* 4. Renderizar cuadro al FBO solo cuando libmpv reporta frame nuevo */
    if (s_redraw_needed) {
        s_redraw_needed = 0;
        uint64_t upd = mpv_render_context_update(s_mpv_context);
        if (upd & MPV_RENDER_UPDATE_FRAME) {
            mpv_render_context_render(s_mpv_context, s_render_params);
            mpv_render_context_report_swap(s_mpv_context);
            s_has_rendered_frame = 1;
            s_frames_without_render = 0;
            if (!s_first_frame_logged) {
                s_first_frame_logged = 1;
                char *hw_cur = mpv_get_property_string(s_mpv, "hwdec-current");
                char *vcodec = mpv_get_property_string(s_mpv, "video-codec");
                vt_log(VT_LOG_INFO, "[VideoPlayer] Primer cuadro GXM renderizado (hwdec=%s codec=%s)",
                       hw_cur ? hw_cur : "no", vcodec ? vcodec : "?");
                if (hw_cur) mpv_free(hw_cur);
                if (vcodec) mpv_free(vcodec);
            }
        }
    } else if (s_has_rendered_frame && s_status == VPLAYER_PLAYING && !s_obs_paused) {
        if (s_frames_without_render < 600) s_frames_without_render++;
    } else {
        s_frames_without_render = 0;
    }
}

void video_player_draw(int x, int y, int width, int height)
{
    vita2d_draw_rectangle(x, y, width, height, RGBA8(0, 0, 0, 255));

    if (s_has_rendered_frame && s_render_texture) {
        float scale_x = (float)width / 960.0f;
        float scale_y = (float)height / 544.0f;
        vita2d_draw_texture_scale(s_render_texture, (float)x, (float)y, scale_x, scale_y);
    }
}

void video_player_draw_rotated(int clockwise)
{
    vita2d_draw_rectangle(0, 0, 960, 544, RGBA8(0, 0, 0, 255));

    if (s_has_rendered_frame && s_render_texture) {
        float scale_x = 544.0f / 960.0f;
        float scale_y = 960.0f / 544.0f;
        float angle = clockwise ? 1.5707963f : -1.5707963f;
        vita2d_draw_texture_scale_rotate_hotspot(
            s_render_texture,
            480.0f, 272.0f,
            scale_x, scale_y,
            angle,
            480.0f, 272.0f
        );
    }
}
