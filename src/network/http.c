#include "http.h"
#include "log.h"
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/http.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/libssl.h>
#include <psp2/sysmodule.h>
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define BROWSER_USER_AGENT "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"

static int http_ready;
static int http_template;
static SceUID s_http_mutex = -1;

int http_init(void)
{
    SceNetInitParam net_param;
    static unsigned char net_memory[256 * 1024];

    if (s_http_mutex < 0) {
        s_http_mutex = sceKernelCreateMutex("VitaTubeHttpMutex", 0, 0, NULL);
    }

    memset(&net_param, 0, sizeof(net_param));
    net_param.memory = net_memory;
    net_param.size = sizeof(net_memory);
    net_param.flags = 0;

    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    sceSysmoduleLoadModule(SCE_SYSMODULE_SSL);
    sceSysmoduleLoadModule(SCE_SYSMODULE_HTTP);
    sceSysmoduleLoadModule(SCE_SYSMODULE_HTTPS);

    if (sceNetInit(&net_param) < 0) {
        return -1;
    }
    sceNetCtlInit();
    sceSslInit(300 * 1024);
    if (sceHttpInit(256 * 1024) < 0) {
        sceNetTerm();
        return -1;
    }

    curl_global_init(CURL_GLOBAL_ALL);

    http_template = sceHttpCreateTemplate(BROWSER_USER_AGENT,
                                           SCE_HTTP_VERSION_1_1, 0);
    if (http_template < 0) {
        curl_global_cleanup();
        sceHttpTerm();
        sceSslTerm();
        sceNetCtlTerm();
        sceNetTerm();
        return -1;
    }

    http_ready = 1;
    return 0;
}

static int http_request(const char *url, const char *method, const char *body,
                        const char *token, char *response,
                        unsigned int response_size)
{
    int connection;
    int request;
    int status;
    int total = 0;
    int received;

    if (!http_ready || !url || !response || response_size < 2) {
        return -1;
    }

    if (s_http_mutex >= 0) sceKernelLockMutex(s_http_mutex, 1, NULL);

    vt_log(VT_LOG_DEBUG, "[HTTP] %s %s", method, url);
    connection = sceHttpCreateConnectionWithURL(http_template, url, 0);
    if (connection < 0) {
        vt_log(VT_LOG_ERROR, "[HTTP] Error creando conexion: %d", connection);
        if (s_http_mutex >= 0) sceKernelUnlockMutex(s_http_mutex, 1);
        return connection;
    }
    request = sceHttpCreateRequestWithURL(connection,
                                          strcmp(method, "POST") == 0
                                              ? SCE_HTTP_METHOD_POST
                                              : SCE_HTTP_METHOD_GET,
                                          url, body ? (unsigned int)strlen(body)
                                                    : 0);
    if (request < 0) {
        vt_log(VT_LOG_ERROR, "[HTTP] Error creando request: %d", request);
        sceHttpDeleteConnection(connection);
        if (s_http_mutex >= 0) sceKernelUnlockMutex(s_http_mutex, 1);
        return request;
    }

    sceHttpSetAutoRedirect(request, 1);
    sceHttpAddRequestHeader(request, "User-Agent", BROWSER_USER_AGENT, SCE_HTTP_HEADER_OVERWRITE);
    sceHttpAddRequestHeader(request, "Accept", "*/*", SCE_HTTP_HEADER_OVERWRITE);
    sceHttpAddRequestHeader(request, "Range", "bytes=0-", SCE_HTTP_HEADER_OVERWRITE);
    sceHttpAddRequestHeader(request, "Connection", "keep-alive", SCE_HTTP_HEADER_OVERWRITE);
    sceHttpSetConnectTimeOut(request, 15000000);
    sceHttpSetSendTimeOut(request, 15000000);
    sceHttpSetRecvTimeOut(request, 35000000);

    sceHttpAddRequestHeader(request, "Accept", "application/json", 0);
    if (body) {
        sceHttpAddRequestHeader(request, "Content-Type",
                                "application/json", 0);
    }
    if (token && token[0]) {
        char authorization[1024];
        snprintf(authorization, sizeof(authorization), "Bearer %s", token);
        sceHttpAddRequestHeader(request, "Authorization", authorization, 0);
    }
    status = sceHttpSendRequest(request, body, body ? strlen(body) : 0);
    if (status >= 0) {
        sceHttpGetStatusCode(request, &status);
    }
    vt_log(VT_LOG_DEBUG, "[HTTP] status=%d url=%s", status, url);
    if (status >= 0 && status < 400) {
        do {
            received = sceHttpReadData(request, response + total,
                                       response_size - 1 - total);
            if (received > 0) total += received;
        } while (received > 0 && total < (int)response_size - 1);
        response[total >= 0 && total < (int)response_size ? total : 0] = '\0';
    } else {
        vt_log(VT_LOG_ERROR, "[HTTP] respuesta fallida status=%d (0x%08X) url=%s",
               status, (unsigned int)status, url);
        response[0] = '\0';
        total = (status < 0) ? status : -status;
    }

    sceHttpDeleteRequest(request);
    sceHttpDeleteConnection(connection);
    if (s_http_mutex >= 0) sceKernelUnlockMutex(s_http_mutex, 1);
    return (total > 0) ? total : (total < 0 ? total : -1);
}

int http_get(const char *url, char *response, unsigned int response_size)
{
    return http_request(url, "GET", NULL, NULL, response, response_size);
}

int http_get_auth(const char *url, const char *token, char *response,
                  unsigned int response_size)
{
    return http_request(url, "GET", NULL, token, response, response_size);
}

int http_post_json(const char *url, const char *body, const char *token,
                   char *response, unsigned int response_size)
{
    return http_request(url, "POST", body, token, response, response_size);
}

int http_get_binary(const char *url, void *response, unsigned int response_size)
{
    int connection;
    int request;
    int status;
    int total = 0;
    int received;

    if (!http_ready || !url || !response || response_size == 0) return -1;
    if (s_http_mutex >= 0) sceKernelLockMutex(s_http_mutex, 1, NULL);

    vt_log(VT_LOG_DEBUG, "[HTTP] GET binario %s", url);
    connection = sceHttpCreateConnectionWithURL(http_template, url, 0);
    if (connection < 0) {
        vt_log(VT_LOG_ERROR, "[HTTP] Error creando conexion binaria: %d", connection);
        if (s_http_mutex >= 0) sceKernelUnlockMutex(s_http_mutex, 1);
        return connection;
    }
    request = sceHttpCreateRequestWithURL(connection, SCE_HTTP_METHOD_GET,
                                          url, 0);
    if (request < 0) {
        sceHttpDeleteConnection(connection);
        if (s_http_mutex >= 0) sceKernelUnlockMutex(s_http_mutex, 1);
        return request;
    }
    sceHttpSetAutoRedirect(request, 1);
    sceHttpAddRequestHeader(request, "User-Agent", BROWSER_USER_AGENT, SCE_HTTP_HEADER_OVERWRITE);
    sceHttpAddRequestHeader(request, "Accept", "*/*", SCE_HTTP_HEADER_OVERWRITE);
    sceHttpAddRequestHeader(request, "Range", "bytes=0-", SCE_HTTP_HEADER_OVERWRITE);
    sceHttpAddRequestHeader(request, "Connection", "keep-alive", SCE_HTTP_HEADER_OVERWRITE);
    sceHttpSetConnectTimeOut(request, 15000000);
    sceHttpSetSendTimeOut(request, 15000000);
    sceHttpSetRecvTimeOut(request, 25000000);
    status = sceHttpSendRequest(request, NULL, 0);
    if (status >= 0) sceHttpGetStatusCode(request, &status);
    vt_log(VT_LOG_DEBUG, "[HTTP] status=%d url=%s", status, url);
    if (status >= 0 && status < 400) {
        do {
            received = sceHttpReadData(request, (char *)response + total,
                                       response_size - total);
            if (received > 0) total += received;
        } while (received > 0 && total < (int)response_size);
    } else {
        total = -1;
    }
    sceHttpDeleteRequest(request);
    sceHttpDeleteConnection(connection);
    if (s_http_mutex >= 0) sceKernelUnlockMutex(s_http_mutex, 1);
    return total;
}

typedef struct {
    FILE *fp;
    volatile int *stop_flag;
    volatile unsigned int *bytes_downloaded;
    unsigned int total;
} CurlStreamDownloadCtx;

static size_t curl_stream_write_cb(void *ptr, size_t size, size_t nmemb, void *userp)
{
    CurlStreamDownloadCtx *ctx = (CurlStreamDownloadCtx *)userp;
    if (!ctx || !ctx->fp) return 0;
    if (ctx->stop_flag && *(ctx->stop_flag)) {
        return 0; /* Abortar descarga inmediatamente si el usuario cambio de video */
    }
    size_t realsize = size * nmemb;
    if (realsize == 0) return 0;
    size_t written = fwrite(ptr, 1, realsize, ctx->fp);
    if (written > 0) {
        fflush(ctx->fp);
        ctx->total += (unsigned int)written;
        if (ctx->bytes_downloaded) {
            *(ctx->bytes_downloaded) = ctx->total;
        }
    }
    return written;
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    volatile int *stop_flag;
} CurlMemBufCtx;

static size_t curl_mem_write_cb(void *ptr, size_t size, size_t nmemb, void *userp)
{
    CurlMemBufCtx *ctx = (CurlMemBufCtx *)userp;
    if (!ctx || !ctx->buf) return 0;
    if (ctx->stop_flag && *(ctx->stop_flag)) return 0;
    size_t realsize = size * nmemb;
    if (realsize == 0) return 0;
    size_t avail = (ctx->cap > ctx->len + 1) ? (ctx->cap - ctx->len - 1) : 0;
    size_t to_copy = (realsize < avail) ? realsize : avail;
    if (to_copy > 0) {
        memcpy(ctx->buf + ctx->len, ptr, to_copy);
        ctx->len += to_copy;
        ctx->buf[ctx->len] = '\0';
    }
    return realsize;
}

static int curl_fetch_text_reuse(CURL *curl, const char *url, const char *ua,
                                 char *buf, size_t cap, volatile int *stop_flag)
{
    if (!curl || !url || !buf || cap < 2) return -1;
    CurlMemBufCtx mctx;
    mctx.buf = buf;
    mctx.len = 0;
    mctx.cap = cap;
    mctx.stop_flag = stop_flag;
    buf[0] = '\0';

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, ua);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_mem_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&mctx);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (res != CURLE_OK || code >= 400 || mctx.len == 0) {
        return -1;
    }
    return (int)mctx.len;
}

static void hls_sleep_interruptible(int total_ms, volatile int *stop_flag)
{
    int elapsed = 0;
    while (elapsed < total_ms) {
        if (stop_flag && *stop_flag) return;
        int step = (total_ms - elapsed > 100) ? 100 : (total_ms - elapsed);
        sceKernelDelayThread(step * 1000);
        elapsed += step;
    }
}

static int pick_hls_variant_url(const char *manifest, char *out_url, size_t out_sz)
{
    if (!manifest || !out_url || out_sz == 0) return -1;
    out_url[0] = '\0';

    int best_score = -1;
    char best_url[2048] = {0};

    const char *p = manifest;
    int pending_inf = 0;
    int cur_score = -1;

    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) {
            len--;
        }

        if (len > 0) {
            if (strncmp(p, "#EXT-X-STREAM-INF:", 18) == 0) {
                char info_line[512];
                size_t clen = len < sizeof(info_line) - 1 ? len : sizeof(info_line) - 1;
                memcpy(info_line, p, clen);
                info_line[clen] = '\0';

                /* Solo aceptar variantes muxed (sin pista AUDIO externa separada) */
                if (strstr(info_line, "AUDIO=") != NULL) {
                    pending_inf = 0;
                } else {
                    int h = 0;
                    const char *res_pos = strstr(info_line, "RESOLUTION=");
                    if (res_pos) {
                        const char *x_pos = strchr(res_pos + 11, 'x');
                        if (x_pos) h = (int)strtol(x_pos + 1, NULL, 10);
                    }
                    int is_h264 = (strstr(info_line, "avc1") != NULL);
                    int is_unsupported = (strstr(info_line, "av01") != NULL || strstr(info_line, "vp9") != NULL);

                    int score = h;
                    if (h > 0 && h <= 480) {
                        score += 2000; /* Ideal para pantalla 544p y Wi-Fi de PS Vita */
                    } else if (h > 480 && h <= 720) {
                        score += 1000;
                    }
                    if (is_h264) score += 500;
                    if (is_unsupported) score -= 3000;

                    cur_score = score;
                    pending_inf = 1;
                }
            } else if (p[0] != '#' && pending_inf) {
                if (strncmp(p, "https://", 8) == 0 || strncmp(p, "http://", 7) == 0) {
                    if (cur_score > best_score && len < sizeof(best_url)) {
                        memcpy(best_url, p, len);
                        best_url[len] = '\0';
                        best_score = cur_score;
                    }
                }
                pending_inf = 0;
            }
        }

        if (!eol) break;
        p = eol + 1;
    }

    if (best_url[0] != '\0') {
        snprintf(out_url, out_sz, "%s", best_url);
        return 0;
    }
    return -1;
}

static int http_download_file_hls(const char *manifest_url, const char *dest_path,
                                  volatile int *stop_flag,
                                  volatile unsigned int *bytes_downloaded)
{
    FILE *fp = fopen(dest_path, "wb");
    if (!fp) return -1;

    CURL *curl = curl_easy_init();
    if (!curl) {
        fclose(fp);
        return -1;
    }

    const size_t M3U8_CAP = 64 * 1024;
    char *m3u8_buf = (char *)malloc(M3U8_CAP);
    if (!m3u8_buf) {
        curl_easy_cleanup(curl);
        fclose(fp);
        return -1;
    }

    const char *ua = "com.google.android.youtube/20.10.38 (Linux; U; Android 11) gzip";
    if (strstr(manifest_url, "c=IOS") != NULL) {
        ua = "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";
    }

    vt_log(VT_LOG_INFO, "[HTTP-HLS] Descargando manifiesto maestro directo de YouTube...");
    int mlen = curl_fetch_text_reuse(curl, manifest_url, ua, m3u8_buf, M3U8_CAP, stop_flag);
    if (mlen <= 0) {
        vt_log(VT_LOG_WARN, "[HTTP-HLS] Fallo al obtener manifiesto maestro");
        free(m3u8_buf);
        curl_easy_cleanup(curl);
        fclose(fp);
        return 0;
    }

    char media_url[2048];
    media_url[0] = '\0';
    if (strstr(m3u8_buf, "#EXT-X-STREAM-INF:") != NULL) {
        if (pick_hls_variant_url(m3u8_buf, media_url, sizeof(media_url)) != 0) {
            vt_log(VT_LOG_WARN, "[HTTP-HLS] No se encontro variante muxed H.264+AAC en el manifiesto");
            free(m3u8_buf);
            curl_easy_cleanup(curl);
            fclose(fp);
            return 0;
        }
        vt_log(VT_LOG_INFO, "[HTTP-HLS] Variante muxed seleccionada correctamente");
    } else if (strstr(m3u8_buf, "#EXTINF:") != NULL) {
        snprintf(media_url, sizeof(media_url), "%s", manifest_url);
    } else {
        vt_log(VT_LOG_WARN, "[HTTP-HLS] Manifiesto no reconocido");
        free(m3u8_buf);
        curl_easy_cleanup(curl);
        fclose(fp);
        return 0;
    }

    CurlStreamDownloadCtx sctx;
    sctx.fp = fp;
    sctx.stop_flag = stop_flag;
    sctx.bytes_downloaded = bytes_downloaded;
    sctx.total = 0;

    long long last_seq = -1;
    int consecutive_errors = 0;

    while (!stop_flag || !(*stop_flag)) {
        int plen = curl_fetch_text_reuse(curl, media_url, ua, m3u8_buf, M3U8_CAP, stop_flag);
        if (plen <= 0) {
            consecutive_errors++;
            if (consecutive_errors >= 3 || sctx.total == 0) {
                vt_log(VT_LOG_WARN, "[HTTP-HLS] Error al refrescar playlist (%d)", consecutive_errors);
                break;
            }
            hls_sleep_interruptible(1000, stop_flag);
            continue;
        }
        consecutive_errors = 0;

        long long media_seq = 0;
        int is_endlist = (strstr(m3u8_buf, "#EXT-X-ENDLIST") != NULL);
        int total_segs = 0;

        /* Primera pasada: leer MEDIA-SEQUENCE y contar segmentos */
        const char *p = m3u8_buf;
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t len = eol ? (size_t)(eol - p) : strlen(p);
            while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;
            if (len > 0) {
                if (strncmp(p, "#EXT-X-MEDIA-SEQUENCE:", 22) == 0) {
                    media_seq = strtoll(p + 22, NULL, 10);
                } else if (p[0] != '#' && (strncmp(p, "https://", 8) == 0 || strncmp(p, "http://", 7) == 0)) {
                    total_segs++;
                }
            }
            if (!eol) break;
            p = eol + 1;
        }

        if (last_seq < 0) {
            /* Empezar con los ultimos 3 segmentos para arrancar cerca del vivo sin cortes */
            last_seq = (total_segs > 3) ? (media_seq + total_segs - 4) : (media_seq - 1);
            vt_log(VT_LOG_INFO, "[HTTP-HLS] Playlist en vivo lista (seq=%lld segs=%d)", media_seq, total_segs);
        }

        int downloaded_now = 0;
        int seg_idx = 0;
        p = m3u8_buf;
        while (*p && (!stop_flag || !(*stop_flag))) {
            const char *eol = strchr(p, '\n');
            size_t len = eol ? (size_t)(eol - p) : strlen(p);
            while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;

            if (len > 0 && p[0] != '#' && (strncmp(p, "https://", 8) == 0 || strncmp(p, "http://", 7) == 0)) {
                long long cur_seq = media_seq + seg_idx;
                seg_idx++;
                if (cur_seq > last_seq && len < 2048) {
                    char seg_url[2048];
                    memcpy(seg_url, p, len);
                    seg_url[len] = '\0';

                    curl_easy_setopt(curl, CURLOPT_URL, seg_url);
                    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
                    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
                    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
                    curl_easy_setopt(curl, CURLOPT_USERAGENT, ua);
                    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_stream_write_cb);
                    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&sctx);
                    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 65536L);
                    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 25L);

                    CURLcode sres = curl_easy_perform(curl);
                    if (sres == CURLE_OK) {
                        last_seq = cur_seq;
                        downloaded_now++;
                    } else if (stop_flag && *stop_flag) {
                        break;
                    } else {
                        vt_log(VT_LOG_WARN, "[HTTP-HLS] Fallo segmento seq=%lld res=%d", cur_seq, (int)sres);
                        break;
                    }
                }
            }

            if (!eol) break;
            p = eol + 1;
        }

        if (is_endlist) break;
        hls_sleep_interruptible(downloaded_now > 0 ? 500 : 1200, stop_flag);
    }

    vt_log(VT_LOG_INFO, "[HTTP-HLS] Sesion HLS finalizada (bytes=%u)", sctx.total);
    free(m3u8_buf);
    curl_easy_cleanup(curl);
    fclose(fp);
    return (int)sctx.total;
}

static int http_download_file_curl(const char *url, const char *dest_path,
                                   volatile int *stop_flag,
                                   volatile unsigned int *bytes_downloaded)
{
    if (strstr(url, ".m3u8") != NULL ||
        strstr(url, "/hls_variant/") != NULL ||
        strstr(url, "/hls_playlist/") != NULL) {
        return http_download_file_hls(url, dest_path, stop_flag, bytes_downloaded);
    }

    FILE *fp = fopen(dest_path, "wb");
    if (!fp) return -1;

    CURL *curl = curl_easy_init();
    if (!curl) {
        fclose(fp);
        return -1;
    }

    CurlStreamDownloadCtx ctx;
    ctx.fp = fp;
    ctx.stop_flag = stop_flag;
    ctx.bytes_downloaded = bytes_downloaded;
    ctx.total = 0;

    const char *ua = "com.google.android.apps.youtube.vr.oculus/1.61.48 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip";
    if (strstr(url, "c=IOS") != NULL) {
        ua = "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";
    } else if (strstr(url, "c=ANDROID_VR") != NULL) {
        ua = "com.google.android.apps.youtube.vr.oculus/1.61.48 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip";
    } else if (strstr(url, "c=ANDROID") != NULL) {
        ua = "com.google.android.youtube/20.10.38 (Linux; U; Android 11) gzip";
    } else if (strstr(url, "c=TVHTML5") != NULL) {
        ua = "Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version";
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, ua);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_stream_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&ctx);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 65536L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 20L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    vt_log(VT_LOG_INFO, "[HTTP] Descarga curl finalizada res=%d status=%ld bytes=%u",
           (int)res, http_code, ctx.total);

    curl_easy_cleanup(curl);
    fclose(fp);
    if (http_code >= 400 || (res != CURLE_OK && ctx.total < 10000)) {
        return 0;
    }
    return (int)ctx.total;
}

int http_download_file(const char *url, const char *dest_path, volatile int *stop_flag, volatile unsigned int *bytes_downloaded)
{
    int stream_tmpl;
    int connection;
    int request;
    int status;
    unsigned int total = 0;
    int received;
    FILE *fp;
    static char chunk_buf[64 * 1024];

    if (!http_ready || !url || !dest_path) return -1;

    if (strncmp(url, "https://", 8) == 0) {
        vt_log(VT_LOG_INFO, "[HTTP] Descargando stream HTTPS directo con libcurl a %s", dest_path);
        return http_download_file_curl(url, dest_path, stop_flag, bytes_downloaded);
    }

    vt_log(VT_LOG_INFO, "[HTTP] Descargando stream continuo desde '%s' a %s", url, dest_path);
    fp = fopen(dest_path, "wb");
    if (!fp) {
        vt_log(VT_LOG_ERROR, "[HTTP] No se pudo abrir %s para escritura", dest_path);
        return -1;
    }

    stream_tmpl = sceHttpCreateTemplate(BROWSER_USER_AGENT, SCE_HTTP_VERSION_1_1, 0);
    if (stream_tmpl < 0) {
        stream_tmpl = http_template;
    }

    connection = sceHttpCreateConnectionWithURL(stream_tmpl, url, 0);
    if (connection < 0) {
        vt_log(VT_LOG_ERROR, "[HTTP] Error conexion stream: %d", connection);
        if (stream_tmpl != http_template && stream_tmpl >= 0) sceHttpDeleteTemplate(stream_tmpl);
        fclose(fp);
        return connection;
    }

    request = sceHttpCreateRequestWithURL(connection, SCE_HTTP_METHOD_GET, url, 0);
    if (request < 0) {
        vt_log(VT_LOG_ERROR, "[HTTP] Error request stream: %d", request);
        sceHttpDeleteConnection(connection);
        if (stream_tmpl != http_template && stream_tmpl >= 0) sceHttpDeleteTemplate(stream_tmpl);
        fclose(fp);
        return request;
    }

    sceHttpSetAutoRedirect(request, 1);
    sceHttpAddRequestHeader(request, "User-Agent", BROWSER_USER_AGENT, SCE_HTTP_HEADER_OVERWRITE);
    sceHttpAddRequestHeader(request, "Accept", "*/*", SCE_HTTP_HEADER_OVERWRITE);
    sceHttpAddRequestHeader(request, "Range", "bytes=0-", SCE_HTTP_HEADER_OVERWRITE);
    sceHttpAddRequestHeader(request, "Connection", "keep-alive", SCE_HTTP_HEADER_OVERWRITE);
    sceHttpSetConnectTimeOut(request, 15000000);
    sceHttpSetSendTimeOut(request, 15000000);
    sceHttpSetRecvTimeOut(request, 30000000);

    status = sceHttpSendRequest(request, NULL, 0);
    if (status >= 0) sceHttpGetStatusCode(request, &status);
    vt_log(VT_LOG_INFO, "[HTTP] Descarga stream iniciada. status=%d", status);

    if (status >= 200 && status < 400) {
        while (!stop_flag || !(*stop_flag)) {
            received = sceHttpReadData(request, chunk_buf, sizeof(chunk_buf));
            if (received <= 0) break;

            size_t written = fwrite(chunk_buf, 1, received, fp);
            if (written > 0) {
                fflush(fp);
                total += (unsigned int)written;
                if (bytes_downloaded) *bytes_downloaded = total;
            }
        }
    } else {
        total = 0;
    }

    fclose(fp);
    sceHttpDeleteRequest(request);
    sceHttpDeleteConnection(connection);
    if (stream_tmpl != http_template && stream_tmpl >= 0) sceHttpDeleteTemplate(stream_tmpl);
    return (int)total;
}

void http_shutdown(void)
{
    if (http_template >= 0) sceHttpDeleteTemplate(http_template);
    if (s_http_mutex >= 0) {
        sceKernelDeleteMutex(s_http_mutex);
        s_http_mutex = -1;
    }
    if (http_ready) {
        curl_global_cleanup();
        sceHttpTerm();
        sceSslTerm();
        sceNetCtlTerm();
        sceNetTerm();
    }
    sceSysmoduleUnloadModule(SCE_SYSMODULE_HTTPS);
    sceSysmoduleUnloadModule(SCE_SYSMODULE_HTTP);
    sceSysmoduleUnloadModule(SCE_SYSMODULE_SSL);
    sceSysmoduleUnloadModule(SCE_SYSMODULE_NET);
    http_template = -1;
    http_ready = 0;
}
