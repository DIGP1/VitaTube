#include "log.h"
#include <debugnet.h>
#include <psp2/kernel/threadmgr.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static int log_ready = 0;
static volatile int s_file_log_enabled = 0;
static int s_file_opened_once = 0;
static FILE *s_log_file = NULL;
static SceUID s_log_mutex = -1;
static char s_log_io_buf[16 * 1024];

extern void __real_debugNetPrintf(int level, const char *format, ...);

/* Intercepta llamadas directas a debugNetPrintf (por ejemplo desde libmpv.a) para evitar
 * crashes C2-12828-1 cuando los logs estan desactivados y no se llamo a debugNetInit(). */
void __wrap_debugNetPrintf(int level, const char *format, ...)
{
    if (!s_file_log_enabled || !log_ready || !format) {
        return;
    }

    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);

    if (s_log_mutex >= 0) {
        sceKernelLockMutex(s_log_mutex, 1, NULL);
    }

    if (s_file_log_enabled && log_ready) {
        __real_debugNetPrintf(level, "%s", message);
    }

    if (s_log_mutex >= 0) {
        sceKernelUnlockMutex(s_log_mutex, 1);
    }
}

static int read_saved_log_setting(void)
{
    FILE *cfg = fopen("ux0:data/VitaTube/config.ini", "r");
    if (!cfg) return 0;
    char line[192];
    int enabled = 0;
    while (fgets(line, sizeof(line), cfg)) {
        if (strncmp(line, "save_logs=", 10) == 0) {
            int v = 0;
            if (sscanf(line + 10, "%d", &v) == 1) {
                enabled = (v != 0) ? 1 : 0;
            }
            break;
        }
    }
    fclose(cfg);
    return enabled;
}

static void open_log_file_locked(void)
{
    if (s_log_file) return;
    mkdir("ux0:data", 0777);
    mkdir("ux0:data/VitaTube", 0777);
    const char *mode = s_file_opened_once ? "a" : "w";
    s_log_file = fopen("ux0:data/VitaTube/vitatube.log", mode);
    if (s_log_file) {
        setvbuf(s_log_file, s_log_io_buf, _IOFBF, sizeof(s_log_io_buf));
        fprintf(s_log_file, s_file_opened_once
                ? "=== VitaTube Log Reactivado ===\n"
                : "=== VitaTube Log Iniciado ===\n");
        s_file_opened_once = 1;
    }
}

static void close_log_file_locked(const char *footer)
{
    if (!s_log_file) return;
    if (footer && footer[0]) {
        fprintf(s_log_file, "%s\n", footer);
    }
    fclose(s_log_file);
    s_log_file = NULL;
}

int vt_log_init(void)
{
    if (s_log_mutex < 0) {
        s_log_mutex = sceKernelCreateMutex("VitaTubeLogMutex", 0, 0, NULL);
    }

    s_file_log_enabled = read_saved_log_setting();
    if (s_file_log_enabled) {
        int result = debugNetInit("192.168.31.8", 18194, DEBUG);
        log_ready = (result >= 0);
        open_log_file_locked();
    }

    return 0;
}

int vt_log_is_file_enabled(void)
{
    return s_file_log_enabled ? 1 : 0;
}

void vt_log_set_file_enabled(int enabled)
{
    int want = enabled ? 1 : 0;
    if (s_log_mutex >= 0) {
        sceKernelLockMutex(s_log_mutex, 1, NULL);
    }

    s_file_log_enabled = want;
    if (want) {
        if (!log_ready) {
            int result = debugNetInit("192.168.31.8", 18194, DEBUG);
            log_ready = (result >= 0);
        }
        open_log_file_locked();
    } else {
        close_log_file_locked("=== VitaTube Log Desactivado ===");
        if (log_ready) {
            debugNetFinish();
            log_ready = 0;
        }
    }

    if (s_log_mutex >= 0) {
        sceKernelUnlockMutex(s_log_mutex, 1);
    }
}

void vt_log(int level, const char *format, ...)
{
    if (!s_file_log_enabled) {
        return;
    }

    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);

    if (s_log_mutex >= 0) {
        sceKernelLockMutex(s_log_mutex, 1, NULL);
    }

    if (s_file_log_enabled) {
        if (log_ready) {
            __real_debugNetPrintf(level, "%s\n", message);
        }

        if (s_log_file) {
            fprintf(s_log_file, "%s\n", message);
            if (level == VT_LOG_ERROR) {
                fflush(s_log_file);
            }
        }
    }

    if (s_log_mutex >= 0) {
        sceKernelUnlockMutex(s_log_mutex, 1);
    }
}

void vt_log_finish(void)
{
    if (s_log_mutex >= 0) {
        sceKernelLockMutex(s_log_mutex, 1, NULL);
    }
    close_log_file_locked("=== VitaTube Log Finalizado ===");
    s_file_log_enabled = 0;
    if (log_ready) {
        debugNetFinish();
        log_ready = 0;
    }
    if (s_log_mutex >= 0) {
        sceKernelUnlockMutex(s_log_mutex, 1);
        sceKernelDeleteMutex(s_log_mutex);
        s_log_mutex = -1;
    }
}
