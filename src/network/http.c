#include "http.h"
#include "log.h"
#include "i18n.h"
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/net/http.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/libssl.h>
#include <psp2/sysmodule.h>
#include <sys/socket.h>
#include <curl/curl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>

#define BROWSER_USER_AGENT "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"

static int http_ready;
static int http_template;
static SceUID s_http_mutex = -1;

int http_init(void)
{
    SceNetInitParam net_param;
    /* 4 MB para sceNet: amplio margen para ventanas TCP, cambios rapidos de calidad y watchtime */
    static unsigned char net_memory[4 * 1024 * 1024];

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
    sceSslInit(512 * 1024);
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

static unsigned int s_preferred_quality = 480;
static unsigned int s_preferred_fps = 30;
static HttpQualityOption s_avail_qualities[HTTP_MAX_QUALITIES];
static volatile int s_avail_quality_count = 0;
static volatile unsigned int s_active_height = 0;
static volatile unsigned int s_active_fps = 0;
static char s_preferred_audio_id[64] = "";
static HttpAudioTrackOption s_avail_audio_tracks[HTTP_MAX_AUDIO_TRACKS];
static volatile int s_avail_audio_count = 0;
static char s_active_audio_id[64] = "";
static char s_active_audio_label[64] = "";
static volatile int s_high_bitrate_stream = 0;
static volatile uint64_t *s_stream_read_pos_ptr = NULL;
static volatile int *s_stream_urgent_ptr = NULL;

static int http_strcasestr_has(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0') {
            char a = p[i];
            char b = needle[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
            if (a != b) break;
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

const char *http_lang_code_to_spanish(const char *lang)
{
    if (!lang || !lang[0]) return NULL;
    static const struct { const char *code; const char *name; } map[] = {
        {"es-419", "Espanol (Latam)"},
        {"es-MX",  "Espanol (Mexico)"},
        {"es-US",  "Espanol (EE.UU.)"},
        {"es-ES",  "Espanol (Espana)"},
        {"es",     "Espanol"},
        {"en-US",  "Ingles (EE.UU.)"},
        {"en-GB",  "Ingles (Reino Unido)"},
        {"en-IN",  "Ingles (India)"},
        {"en",     "Ingles"},
        {"pt-BR",  "Portugues (Brasil)"},
        {"pt-PT",  "Portugues (Portugal)"},
        {"pt",     "Portugues"},
        {"fr-CA",  "Frances (Canada)"},
        {"fr",     "Frances"},
        {"de",     "Aleman"},
        {"it",     "Italiano"},
        {"ru",     "Ruso"},
        {"ja",     "Japones"},
        {"ko",     "Coreano"},
        {"zh-Hans","Chino (Simplificado)"},
        {"zh-CN",  "Chino (Simplificado)"},
        {"zh-Hant","Chino (Tradicional)"},
        {"zh-TW",  "Chino (Tradicional)"},
        {"zh",     "Chino"},
        {"ar",     "Arabe"},
        {"hi",     "Hindi"},
        {"bn",     "Bengali"},
        {"id",     "Indonesio"},
        {"vi",     "Vietnamita"},
        {"th",     "Tailandes"},
        {"tr",     "Turco"},
        {"pl",     "Polaco"},
        {"nl",     "Neerlandes"},
        {"sv",     "Sueco"},
        {"uk",     "Ucraniano"},
        {"ro",     "Rumano"},
        {"el",     "Griego"},
        {"he",     "Hebreo"},
        {"iw",     "Hebreo"},
        {"fa",     "Persa"},
        {"ur",     "Urdu"},
        {"ta",     "Tamil"},
        {"te",     "Telugu"},
        {"mr",     "Marati"},
        {"gu",     "Guyarati"},
        {"kn",     "Canares"},
        {"ml",     "Malabar"},
        {"pa",     "Panyabi"},
        {"fil",    "Filipino"},
        {"tl",     "Tagalo"},
        {"ms",     "Malayo"},
        {"cs",     "Checo"},
        {"hu",     "Hungaro"},
        {"fi",     "Finlandes"},
        {"da",     "Danes"},
        {"no",     "Noruego"},
        {"nb",     "Noruego"},
        {"sk",     "Eslovaco"},
        {"bg",     "Bulgaro"},
        {"hr",     "Croata"},
        {"sr",     "Serbio"},
        {"ca",     "Catalan"},
        {"sw",     "Suajili"},
        {"am",     "Amarico"},
        {"my",     "Birmano"},
        {"km",     "Jemer"},
        {"lo",     "Lao"},
        {"ne",     "Nepali"},
        {"si",     "Cingales"},
        {"uz",     "Uzbeko"},
        {"kk",     "Kazajo"},
        {"az",     "Azeri"},
        {"ka",     "Georgiano"},
        {"hy",     "Armenio"},
        {NULL, NULL}
    };
    /* Coincidencia exacta primero (ej. es-419, pt-BR) */
    for (int i = 0; map[i].code != NULL; i++) {
        if (strcasecmp(lang, map[i].code) == 0) {
            return map[i].name;
        }
    }
    /* Coincidencia por prefijo antes del '-' (ej. ar-SA -> ar) */
    char base[16] = {0};
    size_t blen = 0;
    while (lang[blen] && lang[blen] != '-' && lang[blen] != '_' && blen + 1 < sizeof(base)) {
        base[blen] = lang[blen];
        blen++;
    }
    base[blen] = '\0';
    for (int i = 0; map[i].code != NULL; i++) {
        if (strcasecmp(base, map[i].code) == 0) {
            return map[i].name;
        }
    }
    return NULL;
}

static int http_has_non_latin_script(const char *s)
{
    if (!s) return 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if (*p < 0x80) {
            p++;
        } else if ((*p & 0xE0) == 0xC0 && p[1]) {
            unsigned int cp = ((unsigned int)(p[0] & 0x1F) << 6) | (unsigned int)(p[1] & 0x3F);
            if (cp >= 0x0370) return 1; /* Fuera de Latin/acentos */
            p += 2;
        } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
            return 1; /* Arabe, Devanagari, Bengali, Tailandes, CJK, etc. */
        } else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
            return 1;
        } else {
            p++;
        }
    }
    return 0;
}

void http_set_preferred_quality(unsigned int max_quality)
{
    if (max_quality >= 144 && max_quality <= 720) {
        s_preferred_quality = max_quality;
    } else if (max_quality > 720) {
        s_preferred_quality = 720;
    } else {
        s_preferred_quality = 480;
    }
}

void http_set_preferred_fps(unsigned int max_fps)
{
    s_preferred_fps = (max_fps >= 45) ? 60 : 30;
}

unsigned int http_get_preferred_fps(void)
{
    return s_preferred_fps;
}

void http_clear_available_qualities(void)
{
    s_avail_quality_count = 0;
    s_active_height = 0;
    s_active_fps = 0;
    s_high_bitrate_stream = 0;
}

int http_get_available_qualities(HttpQualityOption *out, int max_count)
{
    int cnt = s_avail_quality_count;
    if (cnt < 0) cnt = 0;
    if (cnt > HTTP_MAX_QUALITIES) cnt = HTTP_MAX_QUALITIES;
    if (out && max_count > 0) {
        if (cnt > max_count) cnt = max_count;
        for (int i = 0; i < cnt; i++) {
            out[i] = s_avail_qualities[i];
        }
    }
    return cnt;
}

int http_get_active_quality(unsigned int *out_height, unsigned int *out_fps)
{
    if (s_active_height == 0) return 0;
    if (out_height) *out_height = s_active_height;
    if (out_fps) *out_fps = s_active_fps > 0 ? s_active_fps : 30;
    return 1;
}

void http_set_preferred_audio_track(const char *track_id)
{
    if (!track_id || !track_id[0]) {
        s_preferred_audio_id[0] = '\0';
        return;
    }
    snprintf(s_preferred_audio_id, sizeof(s_preferred_audio_id), "%s", track_id);
}

const char *http_get_preferred_audio_track(void)
{
    return s_preferred_audio_id;
}

void http_clear_available_audio_tracks(void)
{
    s_avail_audio_count = 0;
    s_active_audio_id[0] = '\0';
    s_active_audio_label[0] = '\0';
}

int http_get_available_audio_tracks(HttpAudioTrackOption *out, int max_count)
{
    int cnt = s_avail_audio_count;
    if (cnt < 0) cnt = 0;
    if (cnt > HTTP_MAX_AUDIO_TRACKS) cnt = HTTP_MAX_AUDIO_TRACKS;
    if (out && max_count > 0) {
        if (cnt > max_count) cnt = max_count;
        for (int i = 0; i < cnt; i++) {
            out[i] = s_avail_audio_tracks[i];
        }
    }
    return cnt;
}

int http_get_active_audio_track(char *out_id, unsigned int id_sz,
                                char *out_label, unsigned int label_sz)
{
    if (s_active_audio_label[0] == '\0' && s_active_audio_id[0] == '\0') return 0;
    if (out_id && id_sz > 0) {
        snprintf(out_id, id_sz, "%s", s_active_audio_id);
    }
    if (out_label && label_sz > 0) {
        snprintf(out_label, label_sz, "%s", s_active_audio_label);
    }
    return 1;
}

int http_is_high_bitrate_stream(void)
{
    return s_high_bitrate_stream;
}

void http_set_stream_read_pos(volatile uint64_t *read_pos_ptr, volatile int *urgent_ptr)
{
    s_stream_read_pos_ptr = read_pos_ptr;
    s_stream_urgent_ptr = urgent_ptr;
}

static unsigned int canonical_quality_tier(int short_side)
{
    if (short_side <= 0) return 0;
    if (short_side <= 165) return 144;
    if (short_side <= 265) return 240;
    if (short_side <= 390) return 360;
    if (short_side <= 520) return 480;
    if (short_side <= 760) return 720;
    return 1080;
}

static int curl_stop_progress_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                                 curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    volatile int *stop_flag = (volatile int *)clientp;
    return (stop_flag && *stop_flag) ? 1 : 0;
}

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    size_t max_cap;
    volatile int *stop_flag;
} CurlDynBufCtx;

static size_t curl_dyn_write_cb(void *ptr, size_t size, size_t nmemb, void *userp)
{
    CurlDynBufCtx *ctx = (CurlDynBufCtx *)userp;
    if (!ctx) return 0;
    if (ctx->stop_flag && *(ctx->stop_flag)) return 0;
    size_t realsize = size * nmemb;
    if (realsize == 0) return 0;

    if (ctx->len + realsize + 1 > ctx->cap) {
        size_t new_cap = ctx->cap ? ctx->cap * 2 : (64 * 1024);
        while (new_cap < ctx->len + realsize + 1) {
            new_cap *= 2;
        }
        if (new_cap > ctx->max_cap) {
            if (ctx->len + realsize + 1 > ctx->max_cap) return 0;
            new_cap = ctx->max_cap;
        }
        uint8_t *nb = (uint8_t *)realloc(ctx->buf, new_cap);
        if (!nb) return 0;
        ctx->buf = nb;
        ctx->cap = new_cap;
    }
    memcpy(ctx->buf + ctx->len, ptr, realsize);
    ctx->len += realsize;
    ctx->buf[ctx->len] = '\0';
    return realsize;
}

static int curl_sockopt_rcvbuf_cb(void *clientp, curl_socket_t curlfd, curlsocktype purpose)
{
    (void)clientp;
    if (purpose == CURLSOCKTYPE_IPCXN) {
        /* 64 KB por socket: evita agotar mbufs de sceNet al cambiar calidad rapidamente */
        int rcvbuf = 64 * 1024;
        setsockopt(curlfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    }
    return CURL_SOCKOPT_OK;
}

static int curl_fetch_dyn_reuse_ex(CURL *curl, const char *url, const char *ua,
                                   CurlDynBufCtx *ctx, long timeout_sec,
                                   int fresh_connect, curl_off_t max_recv_speed,
                                   int *out_curl_err, long *out_http_code)
{
    if (!curl || !url || !ctx) return -1;
    ctx->len = 0;
    if (ctx->buf && ctx->cap > 0) ctx->buf[0] = '\0';

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, ua);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_dyn_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)ctx);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 131072L);
    curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, fresh_connect ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_MAX_RECV_SPEED_LARGE, max_recv_speed);
    curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, curl_sockopt_rcvbuf_cb);
    curl_easy_setopt(curl, CURLOPT_SOCKOPTDATA, NULL);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    if (ctx->stop_flag) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_stop_progress_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, (void *)ctx->stop_flag);
    } else {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
    }

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (out_curl_err) *out_curl_err = (int)res;
    if (out_http_code) *out_http_code = code;
    if (res != CURLE_OK || code >= 400 || ctx->len == 0) {
        return -1;
    }
    return (int)ctx->len;
}

static int curl_fetch_dyn_reuse(CURL *curl, const char *url, const char *ua,
                                CurlDynBufCtx *ctx, long timeout_sec)
{
    return curl_fetch_dyn_reuse_ex(curl, url, ua, ctx, timeout_sec, 0, 0, NULL, NULL);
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

/* ============================================================================
 * Muxer MPEG-TS puro en C (ISO/IEC 13818-1) para combinar segmentos HLS
 * de video H.264 (.ts) + audio ADTS AAC (ID3 + ADTS) en un unico flujo .ts
 * reproducible directamente por libmpv/ff_mpegts_demuxer sin audio-files.
 * ============================================================================ */
static uint32_t mpegts_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= ((uint32_t)data[i]) << 24;
        for (int b = 0; b < 8; b++) {
            if (crc & 0x80000000u) {
                crc = (crc << 1) ^ 0x04C11DB7u;
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}

typedef struct {
    uint16_t video_pid;
    uint16_t audio_pid;
    uint8_t pat_cc;
    uint8_t pmt_cc;
    uint8_t video_cc;
    uint8_t audio_cc;
    uint64_t next_audio_pts;
    int has_pts_init;
    uint8_t *audio_ts_buf;
    size_t audio_ts_cap;
    uint8_t *out_buf;
    size_t out_cap;
} SimpleTsMuxer;

static void ts_build_pat_packet(uint8_t pkt[188], uint8_t *cc)
{
    memset(pkt, 0xFF, 188);
    pkt[0] = 0x47;
    pkt[1] = 0x40;
    pkt[2] = 0x00;
    pkt[3] = (uint8_t)(0x10 | ((*cc) & 0x0F));
    *cc = (uint8_t)(((*cc) + 1) & 0x0F);
    pkt[4] = 0x00; /* pointer_field */

    uint8_t *s = pkt + 5;
    s[0] = 0x00; /* table_id = PAT */
    s[1] = 0xB0;
    s[2] = 0x0D; /* section_length = 13 */
    s[3] = 0x00;
    s[4] = 0x01; /* transport_stream_id = 1 */
    s[5] = 0xC1; /* version=0, current_next=1 */
    s[6] = 0x00; /* section_number */
    s[7] = 0x00; /* last_section_number */
    s[8] = 0x00;
    s[9] = 0x01; /* program_number = 1 */
    s[10] = 0xEF;
    s[11] = 0xFF; /* PMT PID = 0x0FFF */

    uint32_t crc = mpegts_crc32(s, 12);
    s[12] = (uint8_t)((crc >> 24) & 0xFF);
    s[13] = (uint8_t)((crc >> 16) & 0xFF);
    s[14] = (uint8_t)((crc >> 8) & 0xFF);
    s[15] = (uint8_t)(crc & 0xFF);
}

static void ts_build_pmt_packet(uint8_t pkt[188], uint16_t video_pid, uint16_t audio_pid, uint8_t *cc)
{
    memset(pkt, 0xFF, 188);
    pkt[0] = 0x47;
    pkt[1] = 0x4F;
    pkt[2] = 0xFF; /* PMT PID = 0x0FFF */
    pkt[3] = (uint8_t)(0x10 | ((*cc) & 0x0F));
    *cc = (uint8_t)(((*cc) + 1) & 0x0F);
    pkt[4] = 0x00; /* pointer_field */

    uint8_t *s = pkt + 5;
    s[0] = 0x02; /* table_id = PMT */
    s[1] = 0xB0;
    s[2] = 0x17; /* section_length = 23 (9 + 5 + 5 + 4) */
    s[3] = 0x00;
    s[4] = 0x01; /* program_number = 1 */
    s[5] = 0xC1; /* version=0, current_next=1 */
    s[6] = 0x00;
    s[7] = 0x00;
    s[8] = (uint8_t)(0xE0 | ((video_pid >> 8) & 0x1F));
    s[9] = (uint8_t)(video_pid & 0xFF); /* PCR_PID = video_pid */
    s[10] = 0xF0;
    s[11] = 0x00; /* program_info_length = 0 */

    /* Stream 1: H.264 video (0x1B) */
    s[12] = 0x1B;
    s[13] = (uint8_t)(0xE0 | ((video_pid >> 8) & 0x1F));
    s[14] = (uint8_t)(video_pid & 0xFF);
    s[15] = 0xF0;
    s[16] = 0x00;

    /* Stream 2: ADTS AAC audio (0x0F) */
    s[17] = 0x0F;
    s[18] = (uint8_t)(0xE0 | ((audio_pid >> 8) & 0x1F));
    s[19] = (uint8_t)(audio_pid & 0xFF);
    s[20] = 0xF0;
    s[21] = 0x00;

    uint32_t crc = mpegts_crc32(s, 22);
    s[22] = (uint8_t)((crc >> 24) & 0xFF);
    s[23] = (uint8_t)((crc >> 16) & 0xFF);
    s[24] = (uint8_t)((crc >> 8) & 0xFF);
    s[25] = (uint8_t)(crc & 0xFF);
}

static size_t ts_append_audio_pes(SimpleTsMuxer *mux, size_t cur_pkts,
                                  const uint8_t *adts_data, size_t adts_len, uint64_t pts)
{
    if (!mux || !adts_data || adts_len == 0) return cur_pkts;

    uint8_t pes_hdr[14];
    size_t pes_len_val = 8 + adts_len;
    if (pes_len_val > 0xFFFF) pes_len_val = 0;

    pes_hdr[0] = 0x00;
    pes_hdr[1] = 0x00;
    pes_hdr[2] = 0x01;
    pes_hdr[3] = 0xC0; /* Audio stream 0 */
    pes_hdr[4] = (uint8_t)((pes_len_val >> 8) & 0xFF);
    pes_hdr[5] = (uint8_t)(pes_len_val & 0xFF);
    pes_hdr[6] = 0x80;
    pes_hdr[7] = 0x80; /* PTS present */
    pes_hdr[8] = 0x05; /* PTS length = 5 */
    uint64_t p = pts & 0x1FFFFFFFFULL;
    pes_hdr[9]  = (uint8_t)(0x21 | (((p >> 30) & 0x07) << 1));
    pes_hdr[10] = (uint8_t)((p >> 22) & 0xFF);
    pes_hdr[11] = (uint8_t)(0x01 | (((p >> 15) & 0x7F) << 1));
    pes_hdr[12] = (uint8_t)((p >> 7) & 0xFF);
    pes_hdr[13] = (uint8_t)(0x01 | ((p & 0x7F) << 1));

    size_t total_payload = 14 + adts_len;
    size_t pos = 0;
    int first = 1;

    while (pos < total_payload) {
        size_t need_bytes = (cur_pkts + 1) * 188;
        if (need_bytes > mux->audio_ts_cap) {
            size_t new_cap = mux->audio_ts_cap ? mux->audio_ts_cap * 2 : (128 * 1024);
            while (new_cap < need_bytes) new_cap *= 2;
            uint8_t *nb = (uint8_t *)realloc(mux->audio_ts_buf, new_cap);
            if (!nb) return cur_pkts;
            mux->audio_ts_buf = nb;
            mux->audio_ts_cap = new_cap;
        }

        uint8_t *pkt = mux->audio_ts_buf + cur_pkts * 188;
        size_t rem = total_payload - pos;
        size_t take = (rem >= 184) ? 184 : rem;

        pkt[0] = 0x47;
        pkt[1] = (uint8_t)((first ? 0x40 : 0x00) | ((mux->audio_pid >> 8) & 0x1F));
        pkt[2] = (uint8_t)(mux->audio_pid & 0xFF);
        first = 0;

        size_t write_off = 4;
        if (take < 184) {
            /* Adaptation field de relleno */
            pkt[3] = (uint8_t)(0x30 | (mux->audio_cc & 0x0F));
            size_t af_len = 183 - take;
            pkt[4] = (uint8_t)af_len;
            write_off = 5;
            if (af_len >= 1) {
                pkt[5] = 0x00;
                if (af_len > 1) {
                    memset(pkt + 6, 0xFF, af_len - 1);
                }
                write_off = 5 + af_len;
            }
        } else {
            pkt[3] = (uint8_t)(0x10 | (mux->audio_cc & 0x0F));
        }
        mux->audio_cc = (uint8_t)((mux->audio_cc + 1) & 0x0F);

        /* Copiar 'take' bytes desde pes_hdr + adts_data */
        size_t copied = 0;
        while (copied < take) {
            if (pos < 14) {
                size_t avail = 14 - pos;
                size_t chunk = (take - copied < avail) ? (take - copied) : avail;
                memcpy(pkt + write_off + copied, pes_hdr + pos, chunk);
                pos += chunk;
                copied += chunk;
            } else {
                size_t aoff = pos - 14;
                size_t chunk = take - copied;
                memcpy(pkt + write_off + copied, adts_data + aoff, chunk);
                pos += chunk;
                copied += chunk;
            }
        }
        cur_pkts++;
    }
    return cur_pkts;
}

static size_t mux_adts_segment_to_ts_pkts(SimpleTsMuxer *mux, const uint8_t *a_data, size_t a_len)
{
    static const uint32_t sr_table[16] = {
        96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
        16000, 12000, 11025, 8000, 7350, 44100, 44100, 44100
    };

    if (!mux || !a_data || a_len < 16) return 0;

    size_t off = 0;
    uint64_t base_pts = mux->has_pts_init ? mux->next_audio_pts : 0;
    int got_id3_pts = 0;

    /* Saltar encabezados ID3 al inicio y extraer transportStreamTimestamp (90kHz PTS) */
    while (off + 10 <= a_len && a_data[off] == 'I' && a_data[off + 1] == 'D' && a_data[off + 2] == '3') {
        size_t id3_sz = ((size_t)(a_data[off + 6] & 0x7F) << 21) |
                        ((size_t)(a_data[off + 7] & 0x7F) << 14) |
                        ((size_t)(a_data[off + 8] & 0x7F) << 7) |
                        ((size_t)(a_data[off + 9] & 0x7F));
        size_t id3_end = off + 10 + id3_sz;
        if (id3_end > a_len) break;

        static const char ts_tag[] = "com.apple.streaming.transportStreamTimestamp";
        size_t tag_len = sizeof(ts_tag); /* incluye '\0' */
        for (size_t p = off + 10; p + tag_len + 8 <= id3_end; p++) {
            if (memcmp(a_data + p, ts_tag, tag_len) == 0) {
                const uint8_t *q = a_data + p + tag_len;
                uint64_t v = ((uint64_t)q[0] << 56) | ((uint64_t)q[1] << 48) |
                             ((uint64_t)q[2] << 40) | ((uint64_t)q[3] << 32) |
                             ((uint64_t)q[4] << 24) | ((uint64_t)q[5] << 16) |
                             ((uint64_t)q[6] << 8)  | ((uint64_t)q[7]);
                base_pts = v & 0x1FFFFFFFFULL;
                got_id3_pts = 1;
                break;
            }
        }
        off = id3_end;
    }

    if (got_id3_pts) {
        mux->has_pts_init = 1;
    }

    size_t audio_pkts = 0;
    uint64_t frame_idx = 0;
    uint32_t sample_rate = 44100;

    while (off + 7 <= a_len) {
        /* Buscar syncword ADTS 0xFFF */
        if (a_data[off] != 0xFF || (a_data[off + 1] & 0xF0) != 0xF0) {
            off++;
            continue;
        }

        size_t group_start = off;
        uint64_t group_pts = base_pts + (frame_idx * 1024ULL * 90000ULL) / sample_rate;
        int group_frames = 0;

        /* Agrupar hasta 4 frames ADTS (~85-93 ms) en un solo paquete PES */
        while (group_frames < 4 && off + 7 <= a_len) {
            if (a_data[off] != 0xFF || (a_data[off + 1] & 0xF0) != 0xF0) break;
            uint8_t sr_idx = (uint8_t)((a_data[off + 2] >> 2) & 0x0F);
            sample_rate = sr_table[sr_idx];
            size_t flen = ((size_t)(a_data[off + 3] & 0x03) << 11) |
                          ((size_t)a_data[off + 4] << 3) |
                          ((size_t)((a_data[off + 5] >> 5) & 0x07));
            if (flen < 7 || off + flen > a_len) break;
            off += flen;
            frame_idx++;
            group_frames++;
        }

        if (group_frames == 0) {
            off++;
            continue;
        }

        audio_pkts = ts_append_audio_pes(mux, audio_pkts,
                                         a_data + group_start, off - group_start,
                                         group_pts);
    }

    mux->next_audio_pts = base_pts + (frame_idx * 1024ULL * 90000ULL) / sample_rate;
    mux->has_pts_init = 1;
    return audio_pkts;
}

static int ts_pkt_extract_pts(const uint8_t *pkt, uint64_t *out_pts)
{
    if (!pkt || !out_pts) return 0;
    if (pkt[0] != 0x47) return 0;
    if ((pkt[1] & 0x40) == 0) return 0; /* PUSI debe estar activo */
    if ((pkt[3] & 0x10) == 0) return 0; /* Debe tener payload */

    size_t poff = 4;
    if (pkt[3] & 0x20) {
        size_t af_len = pkt[4];
        poff = 5 + af_len;
    }
    if (poff + 14 > 188) return 0;
    if (pkt[poff] != 0x00 || pkt[poff + 1] != 0x00 || pkt[poff + 2] != 0x01) return 0;
    if ((pkt[poff + 7] & 0x80) == 0) return 0; /* Flag PTS */

    const uint8_t *q = pkt + poff + 9;
    uint64_t pts = ((uint64_t)(q[0] & 0x0E) << 29) |
                   ((uint64_t)q[1] << 22) |
                   ((uint64_t)(q[2] & 0xFE) << 14) |
                   ((uint64_t)q[3] << 7) |
                   ((uint64_t)(q[4] >> 1));
    *out_pts = pts & 0x1FFFFFFFFULL;
    return 1;
}

static uint16_t ts_detect_video_pid(const uint8_t *v_data, size_t v_start, size_t total_v_pkts)
{
    uint16_t pmt_pid = 0;

    /* Paso 1: Leer PMT PID desde la tabla PAT (PID 0x0000) */
    for (size_t i = 0; i < total_v_pkts; i++) {
        const uint8_t *p = v_data + v_start + i * 188;
        if (p[0] != 0x47) continue;
        uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
        if (pid != 0x0000 || (p[1] & 0x40) == 0 || (p[3] & 0x10) == 0) continue;
        size_t poff = 4;
        if (p[3] & 0x20) poff = 5 + p[4];
        if (poff + 1 >= 188) continue;
        poff += 1 + p[poff]; /* pointer_field */
        if (poff + 12 > 188 || p[poff] != 0x00) continue;
        size_t sec_len = (size_t)(((p[poff + 1] & 0x0F) << 8) | p[poff + 2]);
        size_t sec_end = poff + 3 + sec_len;
        if (sec_end > 188 || sec_len < 9) continue;
        for (size_t pos = poff + 8; pos + 4 <= sec_end - 4; pos += 4) {
            uint16_t prog_num = (uint16_t)((p[pos] << 8) | p[pos + 1]);
            uint16_t map_pid = (uint16_t)(((p[pos + 2] & 0x1F) << 8) | p[pos + 3]);
            if (prog_num != 0 && map_pid != 0) {
                pmt_pid = map_pid;
                break;
            }
        }
        if (pmt_pid != 0) break;
    }

    /* Paso 2: Leer el PID elemental H.264 (stream_type 0x1B) desde la PMT */
    if (pmt_pid != 0) {
        for (size_t i = 0; i < total_v_pkts; i++) {
            const uint8_t *p = v_data + v_start + i * 188;
            if (p[0] != 0x47) continue;
            uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
            if (pid != pmt_pid || (p[1] & 0x40) == 0 || (p[3] & 0x10) == 0) continue;
            size_t poff = 4;
            if (p[3] & 0x20) poff = 5 + p[4];
            if (poff + 1 >= 188) continue;
            poff += 1 + p[poff];
            if (poff + 12 > 188 || p[poff] != 0x02) continue;
            size_t sec_len = (size_t)(((p[poff + 1] & 0x0F) << 8) | p[poff + 2]);
            size_t sec_end = poff + 3 + sec_len;
            if (sec_end > 188 || sec_len < 13) continue;
            size_t prog_info_len = (size_t)(((p[poff + 10] & 0x0F) << 8) | p[poff + 11]);
            size_t pos = poff + 12 + prog_info_len;
            while (pos + 5 <= sec_end - 4) {
                uint8_t stype = p[pos];
                uint16_t epid = (uint16_t)(((p[pos + 1] & 0x1F) << 8) | p[pos + 2]);
                size_t es_info_len = (size_t)(((p[pos + 3] & 0x0F) << 8) | p[pos + 4]);
                if (stype == 0x1B && epid != 0) {
                    return epid;
                }
                pos += 5 + es_info_len;
            }
        }
    }

    /* Respaldo: primer PID que no sea PAT/PMT/SDT/NULL */
    for (size_t i = 0; i < total_v_pkts; i++) {
        const uint8_t *p = v_data + v_start + i * 188;
        if (p[0] != 0x47) continue;
        uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
        if (pid != 0x0000 && pid != pmt_pid && pid != 0x0FFF &&
            pid != 0x1000 && pid != 0x0011 && pid != 0x1FFF) {
            return pid;
        }
    }
    return 0x0100;
}

static size_t mux_write_interleaved_segment_ex(SimpleTsMuxer *mux, FILE *fp,
                                               uint8_t *v_data, size_t v_len,
                                               const uint8_t *a_data, size_t a_len,
                                               int gentle_io)
{
    if (!mux || !fp || !v_data || v_len < 188) return 0;

    /* Alinear al primer sync byte 0x47 */
    size_t v_start = 0;
    while (v_start + 188 <= v_len && v_data[v_start] != 0x47) v_start++;
    size_t total_v_pkts = (v_len - v_start) / 188;
    if (total_v_pkts == 0) return 0;

    /* Detectar PID de video H.264 real en el primer segmento */
    if (mux->video_pid == 0) {
        mux->video_pid = ts_detect_video_pid(v_data, v_start, total_v_pkts);
        mux->audio_pid = (mux->video_pid == 0x0101) ? 0x0102 : 0x0101;
    }

    /* Convertir segmento ADTS AAC a paquetes TS */
    size_t a_pkts = (a_data && a_len > 0) ? mux_adts_segment_to_ts_pkts(mux, a_data, a_len) : 0;

    /* Ensamblar todo el segmento en un unico buffer en RAM para escribirlo con pocos fwrite() a ux0 */
    size_t need_out = (total_v_pkts + a_pkts + 4) * 188;
    if (need_out > mux->out_cap) {
        size_t new_cap = mux->out_cap ? mux->out_cap * 2 : (512 * 1024);
        while (new_cap < need_out) new_cap *= 2;
        uint8_t *nb = (uint8_t *)realloc(mux->out_buf, new_cap);
        if (!nb) return 0;
        mux->out_buf = nb;
        mux->out_cap = new_cap;
    }

    uint8_t *dst = mux->out_buf;
    size_t out_off = 0;

    /* Emitir PAT + PMT actualizados con Video (0x1B) + Audio AAC (0x0F) */
    ts_build_pat_packet(dst + out_off, &mux->pat_cc);
    out_off += 188;
    ts_build_pmt_packet(dst + out_off, mux->video_pid, mux->audio_pid, &mux->pmt_cc);
    out_off += 188;

    /*
     * Intercalar video y audio por timestamp PTS (en fronteras de cuadro PUSI=1).
     * Esto garantiza que el primer keyframe (IDR + SPS + PPS) nunca quede partido
     * por segundos de audio en directos estaticos o videos de bajo movimiento,
     * permitiendo que libavformat/mpegts y SceVideodec detecten el stream al instante.
     */
    size_t ai = 0;
    int seen_first_video_frame = 0;
    for (size_t i = 0; i < total_v_pkts; i++) {
        uint8_t *p = v_data + v_start + i * 188;
        if (p[0] != 0x47) continue;
        uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
        if (pid != mux->video_pid) continue;

        if ((p[1] & 0x40) != 0) {
            if (seen_first_video_frame) {
                uint64_t v_pts = 0;
                if (ts_pkt_extract_pts(p, &v_pts)) {
                    while (ai < a_pkts) {
                        const uint8_t *ap = mux->audio_ts_buf + ai * 188;
                        uint64_t a_pts = 0;
                        if (ts_pkt_extract_pts(ap, &a_pts)) {
                            int64_t diff = (int64_t)(((v_pts - a_pts) & 0x1FFFFFFFFULL) << 31) >> 31;
                            /* Solo emitir este PES de audio si su PTS <= v_pts (y no hay salto irreal > 60s) */
                            if (diff < 0 || diff > 60LL * 90000LL) {
                                break;
                            }
                        }
                        /* Copiar el paquete PES de audio completo (PUSI + continuaciones) */
                        memcpy(dst + out_off, ap, 188);
                        out_off += 188;
                        ai++;
                        while (ai < a_pkts && (mux->audio_ts_buf[ai * 188 + 1] & 0x40) == 0) {
                            memcpy(dst + out_off, mux->audio_ts_buf + ai * 188, 188);
                            out_off += 188;
                            ai++;
                        }
                    }
                }
            }
            seen_first_video_frame = 1;
        }

        /* Mantener continuity_counter continuo a traves de todos los segmentos */
        if (p[3] & 0x10) {
            p[3] = (uint8_t)((p[3] & 0xF0) | (mux->video_cc & 0x0F));
            mux->video_cc = (uint8_t)((mux->video_cc + 1) & 0x0F);
        }
        memcpy(dst + out_off, p, 188);
        out_off += 188;
    }

    while (ai < a_pkts) {
        memcpy(dst + out_off, mux->audio_ts_buf + ai * 188, 188);
        out_off += 188;
        ai++;
    }

    if (out_off == 0) return 0;

    /* En arranque rapido escribir en bloques de 256 KB; durante reproduccion con colchon,
     * escribir en bloques suaves de 64 KB con pausa de 4 ms para no saturar ux0: */
    size_t written_total = 0;
    const size_t chunk_max = gentle_io ? (64 * 1024) : (256 * 1024);
    const SceUInt delay_us = gentle_io ? 4000 : 1000;
    while (written_total < out_off) {
        size_t rem = out_off - written_total;
        size_t chunk = (rem > chunk_max) ? chunk_max : rem;
        size_t w = fwrite(dst + written_total, 1, chunk, fp);
        if (w == 0) break;
        written_total += w;
        if (written_total < out_off) {
            sceKernelDelayThread(delay_us);
        }
    }
    return written_total;
}

static size_t mux_write_interleaved_segment(SimpleTsMuxer *mux, FILE *fp,
                                            uint8_t *v_data, size_t v_len,
                                            const uint8_t *a_data, size_t a_len)
{
    return mux_write_interleaved_segment_ex(mux, fp, v_data, v_len, a_data, a_len, 0);
}

static int extract_attr_quoted(const char *line, const char *key, char *out, size_t out_sz)
{
    if (!line || !key || !out || out_sz == 0) return -1;
    out[0] = '\0';
    const char *p = strstr(line, key);
    if (!p) return -1;
    p += strlen(key);
    const char *end = strchr(p, '"');
    if (!end) return -1;
    size_t len = (size_t)(end - p);
    if (len == 0 || len >= out_sz) return -1;
    memcpy(out, p, len);
    out[len] = '\0';
    return 0;
}

static int pick_hls_variants(const char *manifest, unsigned int max_q,
                             char *out_vid_url, size_t vid_sz,
                             char *out_aud_url, size_t aud_sz,
                             int *out_is_dual,
                             int *out_w, int *out_h, int *out_fps)
{
    if (!manifest || !out_vid_url || vid_sz == 0) return -1;
    out_vid_url[0] = '\0';
    if (out_aud_url && aud_sz > 0) out_aud_url[0] = '\0';
    if (out_is_dual) *out_is_dual = 0;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_fps) *out_fps = 0;

    /* Paso 1: Buscar primero variante MUXED (sin AUDIO=, tipico de directos en vivo) */
    int best_mux_score = -10000;
    char best_mux_url[2048] = {0};
    int best_mux_w = 0, best_mux_h = 0, best_mux_fps = 0;

    /* Paso 2: En paralelo buscar mejor variante DUAL (H.264 avc1 + grupo AUDIO=, tipico de VISIONOS VOD) */
    int best_dual_score = -10000;
    char best_dual_url[2048] = {0};
    char best_audio_group[64] = {0};
    int best_dual_w = 0, best_dual_h = 0, best_dual_fps = 0;

    HttpQualityOption found_q[HTTP_MAX_QUALITIES];
    int found_q_count = 0;

    const char *p = manifest;
    int pending_type = 0; /* 1=muxed, 2=dual */
    int cur_score = -10000;
    int cur_w = 0, cur_h = 0, cur_fps = 30;
    char cur_group[64] = {0};

    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) len--;

        if (len > 0) {
            if (strncmp(p, "#EXT-X-STREAM-INF:", 18) == 0) {
                char info_line[768];
                size_t clen = len < sizeof(info_line) - 1 ? len : sizeof(info_line) - 1;
                memcpy(info_line, p, clen);
                info_line[clen] = '\0';

                int w = 0, h = 0, fps = 30;
                const char *res_pos = strstr(info_line, "RESOLUTION=");
                if (res_pos) {
                    w = (int)strtol(res_pos + 11, NULL, 10);
                    const char *x_pos = strchr(res_pos + 11, 'x');
                    if (x_pos) h = (int)strtol(x_pos + 1, NULL, 10);
                }
                const char *fps_pos = strstr(info_line, "FRAME-RATE=");
                if (fps_pos) {
                    fps = (int)strtol(fps_pos + 11, NULL, 10);
                }
                int short_side = (w > 0 && h > 0) ? (w < h ? w : h) : h;
                unsigned int tier = canonical_quality_tier(short_side);
                unsigned int fps_bucket = (fps >= 45) ? 60 : 30;

                int is_h264 = (strstr(info_line, "avc1") != NULL);
                int is_bad = (strstr(info_line, "av01") != NULL ||
                              strstr(info_line, "vp09") != NULL ||
                              strstr(info_line, "vp9") != NULL);
                /* SceVideodec (h264_vita) soporta como maximo alto <= 1088px (ej. 1280x720 o 480x854).
                 * Un Short vertical 720x1280 excede 1088px de alto y falla hwdec cayendo a CPU con lag. */
                int exceeds_vita_hwdec = (h > 1080 || w > 1920);

                /* Registrar todas las calidades H.264 reales compatibles con SceVideodec <= 720p */
                if (!is_bad && !exceeds_vita_hwdec && tier >= 144 && tier <= 720) {
                    int dup = 0;
                    for (int qi = 0; qi < found_q_count; qi++) {
                        if (found_q[qi].height == tier && found_q[qi].fps == fps_bucket) {
                            dup = 1;
                            break;
                        }
                    }
                    if (!dup && found_q_count < HTTP_MAX_QUALITIES) {
                        found_q[found_q_count].height = tier;
                        found_q[found_q_count].fps = fps_bucket;
                        if (fps_bucket >= 60) {
                            snprintf(found_q[found_q_count].label, sizeof(found_q[found_q_count].label),
                                     "%up 60fps", tier);
                        } else {
                            snprintf(found_q[found_q_count].label, sizeof(found_q[found_q_count].label),
                                     "%up", tier);
                        }
                        found_q_count++;
                    }
                }

                int score = short_side * 2;
                if (tier == max_q) {
                    score += 5000;
                } else if (tier > 0 && tier < max_q) {
                    score += 3000;
                } else if (tier > max_q && tier <= 720) {
                    score += 500;
                } else if (tier > 720) {
                    score -= 8000; /* Evitar 1080p+ en PS Vita */
                }
                if (exceeds_vita_hwdec) {
                    score -= 12000; /* Evitar 720x1280 vertical que rompe hwdec=vita */
                }
                /* Respetar preferencia exacta de 30fps vs 60fps cuando el video ofrece ambas */
                if (s_preferred_fps >= 60) {
                    if (fps_bucket >= 60) score += 800;
                } else {
                    if (fps_bucket <= 30) score += 800;
                }
                if (is_h264) score += 800;
                if (is_bad) score -= 8000;
                if (strstr(info_line, "mp4a.40.2") != NULL) score += 20; /* Preferir AAC-LC 128k */

                cur_w = w;
                cur_h = h;
                cur_fps = fps;
                cur_group[0] = '\0';
                if (extract_attr_quoted(info_line, "AUDIO=\"", cur_group, sizeof(cur_group)) == 0) {
                    pending_type = is_bad ? 0 : 2;
                    cur_score = score;
                } else {
                    pending_type = is_bad ? 0 : 1;
                    cur_score = score;
                }
            } else if (p[0] != '#' && pending_type != 0) {
                if ((strncmp(p, "https://", 8) == 0 || strncmp(p, "http://", 7) == 0) && len < 2048) {
                    if (pending_type == 1 && cur_score > best_mux_score) {
                        memcpy(best_mux_url, p, len);
                        best_mux_url[len] = '\0';
                        best_mux_score = cur_score;
                        best_mux_w = cur_w;
                        best_mux_h = cur_h;
                        best_mux_fps = cur_fps;
                    } else if (pending_type == 2 && cur_score > best_dual_score) {
                        memcpy(best_dual_url, p, len);
                        best_dual_url[len] = '\0';
                        snprintf(best_audio_group, sizeof(best_audio_group), "%s", cur_group);
                        best_dual_score = cur_score;
                        best_dual_w = cur_w;
                        best_dual_h = cur_h;
                        best_dual_fps = cur_fps;
                    }
                }
                pending_type = 0;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }

    /* Ordenar calidades descubiertas de mayor a menor (720p 60fps -> 720p -> 480p -> ... -> 144p) */
    for (int i = 0; i < found_q_count; i++) {
        for (int j = i + 1; j < found_q_count; j++) {
            int swap = 0;
            if (found_q[j].height > found_q[i].height) swap = 1;
            else if (found_q[j].height == found_q[i].height && found_q[j].fps > found_q[i].fps) swap = 1;
            if (swap) {
                HttpQualityOption tmp = found_q[i];
                found_q[i] = found_q[j];
                found_q[j] = tmp;
            }
        }
    }
    if (found_q_count > 0) {
        for (int i = 0; i < found_q_count; i++) {
            s_avail_qualities[i] = found_q[i];
        }
        s_avail_quality_count = found_q_count;
    }

    if (best_mux_url[0] != '\0') {
        snprintf(out_vid_url, vid_sz, "%s", best_mux_url);
        if (out_is_dual) *out_is_dual = 0;
        if (out_w) *out_w = best_mux_w;
        if (out_h) *out_h = best_mux_h;
        if (out_fps) *out_fps = best_mux_fps;
        int ss = (best_mux_w > 0 && best_mux_h > 0) ? (best_mux_w < best_mux_h ? best_mux_w : best_mux_h) : best_mux_h;
        s_active_height = canonical_quality_tier(ss);
        s_active_fps = (best_mux_fps >= 45) ? 60 : 30;
        s_high_bitrate_stream = (s_active_height >= 720 && s_active_fps >= 60) ? 1 : 0;
        return 0;
    }

    if (best_dual_url[0] != '\0' && out_aud_url && aud_sz > 0) {
        /* Descubrir TODAS las pistas de audio disponibles (#EXT-X-MEDIA:TYPE=AUDIO) */
        typedef struct {
            HttpAudioTrackOption opt;
            char uri[2048];
            int group_rank;
            int score;
        } FoundAudioTrack;

        FoundAudioTrack *found_a = (FoundAudioTrack *)calloc(HTTP_MAX_AUDIO_TRACKS, sizeof(FoundAudioTrack));
        int found_a_count = 0;
        int best_aud_score = -10000;
        char best_aud_url[2048] = {0};
        char best_aud_id[64] = {0};
        char best_aud_label[64] = {0};

        p = manifest;
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t len = eol ? (size_t)(eol - p) : strlen(p);
            while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;

            if (len > 20 && strncmp(p, "#EXT-X-MEDIA:", 13) == 0) {
                char *mline = (char *)malloc(len + 1);
                if (mline) {
                    memcpy(mline, p, len);
                    mline[len] = '\0';
                    if (strstr(mline, "TYPE=AUDIO") != NULL) {
                        char gid[64] = {0};
                        char auri[2048] = {0};
                        char aname[64] = {0};
                        char alang[24] = {0};
                        if (extract_attr_quoted(mline, "GROUP-ID=\"", gid, sizeof(gid)) == 0 &&
                            extract_attr_quoted(mline, "URI=\"", auri, sizeof(auri)) == 0) {
                            extract_attr_quoted(mline, "NAME=\"", aname, sizeof(aname));
                            extract_attr_quoted(mline, "LANGUAGE=\"", alang, sizeof(alang));

                            int group_rank = 0;
                            if (best_audio_group[0] != '\0' && strcmp(gid, best_audio_group) == 0) {
                                group_rank = 2;
                            } else if (strcmp(gid, "234") == 0) {
                                group_rank = 1;
                            }

                            int is_def = (strstr(mline, "DEFAULT=YES") != NULL) ? 1 : 0;
                            int is_orig = http_strcasestr_has(mline, "original") ? 1 : 0;
                            int is_auto_dub = http_strcasestr_has(mline, "dubbed-auto") ? 1 : 0;
                            int is_dubbed = (!is_orig && http_strcasestr_has(mline, "dubbed")) ? 1 : 0;

                            int ascore = group_rank * 500;
                            if (is_def) ascore += 2000;
                            if (is_orig) ascore += 1500;
                            if (strstr(mline, "AUTOSELECT=YES") != NULL) ascore += 200;
                            if (is_auto_dub) ascore -= 2500;

                            /* Nombre legible compatible con la fuente PGF de PS Vita */
                            char label_buf[64];
                            const char *es_name = http_lang_code_to_spanish(alang);
                            const char *tag_orig = i18n_str(STR_TAG_ORIGINAL);
                            const char *tag_auto = i18n_str(STR_TAG_AUTO);
                            const char *tag_dub  = i18n_str(STR_TAG_DUBBED);
                            if (es_name) {
                                if (is_orig) {
                                    snprintf(label_buf, sizeof(label_buf), "%s (%s)", es_name, tag_orig);
                                } else if (is_auto_dub) {
                                    snprintf(label_buf, sizeof(label_buf), "%s (%s)", es_name, tag_auto);
                                } else if (is_dubbed) {
                                    snprintf(label_buf, sizeof(label_buf), "%s (%s)", es_name, tag_dub);
                                } else {
                                    snprintf(label_buf, sizeof(label_buf), "%s", es_name);
                                }
                            } else if (aname[0] != '\0' && !http_has_non_latin_script(aname)) {
                                snprintf(label_buf, sizeof(label_buf), "%s", aname);
                            } else if (alang[0] != '\0') {
                                snprintf(label_buf, sizeof(label_buf), "%s%s%s%s", alang,
                                         (is_orig || is_dubbed) ? " (" : "",
                                         is_orig ? tag_orig : (is_dubbed ? tag_dub : ""),
                                         (is_orig || is_dubbed) ? ")" : "");
                            } else {
                                snprintf(label_buf, sizeof(label_buf), "%s", tag_orig);
                            }

                            /* Clave unica estable basada en codigo de idioma + tipo (orig/auto/dub) */
                            char id_buf[64];
                            snprintf(id_buf, sizeof(id_buf), "%s|%d|%d|%s",
                                     alang[0] ? alang : "und", is_orig, is_auto_dub,
                                     es_name ? es_name : label_buf);

                            if (found_a) {
                                int existing = -1;
                                for (int ai = 0; ai < found_a_count; ai++) {
                                    if (strcmp(found_a[ai].opt.id, id_buf) == 0) {
                                        existing = ai;
                                        break;
                                    }
                                }
                                if (existing >= 0) {
                                    if (group_rank > found_a[existing].group_rank) {
                                        snprintf(found_a[existing].uri, sizeof(found_a[existing].uri), "%s", auri);
                                        found_a[existing].group_rank = group_rank;
                                        found_a[existing].score = ascore;
                                        found_a[existing].opt.is_default = is_def;
                                        found_a[existing].opt.is_original = is_orig;
                                    }
                                } else {
                                    int target_idx = -1;
                                    if (found_a_count < HTTP_MAX_AUDIO_TRACKS) {
                                        target_idx = found_a_count++;
                                    } else if (is_orig || is_def) {
                                        /* Garantizar que Original/Default siempre entre aunque haya >48 idiomas */
                                        for (int ai = found_a_count - 1; ai >= 0; ai--) {
                                            if (!found_a[ai].opt.is_original && !found_a[ai].opt.is_default) {
                                                target_idx = ai;
                                                break;
                                            }
                                        }
                                    }
                                    if (target_idx >= 0) {
                                        FoundAudioTrack *slot = &found_a[target_idx];
                                        snprintf(slot->opt.id, sizeof(slot->opt.id), "%s", id_buf);
                                        snprintf(slot->opt.lang, sizeof(slot->opt.lang), "%s", alang);
                                        snprintf(slot->opt.label, sizeof(slot->opt.label), "%s", label_buf);
                                        slot->opt.is_default = is_def;
                                        slot->opt.is_original = is_orig;
                                        snprintf(slot->uri, sizeof(slot->uri), "%s", auri);
                                        slot->group_rank = group_rank;
                                        slot->score = ascore;
                                    }
                                }
                            }

                            if (ascore > best_aud_score) {
                                best_aud_score = ascore;
                                snprintf(best_aud_url, sizeof(best_aud_url), "%s", auri);
                                snprintf(best_aud_id, sizeof(best_aud_id), "%s", id_buf);
                                snprintf(best_aud_label, sizeof(best_aud_label), "%s", label_buf);
                            }
                        }
                    }
                    free(mline);
                }
            }
            if (!eol) break;
            p = eol + 1;
        }

        if (found_a && found_a_count > 0) {
            /* Ordenar pistas: Original primero, luego Default, luego idioma activo, luego Ingles, luego alfabetico */
            const char *pref_hl = i18n_get_hl();
            for (int i = 0; i < found_a_count; i++) {
                for (int j = i + 1; j < found_a_count; j++) {
                    int pref_i = (strncmp(found_a[i].opt.lang, pref_hl, 2) == 0) ? 1 : 0;
                    int pref_j = (strncmp(found_a[j].opt.lang, pref_hl, 2) == 0) ? 1 : 0;
                    int en_i = (strncmp(found_a[i].opt.lang, "en", 2) == 0) ? 1 : 0;
                    int en_j = (strncmp(found_a[j].opt.lang, "en", 2) == 0) ? 1 : 0;
                    int swap = 0;
                    if (found_a[j].opt.is_original != found_a[i].opt.is_original) {
                        swap = found_a[j].opt.is_original > found_a[i].opt.is_original;
                    } else if (found_a[j].opt.is_default != found_a[i].opt.is_default) {
                        swap = found_a[j].opt.is_default > found_a[i].opt.is_default;
                    } else if (pref_j != pref_i) {
                        swap = pref_j > pref_i;
                    } else if (en_j != en_i) {
                        swap = en_j > en_i;
                    } else if (strcmp(found_a[j].opt.label, found_a[i].opt.label) < 0) {
                        swap = 1;
                    }
                    if (swap) {
                        FoundAudioTrack tmp = found_a[i];
                        found_a[i] = found_a[j];
                        found_a[j] = tmp;
                    }
                }
            }

            for (int i = 0; i < found_a_count; i++) {
                s_avail_audio_tracks[i] = found_a[i].opt;
            }
            s_avail_audio_count = found_a_count;

            /* Si el usuario eligio una pista especifica, buscar coincidencia exacta por id o por lang */
            if (s_preferred_audio_id[0] != '\0') {
                int match_idx = -1;
                for (int i = 0; i < found_a_count; i++) {
                    if (strcmp(found_a[i].opt.id, s_preferred_audio_id) == 0) {
                        match_idx = i;
                        break;
                    }
                }
                if (match_idx < 0) {
                    for (int i = 0; i < found_a_count; i++) {
                        if (found_a[i].opt.lang[0] != '\0' &&
                            strcmp(found_a[i].opt.lang, s_preferred_audio_id) == 0) {
                            match_idx = i;
                            break;
                        }
                    }
                }
                if (match_idx >= 0) {
                    snprintf(best_aud_url, sizeof(best_aud_url), "%s", found_a[match_idx].uri);
                    snprintf(best_aud_id, sizeof(best_aud_id), "%s", found_a[match_idx].opt.id);
                    snprintf(best_aud_label, sizeof(best_aud_label), "%s", found_a[match_idx].opt.label);
                }
            }
        }
        free(found_a);

        if (best_aud_url[0] != '\0') {
            snprintf(out_vid_url, vid_sz, "%s", best_dual_url);
            snprintf(out_aud_url, aud_sz, "%s", best_aud_url);
            snprintf(s_active_audio_id, sizeof(s_active_audio_id), "%s", best_aud_id);
            snprintf(s_active_audio_label, sizeof(s_active_audio_label), "%s", best_aud_label);
            vt_log(VT_LOG_INFO, "[HTTP-HLS] Pistas de audio: %d disponibles | activa='%s'",
                   (int)s_avail_audio_count,
                   s_active_audio_label[0] ? s_active_audio_label : "Original");
            if (out_is_dual) *out_is_dual = 1;
            if (out_w) *out_w = best_dual_w;
            if (out_h) *out_h = best_dual_h;
            if (out_fps) *out_fps = best_dual_fps;
            int ss = (best_dual_w > 0 && best_dual_h > 0) ? (best_dual_w < best_dual_h ? best_dual_w : best_dual_h) : best_dual_h;
            s_active_height = canonical_quality_tier(ss);
            s_active_fps = (best_dual_fps >= 45) ? 60 : 30;
            s_high_bitrate_stream = (s_active_height >= 720 && s_active_fps >= 60) ? 1 : 0;
            return 0;
        }
    }

    return -1;
}

static int parse_m3u8_segment_list(const char *playlist, char ***out_urls, int *out_count)
{
    if (!playlist || !out_urls || !out_count) return -1;
    *out_urls = NULL;
    *out_count = 0;

    int cap = 128;
    char **arr = (char **)malloc((size_t)cap * sizeof(char *));
    if (!arr) return -1;

    int count = 0;
    const char *p = playlist;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;

        if (len > 8 && p[0] != '#' &&
            (strncmp(p, "https://", 8) == 0 || strncmp(p, "http://", 7) == 0)) {
            if (count >= cap) {
                int ncap = cap * 2;
                char **narr = (char **)realloc(arr, (size_t)ncap * sizeof(char *));
                if (!narr) break;
                arr = narr;
                cap = ncap;
            }
            char *u = (char *)malloc(len + 1);
            if (!u) break;
            memcpy(u, p, len);
            u[len] = '\0';
            arr[count++] = u;
        }
        if (!eol) break;
        p = eol + 1;
    }

    *out_urls = arr;
    *out_count = count;
    return (count > 0) ? 0 : -1;
}

static void free_segment_list(char **arr, int count)
{
    if (!arr) return;
    for (int i = 0; i < count; i++) {
        if (arr[i]) free(arr[i]);
    }
    free(arr);
}

static long long parse_m3u8_media_sequence(const char *playlist)
{
    if (!playlist) return 0;
    const char *p = strstr(playlist, "#EXT-X-MEDIA-SEQUENCE:");
    if (!p) return 0;
    return strtoll(p + 22, NULL, 10);
}

typedef struct {
    SceUID thread_id;
    SceUID req_sema;
    SceUID done_sema;
    volatile int quit;
    const char *url;
    const char *ua;
    long timeout_sec;
    CurlDynBufCtx buf;
    int result;
} HlsAudWorker;

static int hls_aud_worker_fn(SceSize args, void *argp)
{
    (void)args;
    HlsAudWorker *w = *(HlsAudWorker **)argp;
    CURL *acurl = curl_easy_init();

    while (1) {
        if (sceKernelWaitSema(w->req_sema, 1, NULL) < 0) break;
        if (w->quit) break;
        if (acurl && w->url && w->url[0]) {
            w->result = curl_fetch_dyn_reuse(acurl, w->url, w->ua, &w->buf, w->timeout_sec);
        } else {
            w->result = -1;
        }
        sceKernelSignalSema(w->done_sema, 1);
    }

    if (acurl) curl_easy_cleanup(acurl);
    return 0;
}

static int hls_aud_worker_start(HlsAudWorker *w, const char *ua, volatile int *stop_flag)
{
    memset(w, 0, sizeof(*w));
    w->thread_id = -1;
    w->req_sema = -1;
    w->done_sema = -1;
    w->ua = ua;
    w->buf.max_cap = 2 * 1024 * 1024;
    w->buf.stop_flag = stop_flag;

    w->req_sema = sceKernelCreateSema("HlsAudReq", 0, 0, 1, NULL);
    w->done_sema = sceKernelCreateSema("HlsAudDone", 0, 0, 1, NULL);
    if (w->req_sema < 0 || w->done_sema < 0) {
        if (w->req_sema >= 0) sceKernelDeleteSema(w->req_sema);
        if (w->done_sema >= 0) sceKernelDeleteSema(w->done_sema);
        w->req_sema = w->done_sema = -1;
        return -1;
    }

    w->thread_id = sceKernelCreateThread("VitaTubeHlsAud", hls_aud_worker_fn,
                                         172, 128 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (w->thread_id < 0) {
        w->thread_id = sceKernelCreateThread("VitaTubeHlsAud", hls_aud_worker_fn,
                                             172, 128 * 1024, 0, 0, NULL);
    }
    if (w->thread_id < 0) {
        sceKernelDeleteSema(w->req_sema);
        sceKernelDeleteSema(w->done_sema);
        w->req_sema = w->done_sema = -1;
        return -1;
    }

    HlsAudWorker *ptr = w;
    if (sceKernelStartThread(w->thread_id, sizeof(ptr), &ptr) < 0) {
        sceKernelDeleteThread(w->thread_id);
        sceKernelDeleteSema(w->req_sema);
        sceKernelDeleteSema(w->done_sema);
        w->thread_id = w->req_sema = w->done_sema = -1;
        return -1;
    }
    return 0;
}

static void hls_aud_worker_submit(HlsAudWorker *w, const char *url, long timeout_sec)
{
    w->url = url;
    w->timeout_sec = timeout_sec;
    w->result = -1;
    sceKernelSignalSema(w->req_sema, 1);
}

static int hls_aud_worker_wait(HlsAudWorker *w)
{
    sceKernelWaitSema(w->done_sema, 1, NULL);
    return w->result;
}

static void hls_aud_worker_stop(HlsAudWorker *w)
{
    if (w->thread_id >= 0) {
        w->quit = 1;
        sceKernelSignalSema(w->req_sema, 1);
        sceKernelWaitThreadEnd(w->thread_id, NULL, NULL);
        sceKernelDeleteThread(w->thread_id);
        w->thread_id = -1;
    }
    if (w->req_sema >= 0) {
        sceKernelDeleteSema(w->req_sema);
        w->req_sema = -1;
    }
    if (w->done_sema >= 0) {
        sceKernelDeleteSema(w->done_sema);
        w->done_sema = -1;
    }
    free(w->buf.buf);
    w->buf.buf = NULL;
}

/* ============================================================================
 * Pool paralelo de descarga de segmentos HLS de video (2 conexiones TLS
 * keep-alive en paralelo + cola ordenada de 4 slots): ofrece ~1,600-2,000 KB/s
 * (3x lo necesario para 720p 60fps) sin saturar CPU ni mbufs de sceNet.
 * ============================================================================ */
#define HLS_VID_MAX_WORKERS 2
#define HLS_VID_SLOTS 4

typedef struct {
    volatile int state; /* 0=LIBRE, 1=DESCARGANDO, 2=LISTO, 3=ERROR */
    int seg_idx;
    CurlDynBufCtx buf;
    int vlen;
} HlsVidSlot;

typedef struct {
    SceUID mutex;
    SceUID free_sema;
    SceUID done_sema;
    SceUID threads[HLS_VID_MAX_WORKERS];
    int worker_count;
    volatile int quit;
    volatile int *stop_flag;
    const char *ua;
    char **v_segs;
    int total_segs;
    int next_fetch_idx;
    int consume_idx;
    volatile curl_off_t worker_speed_cap;
    HlsVidSlot slots[HLS_VID_SLOTS];
} HlsVidPool;

static int hls_vid_worker_fn(SceSize args, void *argp)
{
    (void)args;
    HlsVidPool *pool = *(HlsVidPool **)argp;
    CURL *vcurl = curl_easy_init();

    while (1) {
        if (pool->quit || (pool->stop_flag && *(pool->stop_flag))) break;

        int my_seg = -1;
        int slot_i = -1;
        int all_dispatched = 0;

        sceKernelLockMutex(pool->mutex, 1, NULL);
        if (!pool->quit && !(pool->stop_flag && *(pool->stop_flag))) {
            if (pool->next_fetch_idx < pool->total_segs &&
                (pool->next_fetch_idx - pool->consume_idx) < HLS_VID_SLOTS) {
                int cand = pool->next_fetch_idx;
                int si = cand % HLS_VID_SLOTS;
                if (pool->slots[si].state == 0) {
                    pool->next_fetch_idx++;
                    pool->slots[si].state = 1;
                    pool->slots[si].seg_idx = cand;
                    pool->slots[si].vlen = 0;
                    my_seg = cand;
                    slot_i = si;
                }
            }
        }
        all_dispatched = (pool->next_fetch_idx >= pool->total_segs);
        sceKernelUnlockMutex(pool->mutex, 1);

        if (my_seg < 0) {
            if (all_dispatched || pool->quit || (pool->stop_flag && *(pool->stop_flag))) {
                break;
            }
            SceUInt timeout = 50 * 1000;
            sceKernelWaitSema(pool->free_sema, 1, &timeout);
            continue;
        }

        int vlen = -1;
        int last_cerr = 0;
        long last_http = 0;
        curl_off_t speed_cap = pool->worker_speed_cap;
        if (vcurl) {
            vlen = curl_fetch_dyn_reuse_ex(vcurl, pool->v_segs[my_seg], pool->ua,
                                           &pool->slots[slot_i].buf, 20L, 0, speed_cap,
                                           &last_cerr, &last_http);
            for (int retry = 0; retry < 2 && vlen <= 0 && !pool->quit && !(pool->stop_flag && *(pool->stop_flag)); retry++) {
                hls_sleep_interruptible(300, pool->stop_flag);
                if (pool->quit || (pool->stop_flag && *(pool->stop_flag))) break;
                /* Forzar conexion fresca en reintentos por si el CDN cerro un keep-alive inactivo */
                vlen = curl_fetch_dyn_reuse_ex(vcurl, pool->v_segs[my_seg], pool->ua,
                                               &pool->slots[slot_i].buf, 20L, 1, pool->worker_speed_cap,
                                               &last_cerr, &last_http);
            }
            if (vlen <= 0 && !pool->quit && !(pool->stop_flag && *(pool->stop_flag))) {
                vt_log(VT_LOG_WARN, "[HTTP-HLS] Fallo seg video %d (curl=%d http=%ld)",
                       my_seg, last_cerr, last_http);
            }
        }

        sceKernelLockMutex(pool->mutex, 1, NULL);
        pool->slots[slot_i].vlen = vlen;
        pool->slots[slot_i].state = (vlen > 0) ? 2 : 3;
        sceKernelUnlockMutex(pool->mutex, 1);
        sceKernelSignalSema(pool->done_sema, 1);
    }

    if (vcurl) curl_easy_cleanup(vcurl);
    return 0;
}

static void hls_vid_pool_stop(HlsVidPool *pool)
{
    if (!pool) return;
    pool->quit = 1;
    if (pool->free_sema >= 0 && pool->worker_count > 0) {
        sceKernelSignalSema(pool->free_sema, pool->worker_count);
    }
    for (int i = 0; i < pool->worker_count; i++) {
        if (pool->threads[i] >= 0) {
            sceKernelWaitThreadEnd(pool->threads[i], NULL, NULL);
            sceKernelDeleteThread(pool->threads[i]);
            pool->threads[i] = -1;
        }
    }
    if (pool->done_sema >= 0) {
        sceKernelDeleteSema(pool->done_sema);
        pool->done_sema = -1;
    }
    if (pool->free_sema >= 0) {
        sceKernelDeleteSema(pool->free_sema);
        pool->free_sema = -1;
    }
    if (pool->mutex >= 0) {
        sceKernelDeleteMutex(pool->mutex);
        pool->mutex = -1;
    }
    for (int s = 0; s < HLS_VID_SLOTS; s++) {
        free(pool->slots[s].buf.buf);
        pool->slots[s].buf.buf = NULL;
    }
    free(pool);
}

static HlsVidPool *hls_vid_pool_start(char **v_segs, int total_segs, const char *ua,
                                      volatile int *stop_flag)
{
    if (!v_segs || total_segs < 2) return NULL;

    HlsVidPool *pool = (HlsVidPool *)calloc(1, sizeof(HlsVidPool));
    if (!pool) return NULL;

    pool->mutex = -1;
    pool->free_sema = -1;
    pool->done_sema = -1;
    for (int i = 0; i < HLS_VID_MAX_WORKERS; i++) pool->threads[i] = -1;
    pool->ua = ua;
    pool->v_segs = v_segs;
    pool->total_segs = total_segs;
    pool->stop_flag = stop_flag;

    for (int s = 0; s < HLS_VID_SLOTS; s++) {
        pool->slots[s].buf.max_cap = 6 * 1024 * 1024;
        pool->slots[s].buf.stop_flag = stop_flag;
    }

    pool->mutex = sceKernelCreateMutex("HlsVidMtx", 0, 0, NULL);
    pool->free_sema = sceKernelCreateSema("HlsVidFree", 0, HLS_VID_SLOTS, HLS_VID_SLOTS + 16, NULL);
    pool->done_sema = sceKernelCreateSema("HlsVidDone", 0, 0, HLS_VID_SLOTS + 16, NULL);
    if (pool->mutex < 0 || pool->free_sema < 0 || pool->done_sema < 0) {
        hls_vid_pool_stop(pool);
        return NULL;
    }

    int target_workers = HLS_VID_MAX_WORKERS;
    for (int i = 0; i < target_workers; i++) {
        char tname[32];
        snprintf(tname, sizeof(tname), "VitaTubeHlsVid%d", i);
        /* Fijar workers de descarga al Nucleo 2 para aislar Nucleo 0 (GXM 60fps) y Nucleo 1 (mpv) */
        SceUID tid = sceKernelCreateThread(tname, hls_vid_worker_fn,
                                           172, 128 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
        if (tid < 0) {
            tid = sceKernelCreateThread(tname, hls_vid_worker_fn,
                                        172, 128 * 1024, 0, 0, NULL);
        }
        if (tid < 0) break;
        HlsVidPool *ptr = pool;
        if (sceKernelStartThread(tid, sizeof(ptr), &ptr) < 0) {
            sceKernelDeleteThread(tid);
            break;
        }
        pool->threads[pool->worker_count++] = tid;
    }

    if (pool->worker_count == 0) {
        hls_vid_pool_stop(pool);
        return NULL;
    }
    return pool;
}

static int http_download_file_hls_vod_mux(CURL *curl, FILE *fp, const char *ua,
                                          const char *vid_pl_url, const char *aud_pl_url,
                                          volatile int *stop_flag,
                                          volatile unsigned int *bytes_downloaded)
{
    /* Iniciar hilo paralelo de audio con su propia conexion TLS keep-alive */
    HlsAudWorker aud_w;
    int has_aud_worker = (hls_aud_worker_start(&aud_w, ua, stop_flag) == 0);

    /* Descargar playlists de video y audio EN PARALELO */
    if (has_aud_worker) {
        hls_aud_worker_submit(&aud_w, aud_pl_url, 20L);
    }
    CurlDynBufCtx pl_buf = { NULL, 0, 0, 2 * 1024 * 1024, stop_flag };
    int vpl_ok = (curl_fetch_dyn_reuse(curl, vid_pl_url, ua, &pl_buf, 20L) > 0);
    int apl_ok = 0;
    if (has_aud_worker) {
        apl_ok = (hls_aud_worker_wait(&aud_w) > 0);
    }

    if (!vpl_ok) {
        vt_log(VT_LOG_WARN, "[HTTP-HLS] Fallo al obtener playlist de video");
        free(pl_buf.buf);
        hls_aud_worker_stop(&aud_w);
        return 0;
    }

    int is_vod = (strstr((const char *)pl_buf.buf, "#EXT-X-ENDLIST") != NULL);

    CurlDynBufCtx v_buf = { NULL, 0, 0, 4 * 1024 * 1024, stop_flag };
    CurlDynBufCtx a_buf_fallback = { NULL, 0, 0, 2 * 1024 * 1024, stop_flag };
    SimpleTsMuxer mux;
    memset(&mux, 0, sizeof(mux));
    unsigned int total_written = 0;

    if (is_vod) {
        /* VOD / Short: descargar segmentos de video y audio EN PARALELO del segmento 0 al final */
        char **v_segs = NULL;
        int v_count = 0;
        parse_m3u8_segment_list((const char *)pl_buf.buf, &v_segs, &v_count);

        char **a_segs = NULL;
        int a_count = 0;
        if (has_aud_worker && apl_ok && aud_w.buf.buf) {
            parse_m3u8_segment_list((const char *)aud_w.buf.buf, &a_segs, &a_count);
        } else if (!has_aud_worker && curl_fetch_dyn_reuse(curl, aud_pl_url, ua, &pl_buf, 20L) > 0) {
            parse_m3u8_segment_list((const char *)pl_buf.buf, &a_segs, &a_count);
        }
        free(pl_buf.buf);
        pl_buf.buf = NULL;

        int total_segs = (a_count > 0 && a_count < v_count) ? a_count : v_count;
        HlsVidPool *vid_pool = hls_vid_pool_start(v_segs, total_segs, ua, stop_flag);
        vt_log(VT_LOG_INFO, "[HTTP-HLS] VOD mux listo: video=%d segs, audio=%d segs (vid_hilos=%d, aud_hilo=%d)",
               v_count, a_count, vid_pool ? vid_pool->worker_count : 1, has_aud_worker);

        SceUInt64 dl_start_us = sceKernelGetProcessTimeWide();

        if (total_segs > 0 && vid_pool) {
            int consecutive_err = 0;
            int aud_submitted = 0;
            if (has_aud_worker && a_count > 0) {
                hls_aud_worker_submit(&aud_w, a_segs[0], 20L);
                aud_submitted = 1;
            }

            for (int i = 0; i < total_segs; i++) {
                if (stop_flag && *stop_flag) break;

                int si = i % HLS_VID_SLOTS;
                int slot_state = 0;
                int vlen = -1;

                while (!stop_flag || !(*stop_flag)) {
                    sceKernelLockMutex(vid_pool->mutex, 1, NULL);
                    if (vid_pool->slots[si].seg_idx == i && vid_pool->slots[si].state >= 2) {
                        slot_state = vid_pool->slots[si].state;
                        vlen = vid_pool->slots[si].vlen;
                        sceKernelUnlockMutex(vid_pool->mutex, 1);
                        break;
                    }
                    sceKernelUnlockMutex(vid_pool->mutex, 1);
                    SceUInt wait_us = 50 * 1000;
                    sceKernelWaitSema(vid_pool->done_sema, 1, &wait_us);
                }

                if (stop_flag && *stop_flag) break;

                int alen = 0;
                const uint8_t *a_ptr = NULL;
                if (aud_submitted) {
                    alen = hls_aud_worker_wait(&aud_w);
                    aud_submitted = 0;
                    a_ptr = (alen > 0) ? aud_w.buf.buf : NULL;
                } else if (slot_state == 2 && vlen > 0 && i < a_count) {
                    alen = curl_fetch_dyn_reuse(curl, a_segs[i], ua, &a_buf_fallback, 20L);
                    a_ptr = (alen > 0) ? a_buf_fallback.buf : NULL;
                }

                if (stop_flag && *stop_flag) break;

                uint64_t rpos_now = s_stream_read_pos_ptr ? *s_stream_read_pos_ptr : 0;
                int playback_started = (rpos_now > 0);
                int is_urgent = (s_stream_urgent_ptr && *s_stream_urgent_ptr);
                int gentle_io = (playback_started && !is_urgent);

                if (slot_state == 2 && vlen > 0) {
                    consecutive_err = 0;
                    size_t w = mux_write_interleaved_segment_ex(&mux, fp,
                                                                vid_pool->slots[si].buf.buf, (size_t)vlen,
                                                                a_ptr,
                                                                (alen > 0) ? (size_t)alen : 0,
                                                                gentle_io);
                    if (w > 0) {
                        fflush(fp);
                        total_written += (unsigned int)w;
                        if (bytes_downloaded) *bytes_downloaded = total_written;
                    }
                } else {
                    consecutive_err++;
                }

                if (i == 1) {
                    SceUInt64 elapsed_us = sceKernelGetProcessTimeWide() - dl_start_us;
                    unsigned int kbps = (elapsed_us > 1000)
                        ? (unsigned int)(((uint64_t)total_written * 1000ULL) / (elapsed_us / 1000ULL) / 1024ULL)
                        : 0;
                    vt_log(VT_LOG_INFO, "[HTTP-HLS] Arranque VOD: seg 2/%d | %u KB | vel=%u KB/s",
                           total_segs, total_written / 1024, kbps);
                }

                /* En cuanto mpv empieza a reproducir (rpos > 0), activar suavizado inmediato
                 * (450 KB/s por worker = ~900 KB/s en 720p60) para evitar tirones durante los
                 * primeros 10-15 segundos mientras mpv llena su cache de demuxer. Solo sube a
                 * velocidad ilimitada si vts_read_fn reporta espera real de buffer (is_urgent). */
                rpos_now = s_stream_read_pos_ptr ? *s_stream_read_pos_ptr : 0;
                playback_started = (rpos_now > 0);
                is_urgent = (s_stream_urgent_ptr && *s_stream_urgent_ptr);
                if (playback_started && !is_urgent) {
                    vid_pool->worker_speed_cap = s_high_bitrate_stream ? (450 * 1024) : (300 * 1024);
                } else {
                    vid_pool->worker_speed_cap = 0;
                }

                /* Control de ritmo (backpressure): mantener hasta ~12 MB en disco por delante
                 * de la posicion de lectura de mpv (mas 8 MB en RAM de mpv = ~20 MB totales)
                 * y pausar hasta bajar de ~8 MB para dejar CPU/ux0 completamente libres. */
                uint64_t ahead_now = ((uint64_t)total_written > rpos_now) ? ((uint64_t)total_written - rpos_now) : 0;
                if (s_stream_read_pos_ptr && ahead_now >= 12ULL * 1024ULL * 1024ULL) {
                    while (!stop_flag || !(*stop_flag)) {
                        uint64_t rpos = *s_stream_read_pos_ptr;
                        if (rpos >= (uint64_t)total_written ||
                            ((uint64_t)total_written - rpos) < 8ULL * 1024ULL * 1024ULL) {
                            break;
                        }
                        sceKernelDelayThread(100 * 1000);
                    }
                    is_urgent = (s_stream_urgent_ptr && *s_stream_urgent_ptr);
                    vid_pool->worker_speed_cap = is_urgent
                        ? 0
                        : (s_high_bitrate_stream ? (450 * 1024) : (300 * 1024));
                }

                /* Prefetch inmediato del siguiente segmento de audio en paralelo */
                if (has_aud_worker && (i + 1) < total_segs && (i + 1) < a_count &&
                    (!stop_flag || !(*stop_flag))) {
                    hls_aud_worker_submit(&aud_w, a_segs[i + 1], 20L);
                    aud_submitted = 1;
                }

                /* Liberar slot para que un hilo de video descargue el siguiente segmento */
                sceKernelLockMutex(vid_pool->mutex, 1, NULL);
                vid_pool->slots[si].state = 0;
                vid_pool->consume_idx = i + 1;
                sceKernelUnlockMutex(vid_pool->mutex, 1);
                sceKernelSignalSema(vid_pool->free_sema, 1);

                if (consecutive_err >= 3) break;
            }

            if (aud_submitted) {
                hls_aud_worker_wait(&aud_w);
            }
            hls_vid_pool_stop(vid_pool);
        } else if (total_segs > 0) {
            int consecutive_err = 0;
            for (int i = 0; i < total_segs; i++) {
                if (stop_flag && *stop_flag) break;

                /* Lanzar descarga de audio en paralelo antes de bajar video */
                int aud_submitted = 0;
                if (has_aud_worker && i < a_count) {
                    hls_aud_worker_submit(&aud_w, a_segs[i], 20L);
                    aud_submitted = 1;
                }

                int vlen = curl_fetch_dyn_reuse(curl, v_segs[i], ua, &v_buf, 20L);

                int alen = 0;
                const uint8_t *a_ptr = NULL;
                if (aud_submitted) {
                    alen = hls_aud_worker_wait(&aud_w);
                    a_ptr = (alen > 0) ? aud_w.buf.buf : NULL;
                } else if (vlen > 0 && i < a_count) {
                    alen = curl_fetch_dyn_reuse(curl, a_segs[i], ua, &a_buf_fallback, 20L);
                    a_ptr = (alen > 0) ? a_buf_fallback.buf : NULL;
                }

                if (stop_flag && *stop_flag) break;

                if (vlen <= 0) {
                    consecutive_err++;
                    if (consecutive_err >= 3) break;
                    continue;
                }
                consecutive_err = 0;

                size_t w = mux_write_interleaved_segment(&mux, fp,
                                                         v_buf.buf, (size_t)vlen,
                                                         a_ptr,
                                                         (alen > 0) ? (size_t)alen : 0);
                if (w > 0) {
                    fflush(fp);
                    total_written += (unsigned int)w;
                    if (bytes_downloaded) *bytes_downloaded = total_written;
                }
            }
        }
        vt_log(VT_LOG_INFO, "[HTTP-HLS] Descarga VOD mux finalizada (%u bytes)", total_written);
        free_segment_list(v_segs, v_count);
        free_segment_list(a_segs, a_count);
    } else {
        /* Directo en vivo (DVR dual-track sin #EXT-X-ENDLIST): saltar al borde en vivo y refrescar */
        long long last_seq = -1;
        int consecutive_err = 0;
        int first_iter = 1;

        while (!stop_flag || !(*stop_flag)) {
            if (!first_iter) {
                if (has_aud_worker) {
                    hls_aud_worker_submit(&aud_w, aud_pl_url, 20L);
                }
                vpl_ok = (curl_fetch_dyn_reuse(curl, vid_pl_url, ua, &pl_buf, 20L) > 0);
                if (has_aud_worker) {
                    apl_ok = (hls_aud_worker_wait(&aud_w) > 0);
                }
                if (!vpl_ok) {
                    consecutive_err++;
                    if (consecutive_err >= 3 || total_written == 0) {
                        vt_log(VT_LOG_WARN, "[HTTP-HLS] Error al refrescar playlist live de video (%d)", consecutive_err);
                        break;
                    }
                    hls_sleep_interruptible(1000, stop_flag);
                    continue;
                }
            }
            first_iter = 0;
            consecutive_err = 0;

            int is_endlist = (strstr((const char *)pl_buf.buf, "#EXT-X-ENDLIST") != NULL);
            long long v_seq = parse_m3u8_media_sequence((const char *)pl_buf.buf);
            char **v_segs = NULL;
            int v_count = 0;
            parse_m3u8_segment_list((const char *)pl_buf.buf, &v_segs, &v_count);

            long long a_seq = v_seq;
            char **a_segs = NULL;
            int a_count = 0;
            if (has_aud_worker && apl_ok && aud_w.buf.buf) {
                a_seq = parse_m3u8_media_sequence((const char *)aud_w.buf.buf);
                parse_m3u8_segment_list((const char *)aud_w.buf.buf, &a_segs, &a_count);
            } else if (!has_aud_worker && curl_fetch_dyn_reuse(curl, aud_pl_url, ua, &pl_buf, 20L) > 0) {
                a_seq = parse_m3u8_media_sequence((const char *)pl_buf.buf);
                parse_m3u8_segment_list((const char *)pl_buf.buf, &a_segs, &a_count);
            }

            if (v_count <= 0) {
                free_segment_list(v_segs, v_count);
                free_segment_list(a_segs, a_count);
                if (is_endlist) break;
                hls_sleep_interruptible(1200, stop_flag);
                continue;
            }

            long long v_end = v_seq + v_count - 1;
            long long a_end = (a_count > 0) ? (a_seq + a_count - 1) : v_end;
            long long live_end = (a_end < v_end) ? a_end : v_end;

            if (last_seq < 0) {
                /* Saltar directamente a los ultimos 3 segmentos para empezar en el directo actual */
                last_seq = live_end - 3;
                if (last_seq < v_seq - 1) last_seq = v_seq - 1;
                vt_log(VT_LOG_INFO,
                       "[HTTP-HLS] Directo dual en vivo: saltando al borde live (seq=%lld..%lld, dvr=%d segs)",
                       last_seq + 1, live_end, v_count);
            } else if (last_seq < v_seq - 1) {
                /* Si nos atrasamos mas alla de la ventana DVR, re-enganchar al borde en vivo */
                last_seq = live_end - 2;
                if (last_seq < v_seq - 1) last_seq = v_seq - 1;
            }

            int downloaded_now = 0;
            for (long long cur_seq = last_seq + 1; cur_seq <= live_end; cur_seq++) {
                if (stop_flag && *stop_flag) break;
                int vi = (int)(cur_seq - v_seq);
                int ai = (int)(cur_seq - a_seq);
                if (vi < 0 || vi >= v_count) continue;

                int aud_submitted = 0;
                if (has_aud_worker && ai >= 0 && ai < a_count) {
                    hls_aud_worker_submit(&aud_w, a_segs[ai], 20L);
                    aud_submitted = 1;
                }

                int vlen = curl_fetch_dyn_reuse(curl, v_segs[vi], ua, &v_buf, 20L);

                int alen = 0;
                const uint8_t *a_ptr = NULL;
                if (aud_submitted) {
                    alen = hls_aud_worker_wait(&aud_w);
                    a_ptr = (alen > 0) ? aud_w.buf.buf : NULL;
                } else if (vlen > 0 && ai >= 0 && ai < a_count) {
                    alen = curl_fetch_dyn_reuse(curl, a_segs[ai], ua, &a_buf_fallback, 20L);
                    a_ptr = (alen > 0) ? a_buf_fallback.buf : NULL;
                }

                if (stop_flag && *stop_flag) break;
                if (vlen <= 0) {
                    vt_log(VT_LOG_WARN, "[HTTP-HLS] Fallo seg live video seq=%lld", cur_seq);
                    break;
                }

                size_t w = mux_write_interleaved_segment(&mux, fp,
                                                         v_buf.buf, (size_t)vlen,
                                                         a_ptr,
                                                         (alen > 0) ? (size_t)alen : 0);
                if (w > 0) {
                    fflush(fp);
                    total_written += (unsigned int)w;
                    if (bytes_downloaded) *bytes_downloaded = total_written;
                }
                last_seq = cur_seq;
                downloaded_now++;
            }

            free_segment_list(v_segs, v_count);
            free_segment_list(a_segs, a_count);

            if (is_endlist) break;
            hls_sleep_interruptible(downloaded_now > 0 ? 500 : 1200, stop_flag);
        }

        vt_log(VT_LOG_INFO, "[HTTP-HLS] Sesion live dual finalizada (%u bytes)", total_written);
        free(pl_buf.buf);
    }

    hls_aud_worker_stop(&aud_w);
    free(mux.audio_ts_buf);
    free(mux.out_buf);
    free(v_buf.buf);
    free(a_buf_fallback.buf);
    return (int)total_written;
}

static int http_download_file_hls(const char *manifest_url, const char *dest_path,
                                  volatile int *stop_flag,
                                  volatile unsigned int *bytes_downloaded)
{
    FILE *fp = fopen(dest_path, "wb");
    if (!fp) return -1;
    setvbuf(fp, NULL, _IONBF, 0);

    CURL *curl = curl_easy_init();
    if (!curl) {
        fclose(fp);
        return -1;
    }

    const char *ua = "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";
    if (strstr(manifest_url, "c=IOS") != NULL) {
        ua = "com.google.ios.youtube/21.02.3 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";
    } else if (strstr(manifest_url, "c=ANDROID") != NULL) {
        ua = "com.google.android.youtube/20.10.38 (Linux; U; Android 11) gzip";
    }

    CurlDynBufCtx m_buf = { NULL, 0, 0, 512 * 1024, stop_flag };
    vt_log(VT_LOG_INFO, "[HTTP-HLS] Descargando manifiesto maestro directo de YouTube...");
    int mlen = curl_fetch_dyn_reuse(curl, manifest_url, ua, &m_buf, 20L);
    if (mlen <= 0) {
        vt_log(VT_LOG_WARN, "[HTTP-HLS] Fallo al obtener manifiesto maestro");
        free(m_buf.buf);
        curl_easy_cleanup(curl);
        fclose(fp);
        return 0;
    }

    char media_url[2048] = {0};
    char audio_url[2048] = {0};
    int is_dual = 0;
    int sel_w = 0, sel_h = 0, sel_fps = 0;

    if (strstr((const char *)m_buf.buf, "#EXT-X-STREAM-INF:") != NULL) {
        if (pick_hls_variants((const char *)m_buf.buf, s_preferred_quality,
                              media_url, sizeof(media_url),
                              audio_url, sizeof(audio_url),
                              &is_dual, &sel_w, &sel_h, &sel_fps) != 0) {
            vt_log(VT_LOG_WARN, "[HTTP-HLS] No se encontro variante H.264+AAC usable en el manifiesto");
            free(m_buf.buf);
            curl_easy_cleanup(curl);
            fclose(fp);
            return 0;
        }
        vt_log(VT_LOG_INFO, "[HTTP-HLS] Variante %s seleccionada: %dx%d @%dfps (calidad<=%up)",
               is_dual ? "dual (mux TS)" : "muxed en vivo",
               sel_w, sel_h, sel_fps, s_preferred_quality);
    } else if (strstr((const char *)m_buf.buf, "#EXTINF:") != NULL) {
        snprintf(media_url, sizeof(media_url), "%s", manifest_url);
    } else {
        vt_log(VT_LOG_WARN, "[HTTP-HLS] Manifiesto no reconocido");
        free(m_buf.buf);
        curl_easy_cleanup(curl);
        fclose(fp);
        return 0;
    }

    /* Si es VOD dual-track (VISIONOS), descargar y muxear video .ts + audio AAC en tiempo real */
    if (is_dual) {
        free(m_buf.buf);
        int res = http_download_file_hls_vod_mux(curl, fp, ua, media_url, audio_url,
                                                 stop_flag, bytes_downloaded);
        curl_easy_cleanup(curl);
        fclose(fp);
        return res;
    }

    /* Directo en vivo muxed (.ts ya trae H.264 + AAC) */
    CurlStreamDownloadCtx sctx;
    sctx.fp = fp;
    sctx.stop_flag = stop_flag;
    sctx.bytes_downloaded = bytes_downloaded;
    sctx.total = 0;

    long long last_seq = -1;
    int consecutive_errors = 0;

    while (!stop_flag || !(*stop_flag)) {
        int plen = curl_fetch_dyn_reuse(curl, media_url, ua, &m_buf, 20L);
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

        const char *pl_txt = (const char *)m_buf.buf;
        long long media_seq = 0;
        int is_endlist = (strstr(pl_txt, "#EXT-X-ENDLIST") != NULL);
        int total_segs = 0;

        const char *p = pl_txt;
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
            last_seq = (total_segs > 3) ? (media_seq + total_segs - 4) : (media_seq - 1);
            vt_log(VT_LOG_INFO, "[HTTP-HLS] Playlist en vivo lista (seq=%lld segs=%d)", media_seq, total_segs);
        }

        int downloaded_now = 0;
        int seg_idx = 0;
        p = pl_txt;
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
    free(m_buf.buf);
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
    setvbuf(fp, NULL, _IONBF, 0);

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

    const char *ua = "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";
    if (strstr(url, "c=IOS") != NULL) {
        ua = "com.google.ios.youtube/21.02.3 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";
    } else if (strstr(url, "c=ANDROID_VR") != NULL) {
        ua = "com.google.android.apps.youtube.vr.oculus/1.65.10 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip";
    } else if (strstr(url, "c=VISIONOS") != NULL) {
        ua = "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";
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
