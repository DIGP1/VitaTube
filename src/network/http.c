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

/* ============================================================================
 * Infraestructura global libcurl: CURLSH (cache DNS + sesiones TLS compartidas)
 * y pools persistentes Keep-Alive para API/sugerencias e imagenes/miniaturas.
 * ============================================================================ */
#define CURL_SHARE_MTX_COUNT 4
#define CURL_IMG_POOL_SIZE   2
#define CURL_API_POOL_SIZE   1
#define CURL_CDN_POOL_SIZE   6

typedef struct {
    CURL *curl;
    int in_use;
} CurlPoolSlot;

static CURLSH *s_curl_share = NULL;
static SceUID s_curl_share_mtx[CURL_SHARE_MTX_COUNT] = { -1, -1, -1, -1 };

static CurlPoolSlot s_img_curl_pool[CURL_IMG_POOL_SIZE];
static SceUID s_img_pool_mtx = -1;

static CurlPoolSlot s_api_curl_pool[CURL_API_POOL_SIZE];
static SceUID s_api_pool_mtx = -1;

static CurlPoolSlot s_cdn_curl_pool[CURL_CDN_POOL_SIZE];
static SceUID s_cdn_pool_mtx = -1;

static SceUID s_hls_manifest_cache_mtx = -1;
static char s_cached_manifest_url[4096] = {0};
static char *s_cached_manifest_body = NULL;
static size_t s_cached_manifest_len = 0;
static SceUInt64 s_cached_manifest_time_us = 0;

static int curl_share_slot_for_data(curl_lock_data data)
{
    switch (data) {
        case CURL_LOCK_DATA_DNS:         return 1;
        case CURL_LOCK_DATA_SSL_SESSION: return 2;
        case CURL_LOCK_DATA_COOKIE:      return 3;
        default:                         return 0;
    }
}

static void curl_share_lock_cb(CURL *handle, curl_lock_data data,
                               curl_lock_access access, void *userptr)
{
    (void)handle;
    (void)access;
    (void)userptr;
    int slot = curl_share_slot_for_data(data);
    if (s_curl_share_mtx[slot] >= 0) {
        sceKernelLockMutex(s_curl_share_mtx[slot], 1, NULL);
    }
}

static void curl_share_unlock_cb(CURL *handle, curl_lock_data data, void *userptr)
{
    (void)handle;
    (void)userptr;
    int slot = curl_share_slot_for_data(data);
    if (s_curl_share_mtx[slot] >= 0) {
        sceKernelUnlockMutex(s_curl_share_mtx[slot], 1);
    }
}

static int curl_sockopt_rcvbuf_cb(void *clientp, curl_socket_t curlfd, curlsocktype purpose)
{
    (void)clientp;
    if (purpose == CURLSOCKTYPE_IPCXN) {
        /* 128 KB por socket: duplica ventana TCP (BDP ~1.7 MB/s para 720p60 live) usando <640 KB de net_memory */
        int rcvbuf = 128 * 1024;
        setsockopt(curlfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    }
    return CURL_SOCKOPT_OK;
}

void http_apply_curl_fast_opts(void *curl_handle)
{
    CURL *curl = (CURL *)curl_handle;
    if (!curl) return;
    if (s_curl_share) {
        curl_easy_setopt(curl, CURLOPT_SHARE, s_curl_share);
    }
    /* Limitar a 1 socket Keep-Alive por handle para no acumular decenas de sesiones TLS
     * hacia distintos nodos rr*.googlevideo.com ni agotar sceSsl / sceNet (curl=27). */
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 1L);
    curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, curl_sockopt_rcvbuf_cb);
    curl_easy_setopt(curl, CURLOPT_SOCKOPTDATA, NULL);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 30L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 15L);
    curl_easy_setopt(curl, CURLOPT_SSL_SESSIONID_CACHE, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
}

void http_invalidate_hls_manifest_cache(void)
{
    if (s_hls_manifest_cache_mtx >= 0) {
        sceKernelLockMutex(s_hls_manifest_cache_mtx, 1, NULL);
    }
    s_cached_manifest_url[0] = '\0';
    s_cached_manifest_len = 0;
    s_cached_manifest_time_us = 0;
    if (s_hls_manifest_cache_mtx >= 0) {
        sceKernelUnlockMutex(s_hls_manifest_cache_mtx, 1);
    }
}

static CURL *curl_pool_acquire(CurlPoolSlot *pool, int pool_sz, SceUID mtx, int *out_slot)
{
    if (out_slot) *out_slot = -1;
    if (mtx >= 0) sceKernelLockMutex(mtx, 1, NULL);
    for (int i = 0; i < pool_sz; i++) {
        if (!pool[i].in_use) {
            if (!pool[i].curl) {
                pool[i].curl = curl_easy_init();
            }
            if (pool[i].curl) {
                pool[i].in_use = 1;
                if (out_slot) *out_slot = i;
                CURL *c = pool[i].curl;
                if (mtx >= 0) sceKernelUnlockMutex(mtx, 1);
                curl_easy_reset(c);
                http_apply_curl_fast_opts(c);
                return c;
            }
        }
    }
    if (mtx >= 0) sceKernelUnlockMutex(mtx, 1);

    CURL *fallback = curl_easy_init();
    if (fallback) {
        http_apply_curl_fast_opts(fallback);
    }
    return fallback;
}

static void curl_pool_drain_idle(CurlPoolSlot *pool, int pool_sz, SceUID mtx)
{
    if (mtx >= 0) sceKernelLockMutex(mtx, 1, NULL);
    for (int i = 0; i < pool_sz; i++) {
        if (!pool[i].in_use && pool[i].curl) {
            curl_easy_cleanup(pool[i].curl);
            pool[i].curl = NULL;
        }
    }
    if (mtx >= 0) sceKernelUnlockMutex(mtx, 1);
}

static void http_reclaim_idle_curl_sockets(void)
{
    curl_pool_drain_idle(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx);
    curl_pool_drain_idle(s_img_curl_pool, CURL_IMG_POOL_SIZE, s_img_pool_mtx);
    curl_pool_drain_idle(s_api_curl_pool, CURL_API_POOL_SIZE, s_api_pool_mtx);
}

static void curl_pool_release_ex(CurlPoolSlot *pool, int pool_sz, SceUID mtx,
                                 CURL *curl, int slot, int destroy_handle)
{
    if (!curl) return;
    if (slot >= 0 && slot < pool_sz) {
        if (destroy_handle) {
            curl_easy_cleanup(curl);
            if (mtx >= 0) sceKernelLockMutex(mtx, 1, NULL);
            pool[slot].curl = NULL;
            pool[slot].in_use = 0;
            if (mtx >= 0) sceKernelUnlockMutex(mtx, 1);
            return;
        }
        /* Limpiar punteros a buffers locales preservando el socket Keep-Alive */
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, NULL);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, NULL);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, NULL);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, NULL);
        if (mtx >= 0) sceKernelLockMutex(mtx, 1, NULL);
        pool[slot].in_use = 0;
        if (mtx >= 0) sceKernelUnlockMutex(mtx, 1);
    } else {
        curl_easy_cleanup(curl);
    }
}

static void curl_pool_release(CurlPoolSlot *pool, int pool_sz, SceUID mtx, CURL *curl, int slot)
{
    curl_pool_release_ex(pool, pool_sz, mtx, curl, slot, 0);
}

int http_init(void)
{
    SceNetInitParam net_param;
    /* 8 MB para sceNet + 4 MB para sceSsl: evita CURLE_OUT_OF_MEMORY (curl=27) con conexiones TLS concurrentes */
    static unsigned char net_memory[8 * 1024 * 1024];

    if (s_http_mutex < 0) {
        s_http_mutex = sceKernelCreateMutex("VitaTubeHttpMutex", 0, 0, NULL);
    }
    for (int i = 0; i < CURL_SHARE_MTX_COUNT; i++) {
        if (s_curl_share_mtx[i] < 0) {
            s_curl_share_mtx[i] = sceKernelCreateMutex("VitaTubeCurlShMtx", 0, 0, NULL);
        }
    }
    if (s_img_pool_mtx < 0) {
        s_img_pool_mtx = sceKernelCreateMutex("VitaTubeImgPoolMtx", 0, 0, NULL);
    }
    if (s_api_pool_mtx < 0) {
        s_api_pool_mtx = sceKernelCreateMutex("VitaTubeApiPoolMtx", 0, 0, NULL);
    }
    if (s_cdn_pool_mtx < 0) {
        s_cdn_pool_mtx = sceKernelCreateMutex("VitaTubeCdnPoolMtx", 0, 0, NULL);
    }
    if (s_hls_manifest_cache_mtx < 0) {
        s_hls_manifest_cache_mtx = sceKernelCreateMutex("VitaTubeHlsCacheMtx", 0, 0, NULL);
    }
    memset(s_img_curl_pool, 0, sizeof(s_img_curl_pool));
    memset(s_api_curl_pool, 0, sizeof(s_api_curl_pool));
    memset(s_cdn_curl_pool, 0, sizeof(s_cdn_curl_pool));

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
    sceSslInit(4 * 1024 * 1024);
    if (sceHttpInit(1024 * 1024) < 0) {
        sceNetTerm();
        return -1;
    }

    curl_global_init(CURL_GLOBAL_ALL);
    if (!s_curl_share) {
        s_curl_share = curl_share_init();
        if (s_curl_share) {
            curl_share_setopt(s_curl_share, CURLSHOPT_LOCKFUNC, curl_share_lock_cb);
            curl_share_setopt(s_curl_share, CURLSHOPT_UNLOCKFUNC, curl_share_unlock_cb);
            curl_share_setopt(s_curl_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
            curl_share_setopt(s_curl_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
        }
    }

    http_template = sceHttpCreateTemplate(BROWSER_USER_AGENT,
                                           SCE_HTTP_VERSION_1_1, 0);
    if (http_template < 0) {
        if (s_curl_share) {
            curl_share_cleanup(s_curl_share);
            s_curl_share = NULL;
        }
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

typedef struct {
    char *buf;
    unsigned int cap;
    unsigned int len;
} CurlFixedTextCtx;

static size_t curl_fixed_text_write_cb(void *ptr, size_t size, size_t nmemb, void *userp)
{
    CurlFixedTextCtx *ctx = (CurlFixedTextCtx *)userp;
    size_t realsize = size * nmemb;
    if (!ctx || !ctx->buf || ctx->cap < 2 || realsize == 0) return realsize;
    unsigned int avail = (ctx->cap - 1 > ctx->len) ? (ctx->cap - 1 - ctx->len) : 0;
    if (avail > 0) {
        unsigned int to_copy = (realsize < (size_t)avail) ? (unsigned int)realsize : avail;
        memcpy(ctx->buf + ctx->len, ptr, to_copy);
        ctx->len += to_copy;
        ctx->buf[ctx->len] = '\0';
    }
    return realsize;
}

static int http_request(const char *url, const char *method, const char *body,
                        const char *token, char *response,
                        unsigned int response_size)
{
    if (!http_ready || !url || !response || response_size < 2) {
        return -1;
    }
    response[0] = '\0';

    int slot = -1;
    CURL *curl = curl_pool_acquire(s_api_curl_pool, CURL_API_POOL_SIZE, s_api_pool_mtx, &slot);
    if (!curl) return -1;

    CurlFixedTextCtx ctx = { response, response_size, 0 };
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/json, */*");

    int is_post = (method && strcmp(method, "POST") == 0);
    if (is_post) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body ? body : "");
        headers = curl_slist_append(headers, "Content-Type: application/json");
    } else {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    }

    if (token && token[0]) {
        char authorization[1024];
        snprintf(authorization, sizeof(authorization), "Authorization: Bearer %s", token);
        headers = curl_slist_append(headers, authorization);
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, BROWSER_USER_AGENT);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_fixed_text_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&ctx);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);

    CURLcode res = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

    curl_slist_free_all(headers);
    if (res == CURLE_OUT_OF_MEMORY) {
        http_reclaim_idle_curl_sockets();
    }
    curl_pool_release_ex(s_api_curl_pool, CURL_API_POOL_SIZE, s_api_pool_mtx, curl, slot,
                         res == CURLE_OUT_OF_MEMORY);

    if (res != CURLE_OK || status < 200 || status >= 400) {
        vt_log(VT_LOG_WARN, "[HTTP] %s fallo curl=%d status=%ld url=%s",
               is_post ? "POST" : "GET", (int)res, status, url);
        response[0] = '\0';
        return (status >= 400) ? -(int)status : -1;
    }

    return (ctx.len > 0) ? (int)ctx.len : -1;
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

typedef struct {
    unsigned char *buf;
    unsigned int cap;
    unsigned int len;
    int overflow;
    volatile int *cancel_flag;
} CurlFixedBinCtx;

static size_t curl_fixed_bin_write_cb(void *ptr, size_t size, size_t nmemb, void *userp)
{
    CurlFixedBinCtx *ctx = (CurlFixedBinCtx *)userp;
    if (!ctx || !ctx->buf) return 0;
    if (ctx->cancel_flag && *(ctx->cancel_flag)) return 0;
    size_t realsize = size * nmemb;
    if (realsize == 0) return 0;
    if (ctx->len + realsize > (size_t)ctx->cap) {
        ctx->overflow = 1;
        return 0;
    }
    memcpy(ctx->buf + ctx->len, ptr, realsize);
    ctx->len += (unsigned int)realsize;
    return realsize;
}

static int curl_bin_cancel_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                              curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    volatile int *cancel_flag = (volatile int *)clientp;
    return (cancel_flag && *cancel_flag) ? 1 : 0;
}

int http_get_binary_ex(const char *url, void *response, unsigned int response_size,
                       volatile int *cancel_flag)
{
    if (!http_ready || !url || !response || response_size == 0) return -1;
    if (cancel_flag && *cancel_flag) return -1;

    int slot = -1;
    CURL *curl = curl_pool_acquire(s_img_curl_pool, CURL_IMG_POOL_SIZE, s_img_pool_mtx, &slot);
    if (!curl) return -1;

    CurlFixedBinCtx ctx = { (unsigned char *)response, response_size, 0, 0, cancel_flag };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, BROWSER_USER_AGENT);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_fixed_bin_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&ctx);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 65536L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);

    if (cancel_flag) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_bin_cancel_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, (void *)cancel_flag);
    } else {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
    }

    CURLcode res = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

    if (res == CURLE_OUT_OF_MEMORY) {
        http_reclaim_idle_curl_sockets();
    }
    curl_pool_release_ex(s_img_curl_pool, CURL_IMG_POOL_SIZE, s_img_pool_mtx, curl, slot,
                         res == CURLE_OUT_OF_MEMORY);

    if (res != CURLE_OK || ctx.overflow || status < 200 || status >= 400 || ctx.len == 0) {
        return -1;
    }
    return (int)ctx.len;
}

int http_get_binary(const char *url, void *response, unsigned int response_size)
{
    return http_get_binary_ex(url, response, response_size, NULL);
}

typedef struct {
    HttpStreamWriteFn write_fn;
    void *write_userp;
    int is_live;
    volatile int *stop_flag;
    volatile unsigned int *bytes_downloaded;
    uint64_t total;
} CurlStreamDownloadCtx;

static size_t curl_stream_write_cb(void *ptr, size_t size, size_t nmemb, void *userp)
{
    CurlStreamDownloadCtx *ctx = (CurlStreamDownloadCtx *)userp;
    if (!ctx || !ctx->write_fn) return 0;
    if (ctx->stop_flag && *(ctx->stop_flag)) {
        return 0; /* Abortar descarga inmediatamente si el usuario cambio de video */
    }
    size_t realsize = size * nmemb;
    if (realsize == 0) return 0;
    size_t written = ctx->write_fn(ctx->write_userp, ptr, realsize, ctx->is_live);
    if (written > 0) {
        ctx->total += (uint64_t)written;
        if (ctx->bytes_downloaded) {
            *(ctx->bytes_downloaded) = (ctx->total > 0xFFFFFF00ULL)
                ? 0xFFFFFF00U : (unsigned int)ctx->total;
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
static volatile int s_is_live_stream = 0;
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
    s_is_live_stream = 0;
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

int http_is_live_stream(void)
{
    return s_is_live_stream;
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

static int curl_fetch_dyn_reuse_ex(CURL *curl, const char *url, const char *ua,
                                   CurlDynBufCtx *ctx, long timeout_sec,
                                   int fresh_connect, curl_off_t max_recv_speed,
                                   int *out_curl_err, long *out_http_code)
{
    if (!curl || !url || !ctx) return -1;
    ctx->len = 0;
    if (ctx->buf && ctx->cap > 0) ctx->buf[0] = '\0';

    http_apply_curl_fast_opts(curl);
    /* Permitir hasta 4 sockets Keep-Alive por worker CDN para absorber redirecciones 302
     * (manifest/redirector -> rr*.googlevideo.com) y rotacion multi-nodo en directos sin
     * repetir handshakes TLS; al cerrar el stream se drenan todos los handles CDN. */
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 4L);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, ua);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_dyn_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)ctx);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 131072L);
    curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, fresh_connect ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_MAX_RECV_SPEED_LARGE, max_recv_speed);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec);
    if (ctx->stop_flag) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_stop_progress_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, (void *)ctx->stop_flag);
    } else {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
    }

    CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OUT_OF_MEMORY) {
        http_reclaim_idle_curl_sockets();
    }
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

/* ============================================================================
 * Receptor inteligente para playlists .m3u8 (VOD y Directos DVR de 4-24+ horas):
 * - Activa compresion gzip/deflate (reduce playlists DVR de ~6 MB a ~180 KB).
 * - Si es VOD (#EXT-X-PLAYLIST-TYPE:VOD), conserva el 100% de segmentos (hasta 16 MB).
 * - Si es Directo DVR sin VOD, compacta al vuelo manteniendo cabecera + cola reciente
 *   (~96 KB) y llevando la cuenta exacta de segmentos descartados (dropped_segs),
 *   evitando desbordar max_cap (2 MB) y evitando miles de malloc() cada 2 segundos.
 * ============================================================================ */
typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    size_t max_cap;
    long long dropped_segs;
    int vod_checked;
    int is_vod_playlist;
    volatile int *stop_flag;
} CurlM3u8BufCtx;

static void compact_m3u8_live_tail(CurlM3u8BufCtx *ctx)
{
    if (!ctx || !ctx->buf || ctx->is_vod_playlist || ctx->len <= 128 * 1024) return;
    ctx->buf[ctx->len] = '\0';

    if (strstr((const char *)ctx->buf, "#EXT-X-PLAYLIST-TYPE:VOD") != NULL ||
        strstr((const char *)ctx->buf, "#EXT-X-ENDLIST") != NULL) {
        ctx->is_vod_playlist = 1;
        ctx->vod_checked = 1;
        return;
    }
    ctx->vod_checked = 1;

    /* Localizar el fin de la cabecera M3U8 (antes del primer #EXTINF o primera URL) */
    size_t pos = 0;
    size_t hdr_end = 0;
    while (pos < ctx->len) {
        const uint8_t *nl = (const uint8_t *)memchr(ctx->buf + pos, '\n', ctx->len - pos);
        if (!nl) break;
        size_t l_len = (size_t)(nl - (ctx->buf + pos));
        const char *lp = (const char *)(ctx->buf + pos);
        if (strncmp(lp, "#EXTINF:", 8) == 0 ||
            (l_len > 8 && lp[0] != '#' &&
             (strncmp(lp, "https://", 8) == 0 || strncmp(lp, "http://", 7) == 0))) {
            hdr_end = pos;
            break;
        }
        pos = (size_t)(nl - ctx->buf) + 1;
    }
    if (hdr_end == 0 || hdr_end > 64 * 1024 || ctx->len <= hdr_end + 48 * 1024) return;

    size_t target = ctx->len - 32 * 1024;
    if (target <= hdr_end) return;
    const uint8_t *cut_nl = (const uint8_t *)memchr(ctx->buf + target, '\n', ctx->len - target);
    if (!cut_nl) return;
    size_t cut_pos = (size_t)(cut_nl - ctx->buf) + 1;

    /* No partir un par #EXTINF + URL por la mitad */
    if (cut_pos + 8 < ctx->len &&
        (strncmp((const char *)(ctx->buf + cut_pos), "https://", 8) == 0 ||
         strncmp((const char *)(ctx->buf + cut_pos), "http://", 7) == 0)) {
        const uint8_t *next_nl = (const uint8_t *)memchr(ctx->buf + cut_pos, '\n', ctx->len - cut_pos);
        if (!next_nl) return;
        cut_pos = (size_t)(next_nl - ctx->buf) + 1;
    }
    if (cut_pos <= hdr_end || cut_pos >= ctx->len) return;

    long long dropped = 0;
    size_t scan = hdr_end;
    while (scan < cut_pos) {
        const uint8_t *nl = (const uint8_t *)memchr(ctx->buf + scan, '\n', cut_pos - scan);
        size_t l_len = nl ? (size_t)(nl - (ctx->buf + scan)) : (cut_pos - scan);
        while (l_len > 0 && (ctx->buf[scan + l_len - 1] == '\r' || ctx->buf[scan + l_len - 1] == ' ')) {
            l_len--;
        }
        const char *lp = (const char *)(ctx->buf + scan);
        if (l_len > 8 && lp[0] != '#' &&
            (strncmp(lp, "https://", 8) == 0 || strncmp(lp, "http://", 7) == 0)) {
            dropped++;
        }
        if (!nl) break;
        scan = (size_t)(nl - ctx->buf) + 1;
    }

    size_t tail_len = ctx->len - cut_pos;
    memmove(ctx->buf + hdr_end, ctx->buf + cut_pos, tail_len);
    ctx->len = hdr_end + tail_len;
    ctx->buf[ctx->len] = '\0';
    ctx->dropped_segs += dropped;
}

static size_t curl_m3u8_write_cb(void *ptr, size_t size, size_t nmemb, void *userp)
{
    CurlM3u8BufCtx *ctx = (CurlM3u8BufCtx *)userp;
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

    if (!ctx->vod_checked && ctx->len >= 1024) {
        char save = (char)ctx->buf[1024];
        ctx->buf[1024] = '\0';
        if (strstr((const char *)ctx->buf, "#EXT-X-PLAYLIST-TYPE:VOD") != NULL ||
            strstr((const char *)ctx->buf, "#EXT-X-ENDLIST") != NULL) {
            ctx->is_vod_playlist = 1;
        }
        ctx->buf[1024] = (uint8_t)save;
        ctx->vod_checked = 1;
    }

    if (!ctx->is_vod_playlist && ctx->len > 128 * 1024) {
        compact_m3u8_live_tail(ctx);
    }
    return realsize;
}

static int curl_fetch_m3u8_reuse(CURL *curl, const char *url, const char *ua,
                                 CurlM3u8BufCtx *ctx, long timeout_sec,
                                 int *out_curl_err, long *out_http_code)
{
    if (!curl || !url || !ctx) return -1;
    ctx->len = 0;
    ctx->dropped_segs = 0;
    ctx->vod_checked = 0;
    ctx->is_vod_playlist = 0;
    if (ctx->max_cap < 16 * 1024 * 1024) {
        ctx->max_cap = 16 * 1024 * 1024;
    }
    if (ctx->buf && ctx->cap > 0) ctx->buf[0] = '\0';

    http_apply_curl_fast_opts(curl);
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 2L);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, ua);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_m3u8_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)ctx);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 131072L);
    curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 0L);
    curl_easy_setopt(curl, CURLOPT_MAX_RECV_SPEED_LARGE, (curl_off_t)0);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec);
    if (ctx->stop_flag) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_stop_progress_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, (void *)ctx->stop_flag);
    } else {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
    }

    CURLcode res = curl_easy_perform(curl);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, NULL);
    if (res == CURLE_OUT_OF_MEMORY) {
        http_reclaim_idle_curl_sockets();
    }
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (out_curl_err) *out_curl_err = (int)res;
    if (out_http_code) *out_http_code = code;
    if (res != CURLE_OK || code >= 400 || ctx->len == 0) {
        return -1;
    }
    return (int)ctx->len;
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
    int64_t audio_pts_offset;
    int has_pts_init;
    int has_audio_stream;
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

static void ts_build_pmt_packet(uint8_t pkt[188], uint16_t video_pid, uint16_t audio_pid,
                                int include_audio, uint8_t *cc)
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
    s[2] = include_audio ? 0x17 : 0x12; /* 23 (video+audio) o 18 (solo video) */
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

    size_t crc_off = 17;
    if (include_audio) {
        /* Stream 2: ADTS AAC audio (0x0F) */
        s[17] = 0x0F;
        s[18] = (uint8_t)(0xE0 | ((audio_pid >> 8) & 0x1F));
        s[19] = (uint8_t)(audio_pid & 0xFF);
        s[20] = 0xF0;
        s[21] = 0x00;
        crc_off = 22;
    }

    uint32_t crc = mpegts_crc32(s, crc_off);
    s[crc_off + 0] = (uint8_t)((crc >> 24) & 0xFF);
    s[crc_off + 1] = (uint8_t)((crc >> 16) & 0xFF);
    s[crc_off + 2] = (uint8_t)((crc >> 8) & 0xFF);
    s[crc_off + 3] = (uint8_t)(crc & 0xFF);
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

static int is_valid_adts_header_at(const uint8_t *buf, size_t len, size_t off,
                                   size_t *out_flen, uint8_t *out_sr_idx)
{
    if (off + 7 > len) return 0;
    /* Syncword 0xFFF y layer == 00 */
    if (buf[off] != 0xFF || (buf[off + 1] & 0xF6) != 0xF0) return 0;
    uint8_t sr_idx = (uint8_t)((buf[off + 2] >> 2) & 0x0F);
    if (sr_idx >= 13) return 0; /* 13..15 reservados/invalidos en ADTS AAC */
    size_t flen = ((size_t)(buf[off + 3] & 0x03) << 11) |
                  ((size_t)buf[off + 4] << 3) |
                  ((size_t)((buf[off + 5] >> 5) & 0x07));
    if (flen < 7 || off + flen > len) return 0;
    /* Si quedan bytes tras este frame, verificar que el siguiente frame tambien sincronice */
    size_t next = off + flen;
    if (next + 2 <= len) {
        int next_is_adts = (buf[next] == 0xFF && (buf[next + 1] & 0xF6) == 0xF0);
        int next_is_id3  = (next + 3 <= len && buf[next] == 'I' && buf[next + 1] == 'D' && buf[next + 2] == '3');
        if (!next_is_adts && !next_is_id3) return 0;
    }
    if (out_flen) *out_flen = flen;
    if (out_sr_idx) *out_sr_idx = sr_idx;
    return 1;
}

static size_t mux_adts_segment_to_ts_pkts(SimpleTsMuxer *mux, const uint8_t *a_data, size_t a_len,
                                          int has_v_pts, uint64_t first_v_pts)
{
    static const uint32_t sr_table[16] = {
        96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
        16000, 12000, 11025, 8000, 7350, 44100, 44100, 44100
    };

    if (!mux || !a_data || a_len < 16) return 0;

    /* Soporte nativo si la pista de audio ya viene encapsulada en paquetes MPEG-TS (0x47 cada 188B) */
    if (a_len >= 376 && a_data[0] == 0x47 && a_data[188] == 0x47) {
        size_t total_ts = a_len / 188;
        uint16_t pmt_pid = 0;
        uint16_t src_aud_pid = 0;
        for (size_t i = 0; i < total_ts; i++) {
            const uint8_t *p = a_data + i * 188;
            if (p[0] != 0x47) continue;
            uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
            if (pid == 0x0000 && (p[1] & 0x40) && (p[3] & 0x10)) {
                size_t poff = (p[3] & 0x20) ? (size_t)(5 + p[4]) : 4;
                if (poff + 1 < 188) {
                    poff += 1 + p[poff];
                    if (poff + 12 <= 188 && p[poff] == 0x00) {
                        pmt_pid = (uint16_t)(((p[poff + 10] & 0x1F) << 8) | p[poff + 11]);
                    }
                }
            } else if (pid != 0x0000 && pid != pmt_pid && pid != 0x0FFF &&
                       pid != 0x0011 && pid != 0x1FFF && src_aud_pid == 0) {
                src_aud_pid = pid;
            }
        }
        if (src_aud_pid != 0) {
            size_t need_bytes = total_ts * 188;
            if (need_bytes > mux->audio_ts_cap) {
                size_t new_cap = mux->audio_ts_cap ? mux->audio_ts_cap * 2 : (128 * 1024);
                while (new_cap < need_bytes) new_cap *= 2;
                uint8_t *nb = (uint8_t *)realloc(mux->audio_ts_buf, new_cap);
                if (!nb) return 0;
                mux->audio_ts_buf = nb;
                mux->audio_ts_cap = new_cap;
            }
            size_t out_pkts = 0;
            for (size_t i = 0; i < total_ts; i++) {
                const uint8_t *p = a_data + i * 188;
                if (p[0] != 0x47) continue;
                uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
                if (pid != src_aud_pid) continue;
                uint8_t *dst = mux->audio_ts_buf + out_pkts * 188;
                memcpy(dst, p, 188);
                dst[1] = (uint8_t)((dst[1] & 0xE0) | ((mux->audio_pid >> 8) & 0x1F));
                dst[2] = (uint8_t)(mux->audio_pid & 0xFF);
                if (dst[3] & 0x10) {
                    dst[3] = (uint8_t)((dst[3] & 0xF0) | (mux->audio_cc & 0x0F));
                    mux->audio_cc = (uint8_t)((mux->audio_cc + 1) & 0x0F);
                }
                out_pkts++;
            }
            if (out_pkts > 0) return out_pkts;
        }
    }

    size_t off = 0;
    uint64_t id3_pts = 0;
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
                id3_pts = v & 0x1FFFFFFFFULL;
                got_id3_pts = 1;
                break;
            }
        }
        off = id3_end;
    }

    uint64_t base_pts = 0;
    if (!mux->has_pts_init) {
        /* Segmento inicial: calcular un unico offset constante de epoch si la pista doblada
         * arranca en un epoch distinto al video (>1s), sin saltar PTS en segmentos posteriores. */
        if (got_id3_pts) {
            base_pts = id3_pts;
            if (has_v_pts) {
                int64_t epoch_diff = (int64_t)(((first_v_pts - id3_pts) & 0x1FFFFFFFFULL) << 31) >> 31;
                if (epoch_diff > 90000LL || epoch_diff < -90000LL) {
                    mux->audio_pts_offset = epoch_diff;
                    base_pts = first_v_pts;
                } else {
                    mux->audio_pts_offset = 0;
                }
            }
        } else if (has_v_pts) {
            base_pts = first_v_pts;
            mux->audio_pts_offset = 0;
        }
    } else {
        /* Segmentos 1..N: mantener reloj de audio 100% continuo por muestras (sin underrun ni saltos) */
        base_pts = mux->next_audio_pts;
        if (got_id3_pts) {
            uint64_t adj_id3 = (uint64_t)((int64_t)id3_pts + mux->audio_pts_offset) & 0x1FFFFFFFFULL;
            int64_t drift = (int64_t)(((adj_id3 - base_pts) & 0x1FFFFFFFFULL) << 31) >> 31;
            if (drift > 2LL * 90000LL || drift < -2LL * 90000LL) {
                base_pts = adj_id3;
            }
        }
    }

    size_t audio_pkts = 0;
    uint64_t frame_idx = 0;
    uint32_t sample_rate = 44100;

    while (off + 7 <= a_len) {
        size_t first_flen = 0;
        uint8_t first_sr_idx = 0;
        if (!is_valid_adts_header_at(a_data, a_len, off, &first_flen, &first_sr_idx)) {
            off++;
            continue;
        }

        size_t group_start = off;
        sample_rate = sr_table[first_sr_idx];
        uint64_t group_pts = base_pts + (frame_idx * 1024ULL * 90000ULL) / sample_rate;
        int group_frames = 0;

        /* Agrupar hasta 4 frames ADTS (~85-93 ms) en un solo paquete PES */
        while (group_frames < 4 && off + 7 <= a_len) {
            size_t flen = 0;
            uint8_t sr_idx = 0;
            if (!is_valid_adts_header_at(a_data, a_len, off, &flen, &sr_idx)) break;
            sample_rate = sr_table[sr_idx];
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

    if (audio_pkts > 0) {
        mux->next_audio_pts = (base_pts + (frame_idx * 1024ULL * 90000ULL) / sample_rate) & 0x1FFFFFFFFULL;
        mux->has_pts_init = 1;
    }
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

static size_t mux_write_interleaved_segment_ex(SimpleTsMuxer *mux,
                                               HttpStreamWriteFn write_fn, void *write_userp,
                                               uint8_t *v_data, size_t v_len,
                                               const uint8_t *a_data, size_t a_len,
                                               int is_live)
{
    if (!mux || !write_fn || !v_data || v_len < 188) return 0;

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

    /* Extraer el primer PTS real del segmento de video para sincronizar el audio al mismo epoch */
    uint64_t first_v_pts = 0;
    int has_first_v_pts = 0;
    for (size_t i = 0; i < total_v_pkts; i++) {
        const uint8_t *p = v_data + v_start + i * 188;
        if (p[0] != 0x47) continue;
        uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
        if (pid == mux->video_pid && ts_pkt_extract_pts(p, &first_v_pts)) {
            has_first_v_pts = 1;
            break;
        }
    }

    /* Convertir segmento ADTS/TS AAC a paquetes TS sincronizados */
    size_t a_pkts = (a_data && a_len > 0)
        ? mux_adts_segment_to_ts_pkts(mux, a_data, a_len, has_first_v_pts, first_v_pts)
        : 0;
    if (a_pkts > 0) {
        mux->has_audio_stream = 1;
    }

    /* Ensamblar todo el segmento en un unico buffer en RAM */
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

    /* Emitir PAT + PMT: solo declarar stream AAC (0x0F) si realmente existen paquetes de audio validos,
     * evitando que ffmpeg/libmpv quede bloqueado esperando parametros de un stream de 0 canales. */
    ts_build_pat_packet(dst + out_off, &mux->pat_cc);
    out_off += 188;
    ts_build_pmt_packet(dst + out_off, mux->video_pid, mux->audio_pid, mux->has_audio_stream, &mux->pmt_cc);
    out_off += 188;

    /*
     * Intercalar video y audio por timestamp PTS (en fronteras de cuadro PUSI=1),
     * garantizando ademas que el primer PES de audio aparezca dentro de los primeros ~16 KB
     * para que libavformat/mpegts detecte ambos streams de inmediato dentro de probesize.
     */
    size_t ai = 0;
    size_t video_pkts_emitted = 0;
    int seen_first_video_frame = 0;
    for (size_t i = 0; i < total_v_pkts; i++) {
        uint8_t *p = v_data + v_start + i * 188;
        if (p[0] != 0x47) continue;
        uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
        if (pid != mux->video_pid) continue;

        /* Si el primer IDR supera 64 paquetes TS (~12 KB), inyectar el primer PES de audio en su propio PID */
        if (ai == 0 && a_pkts > 0 && video_pkts_emitted == 64) {
            memcpy(dst + out_off, mux->audio_ts_buf, 188);
            out_off += 188;
            ai = 1;
            while (ai < a_pkts && (mux->audio_ts_buf[ai * 188 + 1] & 0x40) == 0) {
                memcpy(dst + out_off, mux->audio_ts_buf + ai * 188, 188);
                out_off += 188;
                ai++;
            }
        }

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

        /* Mantener continuity_counter continuo a traves de todos los segmentos
         * (ISO/IEC 13818-1 2.4.3.3: paquetes solo-adaptation con PCR repiten el CC previo) */
        if (p[3] & 0x10) {
            p[3] = (uint8_t)((p[3] & 0xF0) | (mux->video_cc & 0x0F));
            mux->video_cc = (uint8_t)((mux->video_cc + 1) & 0x0F);
        } else {
            uint8_t prev_cc = (uint8_t)((mux->video_cc + 15) & 0x0F);
            p[3] = (uint8_t)((p[3] & 0xF0) | prev_cc);
        }
        memcpy(dst + out_off, p, 188);
        out_off += 188;
        video_pkts_emitted++;
    }

    while (ai < a_pkts) {
        memcpy(dst + out_off, mux->audio_ts_buf + ai * 188, 188);
        out_off += 188;
        ai++;
    }

    if (out_off == 0) return 0;

    return write_fn(write_userp, dst, out_off, is_live);
}

static size_t mux_write_interleaved_segment(SimpleTsMuxer *mux,
                                            HttpStreamWriteFn write_fn, void *write_userp,
                                            uint8_t *v_data, size_t v_len,
                                            const uint8_t *a_data, size_t a_len,
                                            int is_live)
{
    return mux_write_interleaved_segment_ex(mux, write_fn, write_userp,
                                            v_data, v_len, a_data, a_len, is_live);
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

static int is_incompatible_hls_fmp4_or_webm(const char *group_id, const char *uri)
{
    if (group_id && group_id[0]) {
        if (strncmp(group_id, "139", 3) == 0 ||
            strncmp(group_id, "140", 3) == 0 ||
            strncmp(group_id, "249", 3) == 0 ||
            strncmp(group_id, "250", 3) == 0 ||
            strncmp(group_id, "251", 3) == 0) {
            return 1;
        }
    }
    if (uri && uri[0]) {
        if (strstr(uri, "/itag/133/") != NULL ||
            strstr(uri, "/itag/134/") != NULL ||
            strstr(uri, "/itag/135/") != NULL ||
            strstr(uri, "/itag/136/") != NULL ||
            strstr(uri, "/itag/137/") != NULL ||
            strstr(uri, "/itag/139/") != NULL ||
            strstr(uri, "/itag/140/") != NULL ||
            strstr(uri, "/itag/160/") != NULL ||
            strstr(uri, "/itag/249/") != NULL ||
            strstr(uri, "/itag/250/") != NULL ||
            strstr(uri, "/itag/251/") != NULL ||
            strstr(uri, "/itag/298/") != NULL ||
            strstr(uri, "/itag/299/") != NULL ||
            strstr(uri, "mime/video%2Fmp4") != NULL ||
            strstr(uri, "mime/audio%2Fmp4") != NULL ||
            strstr(uri, "mime/audio%2Fwebm") != NULL ||
            strstr(uri, "mime=video%2Fmp4") != NULL ||
            strstr(uri, "mime=audio%2Fmp4") != NULL ||
            strstr(uri, "mime=audio%2Fwebm") != NULL) {
            return 1;
        }
    }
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
                    /* Descartar variantes fMP4/WebM (AUDIO="140"/"251", etc.): nuestro muxer requiere MPEG-TS/ADTS */
                    if (is_incompatible_hls_fmp4_or_webm(cur_group, NULL)) {
                        pending_type = 0;
                    } else {
                        pending_type = is_bad ? 0 : 2;
                        cur_score = score;
                    }
                } else {
                    pending_type = is_bad ? 0 : 1;
                    cur_score = score;
                }
            } else if (p[0] != '#' && pending_type != 0) {
                if ((strncmp(p, "https://", 8) == 0 || strncmp(p, "http://", 7) == 0) && len < 2048) {
                    char cand_url[2048];
                    memcpy(cand_url, p, len);
                    cand_url[len] = '\0';
                    if (!is_incompatible_hls_fmp4_or_webm(cur_group, cand_url)) {
                        if (pending_type == 1 && cur_score > best_mux_score) {
                            strcpy(best_mux_url, cand_url);
                            best_mux_score = cur_score;
                            best_mux_w = cur_w;
                            best_mux_h = cur_h;
                            best_mux_fps = cur_fps;
                        } else if (pending_type == 2 && cur_score > best_dual_score) {
                            strcpy(best_dual_url, cand_url);
                            snprintf(best_audio_group, sizeof(best_audio_group), "%s", cur_group);
                            best_dual_score = cur_score;
                            best_dual_w = cur_w;
                            best_dual_h = cur_h;
                            best_dual_fps = cur_fps;
                        }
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
                            extract_attr_quoted(mline, "URI=\"", auri, sizeof(auri)) == 0 &&
                            !is_incompatible_hls_fmp4_or_webm(gid, auri)) {
                            extract_attr_quoted(mline, "NAME=\"", aname, sizeof(aname));
                            extract_attr_quoted(mline, "LANGUAGE=\"", alang, sizeof(alang));

                            int group_rank = 0;
                            if (best_audio_group[0] != '\0' && strcmp(gid, best_audio_group) == 0) {
                                group_rank = 2;
                            } else if (strncmp(gid, "234", 3) == 0 || strncmp(gid, "233", 3) == 0) {
                                group_rank = 1;
                            }
                            if (group_rank == 0 && best_audio_group[0] != '\0') {
                                /* Ignorar grupos de audio ajenos al contenedor MPEG-TS seleccionado */
                                free(mline);
                                if (!eol) break;
                                p = eol + 1;
                                continue;
                            }

                            int is_def = (strstr(mline, "DEFAULT=YES") != NULL) ? 1 : 0;
                            int is_orig = http_strcasestr_has(mline, "original") ? 1 : 0;
                            int is_auto_dub = http_strcasestr_has(mline, "dubbed-auto") ? 1 : 0;
                            int is_dubbed = (!is_orig && http_strcasestr_has(mline, "dubbed")) ? 1 : 0;

                            int ascore = group_rank * 5000;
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

#define LIVE_TAIL_WINDOW_MAX 24

typedef struct {
    long long base_seq;
    int count;
    int ring_start;
    int target_dur;
    int total_dvr_segs;
    char urls[LIVE_TAIL_WINDOW_MAX][2048];
} LiveSegWindow;

static void parse_m3u8_live_window(const char *playlist, long long dropped_segs, LiveSegWindow *win)
{
    if (!win) return;
    win->base_seq = dropped_segs;
    win->count = 0;
    win->ring_start = 0;
    win->target_dur = 5;
    win->total_dvr_segs = (dropped_segs > 0 && dropped_segs < 1000000LL) ? (int)dropped_segs : 0;
    if (!playlist) return;

    long long first_seq = dropped_segs;
    const char *ms = strstr(playlist, "#EXT-X-MEDIA-SEQUENCE:");
    if (ms) {
        first_seq = strtoll(ms + 22, NULL, 10) + dropped_segs;
    }
    const char *td = strstr(playlist, "#EXT-X-TARGETDURATION:");
    if (td) {
        int val = (int)strtol(td + 22, NULL, 10);
        if (val >= 1 && val <= 30) win->target_dur = val;
    }

    int total_urls = 0;
    const char *p = playlist;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;

        if (len > 8 && len < 2048 && p[0] != '#' &&
            (strncmp(p, "https://", 8) == 0 || strncmp(p, "http://", 7) == 0)) {
            int slot = total_urls % LIVE_TAIL_WINDOW_MAX;
            memcpy(win->urls[slot], p, len);
            win->urls[slot][len] = '\0';
            total_urls++;
        }
        if (!eol) break;
        p = eol + 1;
    }

    win->total_dvr_segs += total_urls;
    if (total_urls <= LIVE_TAIL_WINDOW_MAX) {
        win->base_seq = first_seq;
        win->count = total_urls;
        win->ring_start = 0;
    } else {
        win->base_seq = first_seq + (long long)(total_urls - LIVE_TAIL_WINDOW_MAX);
        win->count = LIVE_TAIL_WINDOW_MAX;
        win->ring_start = total_urls % LIVE_TAIL_WINDOW_MAX;
    }
}

static const char *live_window_get_url(const LiveSegWindow *win, long long seq)
{
    if (!win || win->count <= 0) return NULL;
    long long rel = seq - win->base_seq;
    if (rel < 0 || rel >= (long long)win->count) return NULL;
    int slot = (win->ring_start + (int)rel) % LIVE_TAIL_WINDOW_MAX;
    return win->urls[slot];
}

typedef struct {
    SceUID thread_id;
    SceUID req_sema;
    SceUID done_sema;
    volatile int quit;
    const char *url;
    const char *ua;
    long timeout_sec;
    int is_m3u8;
    CurlDynBufCtx buf;
    CurlM3u8BufCtx pl_buf;
    int result;
} HlsAudWorker;

static int hls_aud_worker_fn(SceSize args, void *argp)
{
    (void)args;
    HlsAudWorker *w = *(HlsAudWorker **)argp;
    int cdn_slot = -1;
    CURL *acurl = curl_pool_acquire(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, &cdn_slot);
    /* Si este worker se uso para segmentos y tambien refresca .m3u8, separar el handle de
     * manifest.googlevideo.com del handle de segmentos rr*.googlevideo.com. */
    int pl_cdn_slot = -1;
    CURL *pl_curl = NULL;
    int used_for_seg = 0;

    while (1) {
        if (sceKernelWaitSema(w->req_sema, 1, NULL) < 0) break;
        if (w->quit) break;
        if (acurl && w->url && w->url[0]) {
            if (w->is_m3u8) {
                if (used_for_seg && !pl_curl) {
                    pl_curl = curl_pool_acquire(s_cdn_curl_pool, CURL_CDN_POOL_SIZE,
                                                s_cdn_pool_mtx, &pl_cdn_slot);
                }
                CURL *use_pl = pl_curl ? pl_curl : acurl;
                w->result = curl_fetch_m3u8_reuse(use_pl, w->url, w->ua, &w->pl_buf,
                                                  w->timeout_sec, NULL, NULL);
            } else {
                used_for_seg = 1;
                w->result = curl_fetch_dyn_reuse(acurl, w->url, w->ua, &w->buf, w->timeout_sec);
            }
        } else {
            w->result = -1;
        }
        sceKernelSignalSema(w->done_sema, 1);
    }

    if (pl_curl) {
        curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, pl_curl, pl_cdn_slot);
    }
    if (acurl) {
        curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, acurl, cdn_slot);
    }
    return 0;
}

static int hls_aud_worker_start(HlsAudWorker *w, const char *ua, volatile int *stop_flag)
{
    memset(w, 0, sizeof(*w));
    w->thread_id = -1;
    w->req_sema = -1;
    w->done_sema = -1;
    w->ua = ua;
    w->buf.max_cap = 4 * 1024 * 1024;
    w->buf.stop_flag = stop_flag;
    w->pl_buf.max_cap = 16 * 1024 * 1024;
    w->pl_buf.stop_flag = stop_flag;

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

static void hls_aud_worker_submit_ex(HlsAudWorker *w, const char *url, long timeout_sec, int is_m3u8)
{
    w->url = url;
    w->timeout_sec = timeout_sec;
    w->is_m3u8 = is_m3u8;
    w->result = -1;
    sceKernelSignalSema(w->req_sema, 1);
}

static void hls_aud_worker_submit(HlsAudWorker *w, const char *url, long timeout_sec)
{
    hls_aud_worker_submit_ex(w, url, timeout_sec, 0);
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
    free(w->pl_buf.buf);
    w->pl_buf.buf = NULL;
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
    int cdn_slot = -1;
    CURL *vcurl = curl_pool_acquire(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, &cdn_slot);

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
            SceUInt timeout = 25 * 1000;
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
                hls_sleep_interruptible(250, pool->stop_flag);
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

    if (vcurl) {
        curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, vcurl, cdn_slot);
    }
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
        /* Fijar workers de descarga al Nucleo 2 con prioridad 172 (debajo de ao_vita de libmpv para evitar underruns) */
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

/* ============================================================================
 * Pipeline asincrono continuo para Directos HLS en vivo (720p 60fps / DVR):
 * - 1 hilo poller de playlists .m3u8 en segundo plano (cadencia adaptativa ~2.4s,
 *   sin detener jamas la descarga de segmentos mientras refresca DVR de 3600+ segs).
 * - 3 workers paralelos de segmentos de video + 1 worker continuo de audio con
 *   hasta 4 conexiones TLS Keep-Alive por handle (absorbe 302 y multi-edge rr*).
 * - Hilo principal dedicado exclusivamente a muxear en orden hacia el Ring RAM 24MB.
 * ============================================================================ */
#define LIVE_VID_WORKERS   3
#define LIVE_URL_QUEUE_CAP 32
#define LIVE_DATA_SLOTS    8

typedef struct {
    long long seq;
    char v_url[2048];
    char a_url[2048];
} LiveUrlEntry;

typedef struct {
    int v_q_idx;
    int a_q_idx;
    volatile int v_state; /* 0=LIBRE, 1=DESCARGANDO, 2=LISTO, 3=ERROR */
    volatile int a_state; /* 0=LIBRE, 1=DESCARGANDO, 2=LISTO, 3=ERROR */
    int vlen;
    int alen;
    CurlDynBufCtx v_buf;
    CurlDynBufCtx a_buf;
} LiveDataSlot;

typedef struct {
    SceUID mutex;
    SceUID vid_sema;
    SceUID aud_sema;
    SceUID mux_sema;
    SceUID pl_sema;
    SceUID vid_threads[LIVE_VID_WORKERS];
    int vid_worker_count;
    SceUID aud_thread;
    SceUID pl_thread;

    volatile int quit;
    volatile int pl_finished;
    volatile int pl_waiting_space;
    volatile int *stop_flag;

    const char *ua;
    const char *vid_pl_url;
    const char *aud_pl_url;
    int has_dual_audio;
    CURL *v_pl_curl;
    HlsAudWorker *aud_pl_w;
    CurlM3u8BufCtx *v_pl_buf;
    CurlM3u8BufCtx fallback_a_pl_buf;

    int target_dur;
    int init_back;
    int init_queued;
    long long last_queued_seq;
    int produce_idx;
    int next_vid_idx;
    int next_aud_idx;
    int consume_idx;

    LiveSegWindow v_win;
    LiveSegWindow a_win;
    LiveUrlEntry uqueue[LIVE_URL_QUEUE_CAP];
    LiveDataSlot dslots[LIVE_DATA_SLOTS];
} LiveMuxPipeline;

static void live_pipe_wait_ms(LiveMuxPipeline *pipe, int total_ms)
{
    if (!pipe || total_ms <= 0) return;
    SceUInt64 start_us = sceKernelGetProcessTimeWide();
    SceUInt64 target_us = (SceUInt64)total_ms * 1000ULL;
    while (!pipe->quit && (!pipe->stop_flag || !(*(pipe->stop_flag)))) {
        SceUInt64 elapsed_us = sceKernelGetProcessTimeWide() - start_us;
        if (elapsed_us >= target_us) break;
        SceUInt64 rem_us = target_us - elapsed_us;
        SceUInt slice_us = (rem_us > 100000ULL) ? 100000U : (SceUInt)rem_us;
        if (pipe->pl_sema >= 0) {
            if (sceKernelWaitSema(pipe->pl_sema, 1, &slice_us) >= 0) {
                break;
            }
        } else {
            sceKernelDelayThread(slice_us);
        }
    }
}

static int live_pipeline_enqueue_locked(LiveMuxPipeline *pipe)
{
    if (!pipe || pipe->v_win.count <= 0) return 0;

    long long v_end = pipe->v_win.base_seq + (long long)pipe->v_win.count - 1;
    int has_a = (pipe->has_dual_audio && pipe->a_win.count > 0);
    long long a_end = has_a ? (pipe->a_win.base_seq + (long long)pipe->a_win.count - 1) : v_end;
    long long seq_diff = (v_end >= a_end) ? (v_end - a_end) : (a_end - v_end);
    int same_epoch = (!has_a || seq_diff <= (long long)LIVE_TAIL_WINDOW_MAX);
    long long live_end = (has_a && same_epoch && a_end < v_end) ? a_end : v_end;

    if (pipe->last_queued_seq < 0) {
        pipe->last_queued_seq = live_end - (long long)pipe->init_back;
        if (pipe->last_queued_seq < pipe->v_win.base_seq - 1) {
            pipe->last_queued_seq = pipe->v_win.base_seq - 1;
        }
    } else if (pipe->last_queued_seq < pipe->v_win.base_seq - 1) {
        int catchup = s_high_bitrate_stream ? 6 : 5;
        if (catchup > pipe->v_win.count) catchup = pipe->v_win.count;
        pipe->last_queued_seq = live_end - (long long)catchup;
        if (pipe->last_queued_seq < pipe->v_win.base_seq - 1) {
            pipe->last_queued_seq = pipe->v_win.base_seq - 1;
        }
    }

    int added = 0;
    for (long long seq = pipe->last_queued_seq + 1; seq <= live_end; seq++) {
        if ((pipe->produce_idx - pipe->consume_idx) >= (LIVE_URL_QUEUE_CAP - 1)) {
            break;
        }
        const char *v_url = live_window_get_url(&pipe->v_win, seq);
        if (!v_url) continue;

        const char *a_url = NULL;
        if (has_a) {
            long long a_seq = same_epoch ? seq : (a_end - (v_end - seq));
            a_url = live_window_get_url(&pipe->a_win, a_seq);
        }

        LiveUrlEntry *ue = &pipe->uqueue[pipe->produce_idx % LIVE_URL_QUEUE_CAP];
        ue->seq = seq;
        snprintf(ue->v_url, sizeof(ue->v_url), "%s", v_url);
        if (a_url) {
            snprintf(ue->a_url, sizeof(ue->a_url), "%s", a_url);
        } else {
            ue->a_url[0] = '\0';
        }
        pipe->produce_idx++;
        pipe->last_queued_seq = seq;
        added++;
    }
    return added;
}

static int live_vid_worker_fn(SceSize args, void *argp)
{
    (void)args;
    LiveMuxPipeline *pipe = *(LiveMuxPipeline **)argp;
    int cdn_slot = -1;
    CURL *vcurl = curl_pool_acquire(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, &cdn_slot);

    while (!pipe->quit && (!pipe->stop_flag || !(*(pipe->stop_flag)))) {
        int my_idx = -1;
        int slot_i = -1;
        long long my_seq = -1;
        const char *my_url = NULL;
        int done_all = 0;

        sceKernelLockMutex(pipe->mutex, 1, NULL);
        if (!pipe->quit && (!pipe->stop_flag || !(*(pipe->stop_flag)))) {
            if (pipe->next_vid_idx < pipe->produce_idx &&
                (pipe->next_vid_idx - pipe->consume_idx) < LIVE_DATA_SLOTS) {
                int cand = pipe->next_vid_idx;
                int si = cand % LIVE_DATA_SLOTS;
                if (pipe->dslots[si].v_state == 0) {
                    pipe->next_vid_idx++;
                    pipe->dslots[si].v_q_idx = cand;
                    pipe->dslots[si].v_state = 1;
                    pipe->dslots[si].vlen = 0;
                    my_idx = cand;
                    slot_i = si;
                    my_seq = pipe->uqueue[cand % LIVE_URL_QUEUE_CAP].seq;
                    my_url = pipe->uqueue[cand % LIVE_URL_QUEUE_CAP].v_url;
                }
            }
        }
        done_all = (pipe->pl_finished && pipe->next_vid_idx >= pipe->produce_idx);
        if (my_idx < 0 && !done_all && pipe->vid_sema >= 0) {
            while (sceKernelPollSema(pipe->vid_sema, 1) >= 0) {}
        }
        sceKernelUnlockMutex(pipe->mutex, 1);

        if (my_idx < 0) {
            if (done_all || pipe->quit || (pipe->stop_flag && *(pipe->stop_flag))) {
                break;
            }
            SceUInt wait_us = 30 * 1000;
            sceKernelWaitSema(pipe->vid_sema, 1, &wait_us);
            continue;
        }

        int vlen = -1;
        int last_cerr = 0;
        long last_http = 0;
        if (vcurl && my_url && my_url[0]) {
            vlen = curl_fetch_dyn_reuse_ex(vcurl, my_url, pipe->ua,
                                           &pipe->dslots[slot_i].v_buf, 12L, 0, 0,
                                           &last_cerr, &last_http);
            for (int retry = 0; retry < 2 && vlen <= 0 && !pipe->quit &&
                 (!pipe->stop_flag || !(*(pipe->stop_flag))); retry++) {
                hls_sleep_interruptible(150, pipe->stop_flag);
                if (pipe->quit || (pipe->stop_flag && *(pipe->stop_flag))) break;
                vlen = curl_fetch_dyn_reuse_ex(vcurl, my_url, pipe->ua,
                                               &pipe->dslots[slot_i].v_buf, 12L, 1, 0,
                                               &last_cerr, &last_http);
            }
            if (vlen <= 0 && !pipe->quit && (!pipe->stop_flag || !(*(pipe->stop_flag)))) {
                vt_log(VT_LOG_WARN, "[HTTP-HLS] Fallo seg live video seq=%lld (curl=%d http=%ld)",
                       my_seq, last_cerr, last_http);
            }
        }

        sceKernelLockMutex(pipe->mutex, 1, NULL);
        pipe->dslots[slot_i].vlen = vlen;
        pipe->dslots[slot_i].v_state = (vlen > 0) ? 2 : 3;
        sceKernelUnlockMutex(pipe->mutex, 1);
        sceKernelSignalSema(pipe->mux_sema, 1);
    }

    if (vcurl) {
        curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, vcurl, cdn_slot);
    }
    return 0;
}

static int live_aud_worker_fn(SceSize args, void *argp)
{
    (void)args;
    LiveMuxPipeline *pipe = *(LiveMuxPipeline **)argp;
    int cdn_slot = -1;
    CURL *acurl = curl_pool_acquire(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, &cdn_slot);

    while (!pipe->quit && (!pipe->stop_flag || !(*(pipe->stop_flag)))) {
        int my_idx = -1;
        int slot_i = -1;
        const char *my_url = NULL;
        int done_all = 0;

        sceKernelLockMutex(pipe->mutex, 1, NULL);
        if (!pipe->quit && (!pipe->stop_flag || !(*(pipe->stop_flag)))) {
            if (pipe->next_aud_idx < pipe->produce_idx &&
                (pipe->next_aud_idx - pipe->consume_idx) < LIVE_DATA_SLOTS) {
                int cand = pipe->next_aud_idx;
                int si = cand % LIVE_DATA_SLOTS;
                if (pipe->dslots[si].a_state == 0) {
                    pipe->next_aud_idx++;
                    pipe->dslots[si].a_q_idx = cand;
                    pipe->dslots[si].a_state = 1;
                    pipe->dslots[si].alen = 0;
                    my_idx = cand;
                    slot_i = si;
                    my_url = pipe->uqueue[cand % LIVE_URL_QUEUE_CAP].a_url;
                }
            }
        }
        done_all = (pipe->pl_finished && pipe->next_aud_idx >= pipe->produce_idx);
        if (my_idx < 0 && !done_all && pipe->aud_sema >= 0) {
            while (sceKernelPollSema(pipe->aud_sema, 1) >= 0) {}
        }
        sceKernelUnlockMutex(pipe->mutex, 1);

        if (my_idx < 0) {
            if (done_all || pipe->quit || (pipe->stop_flag && *(pipe->stop_flag))) {
                break;
            }
            SceUInt wait_us = 30 * 1000;
            sceKernelWaitSema(pipe->aud_sema, 1, &wait_us);
            continue;
        }

        int alen = 0;
        int has_url = (my_url && my_url[0] != '\0');
        if (has_url && acurl) {
            alen = curl_fetch_dyn_reuse_ex(acurl, my_url, pipe->ua,
                                           &pipe->dslots[slot_i].a_buf, 10L, 0, 0,
                                           NULL, NULL);
            for (int retry = 0; retry < 2 && alen <= 0 && !pipe->quit &&
                 (!pipe->stop_flag || !(*(pipe->stop_flag))); retry++) {
                hls_sleep_interruptible(120, pipe->stop_flag);
                if (pipe->quit || (pipe->stop_flag && *(pipe->stop_flag))) break;
                alen = curl_fetch_dyn_reuse_ex(acurl, my_url, pipe->ua,
                                               &pipe->dslots[slot_i].a_buf, 10L, 1, 0,
                                               NULL, NULL);
            }
        }

        sceKernelLockMutex(pipe->mutex, 1, NULL);
        pipe->dslots[slot_i].alen = alen;
        pipe->dslots[slot_i].a_state = (!has_url || alen > 0) ? 2 : 3;
        sceKernelUnlockMutex(pipe->mutex, 1);
        sceKernelSignalSema(pipe->mux_sema, 1);
    }

    if (acurl) {
        curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, acurl, cdn_slot);
    }
    return 0;
}

static int live_pl_poller_fn(SceSize args, void *argp)
{
    (void)args;
    LiveMuxPipeline *pipe = *(LiveMuxPipeline **)argp;
    int consecutive_err = 0;

    /* Dejar el 100% del ancho de banda Wi-Fi libre durante los primeros ~1.8s
     * para que los 3 workers de video carguen el buffer inicial en <1s. */
    int init_delay_ms = (pipe->init_queued <= 3)
        ? 500
        : ((pipe->target_dur <= 1) ? 1800 : 2200);
    live_pipe_wait_ms(pipe, init_delay_ms);

    while (!pipe->quit && (!pipe->stop_flag || !(*(pipe->stop_flag)))) {
        int wait_space = 0;
        sceKernelLockMutex(pipe->mutex, 1, NULL);
        if ((pipe->produce_idx - pipe->consume_idx) >= (LIVE_URL_QUEUE_CAP - 4)) {
            pipe->pl_waiting_space = 1;
            wait_space = 1;
            if (pipe->pl_sema >= 0) {
                while (sceKernelPollSema(pipe->pl_sema, 1) >= 0) {}
            }
        }
        sceKernelUnlockMutex(pipe->mutex, 1);

        if (wait_space) {
            live_pipe_wait_ms(pipe, 250);
            continue;
        }

        SceUInt64 poll_t0 = sceKernelGetProcessTimeWide();
        int aud_submitted = 0;
        if (pipe->has_dual_audio && pipe->aud_pl_w && pipe->aud_pl_url) {
            hls_aud_worker_submit_ex(pipe->aud_pl_w, pipe->aud_pl_url, 12L, 1);
            aud_submitted = 1;
        }

        int vpl_ok = (curl_fetch_m3u8_reuse(pipe->v_pl_curl, pipe->vid_pl_url, pipe->ua,
                                            pipe->v_pl_buf, 12L, NULL, NULL) > 0);
        int apl_ok = 0;
        const CurlM3u8BufCtx *use_a_buf = NULL;
        if (aud_submitted) {
            apl_ok = (hls_aud_worker_wait(pipe->aud_pl_w) > 0);
            if (apl_ok) use_a_buf = &pipe->aud_pl_w->pl_buf;
        } else if (vpl_ok && pipe->has_dual_audio && pipe->aud_pl_url &&
                   (!pipe->quit && (!pipe->stop_flag || !(*(pipe->stop_flag))))) {
            apl_ok = (curl_fetch_m3u8_reuse(pipe->v_pl_curl, pipe->aud_pl_url, pipe->ua,
                                            &pipe->fallback_a_pl_buf, 12L, NULL, NULL) > 0);
            if (apl_ok) use_a_buf = &pipe->fallback_a_pl_buf;
        }

        if (pipe->quit || (pipe->stop_flag && *(pipe->stop_flag))) break;

        if (!vpl_ok) {
            consecutive_err++;
            if (consecutive_err >= 5) {
                vt_log(VT_LOG_WARN, "[HTTP-HLS] Error persistente al refrescar playlist live (%d)",
                       consecutive_err);
                break;
            }
            live_pipe_wait_ms(pipe, 550);
            continue;
        }
        consecutive_err = 0;

        int is_endlist = (strstr((const char *)pipe->v_pl_buf->buf, "#EXT-X-ENDLIST") != NULL);
        parse_m3u8_live_window((const char *)pipe->v_pl_buf->buf,
                               pipe->v_pl_buf->dropped_segs, &pipe->v_win);
        if (pipe->has_dual_audio && apl_ok && use_a_buf && use_a_buf->buf) {
            parse_m3u8_live_window((const char *)use_a_buf->buf,
                                   use_a_buf->dropped_segs, &pipe->a_win);
        }

        sceKernelLockMutex(pipe->mutex, 1, NULL);
        if (pipe->v_win.target_dur >= 1) {
            pipe->target_dur = pipe->v_win.target_dur;
        }
        int added = live_pipeline_enqueue_locked(pipe);
        int queued_ahead = pipe->produce_idx - pipe->consume_idx;
        if (is_endlist) {
            pipe->pl_finished = 1;
        }
        sceKernelUnlockMutex(pipe->mutex, 1);

        if (added > 0) {
            sceKernelSignalSema(pipe->vid_sema, LIVE_VID_WORKERS);
            if (pipe->has_dual_audio && pipe->aud_sema >= 0) {
                sceKernelSignalSema(pipe->aud_sema, 1);
            }
        }
        if (is_endlist) break;

        int elapsed_ms = (int)((sceKernelGetProcessTimeWide() - poll_t0) / 1000ULL);
        int td = (pipe->target_dur >= 1) ? pipe->target_dur : 1;
        int target_cycle_ms;
        if (td <= 1) {
            /* Refrescar cada ~2.4s (agrupando 2-3 segmentos nuevos por poll) reduce ~70% el trafico .m3u8 DVR */
            target_cycle_ms = (queued_ahead >= 4) ? 2400 : ((added == 0) ? 900 : 1650);
        } else if (td == 2) {
            target_cycle_ms = (queued_ahead >= 3) ? 2800 : ((added == 0) ? 1000 : 2000);
        } else {
            target_cycle_ms = (added == 0) ? 1200 : (td * 900);
        }
        int sleep_ms = target_cycle_ms - elapsed_ms;
        if (sleep_ms < 250) sleep_ms = 250;
        live_pipe_wait_ms(pipe, sleep_ms);
    }

    sceKernelLockMutex(pipe->mutex, 1, NULL);
    pipe->pl_finished = 1;
    sceKernelUnlockMutex(pipe->mutex, 1);
    if (pipe->vid_sema >= 0) sceKernelSignalSema(pipe->vid_sema, LIVE_VID_WORKERS);
    if (pipe->aud_sema >= 0) sceKernelSignalSema(pipe->aud_sema, 1);
    if (pipe->mux_sema >= 0) sceKernelSignalSema(pipe->mux_sema, 1);
    return 0;
}

static void live_mux_pipeline_destroy(LiveMuxPipeline *pipe)
{
    if (!pipe) return;
    pipe->quit = 1;
    if (pipe->pl_sema >= 0) sceKernelSignalSema(pipe->pl_sema, 1);
    if (pipe->vid_sema >= 0) sceKernelSignalSema(pipe->vid_sema, LIVE_VID_WORKERS);
    if (pipe->aud_sema >= 0) sceKernelSignalSema(pipe->aud_sema, 1);
    if (pipe->mux_sema >= 0) sceKernelSignalSema(pipe->mux_sema, 1);

    if (pipe->pl_thread >= 0) {
        sceKernelWaitThreadEnd(pipe->pl_thread, NULL, NULL);
        sceKernelDeleteThread(pipe->pl_thread);
        pipe->pl_thread = -1;
    }
    for (int i = 0; i < pipe->vid_worker_count; i++) {
        if (pipe->vid_threads[i] >= 0) {
            sceKernelWaitThreadEnd(pipe->vid_threads[i], NULL, NULL);
            sceKernelDeleteThread(pipe->vid_threads[i]);
            pipe->vid_threads[i] = -1;
        }
    }
    if (pipe->aud_thread >= 0) {
        sceKernelWaitThreadEnd(pipe->aud_thread, NULL, NULL);
        sceKernelDeleteThread(pipe->aud_thread);
        pipe->aud_thread = -1;
    }

    if (pipe->pl_sema >= 0) sceKernelDeleteSema(pipe->pl_sema);
    if (pipe->mux_sema >= 0) sceKernelDeleteSema(pipe->mux_sema);
    if (pipe->aud_sema >= 0) sceKernelDeleteSema(pipe->aud_sema);
    if (pipe->vid_sema >= 0) sceKernelDeleteSema(pipe->vid_sema);
    if (pipe->mutex >= 0) sceKernelDeleteMutex(pipe->mutex);

    free(pipe->fallback_a_pl_buf.buf);
    for (int s = 0; s < LIVE_DATA_SLOTS; s++) {
        free(pipe->dslots[s].v_buf.buf);
        free(pipe->dslots[s].a_buf.buf);
    }
    free(pipe);
}

static uint64_t http_download_live_pipeline(CURL *v_pl_curl, HlsAudWorker *aud_pl_w,
                                            SimpleTsMuxer *mux,
                                            HttpStreamWriteFn write_fn, void *write_userp,
                                            const char *ua,
                                            const char *vid_pl_url, const char *aud_pl_url,
                                            CurlM3u8BufCtx *v_pl_buf,
                                            const CurlM3u8BufCtx *init_a_pl_buf,
                                            volatile int *stop_flag,
                                            volatile unsigned int *bytes_downloaded)
{
    LiveMuxPipeline *pipe = (LiveMuxPipeline *)calloc(1, sizeof(LiveMuxPipeline));
    if (!pipe) return 0;

    pipe->mutex = -1;
    pipe->vid_sema = -1;
    pipe->aud_sema = -1;
    pipe->mux_sema = -1;
    pipe->pl_sema = -1;
    for (int i = 0; i < LIVE_VID_WORKERS; i++) pipe->vid_threads[i] = -1;
    pipe->aud_thread = -1;
    pipe->pl_thread = -1;

    pipe->ua = ua;
    pipe->vid_pl_url = vid_pl_url;
    pipe->aud_pl_url = aud_pl_url;
    pipe->has_dual_audio = (mux != NULL && aud_pl_url != NULL && aud_pl_url[0] != '\0') ? 1 : 0;
    pipe->v_pl_curl = v_pl_curl;
    pipe->aud_pl_w = aud_pl_w;
    pipe->v_pl_buf = v_pl_buf;
    pipe->stop_flag = stop_flag;
    pipe->last_queued_seq = -1;
    pipe->fallback_a_pl_buf.max_cap = 16 * 1024 * 1024;
    pipe->fallback_a_pl_buf.stop_flag = stop_flag;

    for (int s = 0; s < LIVE_DATA_SLOTS; s++) {
        pipe->dslots[s].v_q_idx = -1;
        pipe->dslots[s].a_q_idx = -1;
        pipe->dslots[s].v_buf.max_cap = 6 * 1024 * 1024;
        pipe->dslots[s].v_buf.stop_flag = stop_flag;
        pipe->dslots[s].a_buf.max_cap = 2 * 1024 * 1024;
        pipe->dslots[s].a_buf.stop_flag = stop_flag;
    }

    parse_m3u8_live_window((const char *)v_pl_buf->buf, v_pl_buf->dropped_segs, &pipe->v_win);
    if (pipe->has_dual_audio) {
        if (init_a_pl_buf && init_a_pl_buf->buf) {
            parse_m3u8_live_window((const char *)init_a_pl_buf->buf,
                                   init_a_pl_buf->dropped_segs, &pipe->a_win);
        } else if (curl_fetch_m3u8_reuse(v_pl_curl, aud_pl_url, ua,
                                         &pipe->fallback_a_pl_buf, 15L, NULL, NULL) > 0) {
            parse_m3u8_live_window((const char *)pipe->fallback_a_pl_buf.buf,
                                   pipe->fallback_a_pl_buf.dropped_segs, &pipe->a_win);
        }
    }

    int td = (pipe->v_win.target_dur >= 1) ? pipe->v_win.target_dur : 1;
    pipe->target_dur = td;
    int init_back = s_high_bitrate_stream
        ? ((td <= 1) ? 12 : ((td == 2) ? 7 : 5))
        : ((td <= 1) ? 10 : ((td == 2) ? 6 : ((td <= 3) ? 5 : 4)));
    if (init_back > pipe->v_win.count) init_back = pipe->v_win.count;
    if (init_back < 3 && pipe->v_win.count >= 3) init_back = 3;
    pipe->init_back = init_back;

    pipe->init_queued = live_pipeline_enqueue_locked(pipe);
    long long first_seq = (pipe->init_queued > 0) ? pipe->uqueue[0].seq : 0;

    pipe->mutex = sceKernelCreateMutex("LiveMuxMtx", 0, 0, NULL);
    pipe->vid_sema = sceKernelCreateSema("LiveVidSem", 0, LIVE_VID_WORKERS, 1024, NULL);
    pipe->aud_sema = sceKernelCreateSema("LiveAudSem", 0, 1, 1024, NULL);
    pipe->mux_sema = sceKernelCreateSema("LiveOutSem", 0, 0, 1024, NULL);
    pipe->pl_sema  = sceKernelCreateSema("LivePlSem",  0, 0, 64, NULL);
    if (pipe->mutex < 0 || pipe->vid_sema < 0 || pipe->aud_sema < 0 ||
        pipe->mux_sema < 0 || pipe->pl_sema < 0) {
        live_mux_pipeline_destroy(pipe);
        return 0;
    }

    LiveMuxPipeline *ptr = pipe;
    for (int i = 0; i < LIVE_VID_WORKERS; i++) {
        char tname[32];
        snprintf(tname, sizeof(tname), "VitaTubeLiveV%d", i);
        SceUID tid = sceKernelCreateThread(tname, live_vid_worker_fn,
                                           172, 128 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
        if (tid < 0) {
            tid = sceKernelCreateThread(tname, live_vid_worker_fn, 172, 128 * 1024, 0, 0, NULL);
        }
        if (tid < 0) break;
        if (sceKernelStartThread(tid, sizeof(ptr), &ptr) < 0) {
            sceKernelDeleteThread(tid);
            break;
        }
        pipe->vid_threads[pipe->vid_worker_count++] = tid;
    }

    if (pipe->has_dual_audio) {
        pipe->aud_thread = sceKernelCreateThread("VitaTubeLiveA0", live_aud_worker_fn,
                                                 172, 128 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
        if (pipe->aud_thread < 0) {
            pipe->aud_thread = sceKernelCreateThread("VitaTubeLiveA0", live_aud_worker_fn,
                                                     172, 128 * 1024, 0, 0, NULL);
        }
        if (pipe->aud_thread >= 0 &&
            sceKernelStartThread(pipe->aud_thread, sizeof(ptr), &ptr) < 0) {
            sceKernelDeleteThread(pipe->aud_thread);
            pipe->aud_thread = -1;
        }
    }

    pipe->pl_thread = sceKernelCreateThread("VitaTubeLivePl", live_pl_poller_fn,
                                            176, 128 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (pipe->pl_thread < 0) {
        pipe->pl_thread = sceKernelCreateThread("VitaTubeLivePl", live_pl_poller_fn,
                                                176, 128 * 1024, 0, 0, NULL);
    }
    if (pipe->pl_thread >= 0 &&
        sceKernelStartThread(pipe->pl_thread, sizeof(ptr), &ptr) < 0) {
        sceKernelDeleteThread(pipe->pl_thread);
        pipe->pl_thread = -1;
    }

    if (pipe->vid_worker_count == 0 || pipe->pl_thread < 0 ||
        (pipe->has_dual_audio && pipe->aud_thread < 0)) {
        live_mux_pipeline_destroy(pipe);
        return 0;
    }

    vt_log(VT_LOG_INFO,
           "[HTTP-HLS] Directo pipeline listo: colchon=%ds (seq=%lld..%lld, td=%ds, dvr=%d, vid_hilos=%d, aud_hilo=%d)",
           pipe->init_queued * td, first_seq, pipe->last_queued_seq, td,
           pipe->v_win.total_dvr_segs, pipe->vid_worker_count, pipe->has_dual_audio);

    SceUInt64 dl_start_us = sceKernelGetProcessTimeWide();
    uint64_t total_written = 0;
    int consecutive_seg_err = 0;

    while (!stop_flag || !(*stop_flag)) {
        int idx = pipe->consume_idx;
        int si = idx % LIVE_DATA_SLOTS;
        int v_state = 0;
        int a_state = 0;
        int vlen = 0;
        int alen = 0;
        int finished_stream = 0;

        while (!stop_flag || !(*stop_flag)) {
            sceKernelLockMutex(pipe->mutex, 1, NULL);
            int v_ready = (pipe->dslots[si].v_q_idx == idx && pipe->dslots[si].v_state >= 2);
            int a_ready = (!pipe->has_dual_audio ||
                           (pipe->dslots[si].a_q_idx == idx && pipe->dslots[si].a_state >= 2));
            if (v_ready && a_ready) {
                v_state = pipe->dslots[si].v_state;
                a_state = pipe->has_dual_audio ? pipe->dslots[si].a_state : 2;
                vlen = pipe->dslots[si].vlen;
                alen = pipe->dslots[si].alen;
                sceKernelUnlockMutex(pipe->mutex, 1);
                break;
            }
            if (pipe->pl_finished && idx >= pipe->produce_idx) {
                finished_stream = 1;
                sceKernelUnlockMutex(pipe->mutex, 1);
                break;
            }
            while (sceKernelPollSema(pipe->mux_sema, 1) >= 0) {}
            sceKernelUnlockMutex(pipe->mutex, 1);

            SceUInt wait_us = 25 * 1000;
            sceKernelWaitSema(pipe->mux_sema, 1, &wait_us);
        }

        if ((stop_flag && *stop_flag) || finished_stream) break;

        if (v_state == 2 && vlen > 0) {
            consecutive_seg_err = 0;
            size_t w = 0;
            if (mux) {
                const uint8_t *a_ptr = (pipe->has_dual_audio && a_state == 2 && alen > 0)
                    ? pipe->dslots[si].a_buf.buf : NULL;
                size_t a_sz = a_ptr ? (size_t)alen : 0;
                w = mux_write_interleaved_segment(mux, write_fn, write_userp,
                                                  pipe->dslots[si].v_buf.buf, (size_t)vlen,
                                                  a_ptr, a_sz, 1);
            } else {
                w = write_fn(write_userp, pipe->dslots[si].v_buf.buf, (size_t)vlen, 1);
            }
            if (w > 0) {
                total_written += (uint64_t)w;
                if (bytes_downloaded) {
                    *bytes_downloaded = (total_written > 0xFFFFFF00ULL)
                        ? 0xFFFFFF00U : (unsigned int)total_written;
                }
            }
            if (idx == 2 || (pipe->init_queued > 3 && idx == pipe->init_queued - 1)) {
                SceUInt64 elapsed_us = sceKernelGetProcessTimeWide() - dl_start_us;
                unsigned int kbps = (elapsed_us > 1000)
                    ? (unsigned int)((total_written * 1000ULL) / (elapsed_us / 1000ULL) / 1024ULL)
                    : 0;
                vt_log(VT_LOG_INFO, "[HTTP-HLS] Directo buffer: seg %d/%d | %u KB | vel=%u KB/s",
                       idx + 1, pipe->init_queued, (unsigned int)(total_written / 1024ULL), kbps);
            }
        } else {
            consecutive_seg_err++;
            vt_log(VT_LOG_WARN, "[HTTP-HLS] Saltando seg live fallido idx=%d (%d seguidos)",
                   idx, consecutive_seg_err);
        }

        int wake_pl = 0;
        sceKernelLockMutex(pipe->mutex, 1, NULL);
        pipe->dslots[si].v_state = 0;
        pipe->dslots[si].a_state = 0;
        pipe->dslots[si].v_q_idx = -1;
        pipe->dslots[si].a_q_idx = -1;
        pipe->consume_idx = idx + 1;
        wake_pl = pipe->pl_waiting_space;
        pipe->pl_waiting_space = 0;
        sceKernelUnlockMutex(pipe->mutex, 1);

        sceKernelSignalSema(pipe->vid_sema, LIVE_VID_WORKERS);
        if (pipe->has_dual_audio) sceKernelSignalSema(pipe->aud_sema, 1);
        if (wake_pl) sceKernelSignalSema(pipe->pl_sema, 1);

        if (consecutive_seg_err >= 6) break;
    }

    vt_log(VT_LOG_INFO, "[HTTP-HLS] Sesion live pipeline finalizada (%llu bytes)",
           (unsigned long long)total_written);
    live_mux_pipeline_destroy(pipe);
    return total_written;
}

static int http_download_stream_hls_vod_mux(CURL *curl, HttpStreamWriteFn write_fn, void *write_userp,
                                            const char *ua,
                                            const char *vid_pl_url, const char *aud_pl_url,
                                            volatile int *stop_flag,
                                            volatile unsigned int *bytes_downloaded)
{
    /* Iniciar hilo paralelo de audio con su propia conexion TLS keep-alive */
    HlsAudWorker aud_w;
    int has_aud_worker = (hls_aud_worker_start(&aud_w, ua, stop_flag) == 0);

    /* Descargar playlists de video y audio EN PARALELO (con gzip + ventana movil para directos DVR largos) */
    if (has_aud_worker) {
        hls_aud_worker_submit_ex(&aud_w, aud_pl_url, 25L, 1);
    }
    CurlM3u8BufCtx pl_buf = { NULL, 0, 0, 16 * 1024 * 1024, 0, 0, 0, stop_flag };
    int vpl_cerr = 0;
    long vpl_http = 0;
    int vpl_ok = (curl_fetch_m3u8_reuse(curl, vid_pl_url, ua, &pl_buf, 25L, &vpl_cerr, &vpl_http) > 0);
    int apl_ok = 0;
    if (has_aud_worker) {
        apl_ok = (hls_aud_worker_wait(&aud_w) > 0);
    }

    if (!vpl_ok) {
        vt_log(VT_LOG_WARN, "[HTTP-HLS] Fallo al obtener playlist de video (curl=%d http=%ld)",
               vpl_cerr, vpl_http);
        free(pl_buf.buf);
        hls_aud_worker_stop(&aud_w);
        return 0;
    }

    int is_vod = (pl_buf.is_vod_playlist || strstr((const char *)pl_buf.buf, "#EXT-X-ENDLIST") != NULL);
    s_is_live_stream = is_vod ? 0 : 1;

    CurlDynBufCtx v_buf = { NULL, 0, 0, 4 * 1024 * 1024, stop_flag };
    CurlDynBufCtx a_buf_fallback = { NULL, 0, 0, 2 * 1024 * 1024, stop_flag };
    SimpleTsMuxer mux;
    memset(&mux, 0, sizeof(mux));
    uint64_t total_written = 0;

    if (is_vod) {
        /* VOD / Short: descargar segmentos de video y audio EN PARALELO del segmento 0 al final */
        char **v_segs = NULL;
        int v_count = 0;
        parse_m3u8_segment_list((const char *)pl_buf.buf, &v_segs, &v_count);

        char **a_segs = NULL;
        int a_count = 0;
        if (has_aud_worker && apl_ok && aud_w.pl_buf.buf) {
            parse_m3u8_segment_list((const char *)aud_w.pl_buf.buf, &a_segs, &a_count);
            free(aud_w.pl_buf.buf);
            aud_w.pl_buf.buf = NULL;
            aud_w.pl_buf.cap = 0;
        } else if (!has_aud_worker &&
                   curl_fetch_m3u8_reuse(curl, aud_pl_url, ua, &pl_buf, 25L, NULL, NULL) > 0) {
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
                    SceUInt wait_us = 25 * 1000;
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

                if (slot_state == 2 && vlen > 0) {
                    consecutive_err = 0;
                    size_t w = mux_write_interleaved_segment(&mux, write_fn, write_userp,
                                                             vid_pool->slots[si].buf.buf, (size_t)vlen,
                                                             a_ptr,
                                                             (alen > 0) ? (size_t)alen : 0,
                                                             0);
                    if (w > 0) {
                        total_written += (uint64_t)w;
                        if (bytes_downloaded) {
                            *bytes_downloaded = (total_written > 0xFFFFFF00ULL)
                                ? 0xFFFFFF00U : (unsigned int)total_written;
                        }
                    }
                } else {
                    consecutive_err++;
                }

                if (i == 1) {
                    SceUInt64 elapsed_us = sceKernelGetProcessTimeWide() - dl_start_us;
                    unsigned int kbps = (elapsed_us > 1000)
                        ? (unsigned int)((total_written * 1000ULL) / (elapsed_us / 1000ULL) / 1024ULL)
                        : 0;
                    vt_log(VT_LOG_INFO, "[HTTP-HLS] Arranque VOD: seg 2/%d | %u KB | vel=%u KB/s",
                           total_segs, (unsigned int)(total_written / 1024ULL), kbps);
                }

                /* Mantener velocidad maxima hasta consolidar un colchon inicial de >= 1 MB delante
                 * de libmpv (o >= 2 MB descargados en RAM); luego suavizar a ritmo constante. */
                uint64_t rpos_now = s_stream_read_pos_ptr ? *s_stream_read_pos_ptr : 0;
                uint64_t ahead_now = (total_written > rpos_now) ? (total_written - rpos_now) : 0;
                int is_urgent = (s_stream_urgent_ptr && *s_stream_urgent_ptr);
                if (rpos_now > 0 && !is_urgent &&
                    (ahead_now >= (1024ULL * 1024ULL) || total_written >= (2048ULL * 1024ULL))) {
                    vid_pool->worker_speed_cap = s_high_bitrate_stream ? (550 * 1024) : (320 * 1024);
                } else {
                    vid_pool->worker_speed_cap = 0;
                }

                /* Control de ritmo (backpressure): mantener hasta ~14 MB en RAM por delante
                 * de la posicion de lectura de mpv y pausar hasta bajar de ~9 MB. */
                if (s_stream_read_pos_ptr && ahead_now >= 14ULL * 1024ULL * 1024ULL) {
                    while (!stop_flag || !(*stop_flag)) {
                        uint64_t rpos = *s_stream_read_pos_ptr;
                        if (rpos >= total_written ||
                            (total_written - rpos) < 9ULL * 1024ULL * 1024ULL) {
                            break;
                        }
                        sceKernelDelayThread(30 * 1000);
                    }
                    is_urgent = (s_stream_urgent_ptr && *s_stream_urgent_ptr);
                    vid_pool->worker_speed_cap = is_urgent
                        ? 0
                        : (s_high_bitrate_stream ? (550 * 1024) : (320 * 1024));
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

                size_t w = mux_write_interleaved_segment(&mux, write_fn, write_userp,
                                                         v_buf.buf, (size_t)vlen,
                                                         a_ptr,
                                                         (alen > 0) ? (size_t)alen : 0,
                                                         0);
                if (w > 0) {
                    total_written += (uint64_t)w;
                    if (bytes_downloaded) {
                        *bytes_downloaded = (total_written > 0xFFFFFF00ULL)
                            ? 0xFFFFFF00U : (unsigned int)total_written;
                    }
                }
            }
        }
        vt_log(VT_LOG_INFO, "[HTTP-HLS] Descarga VOD mux finalizada (%llu bytes)",
               (unsigned long long)total_written);
        free_segment_list(v_segs, v_count);
        free_segment_list(a_segs, a_count);
    } else {
        total_written = http_download_live_pipeline(curl,
                                                    has_aud_worker ? &aud_w : NULL,
                                                    &mux,
                                                    write_fn, write_userp,
                                                    ua, vid_pl_url, aud_pl_url,
                                                    &pl_buf,
                                                    (has_aud_worker && apl_ok) ? &aud_w.pl_buf : NULL,
                                                    stop_flag, bytes_downloaded);
        free(pl_buf.buf);
    }

    hls_aud_worker_stop(&aud_w);
    free(mux.audio_ts_buf);
    free(mux.out_buf);
    free(v_buf.buf);
    free(a_buf_fallback.buf);
    return (total_written > 0x7FFFFFF0ULL) ? 0x7FFFFFF0 : (int)total_written;
}

static int http_download_stream_hls(const char *manifest_url,
                                    HttpStreamWriteFn write_fn, void *write_userp,
                                    volatile int *stop_flag,
                                    volatile unsigned int *bytes_downloaded)
{
    if (!write_fn) return -1;

    int cdn_slot = -1;
    CURL *curl = curl_pool_acquire(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, &cdn_slot);
    if (!curl) {
        return -1;
    }

    const char *ua = "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";
    if (strstr(manifest_url, "c=IOS") != NULL) {
        ua = "com.google.ios.youtube/21.02.3 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";
    } else if (strstr(manifest_url, "c=ANDROID") != NULL) {
        ua = "com.google.android.youtube/20.10.38 (Linux; U; Android 11) gzip";
    }

    CurlM3u8BufCtx m_buf = { NULL, 0, 0, 16 * 1024 * 1024, 0, 0, 0, stop_flag };
    int used_manifest_cache = 0;

    if (s_hls_manifest_cache_mtx >= 0) sceKernelLockMutex(s_hls_manifest_cache_mtx, 1, NULL);
    if (s_cached_manifest_url[0] != '\0' && s_cached_manifest_body != NULL &&
        s_cached_manifest_len > 0 && strcmp(s_cached_manifest_url, manifest_url) == 0) {
        SceUInt64 now_us = sceKernelGetProcessTimeWide();
        if (now_us >= s_cached_manifest_time_us &&
            (now_us - s_cached_manifest_time_us) < (600ULL * 1000000ULL)) {
            m_buf.buf = (uint8_t *)malloc(s_cached_manifest_len + 1);
            if (m_buf.buf) {
                memcpy(m_buf.buf, s_cached_manifest_body, s_cached_manifest_len + 1);
                m_buf.len = s_cached_manifest_len;
                m_buf.cap = s_cached_manifest_len + 1;
                used_manifest_cache = 1;
            }
        }
    }
    if (s_hls_manifest_cache_mtx >= 0) sceKernelUnlockMutex(s_hls_manifest_cache_mtx, 1);

    if (used_manifest_cache) {
        vt_log(VT_LOG_INFO, "[HTTP-HLS] Manifiesto maestro reutilizado desde cache RAM (%u bytes)",
               (unsigned int)m_buf.len);
    } else {
        vt_log(VT_LOG_INFO, "[HTTP-HLS] Descargando manifiesto maestro directo de YouTube...");
        int mlen = curl_fetch_m3u8_reuse(curl, manifest_url, ua, &m_buf, 20L, NULL, NULL);
        if (mlen <= 0) {
            vt_log(VT_LOG_WARN, "[HTTP-HLS] Fallo al obtener manifiesto maestro");
            free(m_buf.buf);
            curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, curl, cdn_slot);
            return 0;
        }
        if (strstr((const char *)m_buf.buf, "#EXT-X-STREAM-INF:") != NULL) {
            if (s_hls_manifest_cache_mtx >= 0) sceKernelLockMutex(s_hls_manifest_cache_mtx, 1, NULL);
            char *copy = (char *)malloc(m_buf.len + 1);
            if (copy) {
                memcpy(copy, m_buf.buf, m_buf.len + 1);
                free(s_cached_manifest_body);
                s_cached_manifest_body = copy;
                s_cached_manifest_len = m_buf.len;
                snprintf(s_cached_manifest_url, sizeof(s_cached_manifest_url), "%s", manifest_url);
                s_cached_manifest_time_us = sceKernelGetProcessTimeWide();
            }
            if (s_hls_manifest_cache_mtx >= 0) sceKernelUnlockMutex(s_hls_manifest_cache_mtx, 1);
        }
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
            curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, curl, cdn_slot);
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
        curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, curl, cdn_slot);
        return 0;
    }

    /* Si es VOD dual-track (VISIONOS), descargar y muxear video .ts + audio AAC en tiempo real */
    if (is_dual) {
        free(m_buf.buf);
        int res = http_download_stream_hls_vod_mux(curl, write_fn, write_userp, ua,
                                                   media_url, audio_url,
                                                   stop_flag, bytes_downloaded);
        if (res <= 0 && (!stop_flag || !(*stop_flag))) {
            http_invalidate_hls_manifest_cache();
        }
        curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, curl, cdn_slot);
        return res;
    }

    /* Directo en vivo muxed (.ts ya trae H.264 + AAC): usar el mismo pipeline paralelo de 3 workers */
    int init_plen = curl_fetch_m3u8_reuse(curl, media_url, ua, &m_buf, 15L, NULL, NULL);
    if (init_plen <= 0) {
        vt_log(VT_LOG_WARN, "[HTTP-HLS] Fallo al obtener playlist muxed inicial");
        free(m_buf.buf);
        curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, curl, cdn_slot);
        return 0;
    }

    int init_is_vod = (m_buf.is_vod_playlist ||
                       strstr((const char *)m_buf.buf, "#EXT-X-ENDLIST") != NULL);
    if (!init_is_vod) {
        s_is_live_stream = 1;
        uint64_t live_bytes = http_download_live_pipeline(curl, NULL, NULL,
                                                          write_fn, write_userp,
                                                          ua, media_url, NULL,
                                                          &m_buf, NULL,
                                                          stop_flag, bytes_downloaded);
        if (live_bytes == 0 && (!stop_flag || !(*stop_flag))) {
            http_invalidate_hls_manifest_cache();
        }
        free(m_buf.buf);
        curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, curl, cdn_slot);
        return (live_bytes > 0x7FFFFFF0ULL) ? 0x7FFFFFF0 : (int)live_bytes;
    }

    s_is_live_stream = 0;
    int seg_cdn_slot = -1;
    CURL *seg_curl = curl_pool_acquire(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, &seg_cdn_slot);
    CURL *use_seg_curl = seg_curl ? seg_curl : curl;

    CurlStreamDownloadCtx sctx;
    sctx.write_fn = write_fn;
    sctx.write_userp = write_userp;
    sctx.is_live = 0;
    sctx.stop_flag = stop_flag;
    sctx.bytes_downloaded = bytes_downloaded;
    sctx.total = 0;

    char **mux_segs = NULL;
    int mux_seg_count = 0;
    parse_m3u8_segment_list((const char *)m_buf.buf, &mux_segs, &mux_seg_count);
    for (int i = 0; i < mux_seg_count && (!stop_flag || !(*stop_flag)); i++) {
        http_apply_curl_fast_opts(use_seg_curl);
        curl_easy_setopt(use_seg_curl, CURLOPT_MAXCONNECTS, 4L);
        curl_easy_setopt(use_seg_curl, CURLOPT_URL, mux_segs[i]);
        curl_easy_setopt(use_seg_curl, CURLOPT_HTTPGET, 1L);
        curl_easy_setopt(use_seg_curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(use_seg_curl, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(use_seg_curl, CURLOPT_USERAGENT, ua);
        curl_easy_setopt(use_seg_curl, CURLOPT_WRITEFUNCTION, curl_stream_write_cb);
        curl_easy_setopt(use_seg_curl, CURLOPT_WRITEDATA, (void *)&sctx);
        curl_easy_setopt(use_seg_curl, CURLOPT_BUFFERSIZE, 131072L);
        curl_easy_setopt(use_seg_curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(use_seg_curl, CURLOPT_TIMEOUT, 20L);
        if (stop_flag) {
            curl_easy_setopt(use_seg_curl, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(use_seg_curl, CURLOPT_XFERINFOFUNCTION, curl_stop_progress_cb);
            curl_easy_setopt(use_seg_curl, CURLOPT_XFERINFODATA, (void *)stop_flag);
        }
        if (curl_easy_perform(use_seg_curl) != CURLE_OK && stop_flag && *stop_flag) {
            break;
        }
    }
    free_segment_list(mux_segs, mux_seg_count);

    if (seg_curl) {
        curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, seg_curl, seg_cdn_slot);
    }
    vt_log(VT_LOG_INFO, "[HTTP-HLS] Sesion HLS finalizada (bytes=%llu)", (unsigned long long)sctx.total);
    free(m_buf.buf);
    curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, curl, cdn_slot);
    return (sctx.total > 0x7FFFFFF0ULL) ? 0x7FFFFFF0 : (int)sctx.total;
}

static int http_download_stream_curl(const char *url,
                                     HttpStreamWriteFn write_fn, void *write_userp,
                                     volatile int *stop_flag,
                                     volatile unsigned int *bytes_downloaded)
{
    if (strstr(url, ".m3u8") != NULL ||
        strstr(url, "/hls_variant/") != NULL ||
        strstr(url, "/hls_playlist/") != NULL ||
        strstr(url, "/hls_manifest/") != NULL) {
        return http_download_stream_hls(url, write_fn, write_userp, stop_flag, bytes_downloaded);
    }

    if (!write_fn) return -1;

    int cdn_slot = -1;
    CURL *curl = curl_pool_acquire(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, &cdn_slot);
    if (!curl) {
        return -1;
    }

    CurlStreamDownloadCtx ctx;
    ctx.write_fn = write_fn;
    ctx.write_userp = write_userp;
    ctx.is_live = 0;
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

    http_apply_curl_fast_opts(curl);
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 3L);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, ua);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_stream_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&ctx);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 131072L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 20L);
    if (stop_flag) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_stop_progress_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, (void *)stop_flag);
    }

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    vt_log(VT_LOG_INFO, "[HTTP] Descarga curl finalizada res=%d status=%ld bytes=%llu",
           (int)res, http_code, (unsigned long long)ctx.total);

    curl_pool_release(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx, curl, cdn_slot);
    if (http_code >= 400 || (res != CURLE_OK && ctx.total < 10000)) {
        return 0;
    }
    return (ctx.total > 0x7FFFFFF0ULL) ? 0x7FFFFFF0 : (int)ctx.total;
}

int http_download_stream(const char *url, HttpStreamWriteFn write_fn, void *write_userp,
                         volatile int *stop_flag, volatile unsigned int *bytes_downloaded)
{
    int stream_tmpl;
    int connection;
    int request;
    int status;
    uint64_t total = 0;
    int received;
    static char chunk_buf[64 * 1024];

    if (!http_ready || !url || !write_fn) return -1;
    s_is_live_stream = 0;

    if (strncmp(url, "https://", 8) == 0) {
        int rc = http_download_stream_curl(url, write_fn, write_userp, stop_flag, bytes_downloaded);
        /* Cerrar sockets CDN inactivos (rr*.googlevideo.com) al terminar cada video/Short;
         * s_curl_share conserva DNS + sesion TLS en RAM para reconectar en 1-RTT sin agotar sceSsl. */
        curl_pool_drain_idle(s_cdn_curl_pool, CURL_CDN_POOL_SIZE, s_cdn_pool_mtx);
        return rc;
    }

    stream_tmpl = sceHttpCreateTemplate(BROWSER_USER_AGENT, SCE_HTTP_VERSION_1_1, 0);
    if (stream_tmpl < 0) {
        stream_tmpl = http_template;
    }

    connection = sceHttpCreateConnectionWithURL(stream_tmpl, url, 0);
    if (connection < 0) {
        if (stream_tmpl != http_template && stream_tmpl >= 0) sceHttpDeleteTemplate(stream_tmpl);
        return connection;
    }

    request = sceHttpCreateRequestWithURL(connection, SCE_HTTP_METHOD_GET, url, 0);
    if (request < 0) {
        sceHttpDeleteConnection(connection);
        if (stream_tmpl != http_template && stream_tmpl >= 0) sceHttpDeleteTemplate(stream_tmpl);
        return request;
    }

    sceHttpSetAutoRedirect(request, 1);
    sceHttpAddRequestHeader(request, "User-Agent", BROWSER_USER_AGENT, SCE_HTTP_HEADER_OVERWRITE);
    sceHttpAddRequestHeader(request, "Accept", "*/*", SCE_HTTP_HEADER_OVERWRITE);
    sceHttpAddRequestHeader(request, "Connection", "keep-alive", SCE_HTTP_HEADER_OVERWRITE);
    sceHttpSetConnectTimeOut(request, 15000000);
    sceHttpSetSendTimeOut(request, 15000000);
    sceHttpSetRecvTimeOut(request, 30000000);

    status = sceHttpSendRequest(request, NULL, 0);
    if (status >= 0) sceHttpGetStatusCode(request, &status);

    if (status >= 200 && status < 400) {
        while (!stop_flag || !(*stop_flag)) {
            received = sceHttpReadData(request, chunk_buf, sizeof(chunk_buf));
            if (received <= 0) break;

            size_t written = write_fn(write_userp, chunk_buf, (size_t)received, 0);
            if (written == 0) break;
            total += (uint64_t)written;
            if (bytes_downloaded) {
                *bytes_downloaded = (total > 0xFFFFFF00ULL) ? 0xFFFFFF00U : (unsigned int)total;
            }
        }
    }

    sceHttpDeleteRequest(request);
    sceHttpDeleteConnection(connection);
    if (stream_tmpl != http_template && stream_tmpl >= 0) sceHttpDeleteTemplate(stream_tmpl);
    return (total > 0x7FFFFFF0ULL) ? 0x7FFFFFF0 : (int)total;
}

static size_t file_stream_sink_cb(void *userp, const void *data, size_t len, int is_live)
{
    (void)is_live;
    FILE *fp = (FILE *)userp;
    if (!fp || !data || len == 0) return 0;
    size_t w = fwrite(data, 1, len, fp);
    if (w > 0) fflush(fp);
    return w;
}

int http_download_file(const char *url, const char *dest_path, volatile int *stop_flag, volatile unsigned int *bytes_downloaded)
{
    if (!http_ready || !url || !dest_path) return -1;
    FILE *fp = fopen(dest_path, "wb");
    if (!fp) {
        vt_log(VT_LOG_ERROR, "[HTTP] No se pudo abrir %s para escritura", dest_path);
        return -1;
    }
    int res = http_download_stream(url, file_stream_sink_cb, fp, stop_flag, bytes_downloaded);
    fclose(fp);
    return res;
}

void http_shutdown(void)
{
    for (int i = 0; i < CURL_IMG_POOL_SIZE; i++) {
        if (s_img_curl_pool[i].curl) {
            curl_easy_cleanup(s_img_curl_pool[i].curl);
            s_img_curl_pool[i].curl = NULL;
        }
        s_img_curl_pool[i].in_use = 0;
    }
    for (int i = 0; i < CURL_API_POOL_SIZE; i++) {
        if (s_api_curl_pool[i].curl) {
            curl_easy_cleanup(s_api_curl_pool[i].curl);
            s_api_curl_pool[i].curl = NULL;
        }
        s_api_curl_pool[i].in_use = 0;
    }
    for (int i = 0; i < CURL_CDN_POOL_SIZE; i++) {
        if (s_cdn_curl_pool[i].curl) {
            curl_easy_cleanup(s_cdn_curl_pool[i].curl);
            s_cdn_curl_pool[i].curl = NULL;
        }
        s_cdn_curl_pool[i].in_use = 0;
    }
    free(s_cached_manifest_body);
    s_cached_manifest_body = NULL;
    s_cached_manifest_url[0] = '\0';
    s_cached_manifest_len = 0;

    if (s_curl_share) {
        curl_share_cleanup(s_curl_share);
        s_curl_share = NULL;
    }
    if (s_hls_manifest_cache_mtx >= 0) {
        sceKernelDeleteMutex(s_hls_manifest_cache_mtx);
        s_hls_manifest_cache_mtx = -1;
    }
    if (s_img_pool_mtx >= 0) {
        sceKernelDeleteMutex(s_img_pool_mtx);
        s_img_pool_mtx = -1;
    }
    if (s_api_pool_mtx >= 0) {
        sceKernelDeleteMutex(s_api_pool_mtx);
        s_api_pool_mtx = -1;
    }
    if (s_cdn_pool_mtx >= 0) {
        sceKernelDeleteMutex(s_cdn_pool_mtx);
        s_cdn_pool_mtx = -1;
    }
    for (int i = 0; i < CURL_SHARE_MTX_COUNT; i++) {
        if (s_curl_share_mtx[i] >= 0) {
            sceKernelDeleteMutex(s_curl_share_mtx[i]);
            s_curl_share_mtx[i] = -1;
        }
    }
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
