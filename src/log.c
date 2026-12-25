#include "log.h"
#include <debugnet.h>
#include <psp2/kernel/threadmgr.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>

static int log_ready = 0;
static FILE *s_log_file = NULL;
static SceUID s_log_mutex = -1;
static char s_log_io_buf[16 * 1024];

int vt_log_init(void)
{
    if (s_log_mutex < 0) {
        s_log_mutex = sceKernelCreateMutex("VitaTubeLogMutex", 0, 0, NULL);
    }

    int result = debugNetInit("192.168.31.8", 18194, DEBUG);
    log_ready = (result >= 0);

    mkdir("ux0:data", 0777);
    mkdir("ux0:data/VitaTube", 0777);
    s_log_file = fopen("ux0:data/VitaTube/vitatube.log", "w");
    if (s_log_file) {
        setvbuf(s_log_file, s_log_io_buf, _IOFBF, sizeof(s_log_io_buf));
        fprintf(s_log_file, "=== VitaTube Log Iniciado ===\n");
    }

    return 0;
}

void vt_log(int level, const char *format, ...)
{
    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);

    if (s_log_mutex >= 0) {
        sceKernelLockMutex(s_log_mutex, 1, NULL);
    }

    if (log_ready) {
        debugNetPrintf(level, "%s\n", message);
    }

    if (s_log_file) {
        fprintf(s_log_file, "%s\n", message);
        if (level == VT_LOG_ERROR) {
            fflush(s_log_file);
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
    if (s_log_file) {
        fprintf(s_log_file, "=== VitaTube Log Finalizado ===\n");
        fclose(s_log_file);
        s_log_file = NULL;
    }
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
