#include "innertube.h"
#include "../network/http.h"
#include "../log.h"
#include "../i18n.h"

#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <curl/curl.h>
#include <jansson.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define INNERTUBE_BASE_URL           "https://www.youtube.com/youtubei/v1"
#define MAX_INNERTUBE_RESPONSE_BYTES (8 * 1024 * 1024) /* Limite de 8 MB para proteger la RAM de la Vita */

/* ============================================================================
 * Pool persistente Keep-Alive para www.youtube.com + cancelacion por hilo
 * ============================================================================ */
#define IT_CURL_POOL_SIZE   2
#define IT_CANCEL_REG_SLOTS 8

typedef struct {
    CURL *curl;
    int in_use;
} ItCurlSlot;

typedef struct {
    SceUID tid;
    volatile int *flag;
} ItCancelEntry;

static SceUID s_it_pool_mtx = -1;
static SceUID s_visitor_mtx = -1;
static ItCurlSlot s_it_curl_pool[IT_CURL_POOL_SIZE];
static ItCancelEntry s_it_cancel_reg[IT_CANCEL_REG_SLOTS];

static char s_cached_stream_vid[32] = {0};
static char s_cached_stream_hls_url[4096] = {0};
static SceUInt64 s_cached_stream_time_us = 0;

static char s_last_player_vid[32] = {0};
static char s_last_player_title[128] = {0};
static char s_last_player_author[96] = {0};
static unsigned int s_last_player_duration = 0;
static unsigned long s_last_player_views = 0;

static void it_ensure_mutex(void)
{
    if (s_it_pool_mtx < 0) {
        s_it_pool_mtx = sceKernelCreateMutex("VitaTubeItPoolMtx", 0, 0, NULL);
    }
    if (s_visitor_mtx < 0) {
        s_visitor_mtx = sceKernelCreateMutex("VitaTubeVisitorMtx", 0, 0, NULL);
    }
}

void innertube_register_cancel_flag(volatile int *cancel_flag)
{
    if (!cancel_flag) return;
    it_ensure_mutex();
    SceUID me = sceKernelGetThreadId();
    if (s_it_pool_mtx >= 0) sceKernelLockMutex(s_it_pool_mtx, 1, NULL);
    int empty = -1;
    for (int i = 0; i < IT_CANCEL_REG_SLOTS; i++) {
        if (s_it_cancel_reg[i].tid == me) {
            s_it_cancel_reg[i].flag = cancel_flag;
            empty = -2;
            break;
        }
        if (empty < 0 && s_it_cancel_reg[i].tid <= 0) {
            empty = i;
        }
    }
    if (empty >= 0) {
        s_it_cancel_reg[empty].tid = me;
        s_it_cancel_reg[empty].flag = cancel_flag;
    }
    if (s_it_pool_mtx >= 0) sceKernelUnlockMutex(s_it_pool_mtx, 1);
}

void innertube_unregister_cancel_flag(void)
{
    if (s_it_pool_mtx < 0) return;
    SceUID me = sceKernelGetThreadId();
    sceKernelLockMutex(s_it_pool_mtx, 1, NULL);
    for (int i = 0; i < IT_CANCEL_REG_SLOTS; i++) {
        if (s_it_cancel_reg[i].tid == me) {
            s_it_cancel_reg[i].tid = 0;
            s_it_cancel_reg[i].flag = NULL;
            break;
        }
    }
    sceKernelUnlockMutex(s_it_pool_mtx, 1);
}

static volatile int *it_get_current_cancel_flag(void)
{
    if (s_it_pool_mtx < 0) return NULL;
    SceUID me = sceKernelGetThreadId();
    volatile int *flag = NULL;
    sceKernelLockMutex(s_it_pool_mtx, 1, NULL);
    for (int i = 0; i < IT_CANCEL_REG_SLOTS; i++) {
        if (s_it_cancel_reg[i].tid == me) {
            flag = s_it_cancel_reg[i].flag;
            break;
        }
    }
    sceKernelUnlockMutex(s_it_pool_mtx, 1);
    return flag;
}

static int it_curl_cancel_progress_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                                      curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    volatile int *flag = (volatile int *)clientp;
    return (flag && *flag) ? 1 : 0;
}

static CURL *it_curl_acquire(int *out_slot, volatile int **out_cancel_flag)
{
    it_ensure_mutex();
    if (out_slot) *out_slot = -1;
    volatile int *cflag = it_get_current_cancel_flag();
    if (out_cancel_flag) *out_cancel_flag = cflag;
    if (cflag && *cflag) return NULL;

    if (s_it_pool_mtx >= 0) sceKernelLockMutex(s_it_pool_mtx, 1, NULL);
    for (int i = 0; i < IT_CURL_POOL_SIZE; i++) {
        if (!s_it_curl_pool[i].in_use) {
            if (!s_it_curl_pool[i].curl) {
                s_it_curl_pool[i].curl = curl_easy_init();
            }
            if (s_it_curl_pool[i].curl) {
                s_it_curl_pool[i].in_use = 1;
                if (out_slot) *out_slot = i;
                CURL *c = s_it_curl_pool[i].curl;
                if (s_it_pool_mtx >= 0) sceKernelUnlockMutex(s_it_pool_mtx, 1);
                curl_easy_reset(c);
                http_apply_curl_fast_opts(c);
                curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 65536L);
                if (cflag) {
                    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
                    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, it_curl_cancel_progress_cb);
                    curl_easy_setopt(c, CURLOPT_XFERINFODATA, (void *)cflag);
                }
                return c;
            }
        }
    }
    if (s_it_pool_mtx >= 0) sceKernelUnlockMutex(s_it_pool_mtx, 1);

    CURL *fallback = curl_easy_init();
    if (fallback) {
        http_apply_curl_fast_opts(fallback);
        curl_easy_setopt(fallback, CURLOPT_BUFFERSIZE, 65536L);
        if (cflag) {
            curl_easy_setopt(fallback, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(fallback, CURLOPT_XFERINFOFUNCTION, it_curl_cancel_progress_cb);
            curl_easy_setopt(fallback, CURLOPT_XFERINFODATA, (void *)cflag);
        }
    }
    return fallback;
}

static void it_curl_release(CURL *curl, int slot)
{
    if (!curl) return;
    if (slot >= 0 && slot < IT_CURL_POOL_SIZE) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, NULL);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, NULL);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, NULL);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, NULL);
        if (s_it_pool_mtx >= 0) sceKernelLockMutex(s_it_pool_mtx, 1, NULL);
        s_it_curl_pool[slot].in_use = 0;
        if (s_it_pool_mtx >= 0) sceKernelUnlockMutex(s_it_pool_mtx, 1);
    } else {
        curl_easy_cleanup(curl);
    }
}

void innertube_invalidate_stream_cache(void)
{
    it_ensure_mutex();
    if (s_it_pool_mtx >= 0) sceKernelLockMutex(s_it_pool_mtx, 1, NULL);
    s_cached_stream_vid[0] = '\0';
    s_cached_stream_hls_url[0] = '\0';
    s_cached_stream_time_us = 0;
    if (s_it_pool_mtx >= 0) sceKernelUnlockMutex(s_it_pool_mtx, 1);
}

static SceUID s_watched_mtx = -1;
static SceUID s_watched_io_mtx = -1;

void innertube_shutdown(void)
{
    innertube_flush_watched_ids();
    if (s_it_pool_mtx >= 0) sceKernelLockMutex(s_it_pool_mtx, 1, NULL);
    for (int i = 0; i < IT_CURL_POOL_SIZE; i++) {
        if (s_it_curl_pool[i].curl) {
            curl_easy_cleanup(s_it_curl_pool[i].curl);
            s_it_curl_pool[i].curl = NULL;
        }
        s_it_curl_pool[i].in_use = 0;
    }
    memset(s_it_cancel_reg, 0, sizeof(s_it_cancel_reg));
    s_cached_stream_vid[0] = '\0';
    s_cached_stream_hls_url[0] = '\0';
    if (s_it_pool_mtx >= 0) {
        sceKernelUnlockMutex(s_it_pool_mtx, 1);
        sceKernelDeleteMutex(s_it_pool_mtx);
        s_it_pool_mtx = -1;
    }
    if (s_visitor_mtx >= 0) {
        sceKernelDeleteMutex(s_visitor_mtx);
        s_visitor_mtx = -1;
    }
    if (s_watched_mtx >= 0) {
        sceKernelDeleteMutex(s_watched_mtx);
        s_watched_mtx = -1;
    }
    if (s_watched_io_mtx >= 0) {
        sceKernelDeleteMutex(s_watched_io_mtx);
        s_watched_io_mtx = -1;
    }
}

typedef struct {
    char  *data;
    size_t size;
    size_t capacity;
} InnerTubeBuffer;

static size_t innertube_write_cb(void *contents, size_t size, size_t nmemb, void *userp)
{
    size_t realsize = size * nmemb;
    InnerTubeBuffer *buf = (InnerTubeBuffer *)userp;

    if (buf->size + realsize > MAX_INNERTUBE_RESPONSE_BYTES) {
        vt_log(VT_LOG_WARN, "[InnerTube] Respuesta excede limite de seguridad de RAM (%u bytes)",
               (unsigned int)(buf->size + realsize));
        return 0;
    }

    if (buf->size + realsize + 1 > buf->capacity) {
        size_t new_cap = (buf->capacity == 0) ? (64 * 1024) : (buf->capacity * 2);
        while (new_cap < buf->size + realsize + 1) {
            new_cap += 64 * 1024;
        }
        if (new_cap > MAX_INNERTUBE_RESPONSE_BYTES + 1024) {
            new_cap = MAX_INNERTUBE_RESPONSE_BYTES + 1024;
        }
        char *new_ptr = (char *)realloc(buf->data, new_cap);
        if (!new_ptr) {
            return 0;
        }
        buf->data = new_ptr;
        buf->capacity = new_cap;
    }

    memcpy(buf->data + buf->size, contents, realsize);
    buf->size += realsize;
    buf->data[buf->size] = '\0';
    return realsize;
}

static const char *sanitize_innertube_gl(const char *gl)
{
    static const char * const valid_gl[] = {
        "US", "MX", "ES", "AR", "CO", "CL", "PE", "BR",
        "CA", "GB", "FR", "DE", "IT", "JP", "KR", "IN", "AU", NULL
    };
    if (!gl || strlen(gl) != 2) return "US";
    for (int i = 0; valid_gl[i] != NULL; i++) {
        if (strcmp(gl, valid_gl[i]) == 0) {
            return valid_gl[i];
        }
    }
    /* Para regiones de Latinoamerica donde InnerTube rechaza el gl (ej. SV, GT, HN, NI, CR, PA, DO, BO, PY, UY, EC, VE), usar MX */
    return "MX";
}

static char *build_innertube_request_json(InnerTubeClientType client_type,
                                          const char *hl,
                                          const char *gl,
                                          const char *browse_id,
                                          const char *search_query,
                                          const char *params)
{
    json_t *root    = json_object();
    json_t *context = json_object();
    json_t *client  = json_object();

    if (client_type == IT_CLIENT_TV) {
        json_object_set_new(client, "clientName", json_string("TVHTML5"));
        json_object_set_new(client, "clientVersion", json_string("7.20240724.13.00"));
        json_object_set_new(client, "clientScreen", json_string("WATCH"));
        if (browse_id && browse_id[0]) {
            json_t *tv_info = json_object();
            json_object_set_new(tv_info, "appQuality", json_string("TV_APP_QUALITY_FULL_ANIMATION"));
            json_object_set_new(tv_info, "zylonLeftNav", json_true());
            json_object_set_new(client, "tvAppInfo", tv_info);
        }
    } else {
        json_object_set_new(client, "clientName", json_string("WEB"));
        json_object_set_new(client, "clientVersion", json_string("2.20240725.01.00"));
    }

    json_object_set_new(client, "hl", json_string((hl && hl[0]) ? hl : i18n_get_hl()));
    const char *safe_gl = sanitize_innertube_gl(gl);
    json_object_set_new(client, "gl", json_string(safe_gl));

    json_object_set_new(context, "client", client);
    json_t *user_obj = json_object();
    json_object_set_new(user_obj, "enableSafetyMode", json_false());
    json_object_set_new(user_obj, "lockedSafetyMode", json_false());
    json_object_set_new(context, "user", user_obj);
    json_object_set_new(root, "context", context);

    if (browse_id && browse_id[0]) {
        json_object_set_new(root, "browseId", json_string(browse_id));
    }
    if (search_query && search_query[0]) {
        json_object_set_new(root, "query", json_string(search_query));
    }
    if (params && params[0]) {
        if (strncmp(params, "CONT:", 5) == 0) {
            json_object_set_new(root, "continuation", json_string(params + 5));
        } else {
            json_object_set_new(root, "params", json_string(params));
        }
    }

    char *serialized = json_dumps(root, JSON_COMPACT);
    json_decref(root);
    return serialized;
}

static InnerTubeStatus execute_innertube_http_post(const char *url,
                                                   const char *payload,
                                                   const AuthSession *session,
                                                   InnerTubeClientType client_type,
                                                   long *out_http_code,
                                                   InnerTubeBuffer *out_buf)
{
    if (out_http_code) *out_http_code = 0;
    memset(out_buf, 0, sizeof(InnerTubeBuffer));

    int curl_slot = -1;
    volatile int *cflag = NULL;
    CURL *curl = it_curl_acquire(&curl_slot, &cflag);
    if (!curl) {
        return IT_ERR_NETWORK;
    }

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "X-Goog-Api-Format-Version: 2");

    if (client_type == IT_CLIENT_TV) {
        headers = curl_slist_append(headers,
            "User-Agent: Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version");
        headers = curl_slist_append(headers, "Origin: https://www.youtube.com");
        headers = curl_slist_append(headers, "Referer: https://www.youtube.com/tv");
        headers = curl_slist_append(headers, "X-YouTube-Client-Name: 7");
        headers = curl_slist_append(headers, "X-YouTube-Client-Version: 5.20260707");
    } else {
        headers = curl_slist_append(headers,
            "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
            "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36");
        headers = curl_slist_append(headers, "Origin: https://www.youtube.com");
        headers = curl_slist_append(headers, "Referer: https://www.youtube.com/");
    }

    char auth_header[640];
    /* El token OAuth 2.0 Device Flow es exclusivo del cliente TVHTML5 (IT_CLIENT_TV);
     * enviarlo con clientName="WEB" provoca HTTP 400 INVALID_ARGUMENT en /search y /next. */
    if (client_type == IT_CLIENT_TV && session && session->logged_in && session->access_token[0] != '\0') {
        headers = curl_slist_append(headers, "X-Goog-AuthUser: 0");
        snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", session->access_token);
        headers = curl_slist_append(headers, auth_header);
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, ""); /* Descompresion gzip/deflate al vuelo */
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, innertube_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)out_buf);

    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 22L);

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    if (out_http_code) *out_http_code = http_code;

    curl_slist_free_all(headers);
    it_curl_release(curl, curl_slot);

    if (res != CURLE_OK || !out_buf->data) {
        if (!(cflag && *cflag)) {
            vt_log(VT_LOG_ERROR, "[InnerTube] Error libcurl (%d): %s", (int)res, curl_easy_strerror(res));
        }
        free(out_buf->data);
        out_buf->data = NULL;
        return IT_ERR_NETWORK;
    }

    return IT_OK;
}

InnerTubeStatus innertube_post_endpoint(const char *endpoint,
                                        AuthSession *session,
                                        InnerTubeClientType client_type,
                                        const char *hl,
                                        const char *gl,
                                        const char *browse_id,
                                        const char *search_query,
                                        const char *params,
                                        void **out_json_root)
{
    if (!endpoint || !out_json_root) return IT_ERR_JSON;
    *out_json_root = NULL;

    if (session && session->logged_in) {
        auth_ensure_valid_token(session);
    }

    char url[256];
    snprintf(url, sizeof(url), "%s/%s?prettyPrint=false", INNERTUBE_BASE_URL, endpoint);

    char *payload = build_innertube_request_json(client_type, hl, gl, browse_id, search_query, params);
    if (!payload) {
        return IT_ERR_NO_MEM;
    }

    long http_code = 0;
    InnerTubeBuffer raw_buf = {0};
    InnerTubeStatus st = execute_innertube_http_post(url, payload, session, client_type, &http_code, &raw_buf);

    /* Si devuelve HTTP 401 y hay refresh_token, renovamos y reintentamos automaticamente */
    if (st == IT_OK && http_code == 401 && session && session->logged_in) {
        vt_log(VT_LOG_WARN, "[InnerTube] HTTP 401 detectado, refrescando access_token...");
        free(raw_buf.data);
        raw_buf.data = NULL;
        if (auth_refresh_access_token(session) == AUTH_OK) {
            st = execute_innertube_http_post(url, payload, session, client_type, &http_code, &raw_buf);
        } else {
            free(payload);
            return IT_ERR_UNAUTHORIZED;
        }
    }

    free(payload);

    if (st != IT_OK) {
        return st;
    }

    vt_log(VT_LOG_INFO, "[InnerTube] POST /%s (%s) status=%ld bytes=%u",
           endpoint, client_type == IT_CLIENT_TV ? "TV" : "WEB",
           http_code, (unsigned int)raw_buf.size);

    if (http_code == 401 || http_code == 403) {
        free(raw_buf.data);
        return IT_ERR_UNAUTHORIZED;
    }
    if (http_code != 200) {
        if (raw_buf.data && raw_buf.data[0]) {
            vt_log(VT_LOG_WARN, "[InnerTube] Detalle HTTP %ld (gl=%s): %.200s",
                   http_code, (gl && gl[0]) ? gl : "US", raw_buf.data);
        }
        free(raw_buf.data);
        raw_buf.data = NULL;
        /* Si fallo por codigo de pais (gl) en HTTP 400 y no es un token de continuacion, reintentar con gl="US" */
        if (http_code == 400 && (!params || strncmp(params, "CONT:", 5) != 0) &&
            ((gl && strcmp(gl, "US") != 0) || (client_type == IT_CLIENT_WEB && session && session->logged_in))) {
            vt_log(VT_LOG_INFO, "[InnerTube] Reintentando /%s con gl=US...", endpoint);
            char *retry_payload = build_innertube_request_json(client_type, i18n_get_hl(), "US", browse_id, search_query, params);
            if (retry_payload) {
                const AuthSession *retry_session = (client_type == IT_CLIENT_TV) ? session : NULL;
                st = execute_innertube_http_post(url, retry_payload, retry_session, client_type, &http_code, &raw_buf);
                free(retry_payload);
                if (st != IT_OK || http_code != 200) {
                    free(raw_buf.data);
                    return IT_ERR_NETWORK;
                }
            } else {
                return IT_ERR_NETWORK;
            }
        } else {
            return IT_ERR_NETWORK;
        }
    }

    /*
     * OPTIMIZACION DE MEMORIA RAM PARA PS VITA:
     * Parseamos con jansson e inmediatamente liberamos `raw_buf.data` para reducir a la mitad
     * el pico de memoria en el heap antes de recorrer el arbol JSON.
     */
    json_error_t jerr;
    json_t *root = json_loads(raw_buf.data, 0, &jerr);
    free(raw_buf.data);
    raw_buf.data = NULL;

    if (!root) {
        vt_log(VT_LOG_ERROR, "[InnerTube] Error jansson (linea %d): %s", jerr.line, jerr.text);
        return IT_ERR_JSON;
    }

    *out_json_root = (void *)root;
    return IT_OK;
}

/* =========================================================================
 * Funciones auxiliares de extraccion de metadatos desde nodos Jansson
 * ========================================================================= */

static const char *extract_text_obj(json_t *node)
{
    if (!node) return NULL;
    if (json_is_string(node)) return json_string_value(node);
    if (!json_is_object(node)) return NULL;

    const char *simple = json_string_value(json_object_get(node, "simpleText"));
    if (simple && simple[0]) return simple;

    const char *content = json_string_value(json_object_get(node, "content"));
    if (content && content[0]) return content;

    json_t *runs = json_object_get(node, "runs");
    if (json_is_array(runs) && json_array_size(runs) > 0) {
        json_t *first = json_array_get(runs, 0);
        const char *t = json_string_value(json_object_get(first, "text"));
        if (t && t[0]) return t;
    }
    return NULL;
}

static unsigned int parse_duration_string(const char *str)
{
    if (!str || !str[0]) return 0;
    unsigned int parts[3] = {0, 0, 0};
    int count = 0;
    const char *p = str;

    while (*p && count < 3) {
        while (*p && !isdigit((unsigned char)*p)) p++;
        if (!*p) break;
        parts[count++] = (unsigned int)strtoul(p, (char **)&p, 10);
    }

    if (count == 3) return parts[0] * 3600 + parts[1] * 60 + parts[2];
    if (count == 2) return parts[0] * 60 + parts[1];
    if (count == 1) return parts[0];
    return 0;
}

static unsigned long parse_views_string(const char *str)
{
    if (!str || !str[0]) return 0;

    /* Buscar primer digito */
    const char *p = str;
    while (*p && !isdigit((unsigned char)*p)) p++;
    if (!*p) return 0;

    char clean[32];
    size_t ci = 0;
    int has_decimal_sep = 0;
    const char *after_num = p;

    for (const char *c = p; *c && ci + 1 < sizeof(clean); ++c) {
        if (isdigit((unsigned char)*c)) {
            clean[ci++] = *c;
            after_num = c + 1;
        } else if ((*c == '.' || *c == ',') && !has_decimal_sep) {
            clean[ci++] = '.';
            has_decimal_sep = 1;
            after_num = c + 1;
        } else {
            after_num = c;
            break;
        }
    }
    clean[ci] = '\0';

    /* Saltar espacios y espacio duro UTF-8 (\xC2\xA0) despues del numero */
    while (*after_num == ' ' ||
           ((unsigned char)after_num[0] == 0xC2 && (unsigned char)after_num[1] == 0xA0)) {
        if ((unsigned char)after_num[0] == 0xC2) after_num += 2;
        else after_num++;
    }

    double val = atof(clean);
    if (strncasecmp(after_num, "mill", 4) == 0 || *after_num == 'M' ||
        (*after_num == 'm' && strncasecmp(after_num, "mil", 3) != 0 && strncasecmp(after_num, "min", 3) != 0)) {
        return (unsigned long)(val * 1000000.0);
    }
    if (strncasecmp(after_num, "mil", 3) == 0 || *after_num == 'K' || *after_num == 'k') {
        return (unsigned long)(val * 1000.0);
    }

    /* Si son numeros enteros separados por comas o puntos (ej. "124,532 vistas") */
    unsigned long raw_digits = 0;
    for (const char *c = p; *c; ++c) {
        if (isdigit((unsigned char)*c)) {
            raw_digits = raw_digits * 10 + (unsigned long)(*c - '0');
        } else if (*c == ',' || *c == '.') {
            continue;
        } else {
            break;
        }
    }
    return raw_digits;
}

static const char *extract_thumbnail_url(json_t *thumb_parent)
{
    if (!json_is_object(thumb_parent)) return NULL;
    json_t *thumbs = json_object_get(thumb_parent, "thumbnails");
    if (!json_is_array(thumbs)) {
        json_t *inner = json_object_get(thumb_parent, "thumbnail");
        if (json_is_object(inner)) {
            thumbs = json_object_get(inner, "thumbnails");
        }
        if (!json_is_array(thumbs)) {
            thumbs = json_object_get(thumb_parent, "sources");
        }
    }
    if (!json_is_array(thumbs) || json_array_size(thumbs) == 0) return NULL;

    json_t *item = json_array_get(thumbs, 0);
    return json_string_value(json_object_get(item, "url"));
}

static int video_already_added(const YoutubeVideo *videos, unsigned int count, const char *video_id)
{
    for (unsigned int i = 0; i < count; i++) {
        if (strcmp(videos[i].id, video_id) == 0) {
            return 1;
        }
    }
    return 0;
}

static void normalize_published_text(const char *raw, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!raw || !raw[0]) return;

    const char *p = raw;
    if (strncasecmp(p, "Transmitido ", 12) == 0) p += 12;
    else if (strncasecmp(p, "Emitido ", 8) == 0) p += 8;
    else if (strncasecmp(p, "Se estreno ", 11) == 0) p += 11;
    else if (strncasecmp(p, "Se estren\xC3\xB3 ", 12) == 0) p += 12;
    else if (strncasecmp(p, "Streamed ", 9) == 0) p += 9;
    else if (strncasecmp(p, "Premiered ", 10) == 0) p += 10;

    while (*p == ' ') p++;
    snprintf(out, out_sz, "%s", p);
}

static YoutubeVideo s_cached_home_shorts[24];
static unsigned int s_cached_home_shorts_count = 0;
static int s_cached_home_shorts_auth = 0;

/* =========================================================================
 * Registro persistente de videos/Shorts ya vistos y canales recomendados
 * ========================================================================= */
#define MAX_WATCHED_IDS 512
#define WATCHED_IDS_PATH "ux0:data/vitatube/watched_ids.txt"

static char s_watched_ids[MAX_WATCHED_IDS][32];
static unsigned int s_watched_count = 0;
static int s_watched_loaded = 0;
static volatile int s_watched_dirty = 0;
static int s_skip_watched_videos = 0;

static void watched_ensure_mutexes(void)
{
    if (s_watched_mtx < 0) {
        s_watched_mtx = sceKernelCreateMutex("VtWatchMtx", 0, 0, NULL);
    }
    if (s_watched_io_mtx < 0) {
        s_watched_io_mtx = sceKernelCreateMutex("VtWatchIoMtx", 0, 0, NULL);
    }
}

#define MAX_PERSONAL_CHANNELS 32
static char s_personal_channels[MAX_PERSONAL_CHANNELS][64];
static unsigned int s_personal_channel_count = 0;
static unsigned int s_personal_channel_cursor = 0;
static int s_harvest_personal_channels = 0;

#define HOME_CONT_TOKEN_SIZE 4096
#define MAX_HOME_SEEN_IDS 256
#define MAX_USED_CONT_HASHES 32

static char s_tv_home_cont_token[HOME_CONT_TOKEN_SIZE] = {0};
static char s_reel_seq_continuation[2048] = {0};

static char s_home_seen_ids[MAX_HOME_SEEN_IDS][16];
static unsigned int s_home_seen_count = 0;
static unsigned int s_home_seen_write_idx = 0;
static int s_skip_home_seen = 0;
static int s_record_home_seen = 0;

static uint64_t s_used_cont_hashes[MAX_USED_CONT_HASHES];
static unsigned int s_used_cont_count = 0;
static unsigned int s_used_cont_write_idx = 0;
static unsigned int s_home_reloads_done = 0;

static uint64_t cont_token_hash(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    if (!s) return h;
    while (*s) {
        h ^= (unsigned char)(*s++);
        h *= 1099511628211ULL;
    }
    return h;
}

static int is_cont_token_used(const char *tk)
{
    if (!tk || !tk[0]) return 1;
    uint64_t h = cont_token_hash(tk);
    for (unsigned int i = 0; i < s_used_cont_count; i++) {
        if (s_used_cont_hashes[i] == h) return 1;
    }
    return 0;
}

static void mark_cont_token_used(const char *tk)
{
    if (!tk || !tk[0]) return;
    uint64_t h = cont_token_hash(tk);
    for (unsigned int i = 0; i < s_used_cont_count; i++) {
        if (s_used_cont_hashes[i] == h) return;
    }
    s_used_cont_hashes[s_used_cont_write_idx] = h;
    s_used_cont_write_idx = (s_used_cont_write_idx + 1) % MAX_USED_CONT_HASHES;
    if (s_used_cont_count < MAX_USED_CONT_HASHES) s_used_cont_count++;
}

static void home_seen_reset(void)
{
    s_home_seen_count = 0;
    s_home_seen_write_idx = 0;
    s_used_cont_count = 0;
    s_used_cont_write_idx = 0;
    s_home_reloads_done = 0;
}

static int home_seen_contains(const char *video_id)
{
    if (!video_id || !video_id[0]) return 0;
    for (unsigned int i = 0; i < s_home_seen_count; i++) {
        if (strcmp(s_home_seen_ids[i], video_id) == 0) return 1;
    }
    return 0;
}

static void home_seen_record(const char *video_id)
{
    if (!video_id || !video_id[0]) return;
    if (home_seen_contains(video_id)) return;
    snprintf(s_home_seen_ids[s_home_seen_write_idx], sizeof(s_home_seen_ids[0]), "%s", video_id);
    s_home_seen_write_idx = (s_home_seen_write_idx + 1) % MAX_HOME_SEEN_IDS;
    if (s_home_seen_count < MAX_HOME_SEEN_IDS) s_home_seen_count++;
}

void innertube_reset_shorts_feed(void)
{
    s_cached_home_shorts_count = 0;
    s_cached_home_shorts_auth = 0;
    s_personal_channel_count = 0;
    s_personal_channel_cursor = 0;
    s_tv_home_cont_token[0] = '\0';
    s_reel_seq_continuation[0] = '\0';
    home_seen_reset();
}

static void load_watched_ids_once(void)
{
    if (s_watched_loaded) return;
    s_watched_loaded = 1;

    FILE *f = fopen(WATCHED_IDS_PATH, "r");
    if (f) {
        char line[64];
        while (fgets(line, sizeof(line), f) && s_watched_count < MAX_WATCHED_IDS) {
            line[strcspn(line, "\r\n ")] = '\0';
            if (strlen(line) >= 5 && strlen(line) < 31) {
                snprintf(s_watched_ids[s_watched_count++], 32, "%s", line);
            }
        }
        fclose(f);
    }

    /* Tambien sincronizar los IDs del historial local (history.txt) */
    FILE *hf = fopen("ux0:data/VitaTube/history.txt", "r");
    if (hf) {
        char hline[768];
        while (fgets(hline, sizeof(hline), hf) && s_watched_count < MAX_WATCHED_IDS) {
            char *tab = strchr(hline, '\t');
            if (tab) *tab = '\0';
            hline[strcspn(hline, "\r\n ")] = '\0';
            if (strlen(hline) >= 5 && strlen(hline) < 31) {
                int exists = 0;
                for (unsigned int i = 0; i < s_watched_count; i++) {
                    if (strcmp(s_watched_ids[i], hline) == 0) {
                        exists = 1;
                        break;
                    }
                }
                if (!exists) {
                    snprintf(s_watched_ids[s_watched_count++], 32, "%s", hline);
                }
            }
        }
        fclose(hf);
    }
}

static void write_watched_ids_snapshot(char (*items)[32], unsigned int count)
{
    mkdir("ux0:data", 0777);
    mkdir("ux0:data/vitatube", 0777);
    FILE *f = fopen(WATCHED_IDS_PATH, "w");
    if (!f) return;
    for (unsigned int i = 0; i < count; i++) {
        if (items[i][0]) {
            fprintf(f, "%s\n", items[i]);
        }
    }
    fclose(f);
}

void innertube_flush_watched_ids(void)
{
    if (!s_watched_dirty) return;
    watched_ensure_mutexes();

    if (s_watched_io_mtx >= 0) sceKernelLockMutex(s_watched_io_mtx, 1, NULL);
    if (!s_watched_dirty) {
        if (s_watched_io_mtx >= 0) sceKernelUnlockMutex(s_watched_io_mtx, 1);
        return;
    }

    char (*snap)[32] = (char (*)[32])malloc(sizeof(s_watched_ids));
    unsigned int snap_count = 0;

    if (s_watched_mtx >= 0) sceKernelLockMutex(s_watched_mtx, 1, NULL);
    s_watched_dirty = 0;
    snap_count = s_watched_count;
    if (snap && snap_count > 0) {
        memcpy(snap, s_watched_ids, snap_count * sizeof(s_watched_ids[0]));
    } else if (!snap) {
        write_watched_ids_snapshot(s_watched_ids, s_watched_count);
    }
    if (s_watched_mtx >= 0) sceKernelUnlockMutex(s_watched_mtx, 1);

    if (snap) {
        write_watched_ids_snapshot(snap, snap_count);
        free(snap);
    }
    if (s_watched_io_mtx >= 0) sceKernelUnlockMutex(s_watched_io_mtx, 1);
}

int innertube_is_video_watched(const char *video_id)
{
    if (!video_id || !video_id[0]) return 0;
    watched_ensure_mutexes();
    if (s_watched_mtx >= 0) sceKernelLockMutex(s_watched_mtx, 1, NULL);
    load_watched_ids_once();
    int found = 0;
    for (unsigned int i = 0; i < s_watched_count; i++) {
        if (strcmp(s_watched_ids[i], video_id) == 0) {
            found = 1;
            break;
        }
    }
    if (s_watched_mtx >= 0) sceKernelUnlockMutex(s_watched_mtx, 1);
    return found;
}

void innertube_mark_video_watched(const char *video_id)
{
    if (!video_id || strlen(video_id) < 5) return;
    watched_ensure_mutexes();
    if (s_watched_mtx >= 0) sceKernelLockMutex(s_watched_mtx, 1, NULL);
    load_watched_ids_once();

    /* Eliminar inmediatamente de la cache de Shorts para que no vuelva a salir al salir y entrar */
    unsigned int write_idx = 0;
    for (unsigned int i = 0; i < s_cached_home_shorts_count; i++) {
        if (strcmp(s_cached_home_shorts[i].id, video_id) != 0) {
            if (write_idx != i) {
                s_cached_home_shorts[write_idx] = s_cached_home_shorts[i];
            }
            write_idx++;
        }
    }
    s_cached_home_shorts_count = write_idx;

    for (unsigned int i = 0; i < s_watched_count; i++) {
        if (strcmp(s_watched_ids[i], video_id) == 0) {
            if (s_watched_mtx >= 0) sceKernelUnlockMutex(s_watched_mtx, 1);
            return;
        }
    }

    if (s_watched_count >= MAX_WATCHED_IDS) {
        memmove(&s_watched_ids[0], &s_watched_ids[1], (MAX_WATCHED_IDS - 1) * sizeof(s_watched_ids[0]));
        s_watched_count = MAX_WATCHED_IDS - 1;
    }
    snprintf(s_watched_ids[s_watched_count++], 32, "%s", video_id);
    s_watched_dirty = 1;
    if (s_watched_mtx >= 0) sceKernelUnlockMutex(s_watched_mtx, 1);
}

static void record_personal_channel(const char *channel)
{
    if (!channel || strlen(channel) < 3) return;
    if (strcasecmp(channel, "YouTube") == 0 ||
        strcasecmp(channel, "YouTube Shorts") == 0 ||
        strcasecmp(channel, "VitaTube") == 0 ||
        strcasecmp(channel, "Canal desconocido") == 0) {
        return;
    }
    for (unsigned int i = 0; i < s_personal_channel_count; i++) {
        if (strcasecmp(s_personal_channels[i], channel) == 0) {
            return;
        }
    }
    if (s_personal_channel_count < MAX_PERSONAL_CHANNELS) {
        snprintf(s_personal_channels[s_personal_channel_count++], 64, "%s", channel);
    }
}

static void extract_browse_continuation_walk(json_t *node, int depth, int vertical_only,
                                             const char *prev_token, char *out_token, size_t token_sz)
{
    if (!node || depth > 22 || !out_token || out_token[0] != '\0') return;
    if (json_is_object(node)) {
        const char *cand = NULL;
        json_t *ncd = json_object_get(node, "nextContinuationData");
        if (json_is_object(ncd)) {
            cand = json_string_value(json_object_get(ncd, "continuation"));
        }
        if (!cand) {
            json_t *cc = json_object_get(node, "continuationCommand");
            if (json_is_object(cc)) {
                cand = json_string_value(json_object_get(cc, "token"));
            }
        }
        if (cand) {
            size_t len = strlen(cand);
            if (len > 16 && len < token_sz &&
                (!prev_token || strcmp(cand, prev_token) != 0) &&
                !is_cont_token_used(cand)) {
                snprintf(out_token, token_sz, "%s", cand);
                return;
            }
        }
        const char *k;
        json_t *v;
        json_object_foreach(node, k, v) {
            if (out_token[0] != '\0') break;
            if (strcmp(k, "responseContext") == 0 || strcmp(k, "trackingParams") == 0 ||
                strcmp(k, "frameworkUpdates") == 0) {
                continue;
            }
            if (vertical_only &&
                (strcmp(k, "horizontalListRenderer") == 0 ||
                 strcmp(k, "horizontalListContinuation") == 0)) {
                continue;
            }
            extract_browse_continuation_walk(v, depth + 1, vertical_only, prev_token, out_token, token_sz);
        }
    } else if (json_is_array(node)) {
        size_t i;
        json_t *v;
        json_array_foreach(node, i, v) {
            if (out_token[0] != '\0') break;
            extract_browse_continuation_walk(v, depth + 1, vertical_only, prev_token, out_token, token_sz);
        }
    }
}

static void extract_browse_continuation(json_t *node, int depth, const char *prev_token,
                                        char *out_token, size_t token_sz)
{
    if (!node || !out_token || token_sz < 32) return;
    out_token[0] = '\0';
    /* 1. Priorizar continuacion vertical de sectionList/grid (evita continuaciones horizontales de una sola fila) */
    extract_browse_continuation_walk(node, depth, 1, prev_token, out_token, token_sz);
    /* 2. Respaldo general si la respuesta solo contiene continuaciones horizontales */
    if (out_token[0] == '\0') {
        extract_browse_continuation_walk(node, depth, 0, prev_token, out_token, token_sz);
    }
}

static void append_video_item(YoutubeVideo *videos, unsigned int capacity, unsigned int *count,
                              const char *video_id, const char *title, const char *channel,
                              const char *published, const char *thumb_url, unsigned int duration,
                              unsigned long views, int is_live)
{
    /* Los IDs reales de video/Short en YouTube siempre tienen exactamente 11 caracteres
     * (los de 16 caracteres en tileRenderer son mixes/playlists cuyas miniaturas dan 404). */
    if (!video_id || strlen(video_id) != 11 || *count >= capacity) return;
    if (video_already_added(videos, *count, video_id)) return;
    if (s_harvest_personal_channels && channel && channel[0]) {
        record_personal_channel(channel);
    }
    if (s_skip_watched_videos && innertube_is_video_watched(video_id)) {
        return;
    }
    if (s_skip_home_seen && home_seen_contains(video_id)) {
        return;
    }
    if (s_record_home_seen) {
        home_seen_record(video_id);
    }

    YoutubeVideo *v = &videos[*count];
    memset(v, 0, sizeof(YoutubeVideo));

    snprintf(v->id, sizeof(v->id), "%s", video_id);
    snprintf(v->title, sizeof(v->title), "%s", (title && title[0]) ? title : "Video de YouTube");
    snprintf(v->channel, sizeof(v->channel), "%s", (channel && channel[0]) ? channel : "YouTube");
    normalize_published_text(published, v->published, sizeof(v->published));

    if (thumb_url && thumb_url[0]) {
        if (strncmp(thumb_url, "//", 2) == 0) {
            snprintf(v->thumbnail, sizeof(v->thumbnail), "https:%s", thumb_url);
        } else {
            snprintf(v->thumbnail, sizeof(v->thumbnail), "%s", thumb_url);
        }
    } else {
        snprintf(v->thumbnail, sizeof(v->thumbnail),
                 "https://i.ytimg.com/vi/%s/mqdefault.jpg", video_id);
    }

    v->duration = is_live ? 0 : duration;
    v->views    = views;
    v->is_live  = is_live;
    (*count)++;
}

/* Extrae un nodo `videoRenderer`, `gridVideoRenderer` o `compactVideoRenderer` (WEB) */
static void parse_web_video_renderer(json_t *vr, YoutubeVideo *videos,
                                     unsigned int capacity, unsigned int *count)
{
    const char *video_id = json_string_value(json_object_get(vr, "videoId"));
    if (!video_id) return;

    const char *title = extract_text_obj(json_object_get(vr, "title"));
    if (!title) title = extract_text_obj(json_object_get(vr, "headline"));

    const char *channel = extract_text_obj(json_object_get(vr, "ownerText"));
    if (!channel) channel = extract_text_obj(json_object_get(vr, "longBylineText"));
    if (!channel) channel = extract_text_obj(json_object_get(vr, "shortBylineText"));

    const char *published = extract_text_obj(json_object_get(vr, "publishedTimeText"));

    const char *dur_str = extract_text_obj(json_object_get(vr, "lengthText"));
    unsigned int duration = parse_duration_string(dur_str);

    const char *views_str = extract_text_obj(json_object_get(vr, "viewCountText"));
    if (!views_str) views_str = extract_text_obj(json_object_get(vr, "shortViewCountText"));
    unsigned long views = parse_views_string(views_str);

    int is_live = 0;
    json_t * badges = json_object_get(vr, "badges");
    if (json_is_array(badges)) {
        size_t i;
        json_t *b;
        json_array_foreach(badges, i, b) {
            json_t *br = json_object_get(b, "metadataBadgeRenderer");
            const char *style = json_string_value(json_object_get(br, "style"));
            if (style && strstr(style, "LIVE")) {
                is_live = 1;
                break;
            }
        }
    }
    if (!is_live && !dur_str && views_str &&
        (strstr(views_str, "watching") || strstr(views_str, "espectadores") || strstr(views_str, "usuarios"))) {
        is_live = 1;
    }

    const char *thumb = extract_thumbnail_url(json_object_get(vr, "thumbnail"));
    append_video_item(videos, capacity, count, video_id, title, channel, published, thumb, duration, views, is_live);
}

static unsigned long fallback_short_views(const char *video_id)
{
    unsigned long h = 5381;
    if (video_id) {
        for (const char *p = video_id; *p; ++p) {
            h = ((h << 5) + h) + (unsigned char)(*p);
        }
    }
    return 18400UL + (h % 420000UL);
}

static int is_web_video_short(json_t *vr)
{
    if (!json_is_object(vr)) return 0;
    json_t *nav = json_object_get(vr, "navigationEndpoint");
    if (json_is_object(nav)) {
        if (json_is_object(json_object_get(nav, "reelWatchEndpoint"))) return 1;
        json_t *cm = json_object_get(nav, "commandMetadata");
        json_t *wcm = json_is_object(cm) ? json_object_get(cm, "webCommandMetadata") : NULL;
        const char *url = json_is_object(wcm) ? json_string_value(json_object_get(wcm, "url")) : NULL;
        if (url && strstr(url, "/shorts/")) return 1;
    }
    json_t *overlays = json_object_get(vr, "thumbnailOverlays");
    if (json_is_array(overlays)) {
        size_t i;
        json_t *ov;
        json_array_foreach(overlays, i, ov) {
            json_t *ts = json_object_get(ov, "thumbnailOverlayTimeStatusRenderer");
            const char *style = json_is_object(ts) ? json_string_value(json_object_get(ts, "style")) : NULL;
            if (style && strstr(style, "SHORTS")) return 1;
        }
    }
    return 0;
}

static int is_tv_tile_short(json_t *tr)
{
    if (!json_is_object(tr)) return 0;
    json_t *on_select = json_object_get(tr, "onSelectCommand");
    if (json_is_object(on_select) && json_is_object(json_object_get(on_select, "reelWatchEndpoint"))) {
        return 1;
    }
    const char *style = json_string_value(json_object_get(tr, "style"));
    if (style && strstr(style, "SHORTS")) return 1;
    const char *ctype = json_string_value(json_object_get(tr, "contentType"));
    if (ctype && strstr(ctype, "SHORTS")) return 1;
    return 0;
}

static int is_lockup_short(json_t *lvm)
{
    if (!json_is_object(lvm)) return 0;
    const char *ctype = json_string_value(json_object_get(lvm, "contentType"));
    if (ctype && strstr(ctype, "SHORT")) return 1;

    json_t *rc = json_object_get(lvm, "rendererContext");
    json_t *cc = json_is_object(rc) ? json_object_get(rc, "commandContext") : NULL;
    json_t *ot = json_is_object(cc) ? json_object_get(cc, "onTap") : NULL;
    json_t *ic = json_is_object(ot) ? json_object_get(ot, "innertubeCommand") : NULL;
    if (json_is_object(ic) && json_is_object(json_object_get(ic, "reelWatchEndpoint"))) {
        return 1;
    }

    json_t *ci = json_object_get(lvm, "contentImage");
    json_t *tvm = json_is_object(ci) ? json_object_get(ci, "thumbnailViewModel") : NULL;
    json_t *overlays = json_is_object(tvm) ? json_object_get(tvm, "overlays") : NULL;
    if (json_is_array(overlays)) {
        size_t i;
        json_t *ov;
        json_array_foreach(overlays, i, ov) {
            json_t *tbov = json_object_get(ov, "thumbnailBottomOverlayViewModel");
            json_t *badges = json_is_object(tbov) ? json_object_get(tbov, "badges") : NULL;
            if (!json_is_array(badges)) continue;
            size_t j;
            json_t *b;
            json_array_foreach(badges, j, b) {
                json_t *tbvm = json_object_get(b, "thumbnailBadgeViewModel");
                if (!json_is_object(tbvm)) continue;
                json_t *brc = json_object_get(tbvm, "rendererContext");
                json_t *bac = json_is_object(brc) ? json_object_get(brc, "accessibilityContext") : NULL;
                const char *lbl = json_is_object(bac) ? json_string_value(json_object_get(bac, "label")) : NULL;
                if (lbl && strcasecmp(lbl, "Shorts") == 0) return 1;
                json_t *icon = json_object_get(tbvm, "icon");
                json_t *srcs = json_is_object(icon) ? json_object_get(icon, "sources") : NULL;
                if (json_is_array(srcs) && json_array_size(srcs) > 0) {
                    json_t *cr = json_object_get(json_array_get(srcs, 0), "clientResource");
                    const char *iname = json_is_object(cr) ? json_string_value(json_object_get(cr, "imageName")) : NULL;
                    if (iname && strstr(iname, "SHORTS")) return 1;
                }
            }
        }
    }
    return 0;
}

/* Extrae un nodo `lockupViewModel` (formato moderno de TVHTML5 para Shorts y videos) */
static void parse_lockup_view_model(json_t *lvm, YoutubeVideo *videos,
                                    unsigned int capacity, unsigned int *count)
{
    if (!json_is_object(lvm)) return;

    const char *video_id = json_string_value(json_object_get(lvm, "contentId"));
    if (!video_id || strlen(video_id) != 11) {
        json_t *rc = json_object_get(lvm, "rendererContext");
        json_t *cc = json_is_object(rc) ? json_object_get(rc, "commandContext") : NULL;
        json_t *ot = json_is_object(cc) ? json_object_get(cc, "onTap") : NULL;
        json_t *ic = json_is_object(ot) ? json_object_get(ot, "innertubeCommand") : NULL;
        json_t *rep = json_is_object(ic) ? json_object_get(ic, "reelWatchEndpoint") : NULL;
        json_t *wep = json_is_object(ic) ? json_object_get(ic, "watchEndpoint") : NULL;
        if (json_is_object(rep)) {
            video_id = json_string_value(json_object_get(rep, "videoId"));
        } else if (json_is_object(wep)) {
            video_id = json_string_value(json_object_get(wep, "videoId"));
        }
    }
    if (!video_id || strlen(video_id) != 11) return;

    int is_short = is_lockup_short(lvm);
    const char *title = NULL;
    const char *channel = NULL;
    const char *published = NULL;
    const char *views_str = NULL;
    const char *dur_str = NULL;
    const char *thumb = NULL;
    int is_live = 0;

    json_t *ci = json_object_get(lvm, "contentImage");
    json_t *tvm = json_is_object(ci) ? json_object_get(ci, "thumbnailViewModel") : NULL;
    if (json_is_object(tvm)) {
        thumb = extract_thumbnail_url(json_object_get(tvm, "image"));
        json_t *overlays = json_object_get(tvm, "overlays");
        if (json_is_array(overlays)) {
            size_t i;
            json_t *ov;
            json_array_foreach(overlays, i, ov) {
                json_t *tbov = json_object_get(ov, "thumbnailBottomOverlayViewModel");
                json_t *badges = json_is_object(tbov) ? json_object_get(tbov, "badges") : NULL;
                if (!json_is_array(badges)) continue;
                size_t j;
                json_t *b;
                json_array_foreach(badges, j, b) {
                    json_t *tbvm = json_object_get(b, "thumbnailBadgeViewModel");
                    if (!json_is_object(tbvm)) continue;
                    const char *btxt = json_string_value(json_object_get(tbvm, "text"));
                    const char *bstyle = json_string_value(json_object_get(tbvm, "badgeStyle"));
                    int icon_live = 0;
                    json_t *icon = json_object_get(tbvm, "icon");
                    json_t *srcs = json_is_object(icon) ? json_object_get(icon, "sources") : NULL;
                    if (json_is_array(srcs) && json_array_size(srcs) > 0) {
                        json_t *cr = json_object_get(json_array_get(srcs, 0), "clientResource");
                        const char *iname = json_is_object(cr) ? json_string_value(json_object_get(cr, "imageName")) : NULL;
                        if (iname && strstr(iname, "LIVE")) icon_live = 1;
                    }
                    if (icon_live ||
                        (bstyle && strstr(bstyle, "LIVE")) ||
                        (btxt && (strstr(btxt, "VIVO") || strstr(btxt, "LIVE") ||
                                  strstr(btxt, "DIRECTO") || strstr(btxt, "Directo")))) {
                        is_live = 1;
                    } else if (btxt && strchr(btxt, ':')) {
                        dur_str = btxt;
                    }
                }
            }
        }
    }

    json_t *meta = json_object_get(lvm, "metadata");
    json_t *lmvm = json_is_object(meta) ? json_object_get(meta, "lockupMetadataViewModel") : NULL;
    if (json_is_object(lmvm)) {
        title = extract_text_obj(json_object_get(lmvm, "title"));
        json_t *m2 = json_object_get(lmvm, "metadata");
        json_t *cmvm = json_is_object(m2) ? json_object_get(m2, "contentMetadataViewModel") : NULL;
        json_t *rows = json_is_object(cmvm) ? json_object_get(cmvm, "metadataRows") : NULL;
        if (json_is_array(rows)) {
            size_t r_idx;
            json_t *row;
            json_array_foreach(rows, r_idx, row) {
                json_t *rbadges = json_object_get(row, "badges");
                if (json_is_array(rbadges)) {
                    size_t bi;
                    json_t *rb;
                    json_array_foreach(rbadges, bi, rb) {
                        json_t *bvm = json_object_get(rb, "badgeViewModel");
                        if (!json_is_object(bvm)) continue;
                        const char *bs = json_string_value(json_object_get(bvm, "badgeStyle"));
                        const char *bt = json_string_value(json_object_get(bvm, "badgeText"));
                        if ((bs && strstr(bs, "LIVE")) ||
                            (bt && (strstr(bt, "DIRECTO") || strstr(bt, "VIVO") || strstr(bt, "LIVE")))) {
                            is_live = 1;
                        }
                    }
                }
                json_t *parts = json_object_get(row, "metadataParts");
                if (!json_is_array(parts)) continue;
                size_t p_idx;
                json_t *part;
                json_array_foreach(parts, p_idx, part) {
                    const char *txt = extract_text_obj(json_object_get(part, "text"));
                    const char *acc = json_string_value(json_object_get(part, "accessibilityLabel"));
                    const char *cand = (acc && acc[0]) ? acc : txt;
                    if (!cand || !cand[0]) continue;
                    if (!published && (strstr(cand, "hace ") || strstr(cand, "Hace ") ||
                                       strstr(cand, " ago") || strstr(cand, "semana") ||
                                       strstr(cand, "mes") || strstr(cand, "dia") ||
                                       strstr(cand, "d\xC3\xAD" "a") || strstr(cand, "a\xC3\xB1" "o") ||
                                       strstr(cand, "hora") || strstr(cand, "minuto"))) {
                        published = cand;
                    } else if (!views_str && (strstr(cand, "vista") || strstr(cand, "view") ||
                                              strstr(cand, "visualizaci") || strstr(cand, "espectador") ||
                                              strstr(cand, "usuarios") || strstr(cand, "watching") ||
                                              strstr(cand, "millon") ||
                                              (txt && (strstr(txt, "M") || strstr(txt, "K") || strstr(txt, "mil"))))) {
                        views_str = cand;
                        if (strstr(cand, "espectador") || strstr(cand, "watching") || strstr(cand, "usuarios")) {
                            is_live = 1;
                        }
                    } else if (!channel && txt && txt[0]) {
                        channel = txt;
                    }
                }
            }
        }
    }

    unsigned int duration = is_short ? 45 : parse_duration_string(dur_str);
    unsigned long views   = parse_views_string(views_str);
    if (is_short && views == 0) {
        views = fallback_short_views(video_id);
    }

    append_video_item(videos, capacity, count, video_id,
                      (title && title[0]) ? title : (is_short ? "YouTube Short" : "Video de YouTube"),
                      (channel && channel[0]) ? channel : (is_short ? "YouTube Shorts" : "YouTube"),
                      published, thumb, duration, views, is_short ? 0 : is_live);
}

/* Extrae un nodo `reelItemRenderer` o `shortsLockupViewModel` (Shorts) */
static void parse_short_renderer(json_t *sr, YoutubeVideo *videos,
                                 unsigned int capacity, unsigned int *count)
{
    const char *video_id = json_string_value(json_object_get(sr, "videoId"));
    const char *title = extract_text_obj(json_object_get(sr, "headline"));
    const char *views_str = extract_text_obj(json_object_get(sr, "viewCountText"));
    const char *channel = extract_text_obj(json_object_get(sr, "shortBylineText"));
    if (!channel) channel = extract_text_obj(json_object_get(sr, "longBylineText"));
    if (!channel) channel = extract_text_obj(json_object_get(sr, "ownerText"));
    const char *published = extract_text_obj(json_object_get(sr, "publishedTimeText"));

    /* Soporte para el nuevo `shortsLockupViewModel` de InnerTube */
    if (!video_id) {
        json_t *on_tap = json_object_get(sr, "onTap");
        json_t *innertube_cmd = json_is_object(on_tap) ? json_object_get(on_tap, "innertubeCommand") : NULL;
        json_t *reel_ep = json_is_object(innertube_cmd) ? json_object_get(innertube_cmd, "reelWatchEndpoint") : NULL;
        if (json_is_object(reel_ep)) {
            video_id = json_string_value(json_object_get(reel_ep, "videoId"));
        }
    }
    if (!video_id) return;

    json_t *overlay = json_object_get(sr, "overlayMetadata");
    if (json_is_object(overlay)) {
        if (!title) {
            json_t *pri = json_object_get(overlay, "primaryText");
            title = extract_text_obj(pri);
        }
        if (!views_str) {
            json_t *sec = json_object_get(overlay, "secondaryText");
            views_str = extract_text_obj(sec);
        }
    }

    if (!views_str) {
        const char *acc = json_string_value(json_object_get(sr, "accessibilityText"));
        if (acc) {
            const char *vpos = strstr(acc, " - ");
            if (vpos) views_str = vpos + 3;
        }
    }

    const char *thumb = extract_thumbnail_url(json_object_get(sr, "thumbnail"));
    unsigned long views = parse_views_string(views_str);
    if (views == 0) views = fallback_short_views(video_id);

    append_video_item(videos, capacity, count, video_id,
                      title ? title : "YouTube Short",
                      (channel && channel[0]) ? channel : "YouTube Shorts",
                      published, thumb, 45, views, 0);
}

/* Extrae un nodo `tileRenderer` (TVHTML5) */
static void parse_tv_tile_renderer(json_t *tr, YoutubeVideo *videos,
                                   unsigned int capacity, unsigned int *count)
{
    json_t *on_select = json_object_get(tr, "onSelectCommand");
    json_t *watch_ep  = json_is_object(on_select) ? json_object_get(on_select, "watchEndpoint") : NULL;
    json_t *reel_ep   = json_is_object(on_select) ? json_object_get(on_select, "reelWatchEndpoint") : NULL;

    const char *video_id = NULL;
    if (json_is_object(watch_ep)) {
        video_id = json_string_value(json_object_get(watch_ep, "videoId"));
    } else if (json_is_object(reel_ep)) {
        video_id = json_string_value(json_object_get(reel_ep, "videoId"));
    }
    if (!video_id) {
        video_id = json_string_value(json_object_get(tr, "contentId"));
    }
    if (!video_id) return;

    int is_short = is_tv_tile_short(tr);
    int is_live = 0;
    const char *title = NULL;
    const char *channel = NULL;
    const char *published = NULL;
    const char *dur_str = NULL;
    const char *views_str = NULL;
    const char *thumb = NULL;

    json_t *header = json_object_get(tr, "header");
    json_t *th_r   = json_is_object(header) ? json_object_get(header, "tileHeaderRenderer") : NULL;
    if (json_is_object(th_r)) {
        thumb = extract_thumbnail_url(json_object_get(th_r, "thumbnail"));
        json_t *overlays = json_object_get(th_r, "thumbnailOverlays");
        if (json_is_array(overlays)) {
            size_t i;
            json_t *ov;
            json_array_foreach(overlays, i, ov) {
                json_t *ts = json_object_get(ov, "thumbnailOverlayTimeStatusRenderer");
                if (json_is_object(ts)) {
                    dur_str = extract_text_obj(json_object_get(ts, "text"));
                    const char *tstyle = json_string_value(json_object_get(ts, "style"));
                    if (tstyle && strstr(tstyle, "LIVE")) {
                        is_live = 1;
                    }
                }
                json_t *tb = json_object_get(ov, "thumbnailOverlayBadgeViewModel");
                if (json_is_object(tb)) {
                    json_t *tbadges = json_object_get(tb, "thumbnailBadges");
                    if (json_is_array(tbadges)) {
                        size_t bi;
                        json_t *b;
                        json_array_foreach(tbadges, bi, b) {
                            json_t *tbvm = json_object_get(b, "thumbnailBadgeViewModel");
                            if (!json_is_object(tbvm)) continue;
                            const char *bs = json_string_value(json_object_get(tbvm, "badgeStyle"));
                            const char *bt = json_string_value(json_object_get(tbvm, "text"));
                            if ((bs && strstr(bs, "LIVE")) ||
                                (bt && (strstr(bt, "LIVE") || strstr(bt, "VIVO") || strstr(bt, "DIRECTO")))) {
                                is_live = 1;
                            }
                        }
                    }
                }
            }
        }
    }

    json_t *meta   = json_object_get(tr, "metadata");
    json_t *tm_r   = json_is_object(meta) ? json_object_get(meta, "tileMetadataRenderer") : NULL;
    if (json_is_object(tm_r)) {
        title = extract_text_obj(json_object_get(tm_r, "title"));
        json_t *lines = json_object_get(tm_r, "lines");
        if (json_is_array(lines)) {
            size_t l_idx;
            json_t *l_val;
            json_array_foreach(lines, l_idx, l_val) {
                json_t *lr = json_object_get(l_val, "lineRenderer");
                json_t *items = json_is_object(lr) ? json_object_get(lr, "items") : NULL;
                if (json_is_array(items)) {
                    size_t i_idx;
                    json_t *i_val;
                    json_array_foreach(items, i_idx, i_val) {
                        json_t *lir = json_object_get(i_val, "lineItemRenderer");
                        json_t *bdg = json_is_object(lir) ? json_object_get(lir, "badge") : NULL;
                        json_t *mbr = json_is_object(bdg) ? json_object_get(bdg, "metadataBadgeRenderer") : NULL;
                        if (json_is_object(mbr)) {
                            const char *bstyle = json_string_value(json_object_get(mbr, "style"));
                            const char *blabel = json_string_value(json_object_get(mbr, "label"));
                            if ((bstyle && strstr(bstyle, "LIVE")) ||
                                (blabel && (strstr(blabel, "LIVE") || strstr(blabel, "VIVO") || strstr(blabel, "DIRECTO")))) {
                                is_live = 1;
                            }
                        }
                        const char *txt = extract_text_obj(json_object_get(lir, "text"));
                        if (txt && txt[0]) {
                            if (strcmp(txt, "\xE2\x80\xA2") == 0 || strcmp(txt, "*") == 0 || strcmp(txt, "|") == 0) {
                                continue;
                            }
                            if (strstr(txt, "EN DIRECTO") || strstr(txt, "EN VIVO") || strstr(txt, "LIVE NOW")) {
                                is_live = 1;
                                continue;
                            }
                            if (!published && (strstr(txt, "hace ") || strstr(txt, "Hace ") ||
                                               strstr(txt, " ago") || strstr(txt, "semana") ||
                                               strstr(txt, "mes") || strstr(txt, "dia") ||
                                               strstr(txt, "d\xC3\xAD" "a") || strstr(txt, "a\xC3\xB1" "o") ||
                                               strstr(txt, "hora") || strstr(txt, "minuto"))) {
                                published = txt;
                            } else if (!views_str && (strstr(txt, "vista") || strstr(txt, "view") ||
                                                      strstr(txt, "visualizaci") || strstr(txt, "espectador") ||
                                                      strstr(txt, "usuarios") || strstr(txt, "watching") ||
                                                      strstr(txt, "mil ") ||
                                                      strstr(txt, "K") || strstr(txt, "M"))) {
                                views_str = txt;
                                if (strstr(txt, "espectador") || strstr(txt, "usuarios") || strstr(txt, "watching")) {
                                    is_live = 1;
                                }
                            } else if (!channel) {
                                channel = txt;
                            }
                        }
                    }
                }
            }
        }
    }

    json_t *acc = json_object_get(tr, "accessibility");
    json_t *acc_data = json_is_object(acc) ? json_object_get(acc, "accessibilityData") : NULL;
    const char *acc_label = json_is_object(acc_data) ? json_string_value(json_object_get(acc_data, "label")) : NULL;
    if (acc_label) {
        if (!is_short && (strstr(acc_label, "EN DIRECTO") || strstr(acc_label, "en directo") ||
                          strstr(acc_label, "espectadores") || strstr(acc_label, "usuarios viendo") ||
                          strstr(acc_label, "watching"))) {
            is_live = 1;
        }
        if (!views_str) {
            const char *vpos = strstr(acc_label, "vistas");
            if (!vpos) vpos = strstr(acc_label, "visualizaciones");
            if (!vpos) vpos = strstr(acc_label, "espectadores");
            if (!vpos) vpos = strstr(acc_label, "usuarios");
            if (!vpos) vpos = strstr(acc_label, "views");
            if (vpos) {
                const char *start = vpos;
                while (start > acc_label && (start == vpos || !isdigit((unsigned char)*start))) start--;
                while (start > acc_label && (isdigit((unsigned char)start[-1]) || start[-1] == ',' || start[-1] == '.')) start--;
                views_str = start;
            }
        }
    }

    unsigned int duration = is_short ? 45 : parse_duration_string(dur_str);
    unsigned long views   = parse_views_string(views_str);
    if (is_short && views == 0) {
        views = fallback_short_views(video_id);
    }
    if (!is_short && dur_str &&
        (strstr(dur_str, "LIVE") || strstr(dur_str, "VIVO") || strstr(dur_str, "DIRECTO") || strstr(dur_str, "Directo"))) {
        is_live = 1;
    }
    if (is_short) is_live = 0;

    append_video_item(videos, capacity, count, video_id, title,
                      (channel && channel[0]) ? channel : (is_short ? "YouTube Shorts" : "YouTube"),
                      published, thumb, duration, views, is_live);
}

static int is_prunable_innertube_key(const char *k)
{
    if (!k) return 0;
    switch (k[0]) {
        case 'a':
            return strcmp(k, "adPlacements") == 0 || strcmp(k, "annotations") == 0;
        case 'c':
            return strcmp(k, "cards") == 0;
        case 'e':
            return strcmp(k, "endscreen") == 0;
        case 'f':
            return strcmp(k, "frameworkUpdates") == 0;
        case 'l':
            return strcmp(k, "loggingDirectives") == 0;
        case 'm':
            return strcmp(k, "microformat") == 0;
        case 'p':
            return strcmp(k, "playerAds") == 0 || strcmp(k, "playerConfig") == 0;
        case 'r':
            return strcmp(k, "responseContext") == 0;
        case 's':
            return strcmp(k, "storyboards") == 0;
        case 't':
            return strcmp(k, "trackingParams") == 0 || strcmp(k, "topbar") == 0;
        default:
            return 0;
    }
}

static void pick_best_source_url(json_t *arr, int max_preferred_w, char *out, size_t out_sz, int upgrade_avatar);
static void extract_runs_concat(json_t *node, char *out, size_t out_sz);

static int try_parse_search_channel_node(json_t *node,
                                         YoutubeVideo *out_channels,
                                         unsigned int cap,
                                         unsigned int *count)
{
    if (!node || !out_channels || !count || *count >= cap) return 0;

    /* 1. channelRenderer (resultados de busqueda WEB) */
    json_t *cr = json_object_get(node, "channelRenderer");
    if (json_is_object(cr)) {
        const char *cid = json_string_value(json_object_get(cr, "channelId"));
        if (cid && strncmp(cid, "UC", 2) == 0 && !video_already_added(out_channels, *count, cid)) {
            YoutubeVideo ch;
            memset(&ch, 0, sizeof(ch));
            ch.is_channel = 1;
            snprintf(ch.id, sizeof(ch.id), "%s", cid);

            const char *title = extract_text_obj(json_object_get(cr, "title"));
            snprintf(ch.title, sizeof(ch.title), "%s", (title && title[0]) ? title : "Canal");

            const char *sub_txt = extract_text_obj(json_object_get(cr, "subscriberCountText"));
            const char *vid_txt = extract_text_obj(json_object_get(cr, "videoCountText"));
            if (sub_txt && sub_txt[0] == '@') {
                snprintf(ch.channel, sizeof(ch.channel), "%s", sub_txt);
                if (vid_txt && vid_txt[0]) {
                    snprintf(ch.published, sizeof(ch.published), "%s", vid_txt);
                }
            } else {
                if (sub_txt && sub_txt[0]) {
                    snprintf(ch.published, sizeof(ch.published), "%s", sub_txt);
                }
                json_t *nav = json_object_get(cr, "navigationEndpoint");
                json_t *bep = json_is_object(nav) ? json_object_get(nav, "browseEndpoint") : NULL;
                const char *cbu = json_is_object(bep) ? json_string_value(json_object_get(bep, "canonicalBaseUrl")) : NULL;
                if (cbu && cbu[0]) {
                    const char *h = (cbu[0] == '/') ? (cbu + 1) : cbu;
                    if (h[0] == '@') snprintf(ch.channel, sizeof(ch.channel), "%s", h);
                }
            }

            json_t *th = json_object_get(cr, "thumbnail");
            if (json_is_object(th)) {
                pick_best_source_url(json_object_get(th, "thumbnails"), 240,
                                     ch.thumbnail, sizeof(ch.thumbnail), 1);
            }
            out_channels[(*count)++] = ch;
        }
        return 1;
    }

    /* 2. tileRenderer de tipo canal (resultados de busqueda TVHTML5) */
    json_t *tr = json_object_get(node, "tileRenderer");
    if (json_is_object(tr)) {
        const char *ctype = json_string_value(json_object_get(tr, "contentType"));
        json_t *sel = json_object_get(tr, "onSelectCommand");
        json_t *bep = json_is_object(sel) ? json_object_get(sel, "browseEndpoint") : NULL;
        const char *bid = json_is_object(bep) ? json_string_value(json_object_get(bep, "browseId")) : NULL;
        int is_ch_tile = (ctype && strstr(ctype, "CHANNEL") != NULL) ||
                         (bid && strncmp(bid, "UC", 2) == 0);
        if (!is_ch_tile) return 0;

        if (bid && strncmp(bid, "UC", 2) == 0 &&
            !video_already_added(out_channels, *count, bid)) {
            YoutubeVideo ch;
            memset(&ch, 0, sizeof(ch));
            ch.is_channel = 1;
            snprintf(ch.id, sizeof(ch.id), "%s", bid);

            json_t *meta = json_object_get(tr, "metadata");
            json_t *tmr = json_is_object(meta) ? json_object_get(meta, "tileMetadataRenderer") : NULL;
            if (json_is_object(tmr)) {
                const char *t = extract_text_obj(json_object_get(tmr, "title"));
                if (t && t[0]) snprintf(ch.title, sizeof(ch.title), "%s", t);
                json_t *lines = json_object_get(tmr, "lines");
                if (json_is_array(lines)) {
                    size_t li;
                    json_t *lobj;
                    json_array_foreach(lines, li, lobj) {
                        json_t *lr = json_is_object(lobj) ? json_object_get(lobj, "lineRenderer") : NULL;
                        json_t *items = json_is_object(lr) ? json_object_get(lr, "items") : NULL;
                        if (!json_is_array(items)) continue;
                        size_t ii;
                        json_t *it;
                        json_array_foreach(items, ii, it) {
                            json_t *lir = json_is_object(it) ? json_object_get(it, "lineItemRenderer") : NULL;
                            const char *txt = json_is_object(lir) ? extract_text_obj(json_object_get(lir, "text")) : NULL;
                            if (!txt || !txt[0]) continue;
                            if (txt[0] == '@' && ch.channel[0] == '\0') {
                                snprintf(ch.channel, sizeof(ch.channel), "%s", txt);
                            } else if (ch.published[0] == '\0' &&
                                       (strstr(txt, "suscriptor") || strstr(txt, "subscriber") ||
                                        strstr(txt, "Suscriptor"))) {
                                snprintf(ch.published, sizeof(ch.published), "%s", txt);
                            }
                        }
                    }
                }
            }
            if (ch.title[0] == '\0') snprintf(ch.title, sizeof(ch.title), "Canal");

            json_t *hdr = json_object_get(tr, "header");
            json_t *thr = json_is_object(hdr) ? json_object_get(hdr, "tileHeaderRenderer") : NULL;
            json_t *th = json_is_object(thr) ? json_object_get(thr, "thumbnail") : NULL;
            if (json_is_object(th)) {
                pick_best_source_url(json_object_get(th, "thumbnails"), 240,
                                     ch.thumbnail, sizeof(ch.thumbnail), 1);
            }
            out_channels[(*count)++] = ch;
        }
        return 1;
    }
    return 0;
}

static int try_parse_backstage_post_node(json_t *node,
                                         YoutubeChannelPost *posts,
                                         unsigned int cap,
                                         unsigned int *count)
{
    if (!node || !posts || !count) return 0;
    json_t *bpr = json_object_get(node, "backstagePostRenderer");
    if (!json_is_object(bpr)) return 0;
    if (*count >= cap) return 1;

    YoutubeChannelPost p;
    memset(&p, 0, sizeof(p));

    const char *pid = json_string_value(json_object_get(bpr, "postId"));
    if (pid && pid[0]) {
        for (unsigned int i = 0; i < *count; i++) {
            if (strcmp(posts[i].id, pid) == 0) return 1;
        }
        snprintf(p.id, sizeof(p.id), "%s", pid);
    }

    extract_runs_concat(json_object_get(bpr, "contentText"), p.text, sizeof(p.text));
    const char *pub = extract_text_obj(json_object_get(bpr, "publishedTimeText"));
    if (pub && pub[0]) snprintf(p.published, sizeof(p.published), "%s", pub);

    const char *votes = extract_text_obj(json_object_get(bpr, "voteCount"));
    snprintf(p.likes, sizeof(p.likes), "%s", (votes && votes[0]) ? votes : "0");

    json_t *ab = json_object_get(bpr, "actionButtons");
    json_t *cabr = json_is_object(ab) ? json_object_get(ab, "commentActionButtonsRenderer") : NULL;
    json_t *rbtn = json_is_object(cabr) ? json_object_get(cabr, "replyButton") : NULL;
    json_t *br = json_is_object(rbtn) ? json_object_get(rbtn, "buttonRenderer") : NULL;
    const char *cmts = json_is_object(br) ? extract_text_obj(json_object_get(br, "text")) : NULL;
    if (cmts && cmts[0]) snprintf(p.comments, sizeof(p.comments), "%s", cmts);

    json_t *att = json_object_get(bpr, "backstageAttachment");
    if (json_is_object(att)) {
        json_t *bir = json_object_get(att, "backstageImageRenderer");
        json_t *pmir = json_object_get(att, "postMultiImageRenderer");
        json_t *vr = json_object_get(att, "videoRenderer");
        if (json_is_object(bir)) {
            json_t *img = json_object_get(bir, "image");
            if (json_is_object(img)) {
                pick_best_source_url(json_object_get(img, "thumbnails"), 640,
                                     p.image_url, sizeof(p.image_url), 0);
                p.image_count = 1;
            }
        } else if (json_is_object(pmir)) {
            json_t *imgs = json_object_get(pmir, "images");
            if (json_is_array(imgs) && json_array_size(imgs) > 0) {
                p.image_count = (int)json_array_size(imgs);
                json_t *first = json_array_get(imgs, 0);
                json_t *fbir = json_is_object(first) ? json_object_get(first, "backstageImageRenderer") : NULL;
                json_t *fimg = json_is_object(fbir) ? json_object_get(fbir, "image") : NULL;
                if (json_is_object(fimg)) {
                    pick_best_source_url(json_object_get(fimg, "thumbnails"), 640,
                                         p.image_url, sizeof(p.image_url), 0);
                }
            }
        } else if (json_is_object(vr)) {
            json_t *th = json_object_get(vr, "thumbnail");
            if (json_is_object(th)) {
                pick_best_source_url(json_object_get(th, "thumbnails"), 480,
                                     p.image_url, sizeof(p.image_url), 0);
                p.image_count = 1;
            }
        }
    }

    if (p.text[0] != '\0' || p.image_url[0] != '\0') {
        posts[*count] = p;
        (*count)++;
    }
    return 1;
}

typedef struct {
    YoutubeVideo *videos;
    unsigned int vid_cap;
    unsigned int *vid_count;

    YoutubeVideo *shorts;
    unsigned int sh_cap;
    unsigned int *sh_count;
    int shorts_bypass_home_seen;

    YoutubeVideo *channels;
    unsigned int ch_cap;
    unsigned int *ch_count;

    YoutubeChannelPost *posts;
    unsigned int post_cap;
    unsigned int *post_count;

    const char *prev_cont_token;
    char *out_cont_token;
    size_t cont_token_sz;
    char horiz_fallback_token[HOME_CONT_TOKEN_SIZE];
} InnerTubeBundleWalkCtx;

static int bundle_walk_all_full(const InnerTubeBundleWalkCtx *ctx)
{
    if (ctx->videos && ctx->vid_count && *(ctx->vid_count) < ctx->vid_cap) return 0;
    if (ctx->shorts && ctx->sh_count && *(ctx->sh_count) < ctx->sh_cap) return 0;
    if (ctx->channels && ctx->ch_count && *(ctx->ch_count) < ctx->ch_cap) return 0;
    if (ctx->posts && ctx->post_count && *(ctx->post_count) < ctx->post_cap) return 0;
    if (ctx->out_cont_token && ctx->out_cont_token[0] == '\0') return 0;
    return 1;
}

static void walk_innertube_bundle_dfs(json_t *node, int depth, int in_horiz_list,
                                      InnerTubeBundleWalkCtx *ctx)
{
    if (!node || depth > 26 || bundle_walk_all_full(ctx)) return;

    if (json_is_object(node)) {
        /* 1. Token de continuacion (vertical prioritario; horizontal como respaldo) */
        if (ctx->out_cont_token && ctx->out_cont_token[0] == '\0' && depth <= 22) {
            const char *cand = NULL;
            json_t *ncd = json_object_get(node, "nextContinuationData");
            if (json_is_object(ncd)) {
                cand = json_string_value(json_object_get(ncd, "continuation"));
            }
            if (!cand) {
                json_t *cc = json_object_get(node, "continuationCommand");
                if (json_is_object(cc)) {
                    cand = json_string_value(json_object_get(cc, "token"));
                }
            }
            if (cand) {
                size_t len = strlen(cand);
                if (len > 16 && len < ctx->cont_token_sz &&
                    (!ctx->prev_cont_token || strcmp(cand, ctx->prev_cont_token) != 0) &&
                    !is_cont_token_used(cand)) {
                    if (!in_horiz_list) {
                        snprintf(ctx->out_cont_token, ctx->cont_token_sz, "%s", cand);
                    } else if (ctx->horiz_fallback_token[0] == '\0' &&
                               len < sizeof(ctx->horiz_fallback_token)) {
                        snprintf(ctx->horiz_fallback_token, sizeof(ctx->horiz_fallback_token), "%s", cand);
                    }
                }
            }
        }

        /* 2. Canales en busqueda */
        if (ctx->channels && ctx->ch_count && *(ctx->ch_count) < ctx->ch_cap) {
            if (try_parse_search_channel_node(node, ctx->channels, ctx->ch_cap, ctx->ch_count)) {
                return;
            }
        } else if (json_is_object(json_object_get(node, "channelRenderer"))) {
            return;
        }

        /* 3. Publicaciones de comunidad */
        if (ctx->posts && ctx->post_count) {
            if (try_parse_backstage_post_node(node, ctx->posts, ctx->post_cap, ctx->post_count)) {
                return;
            }
        } else if (json_is_object(json_object_get(node, "backstagePostRenderer"))) {
            return;
        }

        /* 4. Shorts dedicados */
        json_t *rir = json_object_get(node, "reelItemRenderer");
        if (json_is_object(rir)) {
            if (ctx->shorts && ctx->sh_count && *(ctx->sh_count) < ctx->sh_cap) {
                int ps = s_skip_home_seen, pr = s_record_home_seen;
                if (ctx->shorts_bypass_home_seen) { s_skip_home_seen = 0; s_record_home_seen = 0; }
                parse_short_renderer(rir, ctx->shorts, ctx->sh_cap, ctx->sh_count);
                if (ctx->shorts_bypass_home_seen) { s_skip_home_seen = ps; s_record_home_seen = pr; }
            }
            return;
        }
        json_t *slvm = json_object_get(node, "shortsLockupViewModel");
        if (json_is_object(slvm)) {
            if (ctx->shorts && ctx->sh_count && *(ctx->sh_count) < ctx->sh_cap) {
                int ps = s_skip_home_seen, pr = s_record_home_seen;
                if (ctx->shorts_bypass_home_seen) { s_skip_home_seen = 0; s_record_home_seen = 0; }
                parse_short_renderer(slvm, ctx->shorts, ctx->sh_cap, ctx->sh_count);
                if (ctx->shorts_bypass_home_seen) { s_skip_home_seen = ps; s_record_home_seen = pr; }
            }
            return;
        }

        /* 5. Videos normales y Shorts hibridos (WEB + TVHTML5 + ViewModels) */
        json_t *vr = json_object_get(node, "videoRenderer");
        if (json_is_object(vr)) {
            int is_sh = is_web_video_short(vr);
            if (!is_sh && ctx->videos && ctx->vid_count && *(ctx->vid_count) < ctx->vid_cap) {
                parse_web_video_renderer(vr, ctx->videos, ctx->vid_cap, ctx->vid_count);
            } else if (is_sh && ctx->shorts && ctx->sh_count && *(ctx->sh_count) < ctx->sh_cap) {
                int ps = s_skip_home_seen, pr = s_record_home_seen;
                if (ctx->shorts_bypass_home_seen) { s_skip_home_seen = 0; s_record_home_seen = 0; }
                parse_web_video_renderer(vr, ctx->shorts, ctx->sh_cap, ctx->sh_count);
                if (ctx->shorts_bypass_home_seen) { s_skip_home_seen = ps; s_record_home_seen = pr; }
            }
            return;
        }
        json_t *gvr = json_object_get(node, "gridVideoRenderer");
        if (json_is_object(gvr)) {
            if (ctx->videos && ctx->vid_count && *(ctx->vid_count) < ctx->vid_cap) {
                parse_web_video_renderer(gvr, ctx->videos, ctx->vid_cap, ctx->vid_count);
            }
            return;
        }
        json_t *cvr = json_object_get(node, "compactVideoRenderer");
        if (json_is_object(cvr)) {
            if (ctx->videos && ctx->vid_count && *(ctx->vid_count) < ctx->vid_cap) {
                parse_web_video_renderer(cvr, ctx->videos, ctx->vid_cap, ctx->vid_count);
            }
            return;
        }
        json_t *tr = json_object_get(node, "tileRenderer");
        if (json_is_object(tr)) {
            int is_sh = is_tv_tile_short(tr);
            if (!is_sh && ctx->videos && ctx->vid_count && *(ctx->vid_count) < ctx->vid_cap) {
                parse_tv_tile_renderer(tr, ctx->videos, ctx->vid_cap, ctx->vid_count);
            } else if (is_sh && ctx->shorts && ctx->sh_count && *(ctx->sh_count) < ctx->sh_cap) {
                int ps = s_skip_home_seen, pr = s_record_home_seen;
                if (ctx->shorts_bypass_home_seen) { s_skip_home_seen = 0; s_record_home_seen = 0; }
                parse_tv_tile_renderer(tr, ctx->shorts, ctx->sh_cap, ctx->sh_count);
                if (ctx->shorts_bypass_home_seen) { s_skip_home_seen = ps; s_record_home_seen = pr; }
            }
            return;
        }
        json_t *lvm = json_object_get(node, "lockupViewModel");
        if (json_is_object(lvm)) {
            int is_sh = is_lockup_short(lvm);
            if (!is_sh && ctx->videos && ctx->vid_count && *(ctx->vid_count) < ctx->vid_cap) {
                parse_lockup_view_model(lvm, ctx->videos, ctx->vid_cap, ctx->vid_count);
            } else if (is_sh && ctx->shorts && ctx->sh_count && *(ctx->sh_count) < ctx->sh_cap) {
                int ps = s_skip_home_seen, pr = s_record_home_seen;
                if (ctx->shorts_bypass_home_seen) { s_skip_home_seen = 0; s_record_home_seen = 0; }
                parse_lockup_view_model(lvm, ctx->shorts, ctx->sh_cap, ctx->sh_count);
                if (ctx->shorts_bypass_home_seen) { s_skip_home_seen = ps; s_record_home_seen = pr; }
            }
            return;
        }

        const char *key;
        json_t *val;
        json_object_foreach(node, key, val) {
            if (bundle_walk_all_full(ctx)) break;
            if (is_prunable_innertube_key(key)) continue;
            int child_horiz = in_horiz_list ||
                              (key[0] == 'h' &&
                               (strcmp(key, "horizontalListRenderer") == 0 ||
                                strcmp(key, "horizontalListContinuation") == 0));
            walk_innertube_bundle_dfs(val, depth + 1, child_horiz, ctx);
        }
    } else if (json_is_array(node)) {
        size_t idx;
        json_t *val;
        json_array_foreach(node, idx, val) {
            if (bundle_walk_all_full(ctx)) break;
            walk_innertube_bundle_dfs(val, depth + 1, in_horiz_list, ctx);
        }
    }
}

static void walk_innertube_bundle(json_t *root, InnerTubeBundleWalkCtx *ctx)
{
    if (!root || !ctx) return;
    if (ctx->out_cont_token && ctx->cont_token_sz > 0) {
        ctx->out_cont_token[0] = '\0';
    }
    ctx->horiz_fallback_token[0] = '\0';
    walk_innertube_bundle_dfs(root, 0, 0, ctx);
    if (ctx->out_cont_token && ctx->out_cont_token[0] == '\0' &&
        ctx->horiz_fallback_token[0] != '\0') {
        snprintf(ctx->out_cont_token, ctx->cont_token_sz, "%s", ctx->horiz_fallback_token);
    }
}

/*
 * shorts_mode:
 *   0 = Solo videos horizontales normales (ignora Shorts)
 *   1 = Solo Shorts (reelItemRenderer, shortsLockupViewModel, o tiles/videos de Shorts)
 *   2 = Ambos (usado en busquedas explicitas de #shorts)
 */
static void walk_innertube_json(json_t *node, int depth, int shorts_mode,
                                YoutubeVideo *videos, unsigned int capacity, unsigned int *count)
{
    if (!node || depth > 26 || *count >= capacity) return;
    if (shorts_mode != 2) {
        InnerTubeBundleWalkCtx bctx;
        memset(&bctx, 0, sizeof(bctx));
        if (shorts_mode == 0) {
            bctx.videos = videos;
            bctx.vid_cap = capacity;
            bctx.vid_count = count;
        } else {
            bctx.shorts = videos;
            bctx.sh_cap = capacity;
            bctx.sh_count = count;
        }
        walk_innertube_bundle_dfs(node, depth, 0, &bctx);
        return;
    }

    if (json_is_object(node)) {
        json_t *rir = json_object_get(node, "reelItemRenderer");
        if (json_is_object(rir)) {
            parse_short_renderer(rir, videos, capacity, count);
            return;
        }
        json_t *slvm = json_object_get(node, "shortsLockupViewModel");
        if (json_is_object(slvm)) {
            parse_short_renderer(slvm, videos, capacity, count);
            return;
        }
        json_t *vr = json_object_get(node, "videoRenderer");
        if (json_is_object(vr)) {
            parse_web_video_renderer(vr, videos, capacity, count);
            return;
        }
        json_t *gvr = json_object_get(node, "gridVideoRenderer");
        if (json_is_object(gvr)) {
            parse_web_video_renderer(gvr, videos, capacity, count);
            return;
        }
        json_t *cvr = json_object_get(node, "compactVideoRenderer");
        if (json_is_object(cvr)) {
            parse_web_video_renderer(cvr, videos, capacity, count);
            return;
        }
        json_t *tr = json_object_get(node, "tileRenderer");
        if (json_is_object(tr)) {
            parse_tv_tile_renderer(tr, videos, capacity, count);
            return;
        }
        json_t *lvm = json_object_get(node, "lockupViewModel");
        if (json_is_object(lvm)) {
            parse_lockup_view_model(lvm, videos, capacity, count);
            return;
        }

        const char *key;
        json_t *val;
        json_object_foreach(node, key, val) {
            if (*count >= capacity) break;
            if (is_prunable_innertube_key(key)) continue;
            walk_innertube_json(val, depth + 1, shorts_mode, videos, capacity, count);
        }
    } else if (json_is_array(node)) {
        size_t idx;
        json_t *val;
        json_array_foreach(node, idx, val) {
            if (*count >= capacity) break;
            walk_innertube_json(val, depth + 1, shorts_mode, videos, capacity, count);
        }
    }
}

/*
 * Consulta el endpoint oficial `POST /youtubei/v1/reel/reel_watch_sequence` con `TVHTML5`
 * (y OAuth 2.0 si hay sesion iniciada) para obtener el feed algoritmico real de Shorts
 * con soporte de continuacion infinita.
 */
static int fetch_reel_watch_sequence_shorts(AuthSession *session,
                                            const char *hl,
                                            const char *gl,
                                            YoutubeVideo *out_videos,
                                            unsigned int capacity,
                                            unsigned int *out_count)
{
    if (!out_videos || !out_count || *out_count >= capacity) return 0;

    if (session && session->logged_in) {
        auth_ensure_valid_token(session);
    }

    unsigned int added_total = 0;
    const char *safe_gl = sanitize_innertube_gl(gl);
    char url[256];
    snprintf(url, sizeof(url), "%s/reel/reel_watch_sequence?prettyPrint=false", INNERTUBE_BASE_URL);

    /* Hasta 2 saltos: si aun no hay continuation, el 1ro obtiene seed + continuation y el 2do trae 10+ Shorts */
    int max_hops = (s_reel_seq_continuation[0] == '\0') ? 2 : 1;
    for (int hop = 0; hop < max_hops && *out_count < capacity; hop++) {
        json_t *req = json_object();
        json_t *context = json_object();
        json_t *client = json_object();
        json_object_set_new(client, "clientName", json_string("TVHTML5"));
        json_object_set_new(client, "clientVersion", json_string("7.20240724.13.00"));
        json_object_set_new(client, "clientScreen", json_string("WATCH"));
        json_object_set_new(client, "hl", json_string((hl && hl[0]) ? hl : i18n_get_hl()));
        json_object_set_new(client, "gl", json_string(safe_gl));
        json_object_set_new(context, "client", client);
        json_t *user_obj = json_object();
        json_object_set_new(user_obj, "enableSafetyMode", json_false());
        json_object_set_new(user_obj, "lockedSafetyMode", json_false());
        json_object_set_new(context, "user", user_obj);
        json_object_set_new(req, "context", context);

        if (s_reel_seq_continuation[0] != '\0') {
            json_object_set_new(req, "continuation", json_string(s_reel_seq_continuation));
        } else {
            json_object_set_new(req, "sequenceParams", json_string("CAE%3D"));
        }

        char *payload = json_dumps(req, JSON_COMPACT);
        json_decref(req);
        if (!payload) break;

        long http_code = 0;
        InnerTubeBuffer raw_buf = {0};
        InnerTubeStatus st = execute_innertube_http_post(url, payload, session, IT_CLIENT_TV, &http_code, &raw_buf);
        if (st == IT_OK && http_code == 401 && session && session->logged_in) {
            free(raw_buf.data);
            raw_buf.data = NULL;
            if (auth_refresh_access_token(session) == AUTH_OK) {
                st = execute_innertube_http_post(url, payload, session, IT_CLIENT_TV, &http_code, &raw_buf);
            }
        }
        free(payload);

        if (st != IT_OK || http_code != 200 || !raw_buf.data) {
            free(raw_buf.data);
            /* Si el token de continuacion expiro, limpiarlo para la proxima peticion */
            if (http_code == 400 || http_code == 403) {
                s_reel_seq_continuation[0] = '\0';
            }
            break;
        }

        json_error_t jerr;
        json_t *root = json_loads(raw_buf.data, 0, &jerr);
        free(raw_buf.data);
        if (!root) break;

        const char *next_cont = json_string_value(json_object_get(root, "continuation"));
        if (next_cont && next_cont[0] && strlen(next_cont) < sizeof(s_reel_seq_continuation)) {
            snprintf(s_reel_seq_continuation, sizeof(s_reel_seq_continuation), "%s", next_cont);
        } else {
            s_reel_seq_continuation[0] = '\0';
        }

        json_t *entries = json_object_get(root, "entries");
        unsigned int hop_added = 0;
        if (json_is_array(entries)) {
            size_t idx;
            json_t *ent;
            json_array_foreach(entries, idx, ent) {
                if (*out_count >= capacity) break;
                json_t *cmd = json_object_get(ent, "command");
                json_t *rep = json_is_object(cmd) ? json_object_get(cmd, "reelWatchEndpoint") : NULL;
                if (!json_is_object(rep)) continue;
                const char *vid = json_string_value(json_object_get(rep, "videoId"));
                if (!vid || strlen(vid) != 11) continue;
                const char *thumb = extract_thumbnail_url(json_object_get(rep, "thumbnail"));
                unsigned int before = *out_count;
                append_video_item(out_videos, capacity, out_count, vid,
                                  "YouTube Short", "YouTube Shorts",
                                  NULL, thumb, 45, fallback_short_views(vid), 0);
                if (*out_count > before) {
                    hop_added++;
                    added_total++;
                }
            }
        }
        json_decref(root);

        vt_log(VT_LOG_INFO, "[InnerTube] reel_watch_sequence (auth=%d) hop=%d +%u shorts (cont=%s)",
               (session && session->logged_in) ? 1 : 0, hop, hop_added,
               s_reel_seq_continuation[0] ? "si" : "no");

        /* Si todos los entries de este lote ya estaban vistos pero hay continuacion, hacer 1 salto extra */
        if (hop_added == 0 && s_reel_seq_continuation[0] != '\0' && max_hops < 2) {
            max_hops = 2;
        }
        if (s_reel_seq_continuation[0] == '\0') break;
    }

    return (int)added_total;
}

InnerTubeStatus innertube_fetch_more_shorts(AuthSession *session,
                                            const char *hl,
                                            const char *gl,
                                            YoutubeVideo *out_videos,
                                            unsigned int capacity,
                                            unsigned int *out_count)
{
    if (!out_videos || capacity == 0 || !out_count) return IT_ERR_JSON;
    *out_count = 0;
    s_skip_watched_videos = 1;

    /* 1. Feed oficial infinito de Shorts (`reel_watch_sequence` autenticado si hay sesion) */
    fetch_reel_watch_sequence_shorts(session, hl, gl, out_videos, capacity, out_count);

    /* 2. Si faltan Shorts y el usuario tiene sesion iniciada, complementar con busqueda TV personalizada */
    if (*out_count < 4 && session && session->logged_in && s_personal_channel_count > 0) {
        unsigned int queries_made = 0;
        unsigned int checked = 0;
        while (*out_count < capacity && checked < s_personal_channel_count && queries_made < 2) {
            const char *ch_name = s_personal_channels[s_personal_channel_cursor % s_personal_channel_count];
            s_personal_channel_cursor = (s_personal_channel_cursor + 1) % s_personal_channel_count;
            checked++;

            char ch_query[96];
            snprintf(ch_query, sizeof(ch_query), "%s #shorts", ch_name);
            void *ch_root = NULL;
            if (innertube_post_endpoint("search", session, IT_CLIENT_TV, hl, gl,
                                        NULL, ch_query, NULL, &ch_root) == IT_OK && ch_root) {
                json_t *chroot = (json_t *)ch_root;
                walk_innertube_json(chroot, 0, 1, out_videos, capacity, out_count);
                json_decref(chroot);
                queries_made++;
            }
        }
    }

    /* 3. Ultimo respaldo solo si no hay sesion iniciada */
    if (*out_count == 0 && (!session || !session->logged_in)) {
        void *search_root = NULL;
        if (innertube_post_endpoint("search", session, IT_CLIENT_WEB, hl, gl,
                                    NULL, "#shorts", NULL, &search_root) == IT_OK && search_root) {
            json_t *sroot = (json_t *)search_root;
            walk_innertube_json(sroot, 0, 1, out_videos, capacity, out_count);
            json_decref(sroot);
        }
    }

    s_skip_watched_videos = 0;
    return (*out_count > 0) ? IT_OK : IT_ERR_NETWORK;
}

static unsigned int s_guest_home_more_cursor = 0;

InnerTubeStatus innertube_fetch_more_home(AuthSession *session,
                                          const char *hl,
                                          const char *gl,
                                          YoutubeVideo *out_videos,
                                          unsigned int capacity,
                                          unsigned int *out_count)
{
    static const char * const guest_topics[] = {
        "tendencias videojuegos", "musica nueva 2026", "tecnologia resena",
        "deportes resumen", "comedia entretenimiento", "ciencia curiosidades",
        "cine trailers", "gameplay en vivo"
    };

    if (!out_videos || capacity == 0 || !out_count) return IT_ERR_JSON;
    *out_count = 0;
    s_skip_watched_videos = 1;
    s_skip_home_seen = 1;
    s_record_home_seen = 1;

    if (session && session->logged_in) {
        s_harvest_personal_channels = 1;

        /* 1. Seguir el token de continuacion vertical real de FEwhat_to_watch (hasta 2 saltos si trae duplicados/Shorts) */
        for (int hop = 0; hop < 2 && *out_count < 9 && s_tv_home_cont_token[0] != '\0'; hop++) {
            char prev_tk[HOME_CONT_TOKEN_SIZE];
            snprintf(prev_tk, sizeof(prev_tk), "%s", s_tv_home_cont_token);
            mark_cont_token_used(prev_tk);

            char cont_param[HOME_CONT_TOKEN_SIZE + 16];
            snprintf(cont_param, sizeof(cont_param), "CONT:%s", prev_tk);
            s_tv_home_cont_token[0] = '\0';

            unsigned int before = *out_count;
            void *raw_root = NULL;
            if (innertube_post_endpoint("browse", session, IT_CLIENT_TV, hl, gl,
                                        NULL, NULL, cont_param, &raw_root) == IT_OK && raw_root) {
                json_t *root = (json_t *)raw_root;
                InnerTubeBundleWalkCtx bctx;
                memset(&bctx, 0, sizeof(bctx));
                bctx.videos = out_videos;
                bctx.vid_cap = capacity;
                bctx.vid_count = out_count;
                bctx.shorts = s_cached_home_shorts;
                bctx.sh_cap = 24;
                bctx.sh_count = &s_cached_home_shorts_count;
                bctx.shorts_bypass_home_seen = 1;
                bctx.prev_cont_token = prev_tk;
                bctx.out_cont_token = s_tv_home_cont_token;
                bctx.cont_token_sz = sizeof(s_tv_home_cont_token);
                walk_innertube_bundle(root, &bctx);
                if (s_cached_home_shorts_count > 0) s_cached_home_shorts_auth = 1;
                json_decref(root);
            } else {
                break;
            }
            if (*out_count == before && s_tv_home_cont_token[0] == '\0') break;
        }

        /* 2. Si se agoto la continuacion, intentar como maximo 1 recarga fresca de FEwhat_to_watch
         *    para no quedarse en bucle recibiendo los mismos videos ya mostrados */
        if (*out_count < 6 && s_home_reloads_done < 1) {
            s_home_reloads_done++;
            void *raw_root = NULL;
            if (innertube_post_endpoint("browse", session, IT_CLIENT_TV, hl, gl,
                                        INNERTUBE_BROWSE_HOME, NULL, NULL, &raw_root) == IT_OK && raw_root) {
                json_t *root = (json_t *)raw_root;
                InnerTubeBundleWalkCtx bctx;
                memset(&bctx, 0, sizeof(bctx));
                bctx.videos = out_videos;
                bctx.vid_cap = capacity;
                bctx.vid_count = out_count;
                bctx.shorts = s_cached_home_shorts;
                bctx.sh_cap = 24;
                bctx.sh_count = &s_cached_home_shorts_count;
                bctx.shorts_bypass_home_seen = 1;
                bctx.out_cont_token = s_tv_home_cont_token;
                bctx.cont_token_sz = sizeof(s_tv_home_cont_token);
                walk_innertube_bundle(root, &bctx);
                json_decref(root);
            }
        }

        /* 3. Cuando el feed inicial de TV ya se recorrio, expandir con videos nuevos de los canales
         *    personalizados recolectados del propio feed del usuario (rapido y sin duplicados) */
        for (int tries = 0; tries < 2 && *out_count < 6 && s_personal_channel_count > 0; tries++) {
            const char *ch_name = s_personal_channels[s_personal_channel_cursor % s_personal_channel_count];
            s_personal_channel_cursor = (s_personal_channel_cursor + 1) % s_personal_channel_count;
            void *ch_root = NULL;
            if (innertube_post_endpoint("search", session, IT_CLIENT_TV, hl, gl,
                                        NULL, ch_name, NULL, &ch_root) == IT_OK && ch_root) {
                json_t *root = (json_t *)ch_root;
                InnerTubeBundleWalkCtx bctx;
                memset(&bctx, 0, sizeof(bctx));
                bctx.videos = out_videos;
                bctx.vid_cap = capacity;
                bctx.vid_count = out_count;
                bctx.shorts = s_cached_home_shorts;
                bctx.sh_cap = 24;
                bctx.sh_count = &s_cached_home_shorts_count;
                bctx.shorts_bypass_home_seen = 1;
                walk_innertube_bundle(root, &bctx);
                json_decref(root);
            }
        }
        s_harvest_personal_channels = 0;
    }

    /* 4. Respaldo final para invitados o si los canales personales se agotaron */
    if (*out_count < 6) {
        const char *q = guest_topics[s_guest_home_more_cursor % 8];
        s_guest_home_more_cursor++;
        void *search_root = NULL;
        if (innertube_post_endpoint("search", session, IT_CLIENT_WEB, hl, gl,
                                    NULL, q, NULL, &search_root) == IT_OK && search_root) {
            json_t *sroot = (json_t *)search_root;
            InnerTubeBundleWalkCtx bctx;
            memset(&bctx, 0, sizeof(bctx));
            bctx.videos = out_videos;
            bctx.vid_cap = capacity;
            bctx.vid_count = out_count;
            bctx.shorts = s_cached_home_shorts;
            bctx.sh_cap = 24;
            bctx.sh_count = &s_cached_home_shorts_count;
            bctx.shorts_bypass_home_seen = 1;
            walk_innertube_bundle(sroot, &bctx);
            json_decref(sroot);
        }
    }

    s_skip_watched_videos = 0;
    s_skip_home_seen = 0;
    s_record_home_seen = 0;
    vt_log(VT_LOG_INFO, "[InnerTube] Home scroll infinito: +%u videos nuevos (cont=%s, shorts_cache=%u)",
           *out_count, s_tv_home_cont_token[0] ? "si" : "no", s_cached_home_shorts_count);
    return (*out_count > 0) ? IT_OK : IT_ERR_NETWORK;
}

InnerTubeStatus innertube_browse(AuthSession *session,
                                 InnerTubeClientType client_type,
                                 const char *browse_id,
                                 const char *hl,
                                 const char *gl,
                                 YoutubeVideo *out_videos,
                                 unsigned int capacity,
                                 unsigned int *out_count)
{
    if (!out_videos || capacity == 0 || !out_count) return IT_ERR_JSON;
    *out_count = 0;

    const char *target_browse = (browse_id && browse_id[0]) ? browse_id : INNERTUBE_BROWSE_HOME;
    int is_shorts_browse   = (strcmp(target_browse, INNERTUBE_BROWSE_SHORTS) == 0);
    int is_trending_browse = (strcmp(target_browse, INNERTUBE_BROWSE_TRENDING) == 0);
    int is_home_browse     = (strcmp(target_browse, INNERTUBE_BROWSE_HOME) == 0);

    if (is_trending_browse) {
        /*
         * YouTube elimino `FEtrending` en `WEB` y `TVHTML5` (devuelve HTTP 400 INVALID_ARGUMENT).
         * Cargamos las tendencias directamente desde busquedas de lo mas viral del momento en InnerTube.
         */
        s_cached_home_shorts_count = 0;
        void *search_root = NULL;
        if (innertube_post_endpoint("search", session, IT_CLIENT_WEB, hl, gl,
                                    NULL, "en tendencia hoy", NULL, &search_root) == IT_OK && search_root) {
            json_t *sroot = (json_t *)search_root;
            InnerTubeBundleWalkCtx bctx;
            memset(&bctx, 0, sizeof(bctx));
            bctx.videos = out_videos;
            bctx.vid_cap = capacity;
            bctx.vid_count = out_count;
            bctx.shorts = s_cached_home_shorts;
            bctx.sh_cap = 24;
            bctx.sh_count = &s_cached_home_shorts_count;
            walk_innertube_bundle(sroot, &bctx);
            json_decref(sroot);
        }
        if (*out_count < capacity) {
            search_root = NULL;
            if (innertube_post_endpoint("search", session, IT_CLIENT_WEB, hl, gl,
                                        NULL, "viral hoy", NULL, &search_root) == IT_OK && search_root) {
                json_t *sroot = (json_t *)search_root;
                InnerTubeBundleWalkCtx bctx;
                memset(&bctx, 0, sizeof(bctx));
                bctx.videos = out_videos;
                bctx.vid_cap = capacity;
                bctx.vid_count = out_count;
                bctx.shorts = s_cached_home_shorts;
                bctx.sh_cap = 24;
                bctx.sh_count = &s_cached_home_shorts_count;
                walk_innertube_bundle(sroot, &bctx);
                json_decref(sroot);
            }
        }
        return (*out_count > 0) ? IT_OK : IT_ERR_NETWORK;
    }

    if (is_shorts_browse) {
        s_skip_watched_videos = 1;
        int is_shelf_request = (capacity <= 6);

        /*
         * 1. Usuario autenticado con Google OAuth 2.0:
         *    - Para la estanteria de Inicio (5 tarjetas): usar los Shorts personalizados con titulo
         *      y vistas extraidos de `FEwhat_to_watch` / `FEsubscriptions` / busqueda TV (`lockupViewModel`).
         *    - Para la pestana Shorts (reproductor vertical infinito): combinar los Shorts en cache
         *      con el feed algoritmico oficial `POST /reel/reel_watch_sequence` autenticado de su cuenta!
         */
        if (session && session->logged_in) {
            if (s_cached_home_shorts_auth) {
                unsigned int cache_limit = is_shelf_request ? capacity : 6;
                for (unsigned int i = 0; i < s_cached_home_shorts_count && *out_count < capacity && *out_count < cache_limit; i++) {
                    if (!innertube_is_video_watched(s_cached_home_shorts[i].id) &&
                        !video_already_added(out_videos, *out_count, s_cached_home_shorts[i].id)) {
                        out_videos[(*out_count)++] = s_cached_home_shorts[i];
                    }
                }
            }

            /* En la estanteria de Inicio, si ya tenemos los 5 Shorts reales de su Home, retornar al instante */
            if (is_shelf_request && *out_count >= capacity) {
                s_skip_watched_videos = 0;
                return IT_OK;
            }

            /* En la pestana Shorts, alimentar directamente con el feed oficial `reel_watch_sequence` de la cuenta */
            if (!is_shelf_request && *out_count < capacity) {
                fetch_reel_watch_sequence_shorts(session, hl, gl, out_videos, capacity, out_count);
                if (*out_count >= 6) {
                    s_skip_watched_videos = 0;
                    return IT_OK;
                }
            }

            /* Si aun faltan Shorts con titulo para la estanteria de Inicio (o fallo reel_watch_sequence),
             * consultar FEsubscriptions (1 sola llamada TV OAuth que ahora parsea `lockupViewModel`) */
            if (*out_count < capacity) {
                s_harvest_personal_channels = 1;
                void *sub_root = NULL;
                if (innertube_post_endpoint("browse", session, IT_CLIENT_TV, hl, gl,
                                            INNERTUBE_BROWSE_SUBSCRIPTIONS, NULL, NULL, &sub_root) == IT_OK && sub_root) {
                    json_t *sroot = (json_t *)sub_root;
                    YoutubeVideo dummy_vids[20];
                    unsigned int dummy_cnt = 0;
                    InnerTubeBundleWalkCtx bctx;
                    memset(&bctx, 0, sizeof(bctx));
                    bctx.shorts = out_videos;
                    bctx.sh_cap = capacity;
                    bctx.sh_count = out_count;
                    bctx.videos = dummy_vids;
                    bctx.vid_cap = 20;
                    bctx.vid_count = &dummy_cnt;
                    walk_innertube_bundle(sroot, &bctx);
                    json_decref(sroot);
                }
                s_harvest_personal_channels = 0;
            }

            /* Complementar con busquedas TV autenticadas de sus canales personales (ahora extrae `lockupViewModel` Shorts!) */
            unsigned int fast_target = is_shelf_request ? capacity : 10;
            if (*out_count < fast_target && s_personal_channel_count > 0) {
                unsigned int max_queries = is_shelf_request ? 2 : 3;
                unsigned int queries_made = 0;
                unsigned int checked = 0;
                while (*out_count < fast_target &&
                       checked < s_personal_channel_count &&
                       queries_made < max_queries) {
                    const char *ch_name = s_personal_channels[s_personal_channel_cursor % s_personal_channel_count];
                    s_personal_channel_cursor = (s_personal_channel_cursor + 1) % s_personal_channel_count;
                    checked++;

                    char ch_query[96];
                    snprintf(ch_query, sizeof(ch_query), "%s #shorts", ch_name);
                    void *ch_root = NULL;
                    if (innertube_post_endpoint("search", session, IT_CLIENT_TV, hl, gl,
                                                NULL, ch_query, NULL, &ch_root) == IT_OK && ch_root) {
                        json_t *chroot = (json_t *)ch_root;
                        YoutubeVideo ch_shorts[10];
                        unsigned int ch_cnt = 0;
                        walk_innertube_json(chroot, 0, 1, ch_shorts, 10, &ch_cnt);
                        json_decref(chroot);

                        for (unsigned int k = 0; k < ch_cnt; k++) {
                            if (innertube_is_video_watched(ch_shorts[k].id)) continue;
                            if (*out_count < capacity &&
                                !video_already_added(out_videos, *out_count, ch_shorts[k].id)) {
                                out_videos[(*out_count)++] = ch_shorts[k];
                            }
                            if (s_cached_home_shorts_count < 24 &&
                                !video_already_added(s_cached_home_shorts, s_cached_home_shorts_count, ch_shorts[k].id)) {
                                s_cached_home_shorts[s_cached_home_shorts_count++] = ch_shorts[k];
                                s_cached_home_shorts_auth = 1;
                            }
                        }
                        queries_made++;
                    }
                }
            }

            /* Si en la estanteria de Inicio aun faltan Shorts, completar con `reel_watch_sequence` autenticado */
            if (*out_count < capacity) {
                fetch_reel_watch_sequence_shorts(session, hl, gl, out_videos, capacity, out_count);
            }

            if (*out_count > 0) {
                s_cached_home_shorts_auth = 1;
                for (unsigned int i = 0; i < *out_count && s_cached_home_shorts_count < 24; i++) {
                    if (!video_already_added(s_cached_home_shorts, s_cached_home_shorts_count, out_videos[i].id)) {
                        s_cached_home_shorts[s_cached_home_shorts_count++] = out_videos[i];
                    }
                }
                s_skip_watched_videos = 0;
                return IT_OK;
            }
        } else {
            if (s_cached_home_shorts_count > 0) {
                for (unsigned int i = 0; i < s_cached_home_shorts_count && *out_count < capacity; i++) {
                    if (!innertube_is_video_watched(s_cached_home_shorts[i].id) &&
                        !video_already_added(out_videos, *out_count, s_cached_home_shorts[i].id)) {
                        out_videos[(*out_count)++] = s_cached_home_shorts[i];
                    }
                }
                if (is_shelf_request && *out_count >= capacity) {
                    s_skip_watched_videos = 0;
                    return IT_OK;
                }
            }

            if (!is_shelf_request && *out_count < capacity) {
                fetch_reel_watch_sequence_shorts(session, hl, gl, out_videos, capacity, out_count);
            }
        }

        /*
         * 2. Solo si NO hay sesion iniciada (o si fallo toda conexion autenticada),
         *    consultar Shorts generales en InnerTube WEB filtrando los ya vistos.
         */
        if (*out_count < capacity) {
            void *search_root = NULL;
            if (innertube_post_endpoint("search", session, IT_CLIENT_WEB, hl, gl,
                                        NULL, "#shorts", NULL, &search_root) == IT_OK && search_root) {
                json_t *sroot = (json_t *)search_root;
                walk_innertube_json(sroot, 0, 1, out_videos, capacity, out_count);
                json_decref(sroot);
            }
        }
        s_skip_watched_videos = 0;
        return (*out_count > 0) ? IT_OK : IT_ERR_NETWORK;
    }

    if (is_home_browse) {
        home_seen_reset();
        s_cached_home_shorts_count = 0;
        s_cached_home_shorts_auth = (session && session->logged_in && client_type == IT_CLIENT_TV) ? 1 : 0;
        s_skip_watched_videos = 1;
        s_record_home_seen = 1;
        if (session && session->logged_in && client_type == IT_CLIENT_TV) {
            s_harvest_personal_channels = 1;
        }
    }

    void *raw_root = NULL;
    InnerTubeStatus st = innertube_post_endpoint(
        "browse", session, client_type, hl, gl,
        target_browse, NULL, NULL, &raw_root);

    if (st == IT_OK && raw_root) {
        json_t *root = (json_t *)raw_root;
        InnerTubeBundleWalkCtx bctx;
        memset(&bctx, 0, sizeof(bctx));
        bctx.videos = out_videos;
        bctx.vid_cap = capacity;
        bctx.vid_count = out_count;
        if (is_home_browse) {
            bctx.shorts = s_cached_home_shorts;
            bctx.sh_cap = 24;
            bctx.sh_count = &s_cached_home_shorts_count;
            bctx.shorts_bypass_home_seen = 1;
            if (client_type == IT_CLIENT_TV) {
                s_tv_home_cont_token[0] = '\0';
                bctx.out_cont_token = s_tv_home_cont_token;
                bctx.cont_token_sz = sizeof(s_tv_home_cont_token);
            }
        }
        walk_innertube_bundle(root, &bctx);
        /* Liberar inmediatamente los nodos JSON de jansson */
        json_decref(root);
    }

    /*
     * Si el cliente TV en Home devolvio pocos videos horizontales (< 12) porque la primera
     * estanteria eran Shorts, seguir el token de continuacion de TV (manteniendo la sesion OAuth)
     * antes de caer al cliente alternativo.
     */
    if (is_home_browse && client_type == IT_CLIENT_TV && *out_count < 12 && s_tv_home_cont_token[0] != '\0') {
        char prev_tk[HOME_CONT_TOKEN_SIZE];
        snprintf(prev_tk, sizeof(prev_tk), "%s", s_tv_home_cont_token);
        mark_cont_token_used(prev_tk);
        char cont_param[HOME_CONT_TOKEN_SIZE + 16];
        snprintf(cont_param, sizeof(cont_param), "CONT:%s", prev_tk);
        s_tv_home_cont_token[0] = '\0';
        raw_root = NULL;
        if (innertube_post_endpoint("browse", session, IT_CLIENT_TV, hl, gl,
                                    NULL, NULL, cont_param, &raw_root) == IT_OK && raw_root) {
            json_t *root = (json_t *)raw_root;
            InnerTubeBundleWalkCtx bctx;
            memset(&bctx, 0, sizeof(bctx));
            bctx.videos = out_videos;
            bctx.vid_cap = capacity;
            bctx.vid_count = out_count;
            bctx.shorts = s_cached_home_shorts;
            bctx.sh_cap = 24;
            bctx.sh_count = &s_cached_home_shorts_count;
            bctx.shorts_bypass_home_seen = 1;
            bctx.prev_cont_token = prev_tk;
            bctx.out_cont_token = s_tv_home_cont_token;
            bctx.cont_token_sz = sizeof(s_tv_home_cont_token);
            walk_innertube_bundle(root, &bctx);
            json_decref(root);
        }
    }

    if (*out_count < 6 && strcmp(target_browse, INNERTUBE_BROWSE_SUBSCRIPTIONS) != 0) {
        InnerTubeClientType alt_client = (client_type == IT_CLIENT_TV) ? IT_CLIENT_WEB : IT_CLIENT_TV;
        raw_root = NULL;
        if (innertube_post_endpoint("browse", session, alt_client, hl, gl,
                                    target_browse, NULL, NULL, &raw_root) == IT_OK && raw_root) {
            json_t *root = (json_t *)raw_root;
            InnerTubeBundleWalkCtx bctx;
            memset(&bctx, 0, sizeof(bctx));
            bctx.videos = out_videos;
            bctx.vid_cap = capacity;
            bctx.vid_count = out_count;
            if (is_home_browse && (!session || !session->logged_in)) {
                bctx.shorts = s_cached_home_shorts;
                bctx.sh_cap = 24;
                bctx.sh_count = &s_cached_home_shorts_count;
                bctx.shorts_bypass_home_seen = 1;
            }
            walk_innertube_bundle(root, &bctx);
            json_decref(root);
        }
    }

    s_skip_watched_videos = 0;
    s_skip_home_seen = 0;
    s_record_home_seen = 0;
    s_harvest_personal_channels = 0;
    return (*out_count > 0) ? IT_OK : st;
}

static YoutubeVideo s_cached_search_shorts[24];
static unsigned int s_cached_search_shorts_count = 0;

static void pick_best_source_url(json_t *arr, int max_preferred_w, char *out, size_t out_sz, int upgrade_avatar);

static void walk_search_channels(json_t *node, int depth,
                                 YoutubeVideo *out_channels, unsigned int cap, unsigned int *count)
{
    if (!node || depth > 22 || !out_channels || !count || *count >= cap) return;

    if (json_is_object(node)) {
        /* 1. channelRenderer (resultados de busqueda WEB) */
        json_t *cr = json_object_get(node, "channelRenderer");
        if (json_is_object(cr)) {
            const char *cid = json_string_value(json_object_get(cr, "channelId"));
            if (cid && strncmp(cid, "UC", 2) == 0 && !video_already_added(out_channels, *count, cid)) {
                YoutubeVideo ch;
                memset(&ch, 0, sizeof(ch));
                ch.is_channel = 1;
                snprintf(ch.id, sizeof(ch.id), "%s", cid);

                const char *title = extract_text_obj(json_object_get(cr, "title"));
                snprintf(ch.title, sizeof(ch.title), "%s", (title && title[0]) ? title : "Canal");

                const char *sub_txt = extract_text_obj(json_object_get(cr, "subscriberCountText"));
                const char *vid_txt = extract_text_obj(json_object_get(cr, "videoCountText"));
                if (sub_txt && sub_txt[0] == '@') {
                    snprintf(ch.channel, sizeof(ch.channel), "%s", sub_txt);
                    if (vid_txt && vid_txt[0]) {
                        snprintf(ch.published, sizeof(ch.published), "%s", vid_txt);
                    }
                } else {
                    if (sub_txt && sub_txt[0]) {
                        snprintf(ch.published, sizeof(ch.published), "%s", sub_txt);
                    }
                    json_t *nav = json_object_get(cr, "navigationEndpoint");
                    json_t *bep = json_is_object(nav) ? json_object_get(nav, "browseEndpoint") : NULL;
                    const char *cbu = json_is_object(bep) ? json_string_value(json_object_get(bep, "canonicalBaseUrl")) : NULL;
                    if (cbu && cbu[0]) {
                        const char *h = (cbu[0] == '/') ? (cbu + 1) : cbu;
                        if (h[0] == '@') snprintf(ch.channel, sizeof(ch.channel), "%s", h);
                    }
                }

                json_t *th = json_object_get(cr, "thumbnail");
                if (json_is_object(th)) {
                    pick_best_source_url(json_object_get(th, "thumbnails"), 240,
                                         ch.thumbnail, sizeof(ch.thumbnail), 1);
                }
                out_channels[(*count)++] = ch;
            }
            return;
        }

        /* 2. tileRenderer de tipo canal (resultados de busqueda TVHTML5) */
        json_t *tr = json_object_get(node, "tileRenderer");
        if (json_is_object(tr)) {
            const char *ctype = json_string_value(json_object_get(tr, "contentType"));
            json_t *sel = json_object_get(tr, "onSelectCommand");
            json_t *bep = json_is_object(sel) ? json_object_get(sel, "browseEndpoint") : NULL;
            const char *bid = json_is_object(bep) ? json_string_value(json_object_get(bep, "browseId")) : NULL;
            int is_ch_tile = (ctype && strstr(ctype, "CHANNEL") != NULL) ||
                             (bid && strncmp(bid, "UC", 2) == 0);
            if (is_ch_tile && bid && strncmp(bid, "UC", 2) == 0 &&
                !video_already_added(out_channels, *count, bid)) {
                YoutubeVideo ch;
                memset(&ch, 0, sizeof(ch));
                ch.is_channel = 1;
                snprintf(ch.id, sizeof(ch.id), "%s", bid);

                json_t *meta = json_object_get(tr, "metadata");
                json_t *tmr = json_is_object(meta) ? json_object_get(meta, "tileMetadataRenderer") : NULL;
                if (json_is_object(tmr)) {
                    const char *t = extract_text_obj(json_object_get(tmr, "title"));
                    if (t && t[0]) snprintf(ch.title, sizeof(ch.title), "%s", t);
                    json_t *lines = json_object_get(tmr, "lines");
                    if (json_is_array(lines)) {
                        size_t li;
                        json_t *lobj;
                        json_array_foreach(lines, li, lobj) {
                            json_t *lr = json_is_object(lobj) ? json_object_get(lobj, "lineRenderer") : NULL;
                            json_t *items = json_is_object(lr) ? json_object_get(lr, "items") : NULL;
                            if (!json_is_array(items)) continue;
                            size_t ii;
                            json_t *it;
                            json_array_foreach(items, ii, it) {
                                json_t *lir = json_is_object(it) ? json_object_get(it, "lineItemRenderer") : NULL;
                                const char *txt = json_is_object(lir) ? extract_text_obj(json_object_get(lir, "text")) : NULL;
                                if (!txt || !txt[0]) continue;
                                if (txt[0] == '@' && ch.channel[0] == '\0') {
                                    snprintf(ch.channel, sizeof(ch.channel), "%s", txt);
                                } else if (ch.published[0] == '\0' &&
                                           (strstr(txt, "suscriptor") || strstr(txt, "subscriber") ||
                                            strstr(txt, "Suscriptor"))) {
                                    snprintf(ch.published, sizeof(ch.published), "%s", txt);
                                }
                            }
                        }
                    }
                }
                if (ch.title[0] == '\0') snprintf(ch.title, sizeof(ch.title), "Canal");

                json_t *hdr = json_object_get(tr, "header");
                json_t *thr = json_is_object(hdr) ? json_object_get(hdr, "tileHeaderRenderer") : NULL;
                json_t *th = json_is_object(thr) ? json_object_get(thr, "thumbnail") : NULL;
                if (json_is_object(th)) {
                    pick_best_source_url(json_object_get(th, "thumbnails"), 240,
                                         ch.thumbnail, sizeof(ch.thumbnail), 1);
                }
                out_channels[(*count)++] = ch;
            }
            return;
        }

        const char *k;
        json_t *v;
        json_object_foreach(node, k, v) {
            if (*count >= cap) break;
            if (strcmp(k, "responseContext") == 0 || strcmp(k, "trackingParams") == 0 ||
                strcmp(k, "frameworkUpdates") == 0 || strcmp(k, "topbar") == 0) {
                continue;
            }
            walk_search_channels(v, depth + 1, out_channels, cap, count);
        }
    } else if (json_is_array(node)) {
        size_t i;
        json_t *v;
        json_array_foreach(node, i, v) {
            if (*count >= cap) break;
            walk_search_channels(v, depth + 1, out_channels, cap, count);
        }
    }
}

InnerTubeStatus innertube_search(AuthSession *session,
                                 InnerTubeClientType client_type,
                                 const char *query,
                                 const char *hl,
                                 const char *gl,
                                 YoutubeVideo *out_videos,
                                 unsigned int capacity,
                                 unsigned int *out_count)
{
    if (!query || !query[0] || !out_videos || capacity == 0 || !out_count) {
        return IT_ERR_JSON;
    }
    *out_count = 0;
    s_cached_search_shorts_count = 0;

    void *raw_root = NULL;
    InnerTubeStatus st = innertube_post_endpoint(
        "search", session, client_type, hl, gl,
        NULL, query, NULL, &raw_root);

    if (st != IT_OK || !raw_root) {
        return st;
    }

    YoutubeVideo found_channels[3];
    unsigned int ch_count = 0;
    YoutubeVideo *vid_tmp = (YoutubeVideo *)calloc(capacity, sizeof(YoutubeVideo));
    unsigned int vid_count = 0;

    json_t *root = (json_t *)raw_root;
    InnerTubeBundleWalkCtx bctx;
    memset(&bctx, 0, sizeof(bctx));
    bctx.channels = found_channels;
    bctx.ch_cap = 3;
    bctx.ch_count = &ch_count;
    bctx.videos = vid_tmp ? vid_tmp : out_videos;
    bctx.vid_cap = capacity;
    bctx.vid_count = vid_tmp ? &vid_count : out_count;
    bctx.shorts = s_cached_search_shorts;
    bctx.sh_cap = 24;
    bctx.sh_count = &s_cached_search_shorts_count;
    walk_innertube_bundle(root, &bctx);
    /* Liberar inmediatamente toda la memoria del arbol JSON */
    json_decref(root);

    /* Si usamos IT_CLIENT_TV y faltan Shorts o canales (@handle/suscriptores), complementar con WEB */
    if (client_type == IT_CLIENT_TV && (s_cached_search_shorts_count < 5 || ch_count == 0)) {
        raw_root = NULL;
        if (innertube_post_endpoint("search", session, IT_CLIENT_WEB, hl, gl,
                                    NULL, query, NULL, &raw_root) == IT_OK && raw_root) {
            root = (json_t *)raw_root;
            memset(&bctx, 0, sizeof(bctx));
            if (ch_count < 3) {
                bctx.channels = found_channels;
                bctx.ch_cap = 3;
                bctx.ch_count = &ch_count;
            }
            if ((vid_tmp ? vid_count : *out_count) < 6) {
                bctx.videos = vid_tmp ? vid_tmp : out_videos;
                bctx.vid_cap = capacity;
                bctx.vid_count = vid_tmp ? &vid_count : out_count;
            }
            bctx.shorts = s_cached_search_shorts;
            bctx.sh_cap = 24;
            bctx.sh_count = &s_cached_search_shorts_count;
            walk_innertube_bundle(root, &bctx);
            json_decref(root);
        }
    }

    if (vid_tmp) {
        /* Colocar los canales encontrados primero en los resultados (estilo YouTube TV), seguidos de los videos */
        for (unsigned int i = 0; i < ch_count && *out_count < capacity; i++) {
            out_videos[(*out_count)++] = found_channels[i];
        }
        for (unsigned int i = 0; i < vid_count && *out_count < capacity; i++) {
            out_videos[(*out_count)++] = vid_tmp[i];
        }
        free(vid_tmp);
    }

    vt_log(VT_LOG_INFO, "[InnerTube] Busqueda '%s' extrajo %u canales, %u items totales y %u shorts",
           query, ch_count, *out_count, s_cached_search_shorts_count);
    return IT_OK;
}

InnerTubeStatus innertube_search_shorts(AuthSession *session,
                                        const char *query,
                                        const char *hl,
                                        const char *gl,
                                        YoutubeVideo *out_videos,
                                        unsigned int capacity,
                                        unsigned int *out_count)
{
    if (!out_videos || capacity == 0 || !out_count) return IT_ERR_JSON;
    *out_count = 0;

    for (unsigned int i = 0; i < s_cached_search_shorts_count && *out_count < capacity; i++) {
        if (!video_already_added(out_videos, *out_count, s_cached_search_shorts[i].id)) {
            out_videos[(*out_count)++] = s_cached_search_shorts[i];
        }
    }

    if (*out_count < 5 && query && query[0]) {
        char sh_query[160];
        snprintf(sh_query, sizeof(sh_query), "%s #shorts", query);
        void *raw_root = NULL;
        if (innertube_post_endpoint("search", session, IT_CLIENT_WEB, hl, gl,
                                    NULL, sh_query, NULL, &raw_root) == IT_OK && raw_root) {
            json_t *root = (json_t *)raw_root;
            walk_innertube_json(root, 0, 2, out_videos, capacity, out_count);
            json_decref(root);
        }
    }

    return (*out_count > 0) ? IT_OK : IT_ERR_NETWORK;
}

static void extract_runs_concat(json_t *node, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!node) return;

    const char * direct = extract_text_obj(node);
    if (direct && direct[0]) {
        json_t *runs = json_is_object(node) ? json_object_get(node, "runs") : NULL;
        if (json_is_array(runs) && json_array_size(runs) > 1) {
            size_t i;
            json_t *r;
            size_t used = 0;
            json_array_foreach(runs, i, r) {
                const char *t = json_string_value(json_object_get(r, "text"));
                if (t && t[0] && used + 1 < out_sz) {
                    int n = snprintf(out + used, out_sz - used, "%s", t);
                    if (n > 0) {
                        used += (size_t)n;
                        if (used >= out_sz) used = out_sz - 1;
                    }
                }
            }
            return;
        }
        snprintf(out, out_sz, "%s", direct);
    }
}

static YoutubeChannelBrief s_last_video_channel;

static void normalize_yt3_jpeg_url(const char *raw_url, char *out, size_t out_sz, int upgrade_avatar_176)
{
    if (!raw_url || !raw_url[0] || !out || out_sz == 0) return;
    char tmp[512];
    if (strncmp(raw_url, "//", 2) == 0) {
        snprintf(tmp, sizeof(tmp), "https:%s", raw_url);
    } else {
        snprintf(tmp, sizeof(tmp), "%s", raw_url);
    }
    /* Reemplazar -rw (WebP) por -rj (JPEG) para decodificacion nativa en PS Vita */
    char *rw = strstr(tmp, "-rw");
    while (rw) {
        rw[2] = 'j';
        rw = strstr(rw + 3, "-rw");
    }
    /* Asegurar formato JPEG (-rj) en URLs de Google Photos/YouTube con parametro =s... */
    if ((strstr(tmp, "yt3.ggpht.com") != NULL || strstr(tmp, "googleusercontent.com") != NULL) &&
        strstr(tmp, "=s") != NULL && strstr(tmp, "-rj") == NULL && strlen(tmp) + 4 < sizeof(tmp)) {
        strcat(tmp, "-rj");
    }
    /* Subir avatar pequeno (=s48- / =s68- / =s88-) a =s176- para el popup y cabecera de canal */
    if (upgrade_avatar_176) {
        const char *small_tags[] = { "=s48-", "=s68-", "=s88-" };
        for (int i = 0; i < 3; i++) {
            char *pos = strstr(tmp, small_tags[i]);
            if (pos) {
                size_t prefix_len = (size_t)(pos - tmp);
                snprintf(out, out_sz, "%.*s=s176-%s", (int)prefix_len, tmp, pos + 5);
                return;
            }
        }
    }
    snprintf(out, out_sz, "%s", tmp);
}

static void normalize_avatar_url(const char *raw_url, char *out, size_t out_sz)
{
    normalize_yt3_jpeg_url(raw_url, out, out_sz, 0);
}

void innertube_get_last_video_channel(YoutubeChannelBrief *out)
{
    if (!out) return;
    *out = s_last_video_channel;
}

static void find_continuation_token_recursive(json_t *node, int depth, char *out_tok, size_t tok_sz)
{
    if (!node || !out_tok || out_tok[0] != '\0' || depth > 14) return;
    if (json_is_object(node)) {
        json_t *ccmd = json_object_get(node, "continuationCommand");
        if (json_is_object(ccmd)) {
            const char *tok = json_string_value(json_object_get(ccmd, "token"));
            if (tok && tok[0]) {
                snprintf(out_tok, tok_sz, "%s", tok);
                return;
            }
        }
        json_t *rcmd = json_object_get(node, "reloadContinuationItemsCommand");
        if (json_is_object(rcmd)) {
            const char *tok = json_string_value(json_object_get(rcmd, "token"));
            if (tok && tok[0]) {
                snprintf(out_tok, tok_sz, "%s", tok);
                return;
            }
        }
        json_t *ncd = json_object_get(node, "nextContinuationData");
        if (json_is_object(ncd)) {
            const char *tok = json_string_value(json_object_get(ncd, "continuation"));
            if (tok && tok[0]) {
                snprintf(out_tok, tok_sz, "%s", tok);
                return;
            }
        }
        const char *k;
        json_t *v;
        json_object_foreach(node, k, v) {
            if (out_tok[0] != '\0') break;
            find_continuation_token_recursive(v, depth + 1, out_tok, tok_sz);
        }
    } else if (json_is_array(node)) {
        size_t i;
        json_t *v;
        json_array_foreach(node, i, v) {
            if (out_tok[0] != '\0') break;
            find_continuation_token_recursive(v, depth + 1, out_tok, tok_sz);
        }
    }
}

static void walk_next_metadata(json_t *node, int depth,
                               char *out_channel, size_t channel_sz,
                               char *out_avatar_url, size_t avatar_sz,
                               char *out_cont_token, size_t token_sz,
                               YoutubeComment *comments, unsigned int cap, unsigned int *count)
{
    if (!node || depth > 38) return;

    if (json_is_object(node)) {
        /* 1. Extraer canal propietario e imagen del canal (videoOwnerRenderer / slimOwnerRenderer / reelPlayerHeaderRenderer) */
        json_t *vor = json_object_get(node, "videoOwnerRenderer");
        if (!json_is_object(vor)) vor = json_object_get(node, "slimOwnerRenderer");
        if (json_is_object(vor)) {
            const char *ch = extract_text_obj(json_object_get(vor, "title"));
            if (ch && ch[0]) {
                if (out_channel && out_channel[0] == '\0') {
                    snprintf(out_channel, channel_sz, "%s", ch);
                }
                if (s_last_video_channel.name[0] == '\0') {
                    snprintf(s_last_video_channel.name, sizeof(s_last_video_channel.name), "%s", ch);
                }
            }
            const char *subs = extract_text_obj(json_object_get(vor, "subscriberCountText"));
            if (subs && subs[0] && s_last_video_channel.subscribers[0] == '\0') {
                snprintf(s_last_video_channel.subscribers, sizeof(s_last_video_channel.subscribers), "%s", subs);
            }
            json_t *nav = json_object_get(vor, "navigationEndpoint");
            if (!json_is_object(nav)) {
                json_t *title_obj = json_object_get(vor, "title");
                json_t *runs = json_is_object(title_obj) ? json_object_get(title_obj, "runs") : NULL;
                json_t *r0 = json_is_array(runs) ? json_array_get(runs, 0) : NULL;
                nav = json_is_object(r0) ? json_object_get(r0, "navigationEndpoint") : NULL;
            }
            json_t *bep = json_is_object(nav) ? json_object_get(nav, "browseEndpoint") : NULL;
            if (json_is_object(bep)) {
                const char *bid = json_string_value(json_object_get(bep, "browseId"));
                if (bid && strncmp(bid, "UC", 2) == 0 && s_last_video_channel.channel_id[0] == '\0') {
                    snprintf(s_last_video_channel.channel_id, sizeof(s_last_video_channel.channel_id), "%s", bid);
                }
                const char *cbu = json_string_value(json_object_get(bep, "canonicalBaseUrl"));
                if (cbu && cbu[0] && s_last_video_channel.handle[0] == '\0') {
                    const char *h = (cbu[0] == '/') ? (cbu + 1) : cbu;
                    if (h[0] == '@') {
                        snprintf(s_last_video_channel.handle, sizeof(s_last_video_channel.handle), "%s", h);
                    }
                }
            }
            const char *av = extract_thumbnail_url(json_object_get(vor, "thumbnail"));
            if (av && av[0]) {
                if (out_avatar_url && out_avatar_url[0] == '\0') {
                    normalize_avatar_url(av, out_avatar_url, avatar_sz);
                }
                if (s_last_video_channel.avatar_url[0] == '\0') {
                    normalize_yt3_jpeg_url(av, s_last_video_channel.avatar_url,
                                           sizeof(s_last_video_channel.avatar_url), 1);
                }
            }
        }

        json_t *rphr = json_object_get(node, "reelPlayerHeaderRenderer");
        if (json_is_object(rphr)) {
            const char *ch = extract_text_obj(json_object_get(rphr, "channelTitleText"));
            if (ch && ch[0]) {
                if (out_channel && out_channel[0] == '\0') {
                    snprintf(out_channel, channel_sz, "%s", ch);
                }
                if (s_last_video_channel.name[0] == '\0') {
                    snprintf(s_last_video_channel.name, sizeof(s_last_video_channel.name), "%s", ch);
                }
            }
            json_t *nav = json_object_get(rphr, "channelNavigationEndpoint");
            json_t *bep = json_is_object(nav) ? json_object_get(nav, "browseEndpoint") : NULL;
            if (json_is_object(bep)) {
                const char *bid = json_string_value(json_object_get(bep, "browseId"));
                if (bid && strncmp(bid, "UC", 2) == 0 && s_last_video_channel.channel_id[0] == '\0') {
                    snprintf(s_last_video_channel.channel_id, sizeof(s_last_video_channel.channel_id), "%s", bid);
                }
                const char *cbu = json_string_value(json_object_get(bep, "canonicalBaseUrl"));
                if (cbu && cbu[0] && s_last_video_channel.handle[0] == '\0') {
                    const char *h = (cbu[0] == '/') ? (cbu + 1) : cbu;
                    if (h[0] == '@') {
                        snprintf(s_last_video_channel.handle, sizeof(s_last_video_channel.handle), "%s", h);
                    }
                }
            }
            const char *av = extract_thumbnail_url(json_object_get(rphr, "channelThumbnail"));
            if (av && av[0]) {
                if (out_avatar_url && out_avatar_url[0] == '\0') {
                    normalize_avatar_url(av, out_avatar_url, avatar_sz);
                }
                if (s_last_video_channel.avatar_url[0] == '\0') {
                    normalize_yt3_jpeg_url(av, s_last_video_channel.avatar_url,
                                           sizeof(s_last_video_channel.avatar_url), 1);
                }
            }
        }

        if (out_avatar_url && out_avatar_url[0] == '\0') {
            json_t *davm = json_object_get(node, "decoratedAvatarViewModel");
            if (json_is_object(davm)) {
                json_t *av_wrap = json_object_get(davm, "avatar");
                json_t *avm = json_is_object(av_wrap) ? json_object_get(av_wrap, "avatarViewModel") : NULL;
                const char *av = json_is_object(avm) ? extract_thumbnail_url(json_object_get(avm, "image")) : NULL;
                if (av && av[0]) {
                    normalize_avatar_url(av, out_avatar_url, avatar_sz);
                }
            }
        }

        /* 1b. Extraer contador real de comentarios (commentsEntryPointHeaderRenderer / engagementPanelTitleHeaderRenderer) */
        if (s_last_video_channel.comment_count_text[0] == '\0') {
            json_t *cephr = json_object_get(node, "commentsEntryPointHeaderRenderer");
            if (json_is_object(cephr)) {
                const char *cc = extract_text_obj(json_object_get(cephr, "commentCount"));
                if (cc && cc[0]) {
                    snprintf(s_last_video_channel.comment_count_text,
                             sizeof(s_last_video_channel.comment_count_text), "%s", cc);
                }
            }
        }
        if (s_last_video_channel.comment_count_text[0] == '\0') {
            json_t *epsl_c = json_object_get(node, "engagementPanelSectionListRenderer");
            if (json_is_object(epsl_c)) {
                const char *pan_id = json_string_value(json_object_get(epsl_c, "panelIdentifier"));
                const char *tgt_id = json_string_value(json_object_get(epsl_c, "targetId"));
                if ((pan_id && strstr(pan_id, "comment")) || (tgt_id && strstr(tgt_id, "comment"))) {
                    json_t *hdr = json_object_get(epsl_c, "header");
                    json_t *thr = json_is_object(hdr)
                        ? json_object_get(hdr, "engagementPanelTitleHeaderRenderer") : NULL;
                    if (json_is_object(thr)) {
                        const char *ci = extract_text_obj(json_object_get(thr, "contextualInfo"));
                        if (ci && ci[0]) {
                            snprintf(s_last_video_channel.comment_count_text,
                                     sizeof(s_last_video_channel.comment_count_text), "%s", ci);
                        }
                    }
                }
            }
        }

        /* 1c. Extraer contador real de likes (likeButtonViewModel / segmentedLikeDislikeButtonRenderer) */
        if (s_last_video_channel.like_count_text[0] == '\0') {
            json_t *lbvm = json_object_get(node, "likeButtonViewModel");
            if (json_is_object(lbvm)) {
                json_t *inner = json_object_get(lbvm, "likeButtonViewModel");
                if (json_is_object(inner)) lbvm = inner;
                json_t *tbvm = json_object_get(lbvm, "toggleButtonViewModel");
                if (json_is_object(tbvm)) {
                    json_t *tb_in = json_object_get(tbvm, "toggleButtonViewModel");
                    if (json_is_object(tb_in)) tbvm = tb_in;
                    json_t *dbvm = json_object_get(tbvm, "defaultButtonViewModel");
                    json_t *bvm = json_is_object(dbvm) ? json_object_get(dbvm, "buttonViewModel") : NULL;
                    const char *lt = json_is_object(bvm) ? json_string_value(json_object_get(bvm, "title")) : NULL;
                    if (lt && lt[0] && (isdigit((unsigned char)lt[0]) || (lt[0] == ' ' && isdigit((unsigned char)lt[1])))) {
                        while (*lt == ' ') lt++;
                        snprintf(s_last_video_channel.like_count_text,
                                 sizeof(s_last_video_channel.like_count_text), "%s", lt);
                    }
                }
            }
        }
        if (s_last_video_channel.like_count_text[0] == '\0') {
            json_t *sldr = json_object_get(node, "segmentedLikeDislikeButtonRenderer");
            if (json_is_object(sldr)) {
                json_t *lb = json_object_get(sldr, "likeButton");
                json_t *tbr = json_is_object(lb) ? json_object_get(lb, "toggleButtonRenderer") : NULL;
                const char *lt = json_is_object(tbr) ? extract_text_obj(json_object_get(tbr, "defaultText")) : NULL;
                if (lt && lt[0] && isdigit((unsigned char)lt[0])) {
                    snprintf(s_last_video_channel.like_count_text,
                             sizeof(s_last_video_channel.like_count_text), "%s", lt);
                }
            }
        }

        /* 2. Extraer token de continuacion de la seccion o panel de comentarios */
        if (out_cont_token && out_cont_token[0] == '\0') {
            json_t *isr = json_object_get(node, "itemSectionRenderer");
            if (json_is_object(isr)) {
                const char *sec_id = json_string_value(json_object_get(isr, "sectionIdentifier"));
                const char *tgt_id = json_string_value(json_object_get(isr, "targetId"));
                if ((sec_id && strstr(sec_id, "comment")) || (tgt_id && strstr(tgt_id, "comment"))) {
                    find_continuation_token_recursive(isr, 0, out_cont_token, token_sz);
                }
            }
            json_t *epsl = json_object_get(node, "engagementPanelSectionListRenderer");
            if (json_is_object(epsl) && out_cont_token[0] == '\0') {
                const char *pan_id = json_string_value(json_object_get(epsl, "panelIdentifier"));
                const char *tgt_id = json_string_value(json_object_get(epsl, "targetId"));
                if ((pan_id && strstr(pan_id, "comment")) || (tgt_id && strstr(tgt_id, "comment"))) {
                    find_continuation_token_recursive(epsl, 0, out_cont_token, token_sz);
                }
            }
        }

        /* 3. Extraer commentEntityPayload (nuevo modelo de comentarios de InnerTube) */
        if (comments && *count < cap) {
            json_t *cep = json_object_get(node, "commentEntityPayload");
            if (json_is_object(cep)) {
                json_t *props = json_object_get(cep, "properties");
                json_t *auth  = json_object_get(cep, "author");
                json_t *tool  = json_object_get(cep, "toolbar");
                const char *content_txt = json_is_object(props)
                    ? extract_text_obj(json_object_get(props, "content")) : NULL;
                const char *author_txt = json_is_object(auth)
                    ? json_string_value(json_object_get(auth, "displayName")) : NULL;
                const char *likes_txt = json_is_object(tool)
                    ? json_string_value(json_object_get(tool, "likeCountNotliked")) : NULL;
                if (content_txt && content_txt[0]) {
                    YoutubeComment *c = &comments[*count];
                    snprintf(c->author, sizeof(c->author), "%s", (author_txt && author_txt[0]) ? author_txt : "@usuario");
                    snprintf(c->text, sizeof(c->text), "%s", content_txt);
                    while (likes_txt && *likes_txt == ' ') likes_txt++;
                    snprintf(c->likes, sizeof(c->likes), "%s", (likes_txt && likes_txt[0]) ? likes_txt : "1");
                    (*count)++;
                    return;
                }
            }

            /* 4. Extraer commentRenderer clasico */
            json_t *cr = json_object_get(node, "commentRenderer");
            if (json_is_object(cr)) {
                char text_buf[256] = {0};
                extract_runs_concat(json_object_get(cr, "contentText"), text_buf, sizeof(text_buf));
                const char *author_txt = extract_text_obj(json_object_get(cr, "authorText"));
                const char *likes_txt  = extract_text_obj(json_object_get(cr, "voteCount"));
                if (text_buf[0] != '\0') {
                    YoutubeComment *c = &comments[*count];
                    snprintf(c->author, sizeof(c->author), "%s", (author_txt && author_txt[0]) ? author_txt : "@usuario");
                    snprintf(c->text, sizeof(c->text), "%s", text_buf);
                    while (likes_txt && *likes_txt == ' ') likes_txt++;
                    snprintf(c->likes, sizeof(c->likes), "%s", (likes_txt && likes_txt[0]) ? likes_txt : "1");
                    (*count)++;
                    return;
                }
            }
        }

        const char *key;
        json_t *val;
        int want_comments = (comments != NULL && cap > 0) ? 1 : 0;
        json_object_foreach(node, key, val) {
            if (strcmp(key, "responseContext") == 0 ||
                strcmp(key, "trackingParams") == 0 ||
                strcmp(key, "playerOverlays") == 0 ||
                strcmp(key, "secondaryResults") == 0 ||
                strcmp(key, "adPlacements") == 0 ||
                strcmp(key, "playerAds") == 0 ||
                strcmp(key, "topbar") == 0 ||
                strcmp(key, "loggingDirectives") == 0 ||
                strcmp(key, "cards") == 0 ||
                strcmp(key, "endscreen") == 0) {
                continue;
            }
            if (!want_comments &&
                (strcmp(key, "frameworkUpdates") == 0 ||
                 strcmp(key, "engagementPanels") == 0)) {
                continue;
            }
            walk_next_metadata(val, depth + 1, out_channel, channel_sz,
                               out_avatar_url, avatar_sz,
                               want_comments ? out_cont_token : NULL,
                               want_comments ? token_sz : 0,
                               comments, cap, count);
        }
    } else if (json_is_array(node)) {
        size_t idx;
        json_t *val;
        json_array_foreach(node, idx, val) {
            walk_next_metadata(val, depth + 1, out_channel, channel_sz,
                               out_avatar_url, avatar_sz,
                               out_cont_token, token_sz, comments, cap, count);
        }
    }
}

/* Recorta un sub-objeto JSON balanceado ("\"videoOwnerRenderer\":{...}") directamente del texto crudo
 * para evitar parsear 1.1 MB (~45,000 mallocs bajo __malloc_lock) cuando solo se requiere canal/avatar. */
static int find_json_key_object_slice(const char *raw, const char *key_token,
                                      const char **out_obj, size_t *out_len)
{
    if (!raw || !key_token || !out_obj || !out_len) return 0;
    const char *p = strstr(raw, key_token);
    if (!p) return 0;
    p += strlen(key_token);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '{') return 0;

    const char *start = p;
    int depth = 0;
    int in_str = 0;
    int esc = 0;
    for (const char *q = start; *q; q++) {
        char c = *q;
        if (in_str) {
            if (esc) {
                esc = 0;
            } else if (c == '\\') {
                esc = 1;
            } else if (c == '"') {
                in_str = 0;
            }
        } else {
            if (c == '"') {
                in_str = 1;
            } else if (c == '{') {
                depth++;
            } else if (c == '}') {
                depth--;
                if (depth == 0) {
                    size_t slen = (size_t)(q - start + 1);
                    if (slen > 2 && slen <= 65536) {
                        *out_obj = start;
                        *out_len = slen;
                        return 1;
                    }
                    return 0;
                }
            }
        }
    }
    return 0;
}

static int try_fast_parse_next_owner_only(const char *raw_json,
                                          char *out_channel, size_t channel_sz,
                                          char *out_avatar_url, size_t avatar_sz,
                                          unsigned int *out_count)
{
    static const struct {
        const char *token;
        const char *key;
    } k_slices[7] = {
        { "\"videoOwnerRenderer\":",               "videoOwnerRenderer" },
        { "\"slimOwnerRenderer\":",                "slimOwnerRenderer" },
        { "\"reelPlayerHeaderRenderer\":",         "reelPlayerHeaderRenderer" },
        { "\"decoratedAvatarViewModel\":",         "decoratedAvatarViewModel" },
        { "\"commentsEntryPointHeaderRenderer\":", "commentsEntryPointHeaderRenderer" },
        { "\"likeButtonViewModel\":",              "likeButtonViewModel" },
        { "\"segmentedLikeDislikeButtonRenderer\":", "segmentedLikeDislikeButtonRenderer" }
    };

    if (!raw_json) return 0;
    int matched = 0;
    for (int i = 0; i < 7; i++) {
        if (i == 3 && out_avatar_url && out_avatar_url[0] != '\0') {
            continue;
        }
        if (i == 6 && s_last_video_channel.like_count_text[0] != '\0') {
            continue;
        }
        const char *obj_ptr = NULL;
        size_t obj_len = 0;
        if (find_json_key_object_slice(raw_json, k_slices[i].token, &obj_ptr, &obj_len)) {
            json_error_t jerr;
            json_t *sub = json_loadb(obj_ptr, obj_len, 0, &jerr);
            if (sub) {
                json_t *wrap = json_object();
                if (wrap) {
                    json_object_set_new(wrap, k_slices[i].key, sub);
                    walk_next_metadata(wrap, 0, out_channel, channel_sz,
                                       out_avatar_url, avatar_sz,
                                       NULL, 0, NULL, 0, out_count);
                    json_decref(wrap);
                    if (i < 4) matched = 1;
                } else {
                    json_decref(sub);
                }
            }
        }
    }

    /* Extraer contador real de comentarios desde engagementPanelTitleHeaderRenderer del panel de comentarios */
    if (s_last_video_channel.comment_count_text[0] == '\0') {
        const char *scan = raw_json;
        while ((scan = strstr(scan, "\"engagementPanelTitleHeaderRenderer\":")) != NULL) {
            const char *obj_ptr = NULL;
            size_t obj_len = 0;
            if (find_json_key_object_slice(scan, "\"engagementPanelTitleHeaderRenderer\":", &obj_ptr, &obj_len)) {
                json_error_t jerr;
                json_t *sub = json_loadb(obj_ptr, obj_len, 0, &jerr);
                if (sub) {
                    const char *ci = extract_text_obj(json_object_get(sub, "contextualInfo"));
                    const char *tl = extract_text_obj(json_object_get(sub, "title"));
                    int is_cm_hdr = 0;
                    if (tl && tl[0]) {
                        if (strstr(tl, "Coment") || strstr(tl, "coment") ||
                            strstr(tl, "Comment") || strstr(tl, "comment") ||
                            strstr(tl, "Kommentar") || strstr(tl, "Комментар") ||
                            strstr(tl, "\xe3\x82\xb3\xe3\x83\xa1\xe3\x83\xb3\xe3\x83\x88")) {
                            is_cm_hdr = 1;
                        }
                    }
                    if (ci && ci[0] && (is_cm_hdr || isdigit((unsigned char)ci[0]))) {
                        snprintf(s_last_video_channel.comment_count_text,
                                 sizeof(s_last_video_channel.comment_count_text), "%s", ci);
                        json_decref(sub);
                        break;
                    }
                    json_decref(sub);
                }
            }
            scan += 37;
        }
    }

    return matched;
}

InnerTubeStatus innertube_get_comments(AuthSession *session,
                                       const char *video_id,
                                       const char *hl,
                                       const char *gl,
                                       char *out_channel,
                                       size_t channel_sz,
                                       char *out_avatar_url,
                                       size_t avatar_sz,
                                       YoutubeComment *out_comments,
                                       unsigned int capacity,
                                       unsigned int *out_count)
{
    if (!video_id || !video_id[0] || !out_count) {
        return IT_ERR_JSON;
    }
    *out_count = 0;
    int want_comments = (out_comments != NULL && capacity > 0) ? 1 : 0;
    if (out_channel && channel_sz > 0) out_channel[0] = '\0';
    if (out_avatar_url && avatar_sz > 0) out_avatar_url[0] = '\0';
    memset(&s_last_video_channel, 0, sizeof(s_last_video_channel));

    const char *safe_gl = sanitize_innertube_gl(gl);

    /* Armar payload para /youtubei/v1/next con videoId */
    json_t *req = json_object();
    json_t *ctx = json_object();
    json_t *cli = json_object();
    json_object_set_new(cli, "clientName", json_string("WEB"));
    json_object_set_new(cli, "clientVersion", json_string("2.20240725.01.00"));
    json_object_set_new(cli, "hl", json_string((hl && hl[0]) ? hl : i18n_get_hl()));
    json_object_set_new(cli, "gl", json_string(safe_gl));
    json_object_set_new(ctx, "client", cli);
    json_object_set_new(req, "context", ctx);
    json_object_set_new(req, "videoId", json_string(video_id));

    char *payload = json_dumps(req, JSON_COMPACT);
    json_decref(req);
    if (!payload) return IT_ERR_NO_MEM;

    char url[256];
    snprintf(url, sizeof(url), "%s/next?prettyPrint=false", INNERTUBE_BASE_URL);

    long http_code = 0;
    InnerTubeBuffer raw_buf = {0};
    InnerTubeStatus st = execute_innertube_http_post(url, payload, session, IT_CLIENT_WEB, &http_code, &raw_buf);
    free(payload);

    if (st != IT_OK || http_code != 200 || !raw_buf.data) {
        free(raw_buf.data);
        return IT_ERR_NETWORK;
    }

    if (!want_comments &&
        try_fast_parse_next_owner_only(raw_buf.data,
                                       out_channel, channel_sz,
                                       out_avatar_url, avatar_sz,
                                       out_count)) {
        free(raw_buf.data);
        raw_buf.data = NULL;
        vt_log(VT_LOG_INFO, "[InnerTube] /next (fast) video=%s canal='%s' id=%s handle=%s subs='%s' avatar=%s cc='%s' lk='%s'",
               video_id,
               (out_channel && out_channel[0]) ? out_channel : "",
               s_last_video_channel.channel_id,
               s_last_video_channel.handle,
               s_last_video_channel.subscribers,
               (out_avatar_url && out_avatar_url[0]) ? "si" : "no",
               s_last_video_channel.comment_count_text,
               s_last_video_channel.like_count_text);
        return IT_OK;
    }

    json_error_t jerr;
    json_t *root = json_loads(raw_buf.data, 0, &jerr);
    free(raw_buf.data);
    raw_buf.data = NULL;
    if (!root) return IT_ERR_JSON;

    char cont_token[1024] = {0};
    walk_next_metadata(root, 0, out_channel, channel_sz,
                       out_avatar_url, avatar_sz,
                       want_comments ? cont_token : NULL,
                       want_comments ? sizeof(cont_token) : 0,
                       out_comments, capacity, out_count);
    json_decref(root);

    /* Solo pedir el segundo lote de comentarios si la UI realmente los solicito (panel abierto) */
    if (want_comments && *out_count == 0 && cont_token[0] != '\0') {
        json_t *creq = json_object();
        json_t *cctx = json_object();
        json_t *ccli = json_object();
        json_object_set_new(ccli, "clientName", json_string("WEB"));
        json_object_set_new(ccli, "clientVersion", json_string("2.20240725.01.00"));
        json_object_set_new(ccli, "hl", json_string((hl && hl[0]) ? hl : i18n_get_hl()));
        json_object_set_new(ccli, "gl", json_string(safe_gl));
        json_object_set_new(cctx, "client", ccli);
        json_object_set_new(creq, "context", cctx);
        json_object_set_new(creq, "continuation", json_string(cont_token));

        char *cpayload = json_dumps(creq, JSON_COMPACT);
        json_decref(creq);
        if (cpayload) {
            InnerTubeBuffer cbuf = {0};
            long ch_code = 0;
            if (execute_innertube_http_post(url, cpayload, session, IT_CLIENT_WEB, &ch_code, &cbuf) == IT_OK &&
                ch_code == 200 && cbuf.data) {
                json_t *croot = json_loads(cbuf.data, 0, &jerr);
                free(cbuf.data);
                cbuf.data = NULL;
                if (croot) {
                    walk_next_metadata(croot, 0, out_channel, channel_sz,
                                       out_avatar_url, avatar_sz,
                                       NULL, 0,
                                       out_comments, capacity, out_count);
                    json_decref(croot);
                }
            } else {
                free(cbuf.data);
            }
            free(cpayload);
        }
    }

    vt_log(VT_LOG_INFO, "[InnerTube] /next video=%s canal='%s' id=%s handle=%s subs='%s' avatar=%s comments=%u",
           video_id,
           (out_channel && out_channel[0]) ? out_channel : "",
           s_last_video_channel.channel_id,
           s_last_video_channel.handle,
           s_last_video_channel.subscribers,
           (out_avatar_url && out_avatar_url[0]) ? "si" : "no",
           *out_count);
    return IT_OK;
}

/* =========================================================================
 * Pagina de Canal de YouTube (Header, En Vivo, Videos, Publicaciones, Shorts)
 * ========================================================================= */

typedef struct ChannelTabParams {
    char videos[160];
    char shorts[160];
    char posts[160];
    char live[160];
} ChannelTabParams;

static void pick_best_source_url(json_t *arr, int max_preferred_w, char *out, size_t out_sz, int upgrade_avatar)
{
    if (!json_is_array(arr) || !out || out_sz == 0) return;
    const char *best_url = NULL;
    int best_w = -1;
    const char *fallback_url = NULL;

    size_t i;
    json_t *item;
    json_array_foreach(arr, i, item) {
        if (!json_is_object(item)) continue;
        const char *u = json_string_value(json_object_get(item, "url"));
        if (!u || !u[0]) continue;
        int w = (int)json_integer_value(json_object_get(item, "width"));
        if (!fallback_url) fallback_url = u;
        if (max_preferred_w > 0) {
            if (w > 0 && w <= max_preferred_w && w > best_w) {
                best_w = w;
                best_url = u;
            }
        } else {
            if (w >= best_w) {
                best_w = w;
                best_url = u;
            }
        }
    }
    if (!best_url) best_url = fallback_url;
    if (best_url) {
        normalize_yt3_jpeg_url(best_url, out, out_sz, upgrade_avatar);
    }
}

static void find_channel_id_in_search(json_t *node, int depth, char *out_id, size_t id_sz,
                                      char *out_handle, size_t handle_sz,
                                      char *out_subs, size_t subs_sz,
                                      char *out_avatar, size_t avatar_sz)
{
    if (!node || depth > 22 || !out_id || out_id[0] != '\0') return;
    if (json_is_object(node)) {
        json_t *cr = json_object_get(node, "channelRenderer");
        if (json_is_object(cr)) {
            const char *cid = json_string_value(json_object_get(cr, "channelId"));
            if (cid && strncmp(cid, "UC", 2) == 0) {
                snprintf(out_id, id_sz, "%s", cid);
                const char *sub_txt = extract_text_obj(json_object_get(cr, "subscriberCountText"));
                const char *vid_txt = extract_text_obj(json_object_get(cr, "videoCountText"));
                if (sub_txt && sub_txt[0] == '@' && out_handle && out_handle[0] == '\0') {
                    snprintf(out_handle, handle_sz, "%s", sub_txt);
                    if (vid_txt && vid_txt[0] && out_subs && out_subs[0] == '\0') {
                        snprintf(out_subs, subs_sz, "%s", vid_txt);
                    }
                } else if (sub_txt && sub_txt[0] && out_subs && out_subs[0] == '\0') {
                    snprintf(out_subs, subs_sz, "%s", sub_txt);
                }
                if (out_avatar && out_avatar[0] == '\0') {
                    json_t *th = json_object_get(cr, "thumbnail");
                    if (json_is_object(th)) {
                        pick_best_source_url(json_object_get(th, "thumbnails"), 240, out_avatar, avatar_sz, 1);
                    }
                }
                return;
            }
        }
        const char *k;
        json_t *v;
        json_object_foreach(node, k, v) {
            if (out_id[0] != '\0') break;
            if (strcmp(k, "responseContext") == 0 || strcmp(k, "trackingParams") == 0) continue;
            find_channel_id_in_search(v, depth + 1, out_id, id_sz, out_handle, handle_sz,
                                      out_subs, subs_sz, out_avatar, avatar_sz);
        }
    } else if (json_is_array(node)) {
        size_t i;
        json_t *v;
        json_array_foreach(node, i, v) {
            if (out_id[0] != '\0') break;
            find_channel_id_in_search(v, depth + 1, out_id, id_sz, out_handle, handle_sz,
                                      out_subs, subs_sz, out_avatar, avatar_sz);
        }
    }
}

static void extract_channel_header(json_t *node, int depth, YoutubeChannelPage *page, ChannelTabParams *tabs)
{
    if (!node || depth > 20 || !page) return;

    if (json_is_object(node)) {
        /* 1. Nuevo modelo pageHeaderViewModel */
        json_t *phvm = json_object_get(node, "pageHeaderViewModel");
        if (json_is_object(phvm)) {
            if (page->name[0] == '\0') {
                json_t *t = json_object_get(phvm, "title");
                json_t *dtvm = json_is_object(t) ? json_object_get(t, "dynamicTextViewModel") : NULL;
                json_t *txt = json_is_object(dtvm) ? json_object_get(dtvm, "text") : NULL;
                const char *c = json_is_object(txt) ? json_string_value(json_object_get(txt, "content")) : NULL;
                if (c && c[0]) snprintf(page->name, sizeof(page->name), "%s", c);
            }
            json_t *meta = json_object_get(phvm, "metadata");
            json_t *cmvm = json_is_object(meta) ? json_object_get(meta, "contentMetadataViewModel") : NULL;
            json_t *rows = json_is_object(cmvm) ? json_object_get(cmvm, "metadataRows") : NULL;
            if (json_is_array(rows)) {
                size_t ri;
                json_t *row;
                json_array_foreach(rows, ri, row) {
                    json_t *parts = json_is_object(row) ? json_object_get(row, "metadataParts") : NULL;
                    if (!json_is_array(parts)) continue;
                    size_t pi;
                    json_t *part;
                    json_array_foreach(parts, pi, part) {
                        json_t *pt = json_is_object(part) ? json_object_get(part, "text") : NULL;
                        const char *pc = json_is_object(pt) ? json_string_value(json_object_get(pt, "content")) : NULL;
                        if (!pc || !pc[0]) continue;
                        if (pc[0] == '@' && page->handle[0] == '\0') {
                            snprintf(page->handle, sizeof(page->handle), "%s", pc);
                        } else if (page->subscribers[0] == '\0' &&
                                   (strstr(pc, "suscriptor") || strstr(pc, "subscriber") || strstr(pc, "Suscriptor"))) {
                            snprintf(page->subscribers, sizeof(page->subscribers), "%s", pc);
                        }
                    }
                }
            }
            if (page->description[0] == '\0') {
                json_t *desc = json_object_get(phvm, "description");
                json_t *dpvm = json_is_object(desc) ? json_object_get(desc, "descriptionPreviewViewModel") : NULL;
                json_t *dtxt = json_is_object(dpvm) ? json_object_get(dpvm, "description") : NULL;
                const char *dc = json_is_object(dtxt) ? json_string_value(json_object_get(dtxt, "content")) : NULL;
                if (dc && dc[0]) snprintf(page->description, sizeof(page->description), "%s", dc);
            }
            if (page->avatar_url[0] == '\0') {
                json_t *img = json_object_get(phvm, "image");
                json_t *davm = json_is_object(img) ? json_object_get(img, "decoratedAvatarViewModel") : NULL;
                json_t *av = json_is_object(davm) ? json_object_get(davm, "avatar") : NULL;
                json_t *avm = json_is_object(av) ? json_object_get(av, "avatarViewModel") : NULL;
                json_t *aimg = json_is_object(avm) ? json_object_get(avm, "image") : NULL;
                json_t *srcs = json_is_object(aimg) ? json_object_get(aimg, "sources") : NULL;
                if (json_is_array(srcs)) {
                    pick_best_source_url(srcs, 240, page->avatar_url, sizeof(page->avatar_url), 1);
                }
            }
            if (page->banner_url[0] == '\0') {
                json_t *ban = json_object_get(phvm, "banner");
                json_t *ibvm = json_is_object(ban) ? json_object_get(ban, "imageBannerViewModel") : NULL;
                json_t *bimg = json_is_object(ibvm) ? json_object_get(ibvm, "image") : NULL;
                json_t *srcs = json_is_object(bimg) ? json_object_get(bimg, "sources") : NULL;
                if (json_is_array(srcs)) {
                    pick_best_source_url(srcs, 1280, page->banner_url, sizeof(page->banner_url), 0);
                }
            }
        }

        /* 2. Modelo clasico c4TabbedHeaderRenderer */
        json_t *c4 = json_object_get(node, "c4TabbedHeaderRenderer");
        if (json_is_object(c4)) {
            const char *t = json_string_value(json_object_get(c4, "title"));
            if (t && t[0] && page->name[0] == '\0') snprintf(page->name, sizeof(page->name), "%s", t);
            const char *h = extract_text_obj(json_object_get(c4, "channelHandleText"));
            if (h && h[0] && page->handle[0] == '\0') snprintf(page->handle, sizeof(page->handle), "%s", h);
            const char *s = extract_text_obj(json_object_get(c4, "subscriberCountText"));
            if (s && s[0] && page->subscribers[0] == '\0') snprintf(page->subscribers, sizeof(page->subscribers), "%s", s);
            if (page->avatar_url[0] == '\0') {
                json_t *av = json_object_get(c4, "avatar");
                if (json_is_object(av)) {
                    pick_best_source_url(json_object_get(av, "thumbnails"), 240, page->avatar_url, sizeof(page->avatar_url), 1);
                }
            }
            if (page->banner_url[0] == '\0') {
                json_t *ban = json_object_get(c4, "tvBanner");
                if (!json_is_object(ban)) ban = json_object_get(c4, "banner");
                if (!json_is_object(ban)) ban = json_object_get(c4, "mobileBanner");
                if (json_is_object(ban)) {
                    pick_best_source_url(json_object_get(ban, "thumbnails"), 1280, page->banner_url, sizeof(page->banner_url), 0);
                }
            }
        }

        /* 3. channelMetadataRenderer (siempre presente con descripcion y vanityChannelUrl) */
        json_t *cmr = json_object_get(node, "channelMetadataRenderer");
        if (json_is_object(cmr)) {
            const char *t = json_string_value(json_object_get(cmr, "title"));
            if (t && t[0] && page->name[0] == '\0') snprintf(page->name, sizeof(page->name), "%s", t);
            const char *d = json_string_value(json_object_get(cmr, "description"));
            if (d && d[0] && page->description[0] == '\0') snprintf(page->description, sizeof(page->description), "%s", d);
            const char *eid = json_string_value(json_object_get(cmr, "externalId"));
            if (eid && strncmp(eid, "UC", 2) == 0 && page->channel_id[0] == '\0') {
                snprintf(page->channel_id, sizeof(page->channel_id), "%s", eid);
            }
            const char *vanity = json_string_value(json_object_get(cmr, "vanityChannelUrl"));
            if (vanity && page->handle[0] == '\0') {
                const char *at = strchr(vanity, '@');
                if (at && at[1]) snprintf(page->handle, sizeof(page->handle), "%s", at);
            }
            if (page->avatar_url[0] == '\0') {
                json_t *av = json_object_get(cmr, "avatar");
                if (json_is_object(av)) {
                    pick_best_source_url(json_object_get(av, "thumbnails"), 240, page->avatar_url, sizeof(page->avatar_url), 1);
                }
            }
        }

        /* 4. Pestanas del canal (Videos, Shorts, Publicaciones/Comunidad, En vivo) */
        if (tabs) {
            json_t *tr = json_object_get(node, "tabRenderer");
            if (json_is_object(tr)) {
                json_t *ep = json_object_get(tr, "endpoint");
                json_t *bep = json_is_object(ep) ? json_object_get(ep, "browseEndpoint") : NULL;
                const char *params = json_is_object(bep) ? json_string_value(json_object_get(bep, "params")) : NULL;
                json_t *cm = json_is_object(ep) ? json_object_get(ep, "commandMetadata") : NULL;
                json_t *wcm = json_is_object(cm) ? json_object_get(cm, "webCommandMetadata") : NULL;
                const char *wurl = json_is_object(wcm) ? json_string_value(json_object_get(wcm, "url")) : NULL;
                const char *ttitle = json_string_value(json_object_get(tr, "title"));

                if (params && params[0]) {
                    if ((wurl && strstr(wurl, "/videos")) ||
                        (ttitle && (strcasecmp(ttitle, "Videos") == 0 || strcasecmp(ttitle, "Vídeos") == 0))) {
                        if (tabs->videos[0] == '\0') snprintf(tabs->videos, sizeof(tabs->videos), "%s", params);
                    } else if ((wurl && strstr(wurl, "/shorts")) ||
                               (ttitle && strcasecmp(ttitle, "Shorts") == 0)) {
                        if (tabs->shorts[0] == '\0') snprintf(tabs->shorts, sizeof(tabs->shorts), "%s", params);
                    } else if ((wurl && (strstr(wurl, "/posts") || strstr(wurl, "/community"))) ||
                               (ttitle && (strstr(ttitle, "Publicacion") || strstr(ttitle, "Comunidad") ||
                                           strstr(ttitle, "Posts") || strstr(ttitle, "Community")))) {
                        if (tabs->posts[0] == '\0') snprintf(tabs->posts, sizeof(tabs->posts), "%s", params);
                    } else if ((wurl && strstr(wurl, "/streams")) ||
                               (ttitle && (strstr(ttitle, "En vivo") || strstr(ttitle, "Directo") ||
                                           strcasecmp(ttitle, "Live") == 0))) {
                        if (tabs->live[0] == '\0') snprintf(tabs->live, sizeof(tabs->live), "%s", params);
                    }
                }
            }
        }

        const char *k;
        json_t *v;
        json_object_foreach(node, k, v) {
            if (strcmp(k, "responseContext") == 0 || strcmp(k, "trackingParams") == 0 ||
                strcmp(k, "frameworkUpdates") == 0 || strcmp(k, "topbar") == 0) {
                continue;
            }
            extract_channel_header(v, depth + 1, page, tabs);
        }
    } else if (json_is_array(node)) {
        size_t i;
        json_t *v;
        json_array_foreach(node, i, v) {
            extract_channel_header(v, depth + 1, page, tabs);
        }
    }
}

static void walk_channel_posts(json_t *node, int depth,
                               YoutubeChannelPost *posts, unsigned int cap, unsigned int *count)
{
    if (!node || depth > 24 || !posts || !count || *count >= cap) return;

    if (json_is_object(node)) {
        json_t *bpr = json_object_get(node, "backstagePostRenderer");
        if (json_is_object(bpr)) {
            YoutubeChannelPost p;
            memset(&p, 0, sizeof(p));

            const char *pid = json_string_value(json_object_get(bpr, "postId"));
            if (pid && pid[0]) {
                for (unsigned int i = 0; i < *count; i++) {
                    if (strcmp(posts[i].id, pid) == 0) return;
                }
                snprintf(p.id, sizeof(p.id), "%s", pid);
            }

            extract_runs_concat(json_object_get(bpr, "contentText"), p.text, sizeof(p.text));
            const char *pub = extract_text_obj(json_object_get(bpr, "publishedTimeText"));
            if (pub && pub[0]) snprintf(p.published, sizeof(p.published), "%s", pub);

            const char *votes = extract_text_obj(json_object_get(bpr, "voteCount"));
            snprintf(p.likes, sizeof(p.likes), "%s", (votes && votes[0]) ? votes : "0");

            json_t *ab = json_object_get(bpr, "actionButtons");
            json_t *cabr = json_is_object(ab) ? json_object_get(ab, "commentActionButtonsRenderer") : NULL;
            json_t *rbtn = json_is_object(cabr) ? json_object_get(cabr, "replyButton") : NULL;
            json_t *br = json_is_object(rbtn) ? json_object_get(rbtn, "buttonRenderer") : NULL;
            const char *cmts = json_is_object(br) ? extract_text_obj(json_object_get(br, "text")) : NULL;
            if (cmts && cmts[0]) snprintf(p.comments, sizeof(p.comments), "%s", cmts);

            json_t *att = json_object_get(bpr, "backstageAttachment");
            if (json_is_object(att)) {
                json_t *bir = json_object_get(att, "backstageImageRenderer");
                json_t *pmir = json_object_get(att, "postMultiImageRenderer");
                json_t *vr = json_object_get(att, "videoRenderer");
                if (json_is_object(bir)) {
                    json_t *img = json_object_get(bir, "image");
                    if (json_is_object(img)) {
                        pick_best_source_url(json_object_get(img, "thumbnails"), 640,
                                             p.image_url, sizeof(p.image_url), 0);
                        p.image_count = 1;
                    }
                } else if (json_is_object(pmir)) {
                    json_t *imgs = json_object_get(pmir, "images");
                    if (json_is_array(imgs) && json_array_size(imgs) > 0) {
                        p.image_count = (int)json_array_size(imgs);
                        json_t *first = json_array_get(imgs, 0);
                        json_t *fbir = json_is_object(first) ? json_object_get(first, "backstageImageRenderer") : NULL;
                        json_t *fimg = json_is_object(fbir) ? json_object_get(fbir, "image") : NULL;
                        if (json_is_object(fimg)) {
                            pick_best_source_url(json_object_get(fimg, "thumbnails"), 640,
                                                 p.image_url, sizeof(p.image_url), 0);
                        }
                    }
                } else if (json_is_object(vr)) {
                    json_t *th = json_object_get(vr, "thumbnail");
                    if (json_is_object(th)) {
                        pick_best_source_url(json_object_get(th, "thumbnails"), 480,
                                             p.image_url, sizeof(p.image_url), 0);
                        p.image_count = 1;
                    }
                }
            }

            if (p.text[0] != '\0' || p.image_url[0] != '\0') {
                posts[*count] = p;
                (*count)++;
            }
            return;
        }

        const char *k;
        json_t *v;
        json_object_foreach(node, k, v) {
            if (*count >= cap) break;
            if (strcmp(k, "responseContext") == 0 || strcmp(k, "trackingParams") == 0 ||
                strcmp(k, "frameworkUpdates") == 0) {
                continue;
            }
            walk_channel_posts(v, depth + 1, posts, cap, count);
        }
    } else if (json_is_array(node)) {
        size_t i;
        json_t *v;
        json_array_foreach(node, i, v) {
            if (*count >= cap) break;
            walk_channel_posts(v, depth + 1, posts, cap, count);
        }
    }
}

static void merge_channel_videos(YoutubeChannelPage *page, const YoutubeVideo *batch,
                                 unsigned int batch_count, int live_only)
{
    if (!page || !batch) return;
    for (unsigned int i = 0; i < batch_count; i++) {
        YoutubeVideo v = batch[i];
        if (v.channel[0] == '\0' && page->name[0] != '\0') {
            snprintf(v.channel, sizeof(v.channel), "%s", page->name);
        }
        if (v.is_live) {
            if (page->live_count < CHANNEL_MAX_LIVE &&
                !video_already_added(page->live_videos, page->live_count, v.id)) {
                page->live_videos[page->live_count++] = v;
            }
        } else if (!live_only) {
            if (page->video_count < CHANNEL_MAX_VIDEOS &&
                !video_already_added(page->live_videos, page->live_count, v.id) &&
                !video_already_added(page->videos, page->video_count, v.id)) {
                page->videos[page->video_count++] = v;
            }
        }
    }
}

InnerTubeStatus innertube_fetch_channel(AuthSession *session,
                                        const char *channel_id,
                                        const char *channel_name,
                                        const char *hl,
                                        const char *gl,
                                        YoutubeChannelPage *out_page)
{
    if (!out_page) return IT_ERR_JSON;
    memset(out_page, 0, sizeof(*out_page));

    if (channel_id && strncmp(channel_id, "UC", 2) == 0) {
        snprintf(out_page->channel_id, sizeof(out_page->channel_id), "%s", channel_id);
    }
    if (channel_name && channel_name[0]) {
        snprintf(out_page->name, sizeof(out_page->name), "%s", channel_name);
    }

    /* 0. Si no tenemos channel_id (UC...), resolverlo buscando el canal por nombre */
    if (out_page->channel_id[0] == '\0' && channel_name && channel_name[0]) {
        void *sroot = NULL;
        if (innertube_post_endpoint("search", session, IT_CLIENT_WEB, hl, gl,
                                    NULL, channel_name, "EgIQAg==", &sroot) == IT_OK && sroot) {
            find_channel_id_in_search((json_t *)sroot, 0,
                                      out_page->channel_id, sizeof(out_page->channel_id),
                                      out_page->handle, sizeof(out_page->handle),
                                      out_page->subscribers, sizeof(out_page->subscribers),
                                      out_page->avatar_url, sizeof(out_page->avatar_url));
            json_decref((json_t *)sroot);
        }
        if (out_page->channel_id[0] == '\0') {
            sroot = NULL;
            if (innertube_post_endpoint("search", session, IT_CLIENT_WEB, hl, gl,
                                        NULL, channel_name, NULL, &sroot) == IT_OK && sroot) {
                find_channel_id_in_search((json_t *)sroot, 0,
                                          out_page->channel_id, sizeof(out_page->channel_id),
                                          out_page->handle, sizeof(out_page->handle),
                                          out_page->subscribers, sizeof(out_page->subscribers),
                                          out_page->avatar_url, sizeof(out_page->avatar_url));
                json_decref((json_t *)sroot);
            }
        }
    }

    if (out_page->channel_id[0] == '\0') {
        vt_log(VT_LOG_WARN, "[InnerTube] No se pudo resolver channel_id para '%s'",
               channel_name ? channel_name : "");
        return IT_ERR_NETWORK;
    }

    /* Desactivar filtros de historial/vistos para mostrar todo el catalogo del canal */
    int prev_skip_w = s_skip_watched_videos;
    int prev_skip_h = s_skip_home_seen;
    int prev_rec_h = s_record_home_seen;
    s_skip_watched_videos = 0;
    s_skip_home_seen = 0;
    s_record_home_seen = 0;

    ChannelTabParams tabs;
    memset(&tabs, 0, sizeof(tabs));

    YoutubeVideo *tmp_batch = (YoutubeVideo *)calloc(CHANNEL_MAX_VIDEOS, sizeof(YoutubeVideo));
    if (!tmp_batch) {
        s_skip_watched_videos = prev_skip_w;
        s_skip_home_seen = prev_skip_h;
        s_record_home_seen = prev_rec_h;
        return IT_ERR_NO_MEM;
    }

    /* 1. Pagina principal del canal: cabecera, banner, directos activos, videos, posts y tabs */
    void *raw_root = NULL;
    InnerTubeStatus st = innertube_post_endpoint("browse", session, IT_CLIENT_WEB, hl, gl,
                                                 out_page->channel_id, NULL, NULL, &raw_root);
    if (st == IT_OK && raw_root) {
        json_t *root = (json_t *)raw_root;
        extract_channel_header(root, 0, out_page, &tabs);

        unsigned int cnt = 0;
        InnerTubeBundleWalkCtx bctx;
        memset(&bctx, 0, sizeof(bctx));
        bctx.videos = tmp_batch;
        bctx.vid_cap = CHANNEL_MAX_VIDEOS;
        bctx.vid_count = &cnt;
        bctx.shorts = out_page->shorts;
        bctx.sh_cap = CHANNEL_MAX_SHORTS;
        bctx.sh_count = &out_page->shorts_count;
        bctx.posts = out_page->posts;
        bctx.post_cap = CHANNEL_MAX_POSTS;
        bctx.post_count = &out_page->post_count;
        walk_innertube_bundle(root, &bctx);
        merge_channel_videos(out_page, tmp_batch, cnt, 0);
        json_decref(root);
    }

    /* 2. Pestana de Videos del canal (para traer la lista completa de videos normales) */
    if (tabs.videos[0] != '\0' && out_page->video_count < 18) {
        raw_root = NULL;
        if (innertube_post_endpoint("browse", session, IT_CLIENT_WEB, hl, gl,
                                    out_page->channel_id, NULL, tabs.videos, &raw_root) == IT_OK && raw_root) {
            json_t *root = (json_t *)raw_root;
            unsigned int cnt = 0;
            walk_innertube_json(root, 0, 0, tmp_batch, CHANNEL_MAX_VIDEOS, &cnt);
            merge_channel_videos(out_page, tmp_batch, cnt, 0);
            json_decref(root);
        }
    }

    /* 3. Pestana de Publicaciones / Comunidad (solo si el canal tiene esa pestana) */
    if (tabs.posts[0] != '\0' && out_page->post_count < 4) {
        raw_root = NULL;
        if (innertube_post_endpoint("browse", session, IT_CLIENT_WEB, hl, gl,
                                    out_page->channel_id, NULL, tabs.posts, &raw_root) == IT_OK && raw_root) {
            json_t *root = (json_t *)raw_root;
            walk_channel_posts(root, 0, out_page->posts, CHANNEL_MAX_POSTS, &out_page->post_count);
            json_decref(root);
        }
    }

    /* 4. Pestana de Shorts del canal (si no vinieron suficientes en el inicio del canal) */
    if (tabs.shorts[0] != '\0' && out_page->shorts_count < 6) {
        raw_root = NULL;
        if (innertube_post_endpoint("browse", session, IT_CLIENT_WEB, hl, gl,
                                    out_page->channel_id, NULL, tabs.shorts, &raw_root) == IT_OK && raw_root) {
            json_t *root = (json_t *)raw_root;
            walk_innertube_json(root, 0, 1, out_page->shorts, CHANNEL_MAX_SHORTS, &out_page->shorts_count);
            json_decref(root);
        }
    }

    /* 5. Pestana de En Vivo (solo para detectar transmision activa si no salio en la portada) */
    if (tabs.live[0] != '\0' && out_page->live_count == 0) {
        raw_root = NULL;
        if (innertube_post_endpoint("browse", session, IT_CLIENT_WEB, hl, gl,
                                    out_page->channel_id, NULL, tabs.live, &raw_root) == IT_OK && raw_root) {
            json_t *root = (json_t *)raw_root;
            unsigned int cnt = 0;
            walk_innertube_json(root, 0, 0, tmp_batch, CHANNEL_MAX_VIDEOS, &cnt);
            merge_channel_videos(out_page, tmp_batch, cnt, 1);
            json_decref(root);
        }
    }

    free(tmp_batch);

    /* Rellenar nombre de canal en los Shorts si venia vacio */
    for (unsigned int i = 0; i < out_page->shorts_count; i++) {
        if (out_page->shorts[i].channel[0] == '\0' && out_page->name[0] != '\0') {
            snprintf(out_page->shorts[i].channel, sizeof(out_page->shorts[i].channel), "%s", out_page->name);
        }
    }

    s_skip_watched_videos = prev_skip_w;
    s_skip_home_seen = prev_skip_h;
    s_record_home_seen = prev_rec_h;

    vt_log(VT_LOG_INFO,
           "[InnerTube] Canal '%s' (%s) handle=%s subs='%s' live=%u videos=%u posts=%u shorts=%u banner=%s avatar=%s",
           out_page->name, out_page->channel_id, out_page->handle, out_page->subscribers,
           out_page->live_count, out_page->video_count, out_page->post_count, out_page->shorts_count,
           out_page->banner_url[0] ? "si" : "no", out_page->avatar_url[0] ? "si" : "no");

    return (out_page->name[0] != '\0' || out_page->video_count > 0 || out_page->live_count > 0)
           ? IT_OK : st;
}

static long execute_authenticated_tracking_get_once(const char *url, const AuthSession *session)
{
    if (!url || !url[0] || !session || !session->logged_in || !session->access_token[0]) return 0;

    int curl_slot = -1;
    CURL *curl = it_curl_acquire(&curl_slot, NULL);
    if (!curl) return 0;

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers,
        "User-Agent: Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version");
    headers = curl_slist_append(headers, "Origin: https://www.youtube.com");
    headers = curl_slist_append(headers, "Referer: https://www.youtube.com/tv");
    headers = curl_slist_append(headers, "X-YouTube-Client-Name: 7");
    headers = curl_slist_append(headers, "X-YouTube-Client-Version: 5.20260707");
    headers = curl_slist_append(headers, "X-Goog-AuthUser: 0");

    char auth_header[640];
    snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", session->access_token);
    headers = curl_slist_append(headers, auth_header);

    InnerTubeBuffer discard_buf = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_UNRESTRICTED_AUTH, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, innertube_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&discard_buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);

    curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    free(discard_buf.data);
    curl_slist_free_all(headers);
    it_curl_release(curl, curl_slot);
    return http_code;
}

static long execute_authenticated_tracking_get(const char *url, AuthSession *session)
{
    long code = execute_authenticated_tracking_get_once(url, session);
    if (code == 401 && session && session->logged_in) {
        if (auth_refresh_access_token(session) == AUTH_OK) {
            code = execute_authenticated_tracking_get_once(url, session);
        }
    }
    return code;
}

/* Extrae el valor crudo (ya URL-encoded) de un parametro query de una URL (ej. ei, vm, of) */
static int extract_url_query_param(const char *url, const char *param_name, char *out, size_t out_sz)
{
    if (!url || !param_name || !out || out_sz == 0) return 0;
    out[0] = '\0';
    size_t plen = strlen(param_name);
    const char *p = strchr(url, '?');
    if (!p) return 0;
    p++;
    while (*p) {
        if (strncmp(p, param_name, plen) == 0 && p[plen] == '=') {
            const char *val = p + plen + 1;
            const char *end = strchr(val, '&');
            size_t vlen = end ? (size_t)(end - val) : strlen(val);
            if (vlen > 0 && vlen < out_sz) {
                memcpy(out, val, vlen);
                out[vlen] = '\0';
                return 1;
            }
            return 0;
        }
        const char *amp = strchr(p, '&');
        if (!amp) break;
        p = amp + 1;
    }
    return 0;
}

static void generate_unique_cpn(char *out_cpn, const char *video_id)
{
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_";
    static unsigned int s_cpn_seq = 1;
    s_cpn_seq++;
    unsigned int seed = s_cpn_seq * 2654435761u;
    if (video_id) {
        for (int i = 0; video_id[i]; i++) {
            seed = (seed ^ (unsigned char)video_id[i]) * 16777619u + (unsigned int)i;
        }
    }
    for (int i = 0; i < 16; i++) {
        seed = seed * 1103515245u + 12345u + (unsigned int)rand();
        out_cpn[i] = alphabet[(seed >> 16) & 63];
    }
    out_cpn[16] = '\0';
}

static char s_visitor_data[1024] = {0};

static void ensure_visitor_data(void)
{
    if (s_visitor_data[0] != '\0') return;

    it_ensure_mutex();
    if (s_visitor_mtx >= 0) sceKernelLockMutex(s_visitor_mtx, 1, NULL);
    if (s_visitor_data[0] != '\0') {
        if (s_visitor_mtx >= 0) sceKernelUnlockMutex(s_visitor_mtx, 1);
        return;
    }

    int curl_slot = -1;
    CURL *curl = it_curl_acquire(&curl_slot, NULL);
    if (!curl) {
        if (s_visitor_mtx >= 0) sceKernelUnlockMutex(s_visitor_mtx, 1);
        return;
    }

    InnerTubeBuffer raw_buf = {0};
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15");

    curl_easy_setopt(curl, CURLOPT_URL, "https://www.youtube.com/sw.js_data");
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, innertube_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&raw_buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(headers);
    it_curl_release(curl, curl_slot);

    if (res == CURLE_OK && http_code == 200 && raw_buf.data && raw_buf.size > 30) {
        const char *p = raw_buf.data;
        while ((p = strstr(p, "\"Cg")) != NULL) {
            const char *start = p + 1;
            const char *end = strchr(start, '"');
            if (!end) break;
            size_t len = (size_t)(end - start);
            if (len >= 20 && len < sizeof(s_visitor_data)) {
                int valid = 1;
                for (size_t i = 0; i < len; i++) {
                    unsigned char ch = (unsigned char)start[i];
                    if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                          (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '%' || ch == '=')) {
                        valid = 0;
                        break;
                    }
                }
                if (valid) {
                    memcpy(s_visitor_data, start, len);
                    s_visitor_data[len] = '\0';
                    vt_log(VT_LOG_INFO, "[InnerTube] visitorData obtenido (%u chars)", (unsigned int)len);
                    break;
                }
            }
            p = end + 1;
        }
    } else {
        vt_log(VT_LOG_WARN, "[InnerTube] No se pudo obtener visitorData (curl=%d http=%ld)",
               (int)res, http_code);
    }

    if (raw_buf.data) free(raw_buf.data);
    if (s_visitor_mtx >= 0) sceKernelUnlockMutex(s_visitor_mtx, 1);
}

void innertube_prewarm_visitor_data(void)
{
    ensure_visitor_data();
}

static json_t *request_player_tracking_json(AuthSession *session,
                                            const char *video_id,
                                            const char *cpn,
                                            const char *hl,
                                            const char *gl,
                                            int client_mode)
{
    json_t *req = json_object();
    json_t *context = json_object();
    json_t *client = json_object();

    const char *custom_ua = NULL;
    const char *yt_client_id = NULL;
    const char *yt_client_ver = NULL;
    int is_mobile_client = 0;

    if (client_mode == 1) {
        /* ANDROID_VR: Devuelve streamingData (.mp4 / DASH directo sin signatureCipher) */
        json_object_set_new(client, "clientName", json_string("ANDROID_VR"));
        json_object_set_new(client, "clientVersion", json_string("1.65.10"));
        json_object_set_new(client, "deviceMake", json_string("Oculus"));
        json_object_set_new(client, "deviceModel", json_string("Quest 3"));
        json_object_set_new(client, "androidSdkVersion", json_integer(32));
        json_object_set_new(client, "osName", json_string("Android"));
        json_object_set_new(client, "osVersion", json_string("12L"));
        custom_ua = "com.google.android.apps.youtube.vr.oculus/1.65.10 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip";
        yt_client_id = "28";
        yt_client_ver = "1.65.10";
        is_mobile_client = 1;
    } else if (client_mode == 4) {
        /* ANDROID: Cliente oficial de YouTube Android (devuelve formats + adaptiveFormats DASH directos) */
        json_object_set_new(client, "clientName", json_string("ANDROID"));
        json_object_set_new(client, "clientVersion", json_string("20.10.38"));
        json_object_set_new(client, "androidSdkVersion", json_integer(30));
        json_object_set_new(client, "osName", json_string("Android"));
        json_object_set_new(client, "osVersion", json_string("11"));
        custom_ua = "com.google.android.youtube/20.10.38 (Linux; U; Android 11) gzip";
        yt_client_id = "3";
        yt_client_ver = "20.10.38";
        is_mobile_client = 1;
    } else if (client_mode == 2) {
        /* IOS: Respaldo movil para streamingData (formats + adaptiveFormats + HLS) */
        json_object_set_new(client, "clientName", json_string("IOS"));
        json_object_set_new(client, "clientVersion", json_string("21.02.3"));
        json_object_set_new(client, "deviceMake", json_string("Apple"));
        json_object_set_new(client, "deviceModel", json_string("iPhone16,2"));
        json_object_set_new(client, "osName", json_string("iPhone"));
        json_object_set_new(client, "osVersion", json_string("18.3.2.22D82"));
        custom_ua = "com.google.ios.youtube/21.02.3 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";
        yt_client_id = "5";
        yt_client_ver = "21.02.3";
        is_mobile_client = 1;
    } else if (client_mode == 5) {
        /* VISIONOS: Cliente Apple visionOS de respaldo */
        json_object_set_new(client, "clientName", json_string("VISIONOS"));
        json_object_set_new(client, "clientVersion", json_string("1.02"));
        json_object_set_new(client, "deviceMake", json_string("Apple"));
        json_object_set_new(client, "deviceModel", json_string("RealityDevice17,1"));
        json_object_set_new(client, "osName", json_string("visionOS"));
        json_object_set_new(client, "osVersion", json_string("26.5.23O471"));
        custom_ua = "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";
        yt_client_id = "101";
        yt_client_ver = "1.02";
        is_mobile_client = 1;
    } else if (client_mode == 3) {
        /* TVHTML5_SIMPLY_EMBEDDED_PLAYER con OAuth */
        json_object_set_new(client, "clientName", json_string("TVHTML5_SIMPLY_EMBEDDED_PLAYER"));
        json_object_set_new(client, "clientVersion", json_string("2.0"));
        json_object_set_new(client, "clientScreen", json_string("EMBED"));
        json_t *tp = json_object();
        json_object_set_new(tp, "embedUrl", json_string("https://www.youtube.com/"));
        json_object_set_new(context, "thirdParty", tp);
        yt_client_id = "85";
        yt_client_ver = "2.0";
    } else if (client_mode == 6) {
        /* TV_DOWNGRADED: TVHTML5 5.20260707 con OAuth (sin requerir TV PoToken) */
        json_object_set_new(client, "clientName", json_string("TVHTML5"));
        json_object_set_new(client, "clientVersion", json_string("5.20260707"));
        json_object_set_new(client, "clientScreen", json_string("WATCH"));
        json_object_set_new(client, "userAgent", json_string("Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version"));
        custom_ua = "Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version";
        yt_client_id = "7";
        yt_client_ver = "5.20260707";
    } else if (client_mode == 7) {
        /* TV_SAMSUNG: TVHTML5 5.20260707 Tizen con OAuth */
        json_object_set_new(client, "clientName", json_string("TVHTML5"));
        json_object_set_new(client, "clientVersion", json_string("5.20260707"));
        json_object_set_new(client, "clientScreen", json_string("WATCH"));
        json_object_set_new(client, "deviceMake", json_string("Samsung"));
        json_object_set_new(client, "deviceModel", json_string("UKS9800"));
        json_object_set_new(client, "osName", json_string("Tizen"));
        json_object_set_new(client, "osVersion", json_string("2.4.0"));
        json_object_set_new(client, "userAgent", json_string("Mozilla/5.0 (SMART-TV; Linux; Tizen 2.4.0) AppleWebKit/538.1 (KHTML, like Gecko) Version/2.4.0 TV Safari/538.1"));
        custom_ua = "Mozilla/5.0 (SMART-TV; Linux; Tizen 2.4.0) AppleWebKit/538.1 (KHTML, like Gecko) Version/2.4.0 TV Safari/538.1";
        yt_client_id = "7";
        yt_client_ver = "5.20260707";
    } else {
        /* TVHTML5 moderno (2026) con Cobalt 25 LTS y OAuth */
        json_object_set_new(client, "clientName", json_string("TVHTML5"));
        json_object_set_new(client, "clientVersion", json_string("7.20261214.16.00"));
        json_object_set_new(client, "clientScreen", json_string("WATCH"));
        json_object_set_new(client, "userAgent", json_string("Mozilla/5.0 (ChromiumStylePlatform) Cobalt/25.lts.30.1034943-gold (unlike Gecko), Unknown_TV_Unknown_0/Unknown (Unknown, Unknown)"));
        custom_ua = "Mozilla/5.0 (ChromiumStylePlatform) Cobalt/25.lts.30.1034943-gold (unlike Gecko), Unknown_TV_Unknown_0/Unknown (Unknown, Unknown)";
        yt_client_id = "7";
        yt_client_ver = "7.20261214.16.00";
    }

    json_object_set_new(client, "hl", json_string((hl && hl[0]) ? hl : i18n_get_hl()));
    json_object_set_new(client, "gl", json_string(sanitize_innertube_gl(gl)));
    if (is_mobile_client) {
        ensure_visitor_data();
        if (s_visitor_data[0] != '\0') {
            json_object_set_new(client, "visitorData", json_string(s_visitor_data));
        }
    }
    json_object_set_new(context, "client", client);
    if (!is_mobile_client) {
        json_t *user_obj = json_object();
        json_object_set_new(user_obj, "enableSafetyMode", json_false());
        json_object_set_new(user_obj, "lockedSafetyMode", json_false());
        json_object_set_new(context, "user", user_obj);
    }
    json_object_set_new(req, "context", context);
    json_object_set_new(req, "videoId", json_string(video_id));
    if (cpn && cpn[0] && !is_mobile_client) {
        json_object_set_new(req, "cpn", json_string(cpn));
    }
    json_object_set_new(req, "racyCheckOk", json_true());
    json_object_set_new(req, "contentCheckOk", json_true());

    if (!is_mobile_client) {
        json_t *pb_ctx = json_object();
        json_t *cpb_ctx = json_object();
        json_object_set_new(cpb_ctx, "html5Preference", json_string("HTML5_PREF_WANTS"));
        json_object_set_new(cpb_ctx, "signatureTimestamp", json_integer(20796));
        json_object_set_new(pb_ctx, "contentPlaybackContext", cpb_ctx);
        json_object_set_new(req, "playbackContext", pb_ctx);
    }

    char *payload = json_dumps(req, JSON_COMPACT);
    json_decref(req);
    if (!payload) return NULL;

    char url[256];
    snprintf(url, sizeof(url), "%s/player?prettyPrint=false", INNERTUBE_BASE_URL);

    InnerTubeBuffer raw_buf = {0};
    long http_code = 0;
    CURLcode res = CURLE_FAILED_INIT;

    for (int attempt = 0; attempt < 2; attempt++) {
        int curl_slot = -1;
        CURL *curl = it_curl_acquire(&curl_slot, NULL);
        if (!curl) break;

        struct curl_slist *headers = NULL;
        headers = curl_slist_append(headers, "Content-Type: application/json");
        headers = curl_slist_append(headers, "Accept: application/json");
        headers = curl_slist_append(headers, "X-Goog-Api-Format-Version: 2");
        if (yt_client_id) {
            char cid_hdr[64];
            snprintf(cid_hdr, sizeof(cid_hdr), "X-YouTube-Client-Name: %s", yt_client_id);
            headers = curl_slist_append(headers, cid_hdr);
        }
        if (yt_client_ver) {
            char cver_hdr[64];
            snprintf(cver_hdr, sizeof(cver_hdr), "X-YouTube-Client-Version: %s", yt_client_ver);
            headers = curl_slist_append(headers, cver_hdr);
        }
        if (is_mobile_client && s_visitor_data[0] != '\0') {
            char vd_hdr[1152];
            snprintf(vd_hdr, sizeof(vd_hdr), "X-Goog-Visitor-Id: %s", s_visitor_data);
            headers = curl_slist_append(headers, vd_hdr);
        }
        if (custom_ua) {
            char ua_hdr[320];
            snprintf(ua_hdr, sizeof(ua_hdr), "User-Agent: %s", custom_ua);
            headers = curl_slist_append(headers, ua_hdr);
        } else {
            headers = curl_slist_append(headers,
                "User-Agent: Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version");
        }
        if (!is_mobile_client) {
            headers = curl_slist_append(headers, "Origin: https://www.youtube.com");
            headers = curl_slist_append(headers, "Referer: https://www.youtube.com/tv");
            if (session && session->logged_in && session->access_token[0] != '\0') {
                headers = curl_slist_append(headers, "X-Goog-AuthUser: 0");
                char auth_header[640];
                snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", session->access_token);
                headers = curl_slist_append(headers, auth_header);
            }
        }

        free(raw_buf.data);
        memset(&raw_buf, 0, sizeof(raw_buf));
        curl_easy_setopt(curl, CURLOPT_URL, url);
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, innertube_write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&raw_buf);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 18L);

        res = curl_easy_perform(curl);
        http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        curl_slist_free_all(headers);
        it_curl_release(curl, curl_slot);

        if (attempt == 0 && !is_mobile_client && res == CURLE_OK && http_code == 401 &&
            session && session->logged_in && auth_refresh_access_token(session) == AUTH_OK) {
            continue;
        }
        break;
    }
    free(payload);

    if (res != CURLE_OK || http_code != 200 || !raw_buf.data) {
        vt_log(VT_LOG_WARN, "[InnerTube] /player modo=%d fallo curl=%d http=%ld",
               client_mode, (int)res, http_code);
        free(raw_buf.data);
        return NULL;
    }

    json_error_t jerr;
    json_t *root = json_loads(raw_buf.data, 0, &jerr);
    free(raw_buf.data);
    return root;
}

static void format_tracking_url_for_short(const char *base_url, int is_short, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!base_url || !base_url[0]) return;

    if (!is_short) {
        snprintf(out, out_sz, "%s", base_url);
        return;
    }

    /* Reemplazar el=detailpage o el=embedded por el=shortspage para que YouTube lo clasifique como Short */
    const char *el_pos = strstr(base_url, "el=detailpage");
    size_t el_len = 13;
    if (!el_pos) {
        el_pos = strstr(base_url, "el=embedded");
        el_len = 11;
    }
    if (el_pos) {
        size_t prefix_len = (size_t)(el_pos - base_url);
        if (prefix_len < out_sz - 32) {
            snprintf(out, out_sz, "%.*sel=shortspage%s",
                     (int)prefix_len, base_url, el_pos + el_len);
            return;
        }
    }

    if (strstr(base_url, "el=shortspage")) {
        snprintf(out, out_sz, "%s", base_url);
    } else {
        snprintf(out, out_sz, "%s&el=shortspage", base_url);
    }
}

static json_t *request_reel_item_watch_json(AuthSession *session,
                                            const char *video_id,
                                            const char *cpn,
                                            const char *hl,
                                            const char *gl)
{
    json_t *req = json_object();
    json_t *context = json_object();
    json_t *client = json_object();

    json_object_set_new(client, "clientName", json_string("TVHTML5"));
    json_object_set_new(client, "clientVersion", json_string("5.20260707"));
    json_object_set_new(client, "clientScreen", json_string("WATCH"));
    json_object_set_new(client, "userAgent", json_string("Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version"));
    json_object_set_new(client, "hl", json_string((hl && hl[0]) ? hl : i18n_get_hl()));
    json_object_set_new(client, "gl", json_string(sanitize_innertube_gl(gl)));
    json_object_set_new(context, "client", client);
    json_t *user_obj = json_object();
    json_object_set_new(user_obj, "enableSafetyMode", json_false());
    json_object_set_new(user_obj, "lockedSafetyMode", json_false());
    json_object_set_new(context, "user", user_obj);
    json_object_set_new(req, "context", context);

    json_t *player_req = json_object();
    json_object_set_new(player_req, "videoId", json_string(video_id));
    if (cpn && cpn[0]) {
        json_object_set_new(player_req, "cpn", json_string(cpn));
    }
    json_object_set_new(player_req, "racyCheckOk", json_true());
    json_object_set_new(player_req, "contentCheckOk", json_true());

    json_t *pb_ctx = json_object();
    json_t *cpb_ctx = json_object();
    char shorts_ref[96];
    snprintf(shorts_ref, sizeof(shorts_ref), "https://www.youtube.com/shorts/%s", video_id);
    json_object_set_new(cpb_ctx, "referer", json_string(shorts_ref));
    json_object_set_new(cpb_ctx, "html5Preference", json_string("HTML5_PREF_WANTS"));
    json_object_set_new(cpb_ctx, "signatureTimestamp", json_integer(20796));
    json_object_set_new(pb_ctx, "contentPlaybackContext", cpb_ctx);
    json_object_set_new(player_req, "playbackContext", pb_ctx);

    json_object_set_new(req, "playerRequest", player_req);
    json_object_set_new(req, "disablePlayerResponse", json_false());

    char *payload = json_dumps(req, JSON_COMPACT);
    json_decref(req);
    if (!payload) return NULL;

    char url[256];
    snprintf(url, sizeof(url), "%s/reel/reel_item_watch?prettyPrint=false", INNERTUBE_BASE_URL);

    long http_code = 0;
    InnerTubeBuffer raw_buf = {0};
    InnerTubeStatus st = execute_innertube_http_post(url, payload, session, IT_CLIENT_TV, &http_code, &raw_buf);
    free(payload);

    if (st != IT_OK || http_code != 200 || !raw_buf.data) {
        free(raw_buf.data);
        return NULL;
    }

    json_error_t jerr;
    json_t *root = json_loads(raw_buf.data, 0, &jerr);
    free(raw_buf.data);
    if (!root) return NULL;

    json_t *pr = json_object_get(root, "playerResponse");
    if (json_is_object(pr)) {
        json_incref(pr);
        json_decref(root);
        return pr;
    }
    json_decref(root);
    return NULL;
}

static void extract_caption_tracks_from_player_json(json_t *root, const char *video_id);

InnerTubeStatus innertube_watch_init(AuthSession *session,
                                     const char *video_id,
                                     int is_short,
                                     const char *hl,
                                     const char *gl,
                                     InnerTubeWatchSession *out_ws)
{
    if (!out_ws) return IT_ERR_JSON;
    memset(out_ws, 0, sizeof(InnerTubeWatchSession));
    if (!video_id || !video_id[0]) return IT_ERR_JSON;

    snprintf(out_ws->video_id, sizeof(out_ws->video_id), "%s", video_id);
    out_ws->is_short = is_short ? 1 : 0;

    if (!session || !session->logged_in) {
        return IT_OK;
    }

    auth_ensure_valid_token(session);
    generate_unique_cpn(out_ws->cpn, video_id);

    json_t *root = NULL;
    const char *play_status = NULL;
    int got_auth_tracking = 0;

    /*
     * CRITICO PARA HISTORIAL EN CUENTA DE GOOGLE:
     * Solo los clientes TV autenticados con `Authorization: Bearer <token>` (y SIN visitorData)
     * generan parametros `ei`, `vm`, `of` vinculados a la cuenta del usuario.
     * Probamos `TV_DOWNGRADED` (5.20260707, sin PoToken) -> `TV` moderno (7.20261214.16.00)
     * -> `TV_SAMSUNG` (5.20260707 Tizen), usando primero `/reel/reel_item_watch` en Shorts.
     */
    const char *play_reason = NULL;
    int used_mode = -1;

    /* Probar primero el cliente TV ligero preferido (modo 7 TV_DOWNGRADED, ~25 KB, 1 sola peticion)
     * tanto en videos como en Shorts, evitando la llamada redundante a reel_item_watch. */
    static int s_preferred_tv_mode = 7;
    int tv_modes[3] = { 7, 6, 0 };
    if (s_preferred_tv_mode == 6) {
        tv_modes[0] = 6; tv_modes[1] = 7; tv_modes[2] = 0;
    } else if (s_preferred_tv_mode == 0) {
        tv_modes[0] = 0; tv_modes[1] = 7; tv_modes[2] = 6;
    }
    for (int m = 0; m < 3 && (!root || !got_auth_tracking || !play_status || strcmp(play_status, "OK") != 0); m++) {
        json_t *tv_root = request_player_tracking_json(session, video_id, out_ws->cpn, hl, gl, tv_modes[m]);
        if (tv_root) {
            json_t *ps = json_object_get(tv_root, "playabilityStatus");
            const char *st_str = json_is_object(ps) ? json_string_value(json_object_get(ps, "status")) : NULL;
            const char *rs_str = json_is_object(ps) ? json_string_value(json_object_get(ps, "reason")) : NULL;
            int has_pt = json_is_object(json_object_get(tv_root, "playbackTracking")) ? 1 : 0;
            if ((has_pt && (!got_auth_tracking || (st_str && strcmp(st_str, "OK") == 0))) || !root) {
                if (root) json_decref(root);
                root = tv_root;
                play_status = st_str;
                play_reason = rs_str;
                got_auth_tracking = has_pt;
                used_mode = tv_modes[m];
                if (has_pt && st_str && strcmp(st_str, "OK") == 0) {
                    s_preferred_tv_mode = tv_modes[m];
                }
            } else {
                json_decref(tv_root);
            }
        }
    }

    if (is_short && (!root || !got_auth_tracking)) {
        json_t *reel_root = request_reel_item_watch_json(session, video_id, out_ws->cpn, hl, gl);
        if (reel_root) {
            json_t *pr = json_object_get(reel_root, "playerResponse");
            json_t *cand = json_is_object(pr) ? pr : reel_root;
            if (json_is_object(json_object_get(cand, "playbackTracking"))) {
                json_incref(cand);
                if (root) json_decref(root);
                root = cand;
                json_t *ps = json_object_get(root, "playabilityStatus");
                play_status = json_is_object(ps) ? json_string_value(json_object_get(ps, "status")) : NULL;
                play_reason = json_is_object(ps) ? json_string_value(json_object_get(ps, "reason")) : NULL;
                got_auth_tracking = 1;
                used_mode = 99;
            }
            json_decref(reel_root);
        }
    }

    if (!root) return IT_ERR_NETWORK;

    unsigned int len_sec = is_short ? 30 : 0;
    json_t *vd = json_object_get(root, "videoDetails");
    if (json_is_object(vd)) {
        const char *lstr = json_string_value(json_object_get(vd, "lengthSeconds"));
        if (lstr && atoi(lstr) > 0) {
            len_sec = (unsigned int)atoi(lstr);
        }
        if (json_is_true(json_object_get(vd, "isLive")) ||
            (json_is_true(json_object_get(vd, "isLiveContent")) && len_sec == 0)) {
            out_ws->is_live = 1;
            len_sec = 0;
        }
        const char *vtitle = json_string_value(json_object_get(vd, "title"));
        if (vtitle && vtitle[0]) {
            snprintf(out_ws->title, sizeof(out_ws->title), "%s", vtitle);
        }
        const char *vauth = json_string_value(json_object_get(vd, "author"));
        if (vauth && vauth[0]) {
            snprintf(out_ws->author, sizeof(out_ws->author), "%s", vauth);
        }
        const char *vcnt = json_string_value(json_object_get(vd, "viewCount"));
        if (vcnt && vcnt[0]) {
            out_ws->view_count = strtoul(vcnt, NULL, 10);
        }
    }
    out_ws->length_sec = len_sec;
    out_ws->auth_verified = got_auth_tracking;

    json_t *pt = json_object_get(root, "playbackTracking");
    if (json_is_object(pt)) {
        json_t *ptr_obj = json_object_get(pt, "ptrackingUrl");
        const char *ptr_base = json_is_object(ptr_obj)
            ? json_string_value(json_object_get(ptr_obj, "baseUrl")) : NULL;
        if (ptr_base && ptr_base[0]) {
            format_tracking_url_for_short(ptr_base, is_short,
                                          out_ws->ptracking_url, sizeof(out_ws->ptracking_url));
        }

        json_t *pb_obj = json_object_get(pt, "videostatsPlaybackUrl");
        const char *pb_base = json_is_object(pb_obj)
            ? json_string_value(json_object_get(pb_obj, "baseUrl")) : NULL;
        if (pb_base && pb_base[0]) {
            format_tracking_url_for_short(pb_base, is_short,
                                          out_ws->playback_url, sizeof(out_ws->playback_url));
            extract_url_query_param(pb_base, "ei", out_ws->ei, sizeof(out_ws->ei));
            extract_url_query_param(pb_base, "vm", out_ws->vm, sizeof(out_ws->vm));
            extract_url_query_param(pb_base, "of", out_ws->of, sizeof(out_ws->of));
        }

        json_t *wt_obj = json_object_get(pt, "videostatsWatchtimeUrl");
        const char *wt_base = json_is_object(wt_obj)
            ? json_string_value(json_object_get(wt_obj, "baseUrl")) : NULL;
        if (wt_base && wt_base[0]) {
            format_tracking_url_for_short(wt_base, is_short,
                                          out_ws->watchtime_url, sizeof(out_ws->watchtime_url));
            if (out_ws->ei[0] == '\0') extract_url_query_param(wt_base, "ei", out_ws->ei, sizeof(out_ws->ei));
            if (out_ws->vm[0] == '\0') extract_url_query_param(wt_base, "vm", out_ws->vm, sizeof(out_ws->vm));
            if (out_ws->of[0] == '\0') extract_url_query_param(wt_base, "of", out_ws->of, sizeof(out_ws->of));
        }
    }

    int has_core_params = (out_ws->ei[0] != '\0' && out_ws->vm[0] != '\0' && out_ws->of[0] != '\0');
    out_ws->valid = (got_auth_tracking && (has_core_params || out_ws->playback_url[0] != '\0' || out_ws->watchtime_url[0] != '\0')) ? 1 : 0;
    vt_log(VT_LOG_INFO,
           "[InnerTube] Tracking preparado video=%s short=%d live=%d modo=%d auth=%d playability=%s reason='%.64s' len=%us params=%d valid=%d",
           video_id, is_short, out_ws->is_live, used_mode, got_auth_tracking,
           play_status ? play_status : "?", play_reason ? play_reason : "",
           len_sec, has_core_params, out_ws->valid);
    extract_caption_tracks_from_player_json(root, video_id);
    json_decref(root);
    return IT_OK;
}

void innertube_watch_ping(AuthSession *session,
                          InnerTubeWatchSession *ws,
                          unsigned int start_sec,
                          unsigned int end_sec,
                          int is_final)
{
    if (!ws || !ws->valid || !session || !session->logged_in) return;
    auth_ensure_valid_token(session);

    unsigned int et = end_sec;
    if (!ws->is_live && ws->length_sec > 0 && et > ws->length_sec) {
        et = ws->length_sec;
    }
    unsigned int st = start_sec;
    if (st > et) st = et;

    const char *el_param = ws->is_short ? "shortspage" : "detailpage";
    long pb_code = 0, wt_code = 0;

    if (ws->ei[0] != '\0' && ws->vm[0] != '\0' && ws->of[0] != '\0') {
        /*
         * Usar los endpoints oficiales `www.youtube.com/api/stats/playback` y `watchtime`
         * con `Authorization: Bearer` y los tokens autenticados `ei`, `vm`, `of` de TVHTML5.
         * - `playback` SIN `final=1` crea el registro de historial sin marcarlo 100% visto.
         * - `watchtime` reporta exactamente el tramo visto (`st`..`et`) y la posicion real (`cmt`)
         *   para que otros dispositivos muestren el tiempo exacto visto y no altere el feed.
         */
        if (!ws->playback_sent) {
            char pb_url[1800];
            if (!ws->is_live && ws->length_sec > 0) {
                snprintf(pb_url, sizeof(pb_url),
                         "https://www.youtube.com/api/stats/playback?ns=yt&ver=2"
                         "&docid=%s&len=%u.0&cmt=%u.0&cpn=%s&ei=%s&vm=%s&of=%s&el=%s",
                         ws->video_id, ws->length_sec, st, ws->cpn,
                         ws->ei, ws->vm, ws->of, el_param);
            } else {
                snprintf(pb_url, sizeof(pb_url),
                         "https://www.youtube.com/api/stats/playback?ns=yt&ver=2"
                         "&docid=%s&cmt=%u.0&cpn=%s&ei=%s&vm=%s&of=%s&el=%s",
                         ws->video_id, st, ws->cpn,
                         ws->ei, ws->vm, ws->of, el_param);
            }
            pb_code = execute_authenticated_tracking_get(pb_url, session);
            ws->playback_sent = 1;
        }

        char wt_url[1800];
        if (!ws->is_live && ws->length_sec > 0) {
            snprintf(wt_url, sizeof(wt_url),
                     "https://www.youtube.com/api/stats/watchtime?ns=yt&ver=2"
                     "&docid=%s&len=%u.0&st=%u.0&et=%u.0&cmt=%u.0&cpn=%s&ei=%s&vm=%s&of=%s&el=%s&state=%s%s",
                     ws->video_id, ws->length_sec, st, et, et, ws->cpn,
                     ws->ei, ws->vm, ws->of, el_param,
                     is_final ? "paused" : "playing",
                     is_final ? "&final=1" : "");
        } else {
            snprintf(wt_url, sizeof(wt_url),
                     "https://www.youtube.com/api/stats/watchtime?ns=yt&ver=2"
                     "&docid=%s&st=%u.0&et=%u.0&cmt=%u.0&cpn=%s&ei=%s&vm=%s&of=%s&el=%s&live=1&state=%s%s",
                     ws->video_id, st, et, et, ws->cpn,
                     ws->ei, ws->vm, ws->of, el_param,
                     is_final ? "paused" : "playing",
                     is_final ? "&final=1" : "");
        }
        wt_code = execute_authenticated_tracking_get(wt_url, session);
        ws->last_reported_sec = et;
    } else {
        /* Respaldo directo si alguna respuesta no incluyo ei/vm/of parseables */
        if (!ws->playback_sent && ws->playback_url[0] != '\0') {
            char url[1800];
            snprintf(url, sizeof(url), "%s&ver=2&cpn=%s&cmt=%u.0",
                     ws->playback_url, ws->cpn, st);
            pb_code = execute_authenticated_tracking_get(url, session);
            ws->playback_sent = 1;
        }
        if (ws->watchtime_url[0] != '\0') {
            char url[1800];
            snprintf(url, sizeof(url),
                     "%s&ver=2&cpn=%s&st=%u.0&et=%u.0&cmt=%u.0&state=%s%s",
                     ws->watchtime_url, ws->cpn, st, et, et,
                     is_final ? "paused" : "playing",
                     is_final ? "&final=1" : "");
            wt_code = execute_authenticated_tracking_get(url, session);
            ws->last_reported_sec = et;
        }
    }

    vt_log(VT_LOG_INFO,
           "[InnerTube] Watchtime enviado video=%s short=%d live=%d st=%u et=%u len=%u final=%d pb=%ld wt=%ld",
           ws->video_id, ws->is_short, ws->is_live, st, et, ws->length_sec, is_final, pb_code, wt_code);
}

InnerTubeStatus innertube_report_watch(AuthSession *session,
                                       const char *video_id,
                                       const char *hl,
                                       const char *gl)
{
    if (!video_id || !video_id[0]) return IT_ERR_JSON;
    innertube_mark_video_watched(video_id);
    InnerTubeWatchSession ws;
    if (innertube_watch_init(session, video_id, 0, hl, gl, &ws) == IT_OK && ws.valid) {
        unsigned int sec = (ws.length_sec > 0 && ws.length_sec < 12) ? ws.length_sec : 10;
        innertube_watch_ping(session, &ws, 0, sec, 1);
    }
    return IT_OK;
}

static YoutubeCaptionTrack s_caption_tracks[YOUTUBE_MAX_CAPTION_TRACKS];
static volatile int s_caption_track_count = 0;
static char s_caption_video_id[32] = "";

void innertube_clear_caption_tracks(void)
{
    s_caption_track_count = 0;
    s_caption_video_id[0] = '\0';
}

int innertube_get_caption_tracks(YoutubeCaptionTrack *out, int max_count)
{
    int cnt = s_caption_track_count;
    if (cnt < 0) cnt = 0;
    if (cnt > YOUTUBE_MAX_CAPTION_TRACKS) cnt = YOUTUBE_MAX_CAPTION_TRACKS;
    if (out && max_count > 0) {
        if (cnt > max_count) cnt = max_count;
        for (int i = 0; i < cnt; i++) {
            out[i] = s_caption_tracks[i];
        }
    }
    return cnt;
}

static void extract_caption_name_text(json_t *name_obj, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!json_is_object(name_obj)) return;

    const char *st = json_string_value(json_object_get(name_obj, "simpleText"));
    if (st && st[0]) {
        snprintf(out, out_sz, "%s", st);
        return;
    }
    json_t *runs = json_object_get(name_obj, "runs");
    if (json_is_array(runs)) {
        size_t pos = 0;
        size_t idx;
        json_t *run;
        json_array_foreach(runs, idx, run) {
            const char *t = json_string_value(json_object_get(run, "text"));
            if (!t) continue;
            size_t tlen = strlen(t);
            if (pos + tlen >= out_sz) tlen = out_sz - 1 - pos;
            if (tlen > 0) {
                memcpy(out + pos, t, tlen);
                pos += tlen;
                out[pos] = '\0';
            }
        }
    }
}

static void extract_caption_tracks_from_player_json(json_t *root, const char *video_id)
{
    if (!root || !video_id || !video_id[0]) return;
    /* Si ya tenemos pistas para este mismo video, no sobrescribir */
    if (s_caption_track_count > 0 && strcmp(s_caption_video_id, video_id) == 0) {
        return;
    }

    json_t *caps = json_object_get(root, "captions");
    if (!json_is_object(caps)) return;
    json_t *pctl = json_object_get(caps, "playerCaptionsTracklistRenderer");
    if (!json_is_object(pctl)) return;
    json_t *tracks = json_object_get(pctl, "captionTracks");
    if (!json_is_array(tracks) || json_array_size(tracks) == 0) return;

    YoutubeCaptionTrack found[YOUTUBE_MAX_CAPTION_TRACKS];
    int found_cnt = 0;
    const char *pref_hl = i18n_get_hl();
    int has_pref_lang = 0;
    int first_translatable_idx = -1;

    size_t idx;
    json_t *tr;
    json_array_foreach(tracks, idx, tr) {
        if (!json_is_object(tr)) continue;
        const char *burl = json_string_value(json_object_get(tr, "baseUrl"));
        if (!burl || (strncmp(burl, "https://", 8) != 0 && strncmp(burl, "http://", 7) != 0)) {
            continue;
        }
        const char *lcode = json_string_value(json_object_get(tr, "languageCode"));
        if (!lcode || !lcode[0]) lcode = "und";

        const char *kind = json_string_value(json_object_get(tr, "kind"));
        const char *vssid = json_string_value(json_object_get(tr, "vssId"));
        int is_auto = ((kind && strcmp(kind, "asr") == 0) ||
                       (vssid && strncmp(vssid, "a.", 2) == 0)) ? 1 : 0;
        int is_trans = json_is_true(json_object_get(tr, "isTranslatable")) ? 1 : 0;

        char label[64] = {0};
        extract_caption_name_text(json_object_get(tr, "name"), label, sizeof(label));
        /* Si el nombre viene en un alfabeto que la fuente PGF no puede dibujar (ej. arabe/hindi/tailandes), usar codigo ISO */
        int non_latin = 0;
        for (const unsigned char *lp = (const unsigned char *)label; *lp; ) {
            if (*lp < 0x80) {
                lp++;
            } else if ((*lp & 0xE0) == 0xC0 && lp[1]) {
                unsigned int cp = ((unsigned int)(lp[0] & 0x1F) << 6) | (unsigned int)(lp[1] & 0x3F);
                if (cp >= 0x0370) { non_latin = 1; break; }
                lp += 2;
            } else {
                non_latin = 1;
                break;
            }
        }
        if (label[0] == '\0' || non_latin) {
            const char *es_l = http_lang_code_to_spanish(lcode);
            snprintf(label, sizeof(label), "%s%s",
                     es_l ? es_l : lcode,
                     is_auto ? " (auto)" : "");
        }

        int dup = 0;
        for (int i = 0; i < found_cnt; i++) {
            if (strcmp(found[i].lang, lcode) == 0 && found[i].is_auto == is_auto) {
                dup = 1;
                break;
            }
        }
        if (dup || found_cnt >= YOUTUBE_MAX_CAPTION_TRACKS - 1) continue;

        YoutubeCaptionTrack *dst = &found[found_cnt];
        memset(dst, 0, sizeof(*dst));
        snprintf(dst->lang, sizeof(dst->lang), "%s", lcode);
        snprintf(dst->label, sizeof(dst->label), "%s", label);
        snprintf(dst->base_url, sizeof(dst->base_url), "%s", burl);
        dst->is_auto = is_auto;
        dst->is_translatable = is_trans;

        if (strncmp(lcode, pref_hl, 2) == 0) has_pref_lang = 1;
        if (is_trans && first_translatable_idx < 0) first_translatable_idx = found_cnt;
        found_cnt++;
    }

    if (found_cnt == 0) return;

    /* Si no hay pista en el idioma activo pero alguna es traducible, agregar traduccion automatica */
    if (!has_pref_lang && first_translatable_idx >= 0 && found_cnt < YOUTUBE_MAX_CAPTION_TRACKS) {
        YoutubeCaptionTrack *dst = &found[found_cnt];
        memset(dst, 0, sizeof(*dst));
        snprintf(dst->lang, sizeof(dst->lang), "%s-tr", pref_hl);
        snprintf(dst->label, sizeof(dst->label), "%s (%s)",
                 i18n_lang_native_name(i18n_get_lang()), i18n_str(STR_TAG_TRANSLATED));
        const char *src_u = found[first_translatable_idx].base_url;
        snprintf(dst->base_url, sizeof(dst->base_url), "%s%stlang=%s",
                 src_u, strchr(src_u, '?') ? "&" : "?", pref_hl);
        dst->is_auto = 1;
        dst->is_translatable = 0;
        found_cnt++;
    }

    /* Ordenar: idioma activo primero, luego manuales antes que auto, luego alfabetico */
    for (int i = 0; i < found_cnt; i++) {
        for (int j = i + 1; j < found_cnt; j++) {
            int pref_i = (strncmp(found[i].lang, pref_hl, 2) == 0) ? 1 : 0;
            int pref_j = (strncmp(found[j].lang, pref_hl, 2) == 0) ? 1 : 0;
            int swap = 0;
            if (pref_j != pref_i) {
                swap = pref_j > pref_i;
            } else if (found[j].is_auto != found[i].is_auto) {
                swap = found[j].is_auto < found[i].is_auto;
            } else if (strcmp(found[j].label, found[i].label) < 0) {
                swap = 1;
            }
            if (swap) {
                YoutubeCaptionTrack tmp = found[i];
                found[i] = found[j];
                found[j] = tmp;
            }
        }
    }

    for (int i = 0; i < found_cnt; i++) {
        s_caption_tracks[i] = found[i];
    }
    snprintf(s_caption_video_id, sizeof(s_caption_video_id), "%s", video_id);
    s_caption_track_count = found_cnt;
    vt_log(VT_LOG_INFO, "[InnerTube] Subtitulos detectados para %s: %d pistas (primera='%s')",
           video_id, found_cnt, found[0].label);
}

static void append_cleaned_codepoint(unsigned int cp, char *out, size_t out_sz,
                                     size_t *pos, int *last_was_space)
{
    /* Ignorar caracteres de control, formato invisible, bidi y marcas zero-width
     * que la fuente PGF de PS Vita dibuja como guiones bajos '_' */
    if (cp == '\r') return;
    if (cp == '\n' || cp == 0x2028 || cp == 0x2029) {
        while (*pos > 0 && out[*pos - 1] == ' ') (*pos)--;
        if (*pos > 0 && out[*pos - 1] != '\n' && *pos + 1 < out_sz) {
            out[(*pos)++] = '\n';
        }
        *last_was_space = 1;
        return;
    }
    if (cp == ' ' || cp == '\t' || cp == 0x00A0 || cp == 0x1680 ||
        (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F ||
        cp == 0x205F || cp == 0x3000) {
        if (!(*last_was_space) && *pos + 1 < out_sz) {
            out[(*pos)++] = ' ';
            *last_was_space = 1;
        }
        return;
    }
    if (cp < 32 || (cp >= 0x007F && cp <= 0x009F) || cp == 0x00AD ||
        cp == 0x034F || cp == 0x061C || cp == 0x180E ||
        (cp >= 0x200B && cp <= 0x200F) ||
        (cp >= 0x202A && cp <= 0x202E) ||
        (cp >= 0x2060 && cp <= 0x206F) ||
        cp == 0xFEFF || cp >= 0xFFF0) {
        return;
    }
    /* Normalizar signos tipograficos comunes a ASCII limpio para PGF */
    if (cp == 0x2018 || cp == 0x2019 || cp == 0x201A || cp == 0x201B) {
        cp = '\'';
    } else if (cp == 0x201C || cp == 0x201D || cp == 0x201E || cp == 0x201F) {
        cp = '"';
    } else if (cp == 0x2010 || cp == 0x2011 || cp == 0x2012 ||
               cp == 0x2013 || cp == 0x2014 || cp == 0x2015) {
        cp = '-';
    } else if (cp == 0x2026) {
        if (*pos + 3 < out_sz) {
            out[(*pos)++] = '.';
            out[(*pos)++] = '.';
            out[(*pos)++] = '.';
            *last_was_space = 0;
        }
        return;
    }

    if (cp < 0x80) {
        if (*pos + 1 < out_sz) {
            out[(*pos)++] = (char)cp;
            *last_was_space = 0;
        }
    } else if (cp <= 0x7FF) {
        if (*pos + 2 < out_sz) {
            out[(*pos)++] = (char)(0xC0 | (cp >> 6));
            out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
            *last_was_space = 0;
        }
    } else if (cp <= 0xFFFF) {
        if (*pos + 3 < out_sz) {
            out[(*pos)++] = (char)(0xE0 | (cp >> 12));
            out[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
            *last_was_space = 0;
        }
    }
}

static void clean_caption_text(const char *in, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!in) return;

    size_t pos = 0;
    int in_tag = 0;
    int last_was_space = 1;
    const unsigned char *p = (const unsigned char *)in;

    while (*p && pos + 4 < out_sz) {
        if (*p == '<') {
            in_tag = 1;
            p++;
            continue;
        }
        if (in_tag) {
            if (*p == '>') in_tag = 0;
            p++;
            continue;
        }
        if (*p == '&') {
            const char *semi = strchr((const char *)p, ';');
            size_t elen = semi ? (size_t)(semi - (const char *)p) : 0;
            if (semi && elen > 1 && elen <= 10) {
                unsigned int cp = 0;
                int matched = 1;
                if (strncmp((const char *)p, "&amp;", 5) == 0) cp = '&';
                else if (strncmp((const char *)p, "&quot;", 6) == 0) cp = '"';
                else if (strncmp((const char *)p, "&apos;", 6) == 0) cp = '\'';
                else if (strncmp((const char *)p, "&lt;", 4) == 0) cp = '<';
                else if (strncmp((const char *)p, "&gt;", 4) == 0) cp = '>';
                else if (strncmp((const char *)p, "&nbsp;", 6) == 0) cp = ' ';
                else if (p[1] == '#') {
                    if (p[2] == 'x' || p[2] == 'X') cp = (unsigned int)strtoul((const char *)p + 3, NULL, 16);
                    else cp = (unsigned int)strtoul((const char *)p + 2, NULL, 10);
                } else {
                    matched = 0;
                }
                if (matched) {
                    append_cleaned_codepoint(cp, out, out_sz, &pos, &last_was_space);
                    p = (const unsigned char *)semi + 1;
                    continue;
                }
            }
        }

        unsigned int cp = 0;
        if (*p < 0x80) {
            cp = *p++;
        } else if ((*p & 0xE0) == 0xC0 && p[1]) {
            cp = ((unsigned int)(p[0] & 0x1F) << 6) | (unsigned int)(p[1] & 0x3F);
            p += 2;
        } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
            cp = ((unsigned int)(p[0] & 0x0F) << 12) |
                 ((unsigned int)(p[1] & 0x3F) << 6) |
                 (unsigned int)(p[2] & 0x3F);
            p += 3;
        } else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
            cp = ((unsigned int)(p[0] & 0x07) << 18) |
                 ((unsigned int)(p[1] & 0x3F) << 12) |
                 ((unsigned int)(p[2] & 0x3F) << 6) |
                 (unsigned int)(p[3] & 0x3F);
            p += 4;
        } else {
            p++;
            continue;
        }

        append_cleaned_codepoint(cp, out, out_sz, &pos, &last_was_space);
    }

    while (pos > 0 && (out[pos - 1] == ' ' || out[pos - 1] == '\n')) {
        pos--;
    }
    out[pos] = '\0';
}

static int parse_vtt_timestamp_ms(const char *s, unsigned int *out_ms)
{
    if (!s || !out_ms) return -1;
    while (*s == ' ' || *s == '\t') s++;
    unsigned int a = 0, b = 0, c = 0, ms = 0;
    const char *p = s;
    if (!isdigit((unsigned char)*p)) return -1;
    a = (unsigned int)strtoul(p, (char **)&p, 10);
    if (*p != ':') return -1;
    p++;
    if (!isdigit((unsigned char)*p)) return -1;
    b = (unsigned int)strtoul(p, (char **)&p, 10);

    if (*p == ':') {
        /* HH:MM:SS.mmm */
        p++;
        if (!isdigit((unsigned char)*p)) return -1;
        c = (unsigned int)strtoul(p, (char **)&p, 10);
        if (*p == '.' || *p == ',') {
            p++;
            ms = (unsigned int)strtoul(p, NULL, 10);
            if (ms > 999) ms = 999;
        }
        *out_ms = ((a * 3600U) + (b * 60U) + c) * 1000U + ms;
        return 0;
    } else if (*p == '.' || *p == ',') {
        /* MM:SS.mmm */
        p++;
        ms = (unsigned int)strtoul(p, NULL, 10);
        if (ms > 999) ms = 999;
        *out_ms = ((a * 60U) + b) * 1000U + ms;
        return 0;
    }
    return -1;
}

static void append_subtitle_cue(YoutubeSubtitleCue *out_cues, unsigned int max_cues,
                                unsigned int *count, unsigned int start_ms,
                                unsigned int end_ms, const char *raw_text)
{
    if (!out_cues || !count || !raw_text) return;
    if (end_ms <= start_ms + 30) return;

    char cleaned[192];
    clean_caption_text(raw_text, cleaned, sizeof(cleaned));
    if (cleaned[0] == '\0') return;

    /* Eliminar linea duplicada superior tipica del modo rolling (ASR) de YouTube */
    if (*count > 0) {
        YoutubeSubtitleCue *prev = &out_cues[*count - 1];
        if (strcmp(prev->text, cleaned) == 0 && start_ms <= prev->end_ms + 500) {
            if (end_ms > prev->end_ms) prev->end_ms = end_ms;
            return;
        }
        char *nl = strchr(cleaned, '\n');
        if (nl) {
            size_t l1_len = (size_t)(nl - cleaned);
            size_t prev_len = strlen(prev->text);
            if (l1_len > 0 && l1_len <= prev_len &&
                strncmp(prev->text + (prev_len - l1_len), cleaned, l1_len) == 0 &&
                nl[1] != '\0') {
                char only_new[192];
                snprintf(only_new, sizeof(only_new), "%s", nl + 1);
                snprintf(cleaned, sizeof(cleaned), "%s", only_new);
            }
        }
    }

    if (*count >= max_cues) return;
    YoutubeSubtitleCue *cue = &out_cues[(*count)++];
    cue->start_ms = start_ms;
    cue->end_ms = end_ms;
    snprintf(cue->text, sizeof(cue->text), "%s", cleaned);
}

static unsigned int parse_webvtt_subtitles(const char *data, YoutubeSubtitleCue *out_cues,
                                           unsigned int max_cues)
{
    unsigned int count = 0;
    const char *p = data;
    while (*p && count < max_cues) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        const char *arrow = NULL;
        for (size_t i = 0; i + 3 <= len; i++) {
            if (p[i] == '-' && p[i + 1] == '-' && p[i + 2] == '>') {
                arrow = p + i;
                break;
            }
        }
        if (arrow) {
            unsigned int s_ms = 0, e_ms = 0;
            if (parse_vtt_timestamp_ms(p, &s_ms) == 0 &&
                parse_vtt_timestamp_ms(arrow + 3, &e_ms) == 0) {
                char block[512];
                size_t bpos = 0;
                block[0] = '\0';
                const char *q = eol ? (eol + 1) : (p + len);
                while (*q) {
                    const char *qeol = strchr(q, '\n');
                    size_t qlen = qeol ? (size_t)(qeol - q) : strlen(q);
                    size_t tlen = qlen;
                    while (tlen > 0 && (q[tlen - 1] == '\r' || q[tlen - 1] == ' ')) tlen--;
                    if (tlen == 0) {
                        p = qeol ? (qeol + 1) : (q + qlen);
                        break;
                    }
                    if (bpos > 0 && bpos + 1 < sizeof(block)) {
                        block[bpos++] = '\n';
                    }
                    if (bpos + tlen >= sizeof(block)) tlen = sizeof(block) - 1 - bpos;
                    if (tlen > 0) {
                        memcpy(block + bpos, q, tlen);
                        bpos += tlen;
                        block[bpos] = '\0';
                    }
                    q = qeol ? (qeol + 1) : (q + qlen);
                    p = q;
                }
                append_subtitle_cue(out_cues, max_cues, &count, s_ms, e_ms, block);
                continue;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    return count;
}

static unsigned int parse_xml_subtitles(const char *data, YoutubeSubtitleCue *out_cues,
                                        unsigned int max_cues)
{
    unsigned int count = 0;
    const char *p = data;
    while (*p && count < max_cues) {
        const char *tag = strstr(p, "<text ");
        if (!tag) break;
        const char *gt = strchr(tag, '>');
        if (!gt) break;
        const char *close = strstr(gt + 1, "</text>");
        if (!close) break;

        double start_s = 0.0, dur_s = 3.0;
        const char *sp = strstr(tag, "start=\"");
        if (sp && sp < gt) start_s = strtod(sp + 7, NULL);
        const char *dp = strstr(tag, "dur=\"");
        if (dp && dp < gt) dur_s = strtod(dp + 5, NULL);
        if (dur_s <= 0.05) dur_s = 2.5;

        size_t inner_len = (size_t)(close - (gt + 1));
        char raw[512];
        if (inner_len >= sizeof(raw)) inner_len = sizeof(raw) - 1;
        memcpy(raw, gt + 1, inner_len);
        raw[inner_len] = '\0';

        unsigned int s_ms = (unsigned int)(start_s * 1000.0);
        unsigned int e_ms = s_ms + (unsigned int)(dur_s * 1000.0);
        append_subtitle_cue(out_cues, max_cues, &count, s_ms, e_ms, raw);
        p = close + 7;
    }
    return count;
}

static int fetch_caption_raw_curl(const char *url, InnerTubeBuffer *out_buf, long *out_http)
{
    if (!url || !out_buf) return -1;
    memset(out_buf, 0, sizeof(*out_buf));
    if (out_http) *out_http = 0;

    int curl_slot = -1;
    CURL *curl = it_curl_acquire(&curl_slot, NULL);
    if (!curl) return -1;

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_USERAGENT,
                     "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
                     "(KHTML, like Gecko) Chrome/128.0.0.0 Safari/537.36");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, innertube_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, out_buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    it_curl_release(curl, curl_slot);
    if (out_http) *out_http = code;

    if (res != CURLE_OK || code < 200 || code >= 300 || !out_buf->data || out_buf->size == 0) {
        free(out_buf->data);
        out_buf->data = NULL;
        out_buf->size = 0;
        return -1;
    }
    return 0;
}

int innertube_fetch_subtitles(const char *base_url,
                              YoutubeSubtitleCue *out_cues,
                              unsigned int max_cues)
{
    if (!base_url || !base_url[0] || !out_cues || max_cues == 0) return -1;

    /* Construir URL solicitando formato WebVTT (muy compacto y limpio) */
    char vtt_url[1664];
    const char *fmt_pos = strstr(base_url, "fmt=");
    if (fmt_pos) {
        size_t prefix_len = (size_t)(fmt_pos - base_url);
        const char *after = strchr(fmt_pos, '&');
        if (prefix_len < sizeof(vtt_url) - 32) {
            memcpy(vtt_url, base_url, prefix_len);
            vtt_url[prefix_len] = '\0';
            snprintf(vtt_url + prefix_len, sizeof(vtt_url) - prefix_len,
                     "fmt=vtt%s", after ? after : "");
        } else {
            snprintf(vtt_url, sizeof(vtt_url), "%s", base_url);
        }
    } else {
        snprintf(vtt_url, sizeof(vtt_url), "%s%sfmt=vtt",
                 base_url, strchr(base_url, '?') ? "&" : "?");
    }

    InnerTubeBuffer buf;
    long http_code = 0;
    unsigned int count = 0;

    if (fetch_caption_raw_curl(vtt_url, &buf, &http_code) == 0 && buf.data) {
        count = parse_webvtt_subtitles(buf.data, out_cues, max_cues);
        if (count == 0 && strstr(buf.data, "<text ") != NULL) {
            count = parse_xml_subtitles(buf.data, out_cues, max_cues);
        }
        vt_log(VT_LOG_INFO, "[InnerTube] Subtitulos descargados (vtt): %u cues (http=%ld bytes=%u)",
               count, http_code, (unsigned int)buf.size);
        free(buf.data);
    }

    /* Respaldo: intentar base_url original (XML timedtext) si VTT devolvio 0 cues */
    if (count == 0 && strcmp(vtt_url, base_url) != 0) {
        if (fetch_caption_raw_curl(base_url, &buf, &http_code) == 0 && buf.data) {
            if (strstr(buf.data, "<text ") != NULL) {
                count = parse_xml_subtitles(buf.data, out_cues, max_cues);
            } else {
                count = parse_webvtt_subtitles(buf.data, out_cues, max_cues);
            }
            vt_log(VT_LOG_INFO, "[InnerTube] Subtitulos respaldo (xml): %u cues (http=%ld bytes=%u)",
                   count, http_code, (unsigned int)buf.size);
            free(buf.data);
        }
    }

    return (int)count;
}

static int pick_best_mp4_from_player_json(json_t *root, unsigned int max_quality,
                                          char *out_url, size_t out_size,
                                          char *out_audio_url, size_t audio_size,
                                          int *out_is_adaptive,
                                          unsigned int *out_selected_height)
{
    if (!root || !out_url || out_size == 0) return -1;
    out_url[0] = '\0';
    if (out_audio_url && audio_size > 0) out_audio_url[0] = '\0';
    if (out_is_adaptive) *out_is_adaptive = 0;
    if (out_selected_height) *out_selected_height = 0;

    json_t *sd = json_object_get(root, "streamingData");
    if (!json_is_object(sd)) return -1;

    /*
     * 1. Priorizar hlsManifestUrl (VISIONOS / IOS / directos):
     *    - En directos en vivo: segmentos MPEG-TS ya muxed (H.264 + AAC).
     *    - En videos/Shorts (VISIONOS): segmentos HLS sin throttling (~400-650 KB/s,
     *      sin 403 ni limite de 60s), que http.c muxea en tiempo real a un unico MPEG-TS.
     */
    const char *hls_url = json_string_value(json_object_get(sd, "hlsManifestUrl"));
    if (hls_url && strncmp(hls_url, "https://", 8) == 0) {
        snprintf(out_url, out_size, "%s", hls_url);
        if (out_selected_height) *out_selected_height = max_quality;
        return 0;
    }

    json_t *vd = json_object_get(root, "videoDetails");
    int is_live = (json_is_object(vd) && json_is_true(json_object_get(vd, "isLive")));
    if (is_live) {
        return -1;
    }

    /* 2. Respaldo: formatos progresivos combinados (formats: itag 18 / 22) */
    const char *best_prog_url = NULL;
    unsigned int best_prog_score = 0;
    unsigned int best_prog_height = 0;

    json_t *formats = json_object_get(sd, "formats");
    if (json_is_array(formats)) {
        size_t idx;
        json_t *fmt;
        json_array_foreach(formats, idx, fmt) {
            const char *url = json_string_value(json_object_get(fmt, "url"));
            if (!url || !url[0]) continue;

            const char *mime = json_string_value(json_object_get(fmt, "mimeType"));
            if (mime && strncmp(mime, "video/mp4", 9) != 0) continue;

            int itag = (int)json_integer_value(json_object_get(fmt, "itag"));
            unsigned int h = (unsigned int)json_integer_value(json_object_get(fmt, "height"));
            unsigned int w = (unsigned int)json_integer_value(json_object_get(fmt, "width"));
            unsigned int short_side = (w > 0 && h > 0) ? (w < h ? w : h) : h;
            if (short_side == 0) {
                short_side = (itag == 22) ? 720 : 360;
            }

            unsigned int score = short_side;
            if (short_side <= max_quality) {
                score += 1000;
            }
            if (score >= best_prog_score) {
                best_prog_score = score;
                best_prog_url = url;
                best_prog_height = short_side;
            }
        }
    }

    if (best_prog_url && best_prog_url[0]) {
        snprintf(out_url, out_size, "%s", best_prog_url);
        if (out_selected_height) *out_selected_height = best_prog_height;
        return 0;
    }

    return -1;
}

InnerTubeStatus innertube_extract_direct_stream(AuthSession *session,
                                                const char *video_id,
                                                unsigned int max_quality,
                                                const char *hl,
                                                const char *gl,
                                                char *out_url,
                                                size_t out_size,
                                                char *out_audio_url,
                                                size_t audio_size)
{
    if (!video_id || !video_id[0] || !out_url || out_size == 0) return IT_ERR_JSON;
    out_url[0] = '\0';
    if (out_audio_url && audio_size > 0) out_audio_url[0] = '\0';

    /* Reutilizar manifiesto HLS maestro reciente si se solicita cambio de calidad/audio del mismo video */
    it_ensure_mutex();
    if (s_it_pool_mtx >= 0) sceKernelLockMutex(s_it_pool_mtx, 1, NULL);
    if (s_cached_stream_vid[0] != '\0' && s_cached_stream_hls_url[0] != '\0' &&
        strcmp(s_cached_stream_vid, video_id) == 0) {
        SceUInt64 now_us = sceKernelGetProcessTimeWide();
        if (now_us >= s_cached_stream_time_us &&
            (now_us - s_cached_stream_time_us) < (600ULL * 1000000ULL)) {
            snprintf(out_url, out_size, "%s", s_cached_stream_hls_url);
            if (s_it_pool_mtx >= 0) sceKernelUnlockMutex(s_it_pool_mtx, 1);
            vt_log(VT_LOG_INFO, "[InnerTube] Reutilizando URL HLS en cache para %s (res<=%up)",
                   video_id, max_quality > 0 ? max_quality : 720);
            return IT_OK;
        }
    }
    if (s_it_pool_mtx >= 0) sceKernelUnlockMutex(s_it_pool_mtx, 1);

    char cpn[20];
    generate_unique_cpn(cpn, video_id);

    /* Probar VISIONOS (5) primero (HTTP 200 directo sin PO token en DASH+HLS), luego IOS (2), ANDROID (4) y ANDROID_VR (1) */
    const int modes[4] = { 5, 2, 4, 1 };
    for (int i = 0; i < 4; i++) {
        json_t *root = request_player_tracking_json(session, video_id, cpn, hl, gl, modes[i]);
        if (root) {
            char pstat_buf[32] = "?";
            json_t *ps = json_object_get(root, "playabilityStatus");
            const char *pstat = json_is_object(ps) ? json_string_value(json_object_get(ps, "status")) : NULL;
            if (pstat && pstat[0]) {
                snprintf(pstat_buf, sizeof(pstat_buf), "%s", pstat);
            }
            /* Si YouTube rechazo el visitorData en cache con LOGIN_REQUIRED, refrescarlo una vez */
            if (modes[i] == 5 && strcmp(pstat_buf, "LOGIN_REQUIRED") == 0 && s_visitor_data[0] != '\0') {
                json_decref(root);
                s_visitor_data[0] = '\0';
                root = request_player_tracking_json(session, video_id, cpn, hl, gl, modes[i]);
                if (!root) continue;
                ps = json_object_get(root, "playabilityStatus");
                pstat = json_is_object(ps) ? json_string_value(json_object_get(ps, "status")) : NULL;
                snprintf(pstat_buf, sizeof(pstat_buf), "%s", (pstat && pstat[0]) ? pstat : "?");
            }
            int is_adaptive = 0;
            unsigned int sel_h = 0;
            extract_caption_tracks_from_player_json(root, video_id);
            {
                json_t *vd = json_object_get(root, "videoDetails");
                if (json_is_object(vd)) {
                    const char *vtitle = json_string_value(json_object_get(vd, "title"));
                    const char *vauth  = json_string_value(json_object_get(vd, "author"));
                    const char *lstr   = json_string_value(json_object_get(vd, "lengthSeconds"));
                    const char *vcnt   = json_string_value(json_object_get(vd, "viewCount"));
                    if (s_it_pool_mtx >= 0) sceKernelLockMutex(s_it_pool_mtx, 1, NULL);
                    snprintf(s_last_player_vid, sizeof(s_last_player_vid), "%s", video_id);
                    snprintf(s_last_player_title, sizeof(s_last_player_title), "%s", (vtitle && vtitle[0]) ? vtitle : "");
                    snprintf(s_last_player_author, sizeof(s_last_player_author), "%s", (vauth && vauth[0]) ? vauth : "");
                    s_last_player_duration = (lstr && atoi(lstr) > 0) ? (unsigned int)atoi(lstr) : 0;
                    s_last_player_views = (vcnt && vcnt[0]) ? strtoul(vcnt, NULL, 10) : 0;
                    if (s_it_pool_mtx >= 0) sceKernelUnlockMutex(s_it_pool_mtx, 1);
                }
            }
            int ok = pick_best_mp4_from_player_json(root, max_quality > 0 ? max_quality : 720,
                                                    out_url, out_size,
                                                    out_audio_url, audio_size,
                                                    &is_adaptive, &sel_h);
            json_decref(root);
            if (ok == 0 && out_url[0] != '\0') {
                if (!is_adaptive &&
                    (strstr(out_url, ".m3u8") != NULL ||
                     strstr(out_url, "/hls_variant/") != NULL ||
                     strstr(out_url, "/hls_playlist/") != NULL ||
                     strstr(out_url, "/hls_manifest/") != NULL)) {
                    if (s_it_pool_mtx >= 0) sceKernelLockMutex(s_it_pool_mtx, 1, NULL);
                    snprintf(s_cached_stream_vid, sizeof(s_cached_stream_vid), "%s", video_id);
                    snprintf(s_cached_stream_hls_url, sizeof(s_cached_stream_hls_url), "%s", out_url);
                    s_cached_stream_time_us = sceKernelGetProcessTimeWide();
                    if (s_it_pool_mtx >= 0) sceKernelUnlockMutex(s_it_pool_mtx, 1);
                }
                vt_log(VT_LOG_INFO,
                       "[InnerTube] Stream directo %s extraido (modo=%d status=%s res=%up) para %s",
                       is_adaptive ? "DASH(V+A)" : "MP4/HLS",
                       modes[i], pstat_buf, sel_h, video_id);
                return IT_OK;
            }
            vt_log(VT_LOG_INFO, "[InnerTube] Directo modo=%d sin stream usable (status=%s) para %s",
                   modes[i], pstat_buf, video_id);
        }
    }

    return IT_ERR_NETWORK;
}

int innertube_get_last_player_details(const char *video_id,
                                      char *out_title, size_t title_sz,
                                      char *out_author, size_t author_sz,
                                      unsigned int *out_duration,
                                      unsigned long *out_views)
{
    if (!video_id || !video_id[0]) return 0;
    it_ensure_mutex();
    int found = 0;
    if (s_it_pool_mtx >= 0) sceKernelLockMutex(s_it_pool_mtx, 1, NULL);
    if (strcmp(s_last_player_vid, video_id) == 0) {
        if (out_title && title_sz > 0) snprintf(out_title, title_sz, "%s", s_last_player_title);
        if (out_author && author_sz > 0) snprintf(out_author, author_sz, "%s", s_last_player_author);
        if (out_duration) *out_duration = s_last_player_duration;
        if (out_views) *out_views = s_last_player_views;
        found = 1;
    }
    if (s_it_pool_mtx >= 0) sceKernelUnlockMutex(s_it_pool_mtx, 1);
    return found;
}

static void walk_account_menu_node(json_t *node, int depth,
                                   char *out_name, size_t name_sz,
                                   char *out_avatar_url, size_t avatar_sz,
                                   int *out_selected_found)
{
    if (!node || depth > 24) return;
    if (json_is_object(node)) {
        /* 1. accountItem / accountItemRenderer (usado por TVHTML5 /account/accounts_list) */
        const char *item_keys[2] = { "accountItem", "accountItemRenderer" };
        for (int i = 0; i < 2; i++) {
            json_t *ai = json_object_get(node, item_keys[i]);
            if (json_is_object(ai)) {
                int is_sel = json_is_true(json_object_get(ai, "isSelected"));
                const char *nm = extract_text_obj(json_object_get(ai, "accountName"));
                const char *av = extract_thumbnail_url(json_object_get(ai, "accountPhoto"));
                if (av && av[0] && (is_sel || !(*out_selected_found) || out_avatar_url[0] == '\0')) {
                    normalize_yt3_jpeg_url(av, out_avatar_url, avatar_sz, 0);
                    if (nm && nm[0] && out_name && name_sz > 0) {
                        snprintf(out_name, name_sz, "%s", nm);
                    }
                    if (is_sel) *out_selected_found = 1;
                }
            }
        }

        /* 2. activeAccountHeaderRenderer / googleAccountHeaderRenderer */
        json_t *aahr = json_object_get(node, "activeAccountHeaderRenderer");
        if (!json_is_object(aahr)) aahr = json_object_get(node, "googleAccountHeaderRenderer");
        if (json_is_object(aahr)) {
            const char *nm = extract_text_obj(json_object_get(aahr, "accountName"));
            if (!nm || !nm[0]) nm = extract_text_obj(json_object_get(aahr, "name"));
            if (nm && nm[0] && out_name && name_sz > 0 && out_name[0] == '\0') {
                snprintf(out_name, name_sz, "%s", nm);
            }
            const char *av = extract_thumbnail_url(json_object_get(aahr, "accountPhoto"));
            if (av && av[0] && out_avatar_url && avatar_sz > 0 && out_avatar_url[0] == '\0') {
                normalize_yt3_jpeg_url(av, out_avatar_url, avatar_sz, 0);
                *out_selected_found = 1;
            }
        }

        /* 3. guideAccountEntryRenderer / pivotBarItemRenderer (usado por TVHTML5 /guide) */
        json_t *gaer = json_object_get(node, "guideAccountEntryRenderer");
        if (!json_is_object(gaer)) gaer = json_object_get(node, "accountEntryRenderer");
        if (json_is_object(gaer)) {
            const char *nm = extract_text_obj(json_object_get(gaer, "title"));
            if (!nm || !nm[0]) nm = extract_text_obj(json_object_get(gaer, "accountName"));
            const char *av = extract_thumbnail_url(json_object_get(gaer, "thumbnail"));
            if (!av || !av[0]) av = extract_thumbnail_url(json_object_get(gaer, "accountPhoto"));
            if (av && av[0] && out_avatar_url && avatar_sz > 0 && out_avatar_url[0] == '\0') {
                normalize_yt3_jpeg_url(av, out_avatar_url, avatar_sz, 0);
                if (nm && nm[0] && out_name && name_sz > 0 && out_name[0] == '\0') {
                    snprintf(out_name, name_sz, "%s", nm);
                }
            }
        }

        /* 4. Respaldo generico: cualquier campo accountPhoto en la respuesta de cuenta */
        if (out_avatar_url && avatar_sz > 0 && out_avatar_url[0] == '\0') {
            json_t *ap = json_object_get(node, "accountPhoto");
            if (json_is_object(ap)) {
                const char *av = extract_thumbnail_url(ap);
                if (av && av[0]) {
                    normalize_yt3_jpeg_url(av, out_avatar_url, avatar_sz, 0);
                }
            }
        }

        const char *k;
        json_t *v;
        json_object_foreach(node, k, v) {
            if (*out_selected_found && out_avatar_url && out_avatar_url[0] != '\0') {
                break;
            }
            walk_account_menu_node(v, depth + 1, out_name, name_sz, out_avatar_url, avatar_sz, out_selected_found);
        }
    } else if (json_is_array(node)) {
        size_t i;
        json_t *v;
        json_array_foreach(node, i, v) {
            if (*out_selected_found && out_avatar_url && out_avatar_url[0] != '\0') {
                break;
            }
            walk_account_menu_node(v, depth + 1, out_name, name_sz, out_avatar_url, avatar_sz, out_selected_found);
        }
    }
}

static void try_innertube_account_endpoint(AuthSession *session,
                                           const char *endpoint,
                                           InnerTubeClientType client_type,
                                           const char *hl,
                                           const char *safe_gl,
                                           char *out_name, size_t name_sz,
                                           char *out_avatar_url, size_t avatar_sz)
{
    json_t *req = json_object();
    json_t *ctx = json_object();
    json_t *cli = json_object();
    if (client_type == IT_CLIENT_TV) {
        json_object_set_new(cli, "clientName", json_string("TVHTML5"));
        json_object_set_new(cli, "clientVersion", json_string("7.20240724.13.00"));
        json_object_set_new(cli, "clientScreen", json_string("WATCH"));
    } else {
        json_object_set_new(cli, "clientName", json_string("WEB"));
        json_object_set_new(cli, "clientVersion", json_string("2.20240725.01.00"));
    }
    json_object_set_new(cli, "hl", json_string((hl && hl[0]) ? hl : i18n_get_hl()));
    json_object_set_new(cli, "gl", json_string(safe_gl));
    json_object_set_new(ctx, "client", cli);
    json_object_set_new(req, "context", ctx);
    char *payload = json_dumps(req, JSON_COMPACT);
    json_decref(req);
    if (!payload) return;

    char url[256];
    snprintf(url, sizeof(url), "%s/%s?prettyPrint=false", INNERTUBE_BASE_URL, endpoint);
    long http_code = 0;
    InnerTubeBuffer raw_buf = {0};
    InnerTubeStatus st = execute_innertube_http_post(url, payload, session, client_type, &http_code, &raw_buf);
    if (st == IT_OK && http_code == 401 && session && session->logged_in) {
        free(raw_buf.data);
        raw_buf.data = NULL;
        if (auth_refresh_access_token(session) == AUTH_OK) {
            st = execute_innertube_http_post(url, payload, session, client_type, &http_code, &raw_buf);
        }
    }
    free(payload);

    vt_log(VT_LOG_DEBUG, "[InnerTube] Perfil /%s (%s) http=%ld bytes=%u",
           endpoint, (client_type == IT_CLIENT_TV) ? "TV" : "WEB",
           http_code, (unsigned int)raw_buf.size);

    if (st == IT_OK && http_code == 200 && raw_buf.data) {
        json_error_t jerr;
        json_t *root = json_loads(raw_buf.data, 0, &jerr);
        if (root) {
            int sel_found = 0;
            walk_account_menu_node(root, 0, out_name, name_sz, out_avatar_url, avatar_sz, &sel_found);
            json_decref(root);
        }
    }
    free(raw_buf.data);
}

InnerTubeStatus innertube_get_account_profile(AuthSession *session,
                                              const char *hl,
                                              const char *gl,
                                              char *out_name,
                                              size_t name_sz,
                                              char *out_avatar_url,
                                              size_t avatar_sz)
{
    if (out_name && name_sz > 0) out_name[0] = '\0';
    if (out_avatar_url && avatar_sz > 0) out_avatar_url[0] = '\0';
    if (!session || !session->logged_in) return IT_ERR_UNAUTHORIZED;

    if (auth_ensure_valid_token(session) != AUTH_OK) {
        return IT_ERR_UNAUTHORIZED;
    }

    const char *safe_gl = sanitize_innertube_gl(gl);

    /* 1. Endpoint oficial de YouTube TV OAuth: /account/accounts_list (accountItemRenderer + accountPhoto) */
    try_innertube_account_endpoint(session, "account/accounts_list", IT_CLIENT_TV,
                                   hl, safe_gl, out_name, name_sz, out_avatar_url, avatar_sz);

    /* 2. Respaldo TVHTML5 /guide (avatar en la barra de navegacion autenticada) */
    if (!out_avatar_url || out_avatar_url[0] == '\0') {
        try_innertube_account_endpoint(session, "guide", IT_CLIENT_TV,
                                       hl, safe_gl, out_name, name_sz, out_avatar_url, avatar_sz);
    }

    /* 3. Respaldo /account/account_menu (TV y WEB) */
    if (!out_avatar_url || out_avatar_url[0] == '\0') {
        try_innertube_account_endpoint(session, "account/account_menu", IT_CLIENT_TV,
                                       hl, safe_gl, out_name, name_sz, out_avatar_url, avatar_sz);
    }

    vt_log(VT_LOG_INFO, "[InnerTube] Perfil de cuenta: nombre='%s' avatar=%s",
           (out_name && out_name[0]) ? out_name : "",
           (out_avatar_url && out_avatar_url[0]) ? "si" : "no");
    return (out_avatar_url && out_avatar_url[0]) ? IT_OK : IT_ERR_NETWORK;
}
