#include "innertube.h"
#include "../log.h"

#include <curl/curl.h>
#include <jansson.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define INNERTUBE_BASE_URL           "https://www.youtube.com/youtubei/v1"
#define MAX_INNERTUBE_RESPONSE_BYTES (8 * 1024 * 1024) /* Limite de 8 MB para proteger la RAM de la Vita */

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
    } else {
        json_object_set_new(client, "clientName", json_string("WEB"));
        json_object_set_new(client, "clientVersion", json_string("2.20240725.01.00"));
    }

    json_object_set_new(client, "hl", json_string((hl && hl[0]) ? hl : "es"));
    const char *safe_gl = sanitize_innertube_gl(gl);
    json_object_set_new(client, "gl", json_string(safe_gl));

    json_object_set_new(context, "client", client);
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

    CURL *curl = curl_easy_init();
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

    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 25L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    if (out_http_code) *out_http_code = http_code;

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || !out_buf->data) {
        vt_log(VT_LOG_ERROR, "[InnerTube] Error libcurl (%d): %s", (int)res, curl_easy_strerror(res));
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
            char *retry_payload = build_innertube_request_json(client_type, "es", "US", browse_id, search_query, params);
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
static int s_skip_watched_videos = 0;

#define MAX_PERSONAL_CHANNELS 32
static char s_personal_channels[MAX_PERSONAL_CHANNELS][64];
static unsigned int s_personal_channel_count = 0;
static unsigned int s_personal_channel_cursor = 0;
static int s_harvest_personal_channels = 0;

static char s_tv_home_cont_token[1024] = {0};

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

static void save_watched_ids(void)
{
    mkdir("ux0:data", 0777);
    mkdir("ux0:data/vitatube", 0777);
    FILE *f = fopen(WATCHED_IDS_PATH, "w");
    if (!f) return;
    for (unsigned int i = 0; i < s_watched_count; i++) {
        if (s_watched_ids[i][0]) {
            fprintf(f, "%s\n", s_watched_ids[i]);
        }
    }
    fclose(f);
}

int innertube_is_video_watched(const char *video_id)
{
    if (!video_id || !video_id[0]) return 0;
    load_watched_ids_once();
    for (unsigned int i = 0; i < s_watched_count; i++) {
        if (strcmp(s_watched_ids[i], video_id) == 0) {
            return 1;
        }
    }
    return 0;
}

void innertube_mark_video_watched(const char *video_id)
{
    if (!video_id || strlen(video_id) < 5) return;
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
            return;
        }
    }

    if (s_watched_count >= MAX_WATCHED_IDS) {
        memmove(&s_watched_ids[0], &s_watched_ids[1], (MAX_WATCHED_IDS - 1) * sizeof(s_watched_ids[0]));
        s_watched_count = MAX_WATCHED_IDS - 1;
    }
    snprintf(s_watched_ids[s_watched_count++], 32, "%s", video_id);
    save_watched_ids();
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

static void extract_browse_continuation(json_t *node, int depth, const char *prev_token,
                                        char *out_token, size_t token_sz)
{
    if (!node || depth > 22 || !out_token || out_token[0] != '\0') return;
    if (json_is_object(node)) {
        json_t *ncd = json_object_get(node, "nextContinuationData");
        if (json_is_object(ncd)) {
            const char *tk = json_string_value(json_object_get(ncd, "continuation"));
            if (tk && strlen(tk) > 16 && (!prev_token || strcmp(tk, prev_token) != 0)) {
                snprintf(out_token, token_sz, "%s", tk);
                return;
            }
        }
        const char *k;
        json_t *v;
        json_object_foreach(node, k, v) {
            if (out_token[0] != '\0') break;
            extract_browse_continuation(v, depth + 1, prev_token, out_token, token_sz);
        }
    } else if (json_is_array(node)) {
        size_t i;
        json_t *v;
        json_array_foreach(node, i, v) {
            if (out_token[0] != '\0') break;
            extract_browse_continuation(v, depth + 1, prev_token, out_token, token_sz);
        }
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
                        const char *txt = extract_text_obj(json_object_get(lir, "text"));
                        if (txt && txt[0]) {
                            if (strcmp(txt, "\xE2\x80\xA2") == 0 || strcmp(txt, "*") == 0 || strcmp(txt, "|") == 0) {
                                continue;
                            }
                            if (!published && (strstr(txt, "hace ") || strstr(txt, "Hace ") ||
                                               strstr(txt, " ago") || strstr(txt, "semana") ||
                                               strstr(txt, "mes") || strstr(txt, "dia") ||
                                               strstr(txt, "d\xC3\xAD" "a") || strstr(txt, "a\xC3\xB1" "o") ||
                                               strstr(txt, "hora") || strstr(txt, "minuto"))) {
                                published = txt;
                            } else if (!views_str && (strstr(txt, "vista") || strstr(txt, "view") ||
                                                      strstr(txt, "visualizaci") || strstr(txt, "mil ") ||
                                                      strstr(txt, "K") || strstr(txt, "M"))) {
                                views_str = txt;
                            } else if (!channel) {
                                channel = txt;
                            }
                        }
                    }
                }
            }
        }
    }

    if (!views_str) {
        json_t *acc = json_object_get(tr, "accessibility");
        json_t *acc_data = json_is_object(acc) ? json_object_get(acc, "accessibilityData") : NULL;
        const char *label = json_is_object(acc_data) ? json_string_value(json_object_get(acc_data, "label")) : NULL;
        if (label) {
            const char *vpos = strstr(label, "vistas");
            if (!vpos) vpos = strstr(label, "visualizaciones");
            if (!vpos) vpos = strstr(label, "views");
            if (vpos) {
                const char *start = vpos;
                while (start > label && (start == vpos || !isdigit((unsigned char)*start))) start--;
                while (start > label && (isdigit((unsigned char)start[-1]) || start[-1] == ',' || start[-1] == '.')) start--;
                views_str = start;
            }
        }
    }

    unsigned int duration = is_short ? 45 : parse_duration_string(dur_str);
    unsigned long views   = parse_views_string(views_str);
    if (is_short && views == 0) {
        views = fallback_short_views(video_id);
    }
    int is_live = (!is_short && dur_str && (strstr(dur_str, "LIVE") || strstr(dur_str, "VIVO"))) ? 1 : 0;

    append_video_item(videos, capacity, count, video_id, title,
                      (channel && channel[0]) ? channel : (is_short ? "YouTube Shorts" : "YouTube"),
                      published, thumb, duration, views, is_live);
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

    if (json_is_object(node)) {
        json_t *rir = json_object_get(node, "reelItemRenderer");
        if (json_is_object(rir)) {
            if (shorts_mode >= 1) {
                parse_short_renderer(rir, videos, capacity, count);
            }
            return;
        }
        json_t *slvm = json_object_get(node, "shortsLockupViewModel");
        if (json_is_object(slvm)) {
            if (shorts_mode >= 1) {
                parse_short_renderer(slvm, videos, capacity, count);
            }
            return;
        }

        json_t *vr = json_object_get(node, "videoRenderer");
        if (json_is_object(vr)) {
            int is_sh = is_web_video_short(vr);
            if ((shorts_mode == 0 && !is_sh) || (shorts_mode == 1 && is_sh) || shorts_mode == 2) {
                parse_web_video_renderer(vr, videos, capacity, count);
            }
            return;
        }
        json_t *gvr = json_object_get(node, "gridVideoRenderer");
        if (json_is_object(gvr)) {
            if (shorts_mode != 1) {
                parse_web_video_renderer(gvr, videos, capacity, count);
            }
            return;
        }
        json_t *cvr = json_object_get(node, "compactVideoRenderer");
        if (json_is_object(cvr)) {
            if (shorts_mode != 1) {
                parse_web_video_renderer(cvr, videos, capacity, count);
            }
            return;
        }
        json_t *tr = json_object_get(node, "tileRenderer");
        if (json_is_object(tr)) {
            int is_sh = is_tv_tile_short(tr);
            if ((shorts_mode == 0 && !is_sh) || (shorts_mode == 1 && is_sh) || shorts_mode == 2) {
                parse_tv_tile_renderer(tr, videos, capacity, count);
            }
            return;
        }

        const char *key;
        json_t *val;
        json_object_foreach(node, key, val) {
            if (*count >= capacity) break;
            if (strcmp(key, "responseContext") == 0 ||
                strcmp(key, "trackingParams") == 0 ||
                strcmp(key, "frameworkUpdates") == 0 ||
                strcmp(key, "topbar") == 0 ||
                strcmp(key, "microformat") == 0) {
                continue;
            }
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
            walk_innertube_json(sroot, 0, 0, out_videos, capacity, out_count);
            walk_innertube_json(sroot, 0, 1, s_cached_home_shorts, 24, &s_cached_home_shorts_count);
            json_decref(sroot);
        }
        if (*out_count < capacity) {
            search_root = NULL;
            if (innertube_post_endpoint("search", session, IT_CLIENT_WEB, hl, gl,
                                        NULL, "viral hoy", NULL, &search_root) == IT_OK && search_root) {
                json_t *sroot = (json_t *)search_root;
                walk_innertube_json(sroot, 0, 0, out_videos, capacity, out_count);
                walk_innertube_json(sroot, 0, 1, s_cached_home_shorts, 24, &s_cached_home_shorts_count);
                json_decref(sroot);
            }
        }
        return (*out_count > 0) ? IT_OK : IT_ERR_NETWORK;
    }

    if (is_shorts_browse) {
        s_skip_watched_videos = 1;

        /*
         * 1. Si el usuario tiene sesion iniciada, TODO el feed de Shorts debe provenir
         *    de su cuenta autenticada (IT_CLIENT_TV con OAuth 2.0: FEwhat_to_watch,
         *    sus paginas de continuacion, FEsubscriptions y sus canales recomendados),
         *    filtrando cualquier Short que ya haya sido visto.
         */
        if (session && session->logged_in) {
            if (s_cached_home_shorts_auth) {
                for (unsigned int i = 0; i < s_cached_home_shorts_count && *out_count < capacity; i++) {
                    if (!innertube_is_video_watched(s_cached_home_shorts[i].id) &&
                        !video_already_added(out_videos, *out_count, s_cached_home_shorts[i].id)) {
                        out_videos[(*out_count)++] = s_cached_home_shorts[i];
                    }
                }
            }

            /* Si solo se pidio la fila rapida de 5 Shorts para Inicio y ya la tenemos, retornar al instante */
            if (capacity <= 6 && *out_count >= capacity) {
                s_skip_watched_videos = 0;
                return IT_OK;
            }

            s_harvest_personal_channels = 1;
            char next_cont[1024] = {0};
            if (s_tv_home_cont_token[0] != '\0') {
                snprintf(next_cont, sizeof(next_cont), "%s", s_tv_home_cont_token);
                s_tv_home_cont_token[0] = '\0';
            }

            /* Consultar FEwhat_to_watch autenticado en IT_CLIENT_TV */
            if (*out_count < capacity) {
                void *tv_root = NULL;
                if (innertube_post_endpoint("browse", session, IT_CLIENT_TV, hl, gl,
                                            INNERTUBE_BROWSE_HOME, NULL, NULL, &tv_root) == IT_OK && tv_root) {
                    json_t *troot = (json_t *)tv_root;
                    YoutubeVideo dummy_vids[16];
                    unsigned int dummy_cnt = 0;
                    walk_innertube_json(troot, 0, 1, out_videos, capacity, out_count);
                    walk_innertube_json(troot, 0, 0, dummy_vids, 16, &dummy_cnt);
                    if (next_cont[0] == '\0') {
                        extract_browse_continuation(troot, 0, NULL, next_cont, sizeof(next_cont));
                    }
                    json_decref(troot);
                }
            }

            /* Seguir hasta 2 paginas de continuacion personalizadas de FEwhat_to_watch (IT_CLIENT_TV) */
            for (int page = 0; page < 2 && *out_count < capacity && next_cont[0] != '\0'; page++) {
                char prev_tk[1024];
                snprintf(prev_tk, sizeof(prev_tk), "%s", next_cont);
                char cont_param[1040];
                snprintf(cont_param, sizeof(cont_param), "CONT:%s", next_cont);
                next_cont[0] = '\0';
                void *c_root = NULL;
                if (innertube_post_endpoint("browse", session, IT_CLIENT_TV, hl, gl,
                                            NULL, NULL, cont_param, &c_root) == IT_OK && c_root) {
                    json_t *croot = (json_t *)c_root;
                    YoutubeVideo dummy_vids[16];
                    unsigned int dummy_cnt = 0;
                    walk_innertube_json(croot, 0, 1, out_videos, capacity, out_count);
                    walk_innertube_json(croot, 0, 0, dummy_vids, 16, &dummy_cnt);
                    extract_browse_continuation(croot, 0, prev_tk, next_cont, sizeof(next_cont));
                    json_decref(croot);
                }
            }
            if (next_cont[0] != '\0') {
                snprintf(s_tv_home_cont_token, sizeof(s_tv_home_cont_token), "%s", next_cont);
            }

            /* Si aun faltan Shorts (y no es la carga rapida de 5 tarjetas), consultar FEsubscriptions autenticado */
            if (capacity > 6 && *out_count < capacity) {
                void *sub_root = NULL;
                if (innertube_post_endpoint("browse", session, IT_CLIENT_TV, hl, gl,
                                            INNERTUBE_BROWSE_SUBSCRIPTIONS, NULL, NULL, &sub_root) == IT_OK && sub_root) {
                    json_t *sroot = (json_t *)sub_root;
                    YoutubeVideo dummy_vids[20];
                    unsigned int dummy_cnt = 0;
                    walk_innertube_json(sroot, 0, 1, out_videos, capacity, out_count);
                    walk_innertube_json(sroot, 0, 0, dummy_vids, 20, &dummy_cnt);
                    json_decref(sroot);
                }
            }
            s_harvest_personal_channels = 0;

            /*
             * Completar el lote de 24 Shorts consultando exclusivamente Shorts de los canales
             * recomendados y suscritos del propio usuario con su sesion IT_CLIENT_TV (nunca aleatorios).
             */
            if (capacity > 6 && *out_count < capacity && s_personal_channel_count > 0) {
                unsigned int queries_made = 0;
                unsigned int checked = 0;
                while (*out_count < capacity &&
                       checked < s_personal_channel_count &&
                       queries_made < 5) {
                    const char *ch_name = s_personal_channels[s_personal_channel_cursor % s_personal_channel_count];
                    s_personal_channel_cursor = (s_personal_channel_cursor + 1) % s_personal_channel_count;
                    checked++;

                    char ch_query[96];
                    snprintf(ch_query, sizeof(ch_query), "%s #shorts", ch_name);
                    void *ch_root = NULL;
                    if (innertube_post_endpoint("search", session, IT_CLIENT_TV, hl, gl,
                                                NULL, ch_query, NULL, &ch_root) == IT_OK && ch_root) {
                        json_t *chroot = (json_t *)ch_root;
                        YoutubeVideo ch_shorts[6];
                        unsigned int ch_cnt = 0;
                        walk_innertube_json(chroot, 0, 2, ch_shorts, 4, &ch_cnt);
                        json_decref(chroot);
                        for (unsigned int k = 0; k < ch_cnt && *out_count < capacity; k++) {
                            if (!innertube_is_video_watched(ch_shorts[k].id) &&
                                !video_already_added(out_videos, *out_count, ch_shorts[k].id)) {
                                out_videos[(*out_count)++] = ch_shorts[k];
                            }
                        }
                        queries_made++;
                    }
                }
            }

            /* Actualizar la cache de Shorts de Home solo cuando se cargo un lote completo (no la fila de 5) */
            if (capacity > 6 && *out_count > 0) {
                s_cached_home_shorts_count = 0;
                s_cached_home_shorts_auth = 1;
                for (unsigned int i = 0; i < *out_count && s_cached_home_shorts_count < 24; i++) {
                    s_cached_home_shorts[s_cached_home_shorts_count++] = out_videos[i];
                }
            }

            if (*out_count > 0) {
                s_skip_watched_videos = 0;
                return IT_OK;
            }
        } else if (s_cached_home_shorts_count > 0) {
            for (unsigned int i = 0; i < s_cached_home_shorts_count && *out_count < capacity; i++) {
                if (!innertube_is_video_watched(s_cached_home_shorts[i].id) &&
                    !video_already_added(out_videos, *out_count, s_cached_home_shorts[i].id)) {
                    out_videos[(*out_count)++] = s_cached_home_shorts[i];
                }
            }
            if (capacity <= 6 && *out_count >= capacity) {
                s_skip_watched_videos = 0;
                return IT_OK;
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
                walk_innertube_json(sroot, 0, 2, out_videos, capacity, out_count);
                json_decref(sroot);
            }
        }
        if (capacity > 6 && *out_count < capacity) {
            void *search_root = NULL;
            if (innertube_post_endpoint("search", session, IT_CLIENT_WEB, hl, gl,
                                        NULL, "shorts virales", NULL, &search_root) == IT_OK && search_root) {
                json_t *sroot = (json_t *)search_root;
                walk_innertube_json(sroot, 0, 2, out_videos, capacity, out_count);
                json_decref(sroot);
            }
        }
        s_skip_watched_videos = 0;
        return (*out_count > 0) ? IT_OK : IT_ERR_NETWORK;
    }

    if (is_home_browse) {
        s_cached_home_shorts_count = 0;
        s_cached_home_shorts_auth = (session && session->logged_in && client_type == IT_CLIENT_TV) ? 1 : 0;
        s_skip_watched_videos = 1;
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
        walk_innertube_json(root, 0, 0, out_videos, capacity, out_count);
        if (is_home_browse) {
            walk_innertube_json(root, 0, 1, s_cached_home_shorts, 24, &s_cached_home_shorts_count);
            if (client_type == IT_CLIENT_TV) {
                s_tv_home_cont_token[0] = '\0';
                extract_browse_continuation(root, 0, NULL, s_tv_home_cont_token, sizeof(s_tv_home_cont_token));
            }
        }
        /* Liberar inmediatamente los nodos JSON de jansson */
        json_decref(root);
    }

    /*
     * Si el cliente TV en Home devolvio pocos videos horizontales (< 6) porque la primera
     * estanteria eran Shorts, seguir el token de continuacion de TV (manteniendo la sesion OAuth)
     * antes de caer al cliente alternativo.
     */
    if (is_home_browse && client_type == IT_CLIENT_TV && *out_count < 12 && s_tv_home_cont_token[0] != '\0') {
        char prev_tk[1024];
        snprintf(prev_tk, sizeof(prev_tk), "%s", s_tv_home_cont_token);
        char cont_param[1040];
        snprintf(cont_param, sizeof(cont_param), "CONT:%s", s_tv_home_cont_token);
        s_tv_home_cont_token[0] = '\0';
        raw_root = NULL;
        if (innertube_post_endpoint("browse", session, IT_CLIENT_TV, hl, gl,
                                    NULL, NULL, cont_param, &raw_root) == IT_OK && raw_root) {
            json_t *root = (json_t *)raw_root;
            walk_innertube_json(root, 0, 0, out_videos, capacity, out_count);
            walk_innertube_json(root, 0, 1, s_cached_home_shorts, 24, &s_cached_home_shorts_count);
            extract_browse_continuation(root, 0, prev_tk, s_tv_home_cont_token, sizeof(s_tv_home_cont_token));
            json_decref(root);
        }
    }

    if (*out_count < 6 && strcmp(target_browse, INNERTUBE_BROWSE_SUBSCRIPTIONS) != 0) {
        InnerTubeClientType alt_client = (client_type == IT_CLIENT_TV) ? IT_CLIENT_WEB : IT_CLIENT_TV;
        raw_root = NULL;
        if (innertube_post_endpoint("browse", session, alt_client, hl, gl,
                                    target_browse, NULL, NULL, &raw_root) == IT_OK && raw_root) {
            json_t *root = (json_t *)raw_root;
            walk_innertube_json(root, 0, 0, out_videos, capacity, out_count);
            if (is_home_browse && (!session || !session->logged_in)) {
                walk_innertube_json(root, 0, 1, s_cached_home_shorts, 24, &s_cached_home_shorts_count);
            }
            json_decref(root);
        }
    }

    s_skip_watched_videos = 0;
    s_harvest_personal_channels = 0;
    return (*out_count > 0) ? IT_OK : st;
}

static YoutubeVideo s_cached_search_shorts[24];
static unsigned int s_cached_search_shorts_count = 0;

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

    json_t *root = (json_t *)raw_root;
    walk_innertube_json(root, 0, 0, out_videos, capacity, out_count);
    walk_innertube_json(root, 0, 1, s_cached_search_shorts, 24, &s_cached_search_shorts_count);
    /* Liberar inmediatamente toda la memoria del arbol JSON */
    json_decref(root);

    /* Si usamos IT_CLIENT_TV y no devolvio la fila de Shorts, complementar con WEB */
    if (client_type == IT_CLIENT_TV && s_cached_search_shorts_count < 5) {
        raw_root = NULL;
        if (innertube_post_endpoint("search", session, IT_CLIENT_WEB, hl, gl,
                                    NULL, query, NULL, &raw_root) == IT_OK && raw_root) {
            root = (json_t *)raw_root;
            if (*out_count < 6) {
                walk_innertube_json(root, 0, 0, out_videos, capacity, out_count);
            }
            walk_innertube_json(root, 0, 1, s_cached_search_shorts, 24, &s_cached_search_shorts_count);
            json_decref(root);
        }
    }

    vt_log(VT_LOG_INFO, "[InnerTube] Busqueda '%s' extrajo %u videos y %u shorts",
           query, *out_count, s_cached_search_shorts_count);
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

static void normalize_avatar_url(const char *raw_url, char *out, size_t out_sz)
{
    if (!raw_url || !raw_url[0] || !out || out_sz == 0) return;
    if (strncmp(raw_url, "//", 2) == 0) {
        snprintf(out, out_sz, "https:%s", raw_url);
    } else {
        snprintf(out, out_sz, "%s", raw_url);
    }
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
            if (out_channel && out_channel[0] == '\0') {
                const char *ch = extract_text_obj(json_object_get(vor, "title"));
                if (ch && ch[0]) {
                    snprintf(out_channel, channel_sz, "%s", ch);
                }
            }
            if (out_avatar_url && out_avatar_url[0] == '\0') {
                const char *av = extract_thumbnail_url(json_object_get(vor, "thumbnail"));
                if (av && av[0]) {
                    normalize_avatar_url(av, out_avatar_url, avatar_sz);
                }
            }
        }

        json_t *rphr = json_object_get(node, "reelPlayerHeaderRenderer");
        if (json_is_object(rphr)) {
            if (out_channel && out_channel[0] == '\0') {
                const char *ch = extract_text_obj(json_object_get(rphr, "channelTitleText"));
                if (ch && ch[0]) {
                    snprintf(out_channel, channel_sz, "%s", ch);
                }
            }
            if (out_avatar_url && out_avatar_url[0] == '\0') {
                const char *av = extract_thumbnail_url(json_object_get(rphr, "channelThumbnail"));
                if (av && av[0]) {
                    normalize_avatar_url(av, out_avatar_url, avatar_sz);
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
        json_object_foreach(node, key, val) {
            if (strcmp(key, "responseContext") == 0 ||
                strcmp(key, "trackingParams") == 0 ||
                strcmp(key, "playerOverlays") == 0) {
                continue;
            }
            walk_next_metadata(val, depth + 1, out_channel, channel_sz,
                               out_avatar_url, avatar_sz,
                               out_cont_token, token_sz, comments, cap, count);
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
    if (!video_id || !video_id[0] || !out_comments || capacity == 0 || !out_count) {
        return IT_ERR_JSON;
    }
    *out_count = 0;
    if (out_channel && channel_sz > 0) out_channel[0] = '\0';
    if (out_avatar_url && avatar_sz > 0) out_avatar_url[0] = '\0';

    const char *safe_gl = sanitize_innertube_gl(gl);

    /* Armar payload para /youtubei/v1/next con videoId */
    json_t *req = json_object();
    json_t *ctx = json_object();
    json_t *cli = json_object();
    json_object_set_new(cli, "clientName", json_string("WEB"));
    json_object_set_new(cli, "clientVersion", json_string("2.20240725.01.00"));
    json_object_set_new(cli, "hl", json_string((hl && hl[0]) ? hl : "es"));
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

    json_error_t jerr;
    json_t *root = json_loads(raw_buf.data, 0, &jerr);
    free(raw_buf.data);
    raw_buf.data = NULL;
    if (!root) return IT_ERR_JSON;

    char cont_token[1024] = {0};
    walk_next_metadata(root, 0, out_channel, channel_sz,
                       out_avatar_url, avatar_sz,
                       cont_token, sizeof(cont_token),
                       out_comments, capacity, out_count);
    json_decref(root);

    /* Si se encontro el token de continuacion de comentarios, pedir el lote de comentarios */
    if (*out_count == 0 && cont_token[0] != '\0') {
        json_t *creq = json_object();
        json_t *cctx = json_object();
        json_t *ccli = json_object();
        json_object_set_new(ccli, "clientName", json_string("WEB"));
        json_object_set_new(ccli, "clientVersion", json_string("2.20240725.01.00"));
        json_object_set_new(ccli, "hl", json_string((hl && hl[0]) ? hl : "es"));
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

    vt_log(VT_LOG_INFO, "[InnerTube] /next video=%s canal='%s' avatar=%s comments=%u",
           video_id,
           (out_channel && out_channel[0]) ? out_channel : "",
           (out_avatar_url && out_avatar_url[0]) ? "si" : "no",
           *out_count);
    return IT_OK;
}

static long execute_authenticated_tracking_get(const char *url, const AuthSession *session)
{
    if (!url || !url[0] || !session || !session->logged_in || !session->access_token[0]) return 0;

    CURL *curl = curl_easy_init();
    if (!curl) return 0;

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers,
        "User-Agent: Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version");
    headers = curl_slist_append(headers, "Origin: https://www.youtube.com");
    headers = curl_slist_append(headers, "Referer: https://www.youtube.com/tv");
    headers = curl_slist_append(headers, "X-Goog-AuthUser: 0");

    char auth_header[640];
    snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", session->access_token);
    headers = curl_slist_append(headers, auth_header);

    InnerTubeBuffer discard_buf = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, innertube_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&discard_buf);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

    curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    free(discard_buf.data);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return http_code;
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
        /* ANDROID_VR: Devuelve streamingData.formats (.mp4 directo sin signatureCipher) */
        json_object_set_new(client, "clientName", json_string("ANDROID_VR"));
        json_object_set_new(client, "clientVersion", json_string("1.61.48"));
        json_object_set_new(client, "deviceMake", json_string("Oculus"));
        json_object_set_new(client, "deviceModel", json_string("Quest 3"));
        json_object_set_new(client, "androidSdkVersion", json_integer(32));
        json_object_set_new(client, "osName", json_string("Android"));
        json_object_set_new(client, "osVersion", json_string("12L"));
        custom_ua = "com.google.android.apps.youtube.vr.oculus/1.61.48 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip";
        yt_client_id = "28";
        yt_client_ver = "1.61.48";
        is_mobile_client = 1;
    } else if (client_mode == 4) {
        /* ANDROID: Cliente oficial de YouTube Android (devuelve itag 18 MP4 directo) */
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
        /* IOS: Respaldo movil para streamingData.formats */
        json_object_set_new(client, "clientName", json_string("IOS"));
        json_object_set_new(client, "clientVersion", json_string("20.10.4"));
        json_object_set_new(client, "deviceMake", json_string("Apple"));
        json_object_set_new(client, "deviceModel", json_string("iPhone16,2"));
        json_object_set_new(client, "osName", json_string("iPhone"));
        json_object_set_new(client, "osVersion", json_string("18.3.2.22D82"));
        custom_ua = "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";
        yt_client_id = "5";
        yt_client_ver = "20.10.4";
        is_mobile_client = 1;
    } else if (client_mode == 3) {
        /* TVHTML5_SIMPLY_EMBEDDED_PLAYER con OAuth: devuelve playabilityStatus="OK" y playbackTracking valido */
        json_object_set_new(client, "clientName", json_string("TVHTML5_SIMPLY_EMBEDDED_PLAYER"));
        json_object_set_new(client, "clientVersion", json_string("2.0"));
        json_t *tp = json_object();
        json_object_set_new(tp, "embedUrl", json_string("https://www.youtube.com/"));
        json_object_set_new(context, "thirdParty", tp);
        yt_client_id = "85";
        yt_client_ver = "2.0";
    } else {
        json_object_set_new(client, "clientName", json_string("TVHTML5"));
        json_object_set_new(client, "clientVersion", json_string("7.20240724.13.00"));
        json_object_set_new(client, "clientScreen", json_string("WATCH"));
        yt_client_id = "7";
        yt_client_ver = "7.20240724.13.00";
    }

    json_object_set_new(client, "hl", json_string((hl && hl[0]) ? hl : "es"));
    json_object_set_new(client, "gl", json_string(sanitize_innertube_gl(gl)));
    json_object_set_new(context, "client", client);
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
        json_object_set_new(cpb_ctx, "signatureTimestamp", json_integer(20040));
        json_object_set_new(pb_ctx, "contentPlaybackContext", cpb_ctx);
        json_object_set_new(req, "playbackContext", pb_ctx);
    }

    char *payload = json_dumps(req, JSON_COMPACT);
    json_decref(req);
    if (!payload) return NULL;

    char url[256];
    snprintf(url, sizeof(url), "%s/player?prettyPrint=false", INNERTUBE_BASE_URL);

    CURL *curl = curl_easy_init();
    if (!curl) {
        free(payload);
        return NULL;
    }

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
    if (custom_ua) {
        char ua_hdr[256];
        snprintf(ua_hdr, sizeof(ua_hdr), "User-Agent: %s", custom_ua);
        headers = curl_slist_append(headers, ua_hdr);
    } else {
        headers = curl_slist_append(headers,
            "User-Agent: Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version");
        headers = curl_slist_append(headers, "Origin: https://www.youtube.com");
        headers = curl_slist_append(headers, "Referer: https://www.youtube.com/tv");
        if (session && session->logged_in && session->access_token[0] != '\0') {
            char auth_header[640];
            snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", session->access_token);
            headers = curl_slist_append(headers, auth_header);
        }
    }

    InnerTubeBuffer raw_buf = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, innertube_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&raw_buf);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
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
    json_object_set_new(client, "clientVersion", json_string("7.20240724.13.00"));
    json_object_set_new(client, "clientScreen", json_string("WATCH"));
    json_object_set_new(client, "hl", json_string((hl && hl[0]) ? hl : "es"));
    json_object_set_new(client, "gl", json_string(sanitize_innertube_gl(gl)));
    json_object_set_new(context, "client", client);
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

    /* Para Shorts, usar primero el endpoint oficial /reel/reel_item_watch para que YouTube
     * lo registre en la seccion de "Shorts" del historial y no como video normal. */
    if (is_short) {
        root = request_reel_item_watch_json(session, video_id, out_ws->cpn, hl, gl);
        if (root) {
            json_t *ps = json_object_get(root, "playabilityStatus");
            play_status = json_is_object(ps) ? json_string_value(json_object_get(ps, "status")) : NULL;
        }
    }

    if (!root || !play_status || strcmp(play_status, "OK") != 0) {
        /* TVHTML5_SIMPLY_EMBEDDED_PLAYER (modo 3) con OAuth 2.0 devuelve playabilityStatus="OK" y playbackTracking */
        json_t *emb_root = request_player_tracking_json(session, video_id, out_ws->cpn, hl, gl, 3);
        if (emb_root) {
            json_t *eps = json_object_get(emb_root, "playabilityStatus");
            const char *est = json_is_object(eps) ? json_string_value(json_object_get(eps, "status")) : NULL;
            if ((est && strcmp(est, "OK") == 0) || !root) {
                if (root) json_decref(root);
                root = emb_root;
                play_status = est;
            } else {
                json_decref(emb_root);
            }
        }
    }

    if (!root || !play_status || strcmp(play_status, "OK") != 0) {
        json_t *tv_root = request_player_tracking_json(session, video_id, out_ws->cpn, hl, gl, 0);
        if (tv_root) {
            json_t *ps = json_object_get(tv_root, "playabilityStatus");
            const char *st_str = json_is_object(ps) ? json_string_value(json_object_get(ps, "status")) : NULL;
            if ((st_str && strcmp(st_str, "OK") == 0) || !root) {
                if (root) json_decref(root);
                root = tv_root;
                play_status = st_str;
            } else {
                json_decref(tv_root);
            }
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
    }
    out_ws->length_sec = len_sec;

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
        }

        json_t *wt_obj = json_object_get(pt, "videostatsWatchtimeUrl");
        const char *wt_base = json_is_object(wt_obj)
            ? json_string_value(json_object_get(wt_obj, "baseUrl")) : NULL;
        if (wt_base && wt_base[0]) {
            format_tracking_url_for_short(wt_base, is_short,
                                          out_ws->watchtime_url, sizeof(out_ws->watchtime_url));
        }
    }

    out_ws->valid = (out_ws->playback_url[0] != '\0' || out_ws->watchtime_url[0] != '\0') ? 1 : 0;
    vt_log(VT_LOG_INFO,
           "[InnerTube] Tracking preparado video=%s short=%d playability=%s len=%us valid=%d",
           video_id, is_short, play_status ? play_status : "?", len_sec, out_ws->valid);
    json_decref(root);
    return IT_OK;
}

void innertube_watch_ping(AuthSession *session,
                          InnerTubeWatchSession *ws,
                          unsigned int watched_sec,
                          int is_final)
{
    if (!ws || !ws->valid || !session || !session->logged_in) return;
    auth_ensure_valid_token(session);

    const char *short_extra = ws->is_short ? "&feature=shorts" : "";
    long ptr_code = 0, pb_code = 0, wt_code = 0;

    if (!ws->playback_sent) {
        if (ws->ptracking_url[0] != '\0') {
            char url[1800];
            snprintf(url, sizeof(url), "%s&cpn=%s&ptk=youtube_none&pltype=content%s",
                     ws->ptracking_url, ws->cpn, short_extra);
            ptr_code = execute_authenticated_tracking_get(url, session);
        }
        if (ws->playback_url[0] != '\0') {
            char url[1800];
            snprintf(url, sizeof(url),
                     "%s&ver=2&cpn=%s&cmt=0&fmt=18&fs=0&rt=0.5&lact=500&volume=100%s",
                     ws->playback_url, ws->cpn, short_extra);
            pb_code = execute_authenticated_tracking_get(url, session);
        }
        ws->playback_sent = 1;
        ws->last_reported_sec = 0;
    }

    if (ws->watchtime_url[0] != '\0') {
        unsigned int et = watched_sec;
        if (ws->length_sec > 0 && et > ws->length_sec) {
            et = ws->length_sec;
        }
        unsigned int st = ws->last_reported_sec;
        if (st > et) st = 0;

        char url[1800];
        if (ws->length_sec > 0) {
            snprintf(url, sizeof(url),
                     "%s&ver=2&cpn=%s&st=%u&et=%u&cmt=%u&len=%u&state=%s%s&rt=%u.0&lact=1000&volume=100%s",
                     ws->watchtime_url, ws->cpn, st, et, et, ws->length_sec,
                     is_final ? "paused" : "playing",
                     is_final ? "&final=1" : "",
                     et > 0 ? et : 1,
                     short_extra);
        } else {
            snprintf(url, sizeof(url),
                     "%s&ver=2&cpn=%s&st=%u&et=%u&cmt=%u&state=%s%s&rt=%u.0&lact=1000&volume=100%s",
                     ws->watchtime_url, ws->cpn, st, et, et,
                     is_final ? "paused" : "playing",
                     is_final ? "&final=1" : "",
                     et > 0 ? et : 1,
                     short_extra);
        }
        wt_code = execute_authenticated_tracking_get(url, session);
        ws->last_reported_sec = et;
    }

    vt_log(VT_LOG_INFO,
           "[InnerTube] Watchtime enviado video=%s short=%d sec=%u final=%d ptr=%ld pb=%ld wt=%ld",
           ws->video_id, ws->is_short, watched_sec, is_final, ptr_code, pb_code, wt_code);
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
        innertube_watch_ping(session, &ws, sec, 1);
    }
    return IT_OK;
}

static int pick_best_mp4_from_player_json(json_t *root, unsigned int max_quality,
                                          char *out_url, size_t out_size)
{
    if (!root || !out_url || out_size == 0) return -1;

    json_t *sd = json_object_get(root, "streamingData");
    if (!json_is_object(sd)) return -1;

    /* Para directos en vivo, extraer el manifiesto HLS directo de YouTube (.m3u8) */
    json_t *vd = json_object_get(root, "videoDetails");
    int is_live = (json_is_object(vd) && json_is_true(json_object_get(vd, "isLive")));
    if (is_live) {
        const char *hls_url = json_string_value(json_object_get(sd, "hlsManifestUrl"));
        if (hls_url && strncmp(hls_url, "https://", 8) == 0) {
            snprintf(out_url, out_size, "%s", hls_url);
            return 0;
        }
        return -1;
    }

    json_t *formats = json_object_get(sd, "formats");
    if (!json_is_array(formats)) return -1;

    const char *best_url = NULL;
    unsigned int best_score = 0;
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
        if (score >= best_score) {
            best_score = score;
            best_url = url;
        }
    }

    if (best_url && best_url[0]) {
        snprintf(out_url, out_size, "%s", best_url);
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
                                                size_t out_size)
{
    if (!video_id || !video_id[0] || !out_url || out_size == 0) return IT_ERR_JSON;
    out_url[0] = '\0';

    char cpn[20];
    generate_unique_cpn(cpn, video_id);

    /* Probar ANDROID (4) primero (mas rapido y confiable), luego ANDROID_VR (1), IOS (2) y TVHTML5 (3) */
    const int modes[4] = { 4, 1, 2, 3 };
    for (int i = 0; i < 4; i++) {
        json_t *root = request_player_tracking_json(session, video_id, cpn, hl, gl, modes[i]);
        if (root) {
            char pstat_buf[32] = "?";
            json_t *ps = json_object_get(root, "playabilityStatus");
            const char *pstat = json_is_object(ps) ? json_string_value(json_object_get(ps, "status")) : NULL;
            if (pstat && pstat[0]) {
                snprintf(pstat_buf, sizeof(pstat_buf), "%s", pstat);
            }
            int ok = pick_best_mp4_from_player_json(root, max_quality > 0 ? max_quality : 720,
                                                    out_url, out_size);
            json_decref(root);
            if (ok == 0 && out_url[0] != '\0') {
                vt_log(VT_LOG_INFO, "[InnerTube] Stream directo MP4 extraido exitosamente (modo=%d status=%s) para %s",
                       modes[i], pstat_buf, video_id);
                return IT_OK;
            }
            vt_log(VT_LOG_INFO, "[InnerTube] Directo modo=%d sin MP4 usable (status=%s) para %s",
                   modes[i], pstat_buf, video_id);
        }
    }

    return IT_ERR_NETWORK;
}
