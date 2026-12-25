#include "history.h"
#include "log.h"
#include <psp2/kernel/threadmgr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define HISTORY_FILE "ux0:data/VitaTube/history.dat"
#define HISTORY_MAGIC "VTH2"

static YoutubeVideo history_videos[HISTORY_MAX];
static unsigned int history_total = 0;
static volatile int s_history_dirty = 0;
static SceUID s_history_mtx = -1;
static SceUID s_history_io_mtx = -1;

static void history_ensure_mutexes(void)
{
    if (s_history_mtx < 0) {
        s_history_mtx = sceKernelCreateMutex("VtHistMtx", 0, 0, NULL);
    }
    if (s_history_io_mtx < 0) {
        s_history_io_mtx = sceKernelCreateMutex("VtHistIoMtx", 0, 0, NULL);
    }
}

static int is_valid_history_video_id(const char *id)
{
    size_t len;
    size_t i;

    if (!id || !id[0]) return 0;
    len = strlen(id);
    if (len < 6 || len > 16) return 0;
    for (i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)id[i];
        int ok = (c >= 'a' && c <= 'z') ||
                 (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') ||
                 c == '-' || c == '_';
        if (!ok) return 0;
    }
    return 1;
}

static void history_write_snapshot(const YoutubeVideo *items, unsigned int total)
{
    mkdir("ux0:data/VitaTube", 0777);
    FILE *file = fopen(HISTORY_FILE, "wb");
    if (!file) return;

    fwrite(HISTORY_MAGIC, 1, 4, file);
    fwrite(&total, sizeof(unsigned int), 1, file);
    if (total > 0 && items) {
        fwrite(items, sizeof(YoutubeVideo), total, file);
    }
    fclose(file);
}

static void history_save_file(void)
{
    history_write_snapshot(history_videos, history_total);
}

void history_flush(void)
{
    if (!s_history_dirty) return;
    history_ensure_mutexes();

    if (s_history_io_mtx >= 0) sceKernelLockMutex(s_history_io_mtx, 1, NULL);
    if (!s_history_dirty) {
        if (s_history_io_mtx >= 0) sceKernelUnlockMutex(s_history_io_mtx, 1);
        return;
    }

    YoutubeVideo *snap = (YoutubeVideo *)malloc(sizeof(YoutubeVideo) * HISTORY_MAX);
    unsigned int snap_count = 0;

    if (s_history_mtx >= 0) sceKernelLockMutex(s_history_mtx, 1, NULL);
    s_history_dirty = 0;
    snap_count = history_total;
    if (snap && snap_count > 0) {
        memcpy(snap, history_videos, sizeof(YoutubeVideo) * snap_count);
    } else if (!snap) {
        history_write_snapshot(history_videos, history_total);
    }
    if (s_history_mtx >= 0) sceKernelUnlockMutex(s_history_mtx, 1);

    if (snap) {
        history_write_snapshot(snap, snap_count);
        free(snap);
    }
    if (s_history_io_mtx >= 0) sceKernelUnlockMutex(s_history_io_mtx, 1);
}

int history_init(void)
{
    char magic[4];
    unsigned int count = 0;
    unsigned int loaded = 0;
    unsigned int valid_count = 0;
    unsigned int i;
    long file_size = -1;
    int needs_resave = 0;
    FILE *file = fopen(HISTORY_FILE, "rb");

    history_ensure_mutexes();
    s_history_dirty = 0;
    history_total = 0;
    memset(history_videos, 0, sizeof(history_videos));

    if (!file) {
        return 0;
    }

    if (fseek(file, 0, SEEK_END) == 0) {
        file_size = ftell(file);
        fseek(file, 0, SEEK_SET);
    }

    if (fread(magic, 1, 4, file) != 4 || memcmp(magic, HISTORY_MAGIC, 4) != 0) {
        fclose(file);
        return -1;
    }

    if (fread(&count, sizeof(unsigned int), 1, file) != 1) {
        fclose(file);
        return -1;
    }

    if (count > HISTORY_MAX) {
        count = HISTORY_MAX;
    }

    if (count > 0) {
        long payload_bytes = (file_size >= 8) ? (file_size - 8) : -1;
        size_t padded_size = sizeof(YoutubeVideo) + 4;
        if (payload_bytes > 0 &&
            (size_t)payload_bytes == (size_t)count * padded_size) {
            /* Migrar registros guardados con el struct temporal de +4 bytes */
            for (i = 0; i < count; ++i) {
                if (fread(&history_videos[loaded], sizeof(YoutubeVideo), 1, file) != 1) {
                    break;
                }
                if (fseek(file, 4, SEEK_CUR) != 0) {
                    ++loaded;
                    break;
                }
                ++loaded;
            }
            needs_resave = 1;
        } else {
            loaded = (unsigned int)fread(history_videos, sizeof(YoutubeVideo), count, file);
        }
    }

    fclose(file);

    for (i = 0; i < loaded; ++i) {
        YoutubeVideo *v = &history_videos[i];
        v->id[sizeof(v->id) - 1] = '\0';
        v->title[sizeof(v->title) - 1] = '\0';
        v->thumbnail[sizeof(v->thumbnail) - 1] = '\0';
        v->channel[sizeof(v->channel) - 1] = '\0';
        v->published[sizeof(v->published) - 1] = '\0';
        if (v->is_channel != 0) {
            v->is_channel = 0;
            needs_resave = 1;
        }
        if (!is_valid_history_video_id(v->id)) {
            needs_resave = 1;
            continue;
        }
        if (valid_count != i) {
            history_videos[valid_count] = *v;
        }
        ++valid_count;
    }
    history_total = valid_count;
    if (needs_resave) {
        history_save_file();
    }

    vt_log(VT_LOG_INFO, "[Historial] Cargados %u videos guardados", history_total);
    return (int)history_total;
}

void history_shutdown(void)
{
    history_flush();
    if (s_history_mtx >= 0) {
        sceKernelDeleteMutex(s_history_mtx);
        s_history_mtx = -1;
    }
    if (s_history_io_mtx >= 0) {
        sceKernelDeleteMutex(s_history_io_mtx);
        s_history_io_mtx = -1;
    }
}

int history_add(const YoutubeVideo *video)
{
    int existing_index = -1;
    unsigned int i;

    if (!video || video->is_channel || !is_valid_history_video_id(video->id)) {
        return -1;
    }

    history_ensure_mutexes();
    if (s_history_mtx >= 0) sceKernelLockMutex(s_history_mtx, 1, NULL);

    for (i = 0; i < history_total; ++i) {
        if (strcmp(history_videos[i].id, video->id) == 0) {
            existing_index = (int)i;
            break;
        }
    }

    if (existing_index >= 0) {
        /* Desplazar elementos anteriores hacia abajo para mover el existente a la cima */
        YoutubeVideo current = history_videos[existing_index];
        for (i = (unsigned int)existing_index; i > 0; --i) {
            history_videos[i] = history_videos[i - 1];
        }
        history_videos[0] = current;
    } else {
        /* Insertar nuevo al inicio desplazando los existentes */
        unsigned int limit = history_total < HISTORY_MAX ? history_total : HISTORY_MAX - 1;
        for (i = limit; i > 0; --i) {
            history_videos[i] = history_videos[i - 1];
        }
        history_videos[0] = *video;
        if (history_total < HISTORY_MAX) {
            ++history_total;
        }
    }

    s_history_dirty = 1;
    unsigned int cur_total = history_total;
    if (s_history_mtx >= 0) sceKernelUnlockMutex(s_history_mtx, 1);

    vt_log(VT_LOG_INFO, "[Historial] Agregado en RAM id=%s total=%u (flush diferido)", video->id, cur_total);
    return 0;
}

unsigned int history_count(void)
{
    return history_total;
}

const YoutubeVideo *history_get(unsigned int index)
{
    if (index >= history_total) {
        return NULL;
    }
    return &history_videos[index];
}

void history_clear(void)
{
    history_ensure_mutexes();
    if (s_history_io_mtx >= 0) sceKernelLockMutex(s_history_io_mtx, 1, NULL);
    if (s_history_mtx >= 0) sceKernelLockMutex(s_history_mtx, 1, NULL);
    history_total = 0;
    s_history_dirty = 0;
    memset(history_videos, 0, sizeof(history_videos));
    if (s_history_mtx >= 0) sceKernelUnlockMutex(s_history_mtx, 1);
    remove(HISTORY_FILE);
    history_write_snapshot(NULL, 0);
    if (s_history_io_mtx >= 0) sceKernelUnlockMutex(s_history_io_mtx, 1);
    vt_log(VT_LOG_INFO, "[Historial] Historial vaciado");
}
