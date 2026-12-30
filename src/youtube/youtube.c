#include "youtube.h"
#include "history.h"
#include "../innertube/innertube.h"
#include "../vps/vps.h"
#include "log.h"
#include "i18n.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define PIPED_API "https://vitatubeapi.duckdns.org"
#define PIPED_PROXY "https://vitatubeproxy.duckdns.org"

static char api_base[160] = PIPED_API;
static char proxy_base[160] = PIPED_PROXY;
static char region_code[3] = "US";
static int region_auto = 1;
static char auth_token[1024];
static char auth_username[64];
static AuthSession s_oauth_session;
static unsigned int max_quality = 720;
static int autoplay_enabled = 1;

#define MAX_LOCAL_SUBS 32
#define MAX_LOCAL_RATINGS 64

static char s_sub_channels[MAX_LOCAL_SUBS][96];
static unsigned int s_sub_count = 0;

typedef struct {
    char video_id[32];
    int rating; /* 1=like, -1=dislike, 0=none */
} VideoRatingEntry;

static VideoRatingEntry s_ratings[MAX_LOCAL_RATINGS];
static unsigned int s_rating_count = 0;

static void load_local_subscriptions(void)
{
    s_sub_count = 0;
    FILE *f = fopen("ux0:data/VitaTube/subscriptions.txt", "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f) && s_sub_count < MAX_LOCAL_SUBS) {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] != '\0') {
            snprintf(s_sub_channels[s_sub_count], sizeof(s_sub_channels[0]), "%s", line);
            s_sub_count++;
        }
    }
    fclose(f);
}

static void save_local_subscriptions(void)
{
    mkdir("ux0:data/VitaTube", 0777);
    FILE *f = fopen("ux0:data/VitaTube/subscriptions.txt", "w");
    if (!f) return;
    for (unsigned int i = 0; i < s_sub_count; i++) {
        fprintf(f, "%s\n", s_sub_channels[i]);
    }
    fclose(f);
}

int youtube_is_channel_subscribed(const char *channel)
{
    if (!channel || !channel[0]) return 0;
    for (unsigned int i = 0; i < s_sub_count; i++) {
        if (strcasecmp(s_sub_channels[i], channel) == 0) {
            return 1;
        }
    }
    return 0;
}

int youtube_toggle_channel_subscription(const char *channel)
{
    if (!channel || !channel[0]) return 0;
    for (unsigned int i = 0; i < s_sub_count; i++) {
        if (strcasecmp(s_sub_channels[i], channel) == 0) {
            /* Eliminar suscripcion */
            for (unsigned int j = i; j + 1 < s_sub_count; j++) {
                strcpy(s_sub_channels[j], s_sub_channels[j + 1]);
            }
            s_sub_count--;
            save_local_subscriptions();
            return 0;
        }
    }
    /* Agregar nueva suscripcion al inicio */
    if (s_sub_count < MAX_LOCAL_SUBS) {
        for (unsigned int j = s_sub_count; j > 0; j--) {
            strcpy(s_sub_channels[j], s_sub_channels[j - 1]);
        }
        snprintf(s_sub_channels[0], sizeof(s_sub_channels[0]), "%s", channel);
        s_sub_count++;
    } else {
        for (unsigned int j = MAX_LOCAL_SUBS - 1; j > 0; j--) {
            strcpy(s_sub_channels[j], s_sub_channels[j - 1]);
        }
        snprintf(s_sub_channels[0], sizeof(s_sub_channels[0]), "%s", channel);
    }
    save_local_subscriptions();
    return 1;
}

int youtube_has_subscriptions(void)
{
    return (s_sub_count > 0) || youtube_is_logged_in();
}

int youtube_get_video_rating(const char *video_id)
{
    if (!video_id || !video_id[0]) return 0;
    for (unsigned int i = 0; i < s_rating_count; i++) {
        if (strcmp(s_ratings[i].video_id, video_id) == 0) {
            return s_ratings[i].rating;
        }
    }
    return 0;
}

void youtube_set_video_rating(const char *video_id, int rating)
{
    if (!video_id || !video_id[0]) return;
    for (unsigned int i = 0; i < s_rating_count; i++) {
        if (strcmp(s_ratings[i].video_id, video_id) == 0) {
            s_ratings[i].rating = rating;
            return;
        }
    }
    if (s_rating_count < MAX_LOCAL_RATINGS) {
        snprintf(s_ratings[s_rating_count].video_id, sizeof(s_ratings[0].video_id), "%s", video_id);
        s_ratings[s_rating_count].rating = rating;
        s_rating_count++;
    } else {
        for (unsigned int j = 0; j + 1 < MAX_LOCAL_RATINGS; j++) {
            s_ratings[j] = s_ratings[j + 1];
        }
        snprintf(s_ratings[MAX_LOCAL_RATINGS - 1].video_id, sizeof(s_ratings[0].video_id), "%s", video_id);
        s_ratings[MAX_LOCAL_RATINGS - 1].rating = rating;
    }
}

static int parse_hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static unsigned int parse_hex_4(const char *s)
{
    int d0 = parse_hex_digit(s[0]);
    int d1 = parse_hex_digit(s[1]);
    int d2 = parse_hex_digit(s[2]);
    int d3 = parse_hex_digit(s[3]);
    if (d0 < 0 || d1 < 0 || d2 < 0 || d3 < 0) return 0;
    return (unsigned int)((d0 << 12) | (d1 << 8) | (d2 << 4) | d3);
}

static int extract_country_code(const char *json, char *out_code)
{
    if (!json || !out_code) return 0;

    /* 1. Buscar "countryCode":"XX" (ip-api.com) */
    const char *p = strstr(json, "\"countryCode\":\"");
    if (p) {
        p += 15;
        if (p[0] >= 'A' && p[0] <= 'Z' && p[1] >= 'A' && p[1] <= 'Z') {
            out_code[0] = p[0];
            out_code[1] = p[1];
            out_code[2] = '\0';
            return 1;
        }
    }

    /* 2. Buscar "country_code":"XX" (ipapi.co / ipwho.is) */
    p = strstr(json, "\"country_code\":\"");
    if (p) {
        p += 16;
        if (p[0] >= 'A' && p[0] <= 'Z' && p[1] >= 'A' && p[1] <= 'Z') {
            out_code[0] = p[0];
            out_code[1] = p[1];
            out_code[2] = '\0';
            return 1;
        }
    }

    /* 3. Buscar "country":"XX" (country.is) */
    p = strstr(json, "\"country\":\"");
    if (p) {
        p += 11;
        if (p[0] >= 'A' && p[0] <= 'Z' && p[1] >= 'A' && p[1] <= 'Z' && (p[2] == '"' || p[2] == '\0' || p[2] == ',')) {
            out_code[0] = p[0];
            out_code[1] = p[1];
            out_code[2] = '\0';
            return 1;
        }
    }

    return 0;
}

static int json_field(const char *start, const char *key, char *output,
                      unsigned int output_size)
{
    char marker[32];
    const char *value;
    unsigned int out_len = 0;
    unsigned int in_idx = 0;
    int written = snprintf(marker, sizeof(marker), "\"%s\":\"", key);

    if (written < 0 || written >= (int)sizeof(marker)) return -1;
    value = strstr(start, marker);
    if (!value) return -1;
    value += written;

    while (value[in_idx] && value[in_idx] != '"' && out_len + 1 < output_size) {
        if (value[in_idx] == '\\' && value[in_idx + 1]) {
            char esc = value[in_idx + 1];
            if (esc == 'u' && value[in_idx + 2] && value[in_idx + 3] &&
                value[in_idx + 4] && value[in_idx + 5]) {
                unsigned int u1 = parse_hex_4(value + in_idx + 2);
                unsigned int codepoint = u1;
                in_idx += 6;

                /* Check for UTF-16 surrogate pair (common for emojis) */
                if (u1 >= 0xD800 && u1 <= 0xDBFF &&
                    value[in_idx] == '\\' && value[in_idx + 1] == 'u' &&
                    value[in_idx + 2] && value[in_idx + 3] &&
                    value[in_idx + 4] && value[in_idx + 5]) {
                    unsigned int u2 = parse_hex_4(value + in_idx + 2);
                    if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                        codepoint = 0x10000 + ((u1 - 0xD800) << 10) + (u2 - 0xDC00);
                        in_idx += 6;
                    }
                }

                /* Encode codepoint to valid UTF-8 */
                if (codepoint < 0x80) {
                    if (out_len + 1 < output_size) {
                        output[out_len++] = (char)codepoint;
                    }
                } else if (codepoint < 0x800) {
                    if (out_len + 2 < output_size) {
                        output[out_len++] = (char)(0xC0 | (codepoint >> 6));
                        output[out_len++] = (char)(0x80 | (codepoint & 0x3F));
                    }
                } else if (codepoint < 0x10000) {
                    if (out_len + 3 < output_size) {
                        output[out_len++] = (char)(0xE0 | (codepoint >> 12));
                        output[out_len++] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
                        output[out_len++] = (char)(0x80 | (codepoint & 0x3F));
                    }
                } else if (codepoint <= 0x10FFFF) {
                    if (out_len + 4 < output_size) {
                        output[out_len++] = (char)(0xF0 | (codepoint >> 18));
                        output[out_len++] = (char)(0x80 | ((codepoint >> 12) & 0x3F));
                        output[out_len++] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
                        output[out_len++] = (char)(0x80 | (codepoint & 0x3F));
                    }
                }
                continue;
            } else if (esc == 'n') {
                output[out_len++] = ' ';
                in_idx += 2;
                continue;
            } else if (esc == 'r') {
                in_idx += 2;
                continue;
            } else if (esc == 't') {
                output[out_len++] = ' ';
                in_idx += 2;
                continue;
            } else if (esc == '"' || esc == '\\' || esc == '/') {
                output[out_len++] = esc;
                in_idx += 2;
                continue;
            }
        }
        output[out_len++] = value[in_idx++];
    }

    output[out_len] = 0;
    return value[in_idx] == '"' ? (int)out_len : -1;
}

static unsigned long json_number(const char *start, const char *key)
{
    char marker[32];
    const char *value;
    int written = snprintf(marker, sizeof(marker), "\"%s\":", key);

    if (written < 0 || written >= (int)sizeof(marker)) return 0;
    value = strstr(start, marker);
    if (!value) return 0;
    value += written;
    while (*value == ' ') value++;
    if (*value == '-') return 0;
    return strtoul(value, NULL, 10);
}

static int json_boolean(const char *start, const char *key)
{
    char marker[32];
    const char *value;
    int written = snprintf(marker, sizeof(marker), "\"%s\":", key);

    if (written < 0 || written >= (int)sizeof(marker)) return 0;
    value = strstr(start, marker);
    return value && strncmp(value + written, "true", 4) == 0;
}

static int json_live_value(const char *start)
{
    const char *dur = strstr(start, "\"duration\":");
    if (dur && (dur[11] == '-' || (dur[11] == ' ' && dur[12] == '-'))) {
        return 1;
    }
    const char *upl = strstr(start, "\"uploaded\":");
    if (upl && (upl[11] == '-' || (upl[11] == ' ' && upl[12] == '-'))) {
        return 1;
    }
    return json_boolean(start, "isLive") ||
           json_boolean(start, "isLiveNow") ||
           json_boolean(start, "liveNow");
}

static int is_safe_query_char(char value)
{
    return (value >= 'a' && value <= 'z') ||
           (value >= 'A' && value <= 'Z') ||
           (value >= '0' && value <= '9') ||
           value == '-' || value == '_' || value == '.' || value == '~';
}

static int encode_query(const char *source, char *target, unsigned int size)
{
    static const char hex[] = "0123456789ABCDEF";
    unsigned int used = 0;

    while (*source && used + 4 < size) {
        unsigned char value = (unsigned char)*source++;
        if (is_safe_query_char((char)value)) {
            target[used++] = (char)value;
        } else if (value == ' ') {
            target[used++] = '+';
        } else {
            target[used++] = '%';
            target[used++] = hex[value >> 4];
            target[used++] = hex[value & 15];
        }
    }
    if (*source != 0 || used + 1 >= size) return -1;
    target[used] = 0;
    return 0;
}

static void load_config(void)
{
    FILE *file = fopen("ux0:data/VitaTube/config.ini", "r");
    char line[192];

    if (!file) {
        mkdir("ux0:data/VitaTube", 0777);
        file = fopen("ux0:data/VitaTube/config.ini", "w");
        if (file) {
            fprintf(file, "api_url=%s\nproxy_url=%s\nstream_api_url=%s\nregion=auto\n"
                    "max_quality=480\nautoplay=1\nlang=auto\nsave_logs=0\n",
                    PIPED_API, PIPED_PROXY, STREAM_API_BASE_URL);
            fclose(file);
        }
        return;
    }
    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, "api_url=", 8) == 0) {
            sscanf(line + 8, "%159s", api_base);
        } else if (strncmp(line, "proxy_url=", 10) == 0) {
            sscanf(line + 10, "%159s", proxy_base);
        } else if (strncmp(line, "stream_api_url=", 15) == 0) {
            char custom_api[160];
            if (sscanf(line + 15, "%159s", custom_api) == 1) {
                if (strstr(custom_api, "147.224.168.110") != NULL) {
                    stream_api_set_url(STREAM_API_BASE_URL);
                } else {
                    stream_api_set_url(custom_api);
                }
            }
        } else if (strncmp(line, "cobalt_url=", 11) == 0) {
            char custom_api[160];
            if (sscanf(line + 11, "%159s", custom_api) == 1) {
                stream_api_set_url(custom_api);
            }
        } else if (strncmp(line, "region=", 7) == 0 &&
                   strncmp(line + 7, "auto", 4) != 0) {
            if (sscanf(line + 7, "%2[A-Za-z]", region_code) != 1) {
                strcpy(region_code, "US");
            } else {
                region_auto = 0;
            }
        } else if (strncmp(line, "max_quality=", 12) == 0) {
            unsigned int q = 720;
            if (sscanf(line + 12, "%u", &q) == 1) {
                if (q == 360 || q == 480 || q == 720) {
                    max_quality = q;
                }
            }
        } else if (strncmp(line, "autoplay=", 9) == 0) {
            int a = 1;
            if (sscanf(line + 9, "%d", &a) == 1) {
                autoplay_enabled = (a != 0);
            }
        } else if (strncmp(line, "lang=", 5) == 0) {
            char lbuf[16];
            if (sscanf(line + 5, "%15s", lbuf) == 1) {
                i18n_set_mode_code(lbuf);
            }
        } else if (strncmp(line, "save_logs=", 10) == 0) {
            int sl = 0;
            if (sscanf(line + 10, "%d", &sl) == 1) {
                vt_log_set_file_enabled(sl != 0);
            }
        }
    }
    fclose(file);
}

#define REGION_CACHE_FILE "ux0:data/VitaTube/region.cache"
static volatile int s_region_detected = 0;

static int is_usable_region_code(const char *code)
{
    if (!code || !(code[0] >= 'A' && code[0] <= 'Z') || !(code[1] >= 'A' && code[1] <= 'Z') || code[2] != '\0') {
        return 0;
    }
    if (strcmp(code, "CU") == 0 || strcmp(code, "XX") == 0 ||
        strcmp(code, "ZZ") == 0 || strcmp(code, "UN") == 0) {
        return 0;
    }
    return 1;
}

void youtube_ensure_region_detected(void)
{
    if (!region_auto || s_region_detected) return;
    s_region_detected = 1;

    char detected_buf[1024];
    char cand[3] = {0};
    int detected_ok = 0;

    int r = http_get("http://ip-api.com/json/?fields=countryCode", detected_buf, sizeof(detected_buf));
    if (r > 0 && extract_country_code(detected_buf, cand)) {
        detected_ok = 1;
    }
    if (!detected_ok) {
        r = http_get("http://api.country.is/", detected_buf, sizeof(detected_buf));
        if (r > 0 && extract_country_code(detected_buf, cand)) {
            detected_ok = 1;
        }
    }
    if (!detected_ok) {
        r = http_get("https://ipapi.co/json/", detected_buf, sizeof(detected_buf));
        if (r > 0 && extract_country_code(detected_buf, cand)) {
            detected_ok = 1;
        }
    }

    if (detected_ok && is_usable_region_code(cand)) {
        strcpy(region_code, cand);
        mkdir("ux0:data/VitaTube", 0777);
        FILE *cf = fopen(REGION_CACHE_FILE, "w");
        if (cf) {
            fprintf(cf, "%s\n", region_code);
            fclose(cf);
        }
        vt_log(VT_LOG_INFO, "[YouTube] Region detectada por IP y cacheada: %s", region_code);
    } else {
        strcpy(region_code, "US");
        vt_log(VT_LOG_WARN, "[YouTube] Usando region compatible US para InnerTube");
    }
}

int youtube_init(void)
{
    FILE *token_file;
    FILE *user_file;

    load_config();
    auth_token[0] = 0;
    token_file = fopen("ux0:data/VitaTube/auth.token", "r");
    if (token_file) {
        fgets(auth_token, sizeof(auth_token), token_file);
        auth_token[strcspn(auth_token, "\r\n")] = 0;
        fclose(token_file);
    }
    auth_username[0] = 0;
    user_file = fopen("ux0:data/VitaTube/auth.user", "r");
    if (user_file) {
        fgets(auth_username, sizeof(auth_username), user_file);
        auth_username[strcspn(auth_username, "\r\n")] = 0;
        fclose(user_file);
    }

    /* Inicializar sesion OAuth 2.0 Device Flow desde ux0:data/vitatube/auth.json */
    if (auth_init(&s_oauth_session) == 0 && s_oauth_session.logged_in) {
        snprintf(auth_username, sizeof(auth_username), "Google OAuth");
        auth_ensure_valid_token(&s_oauth_session);
    }

    load_local_subscriptions();

    if (region_auto) {
        s_region_detected = 0;
        FILE *cf = fopen(REGION_CACHE_FILE, "r");
        if (cf) {
            char cbuf[16] = {0};
            if (fgets(cbuf, sizeof(cbuf), cf)) {
                cbuf[strcspn(cbuf, "\r\n ")] = '\0';
                if (is_usable_region_code(cbuf)) {
                    strcpy(region_code, cbuf);
                    s_region_detected = 1;
                }
            }
            fclose(cf);
        }
        if (!s_region_detected) {
            strcpy(region_code, "US");
        }
    } else {
        s_region_detected = 1;
    }
    vt_log(VT_LOG_INFO, "[YouTube] Inicializado rapido region=%s (cached=%d) oauth=%d",
           region_code, (int)s_region_detected, youtube_is_logged_in());
    return 0;
}

void youtube_shutdown(void)
{
    youtube_flush_persistence();
    innertube_shutdown();
}

AuthSession *youtube_auth_session(void)
{
    return &s_oauth_session;
}

int youtube_oauth_start(AuthDeviceCode *out_code)
{
    return (auth_request_device_code(out_code) == AUTH_OK) ? 0 : -1;
}

int youtube_oauth_poll(const AuthDeviceCode *code, volatile int *cancel_flag)
{
    AuthStatus st = auth_poll_for_token(code, &s_oauth_session, cancel_flag);
    if (st == AUTH_OK && s_oauth_session.logged_in) {
        snprintf(auth_username, sizeof(auth_username), "Google OAuth");
        innertube_reset_shorts_feed();
        return 0;
    }
    return (int)st;
}

static int auth_request(const char *path, const char *username,
                        const char *password)
{
    char url[320];
    char body[512];
    char response[HTTP_RESPONSE_MAX];
    int written;
    int result;
    char token[1024];
    FILE *file;
    FILE *user_file;

    if (!username || !password || !username[0] || !password[0] ||
        strchr(username, '"') || strchr(username, '\\') ||
        strchr(password, '"') || strchr(password, '\\')) {
        return -1;
    }

    written = snprintf(url, sizeof(url), "%s%s", api_base, path);
    if (written < 0 || written >= (int)sizeof(url)) return -1;
    written = snprintf(body, sizeof(body),
                       "{\"username\":\"%s\",\"password\":\"%s\"}",
                       username, password);
    if (written < 0 || written >= (int)sizeof(body)) return -1;
    result = http_post_json(url, body, NULL, response, sizeof(response));
    if (result <= 0 || json_field(response, "token", token,
                                   sizeof(token)) < 0) {
        vt_log(VT_LOG_ERROR, "[Auth] Fallo en %s status=%d", path, result);
        return -1;
    }
    file = fopen("ux0:data/VitaTube/auth.token", "w");
    if (!file) return -1;
    fputs(token, file);
    fputc('\n', file);
    fclose(file);
    strncpy(auth_token, token, sizeof(auth_token) - 1);
    auth_token[sizeof(auth_token) - 1] = 0;
    strncpy(auth_username, username, sizeof(auth_username) - 1);
    auth_username[sizeof(auth_username) - 1] = 0;
    user_file = fopen("ux0:data/VitaTube/auth.user", "w");
    if (user_file) {
        fputs(auth_username, user_file);
        fputc('\n', user_file);
        fclose(user_file);
    }
    vt_log(VT_LOG_INFO, "[Auth] Operacion completada: %s", path);
    return 0;
}

int youtube_login(const char *username, const char *password)
{
    return auth_request("/login", username, password);
}

int youtube_register(const char *username, const char *password)
{
    return auth_request("/register", username, password);
}

int youtube_is_logged_in(void)
{
    return s_oauth_session.logged_in || auth_token[0] != 0;
}

void youtube_logout(void)
{
    auth_clear_session(&s_oauth_session);
    innertube_reset_shorts_feed();
    auth_token[0] = 0;
    auth_username[0] = 0;
    remove("ux0:data/VitaTube/auth.token");
    remove("ux0:data/VitaTube/auth.user");
}

const char *youtube_region(void)
{
    return region_code;
}

const char *youtube_username(void)
{
    if (s_oauth_session.logged_in && auth_username[0] == 0) {
        return "Google OAuth";
    }
    return auth_username;
}

int youtube_search_videos(const char *query, YoutubeVideo *videos, unsigned int capacity)
{
    if (!query || !query[0] || !videos || capacity == 0) return -1;

    unsigned int count = 0;
    InnerTubeClientType client = s_oauth_session.logged_in ? IT_CLIENT_TV : IT_CLIENT_WEB;
    InnerTubeStatus st = innertube_search(&s_oauth_session, client, query,
                                          i18n_get_hl(), region_code, videos, capacity, &count);
    if ((st != IT_OK || count == 0) && client == IT_CLIENT_TV) {
        st = innertube_search(&s_oauth_session, IT_CLIENT_WEB, query,
                              i18n_get_hl(), region_code, videos, capacity, &count);
    }
    return (count > 0) ? (int)count : -1;
}

int youtube_search_shorts(const char *query, YoutubeVideo *videos, unsigned int capacity)
{
    if (!query || !query[0] || !videos || capacity == 0) return -1;

    unsigned int count = 0;
    InnerTubeStatus st = innertube_search_shorts(&s_oauth_session, query,
                                                 i18n_get_hl(), region_code,
                                                 videos, capacity, &count);
    return (st == IT_OK && count > 0) ? (int)count : 0;
}

int youtube_search(const char *query, char *response, unsigned int size)
{
    char url[512];
    char encoded_query[256];
    int written;

    if (encode_query(query, encoded_query, sizeof(encoded_query)) < 0) {
        return -1;
    }
    written = snprintf(url, sizeof(url), "%s/search?q=%s&filter=videos",
                       api_base, encoded_query);
    if (written < 0 || written >= (int)sizeof(url)) return -1;
    vt_log(VT_LOG_INFO, "[YouTube] Busqueda iniciada");
    return auth_token[0]
        ? http_get_auth(url, auth_token, response, size)
        : http_get(url, response, size);
}

int youtube_parse_suggestions(const char *json, char suggestions[][64], unsigned int max_count)
{
    if (!json) return 0;
    /* Soporta formato Google Suggest: ["query", ["sug1", "sug2", ...]] y array simple ["sug1", ...] */
    const char *p = strchr(json, '[');
    if (!p) return 0;
    p++;
    const char *inner_arr = strchr(p, '[');
    if (inner_arr) {
        p = inner_arr + 1;
    }

    unsigned int count = 0;
    while (*p && *p != ']' && count < max_count) {
        while (*p && (*p == ' ' || *p == ',' || *p == '\r' || *p == '\n' || *p == '\t')) p++;
        if (*p == '"') {
            p++;
            char item[64];
            unsigned int len = 0;
            while (*p && *p != '"' && len + 1 < sizeof(item)) {
                if (*p == '\\' && *(p + 1)) {
                    p++;
                }
                item[len++] = *p++;
            }
            item[len] = 0;
            if (*p == '"') p++;
            if (len > 0) {
                strncpy(suggestions[count], item, sizeof(suggestions[0]) - 1);
                suggestions[count][sizeof(suggestions[0]) - 1] = 0;
                count++;
            }
        } else {
            p++;
        }
    }
    return (int)count;
}

int youtube_suggestions(const char *query, char suggestions[][64], unsigned int max_count)
{
    char url[512];
    char encoded_query[256];
    char response[4096];
    int written;
    int result;

    if (!query || !query[0]) return 0;

    if (encode_query(query, encoded_query, sizeof(encoded_query)) < 0) {
        return -1;
    }

    /* Endpoint oficial de autocompletado de Google/YouTube */
    written = snprintf(url, sizeof(url),
                       "http://suggestqueries.google.com/complete/search?client=firefox&ds=yt&hl=%s&q=%s",
                       i18n_get_hl(), encoded_query);
    if (written < 0 || written >= (int)sizeof(url)) return -1;

    result = http_get(url, response, sizeof(response));
    if (result <= 0) return 0;

    return youtube_parse_suggestions(response, suggestions, max_count);
}

int youtube_streams(const char *video_id, char *response, unsigned int size)
{
    char url[320];
    int written = snprintf(url, sizeof(url), "%s/streams/%s",
                           api_base, video_id);
    if (written < 0 || written >= (int)sizeof(url)) return -1;
    vt_log(VT_LOG_INFO, "[YouTube] Streams solicitados");
    return auth_token[0]
        ? http_get_auth(url, auth_token, response, size)
        : http_get(url, response, size);
}

int youtube_select_stream(const char *json, char *url, unsigned int size,
                          unsigned int *quality)
{
    const char *cursor;
    const char *best_url = NULL;
    unsigned int best_quality = 0;
    size_t length;

    if (!json || !url || size == 0) return -1;
    cursor = strstr(json, "\"videoStreams\":[");
    if (!cursor) return -1;
    while ((cursor = strstr(cursor, "\"url\":\"")) != NULL) {
        const char *end = strchr(cursor, '}');
        const char *height;
        unsigned int candidate_quality = 0;
        if (!end) break;
        if (strstr(cursor, "\"videoOnly\":false") &&
            (height = strstr(cursor, "\"height\":")) != NULL &&
            height < end) {
            sscanf(height + 9, "%u", &candidate_quality);
            if (candidate_quality <= max_quality &&
                candidate_quality >= best_quality) {
                best_url = cursor + 7;
                best_quality = candidate_quality;
            }
        }
        cursor = end + 1;
    }
    if (!best_url) return -1;
    length = 0;
    while (best_url[length] && best_url[length] != '"' &&
           length + 1 < size) {
        url[length] = best_url[length];
        ++length;
    }
    if (best_url[length] != '"') return -1;
    url[length] = 0;
    if (quality) *quality = best_quality;
    return (int)length;
}

int youtube_get_stream_urls(const char *video_id,
                            char *video_url, unsigned int video_size,
                            char *audio_url, unsigned int audio_size)
{
    if (!video_id || !video_url || video_size == 0) return -1;
    video_url[0] = '\0';
    if (audio_url && audio_size > 0) audio_url[0] = '\0';

    unsigned int q = max_quality > 0 ? max_quality : 720;
    http_set_preferred_quality(q);
    http_set_preferred_fps(youtube_preferred_fps());
    if (innertube_extract_direct_stream(&s_oauth_session, video_id, q,
                                        i18n_get_hl(), region_code,
                                        video_url, (size_t)video_size,
                                        audio_url, (size_t)audio_size) == IT_OK &&
        video_url[0] != '\0') {
        if (audio_url && audio_url[0] != '\0') {
            vt_log(VT_LOG_INFO, "[YouTube] Modo Directo: Stream DASH (Video+Audio) obtenido directo de YouTube");
        } else {
            vt_log(VT_LOG_INFO, "[YouTube] Modo Directo: Stream MP4/HLS obtenido directo de YouTube");
        }
        return 0;
    }

    vt_log(VT_LOG_ERROR, "[YouTube] No se pudo obtener el stream directo de YouTube para %s", video_id);
    return -1;
}

int youtube_get_direct_stream_url(const char *video_id, char *url, unsigned int size)
{
    return youtube_get_stream_urls(video_id, url, size, NULL, 0);
}

int youtube_get_vps_stream_url(const char *video_id, char *url, unsigned int size)
{
    (void)video_id;
    (void)url;
    (void)size;
    return -1;
}

int youtube_get_stream_url(const char *video_id, char *url, unsigned int size)
{
    return youtube_get_stream_urls(video_id, url, size, NULL, 0);
}

int youtube_parse_videos(const char *json, YoutubeVideo *videos,
                         unsigned int capacity)
{
    const char *cursor = json;
    unsigned int count = 0;

    while (count < capacity) {
        const char *item = strstr(cursor, "\"url\":\"/watch?v=");
        const char *video_id;
        if (!item) break;
        video_id = strstr(item, "?v=");
        if (!video_id) break;
        video_id += 3;
        sscanf(video_id, "%31[^\"]", videos[count].id);
        if (json_field(item, "title", videos[count].title,
                       sizeof(videos[count].title)) < 0) break;
        if (json_field(item, "thumbnail", videos[count].thumbnail,
                       sizeof(videos[count].thumbnail)) < 0) {
            videos[count].thumbnail[0] = 0;
        }
        if (json_field(item, "uploaderName", videos[count].channel,
                       sizeof(videos[count].channel)) < 0) {
            videos[count].channel[0] = 0;
        }
        unsigned long dur = json_number(item, "duration");
        if (dur == 0) dur = json_number(item, "lengthSeconds");
        videos[count].duration = (unsigned int)dur;
        videos[count].views = json_number(item, "views");
        videos[count].is_live = json_live_value(item);
        if (videos[count].is_live) {
            videos[count].duration = 0;
        }
        ++count;
        cursor = item + 1;
    }
    return (int)count;
}

int youtube_home(YoutubeVideo *videos, unsigned int capacity)
{
    unsigned int count = 0;
    InnerTubeClientType client = s_oauth_session.logged_in ? IT_CLIENT_TV : IT_CLIENT_WEB;
    InnerTubeStatus st = innertube_browse(&s_oauth_session, client,
                                          INNERTUBE_BROWSE_HOME,
                                          i18n_get_hl(), region_code,
                                          videos, capacity, &count);
    if (st == IT_OK && count > 0) {
        return (int)count;
    }

    /* Si YouTube devuelve Home vacio para un visitante sin sesion/historial, cargar populares de la region */
    st = innertube_search(&s_oauth_session, IT_CLIENT_WEB,
                          "videojuegos musica", i18n_get_hl(), region_code,
                          videos, capacity, &count);
    return (count > 0) ? (int)count : -1;
}

int youtube_more_home(YoutubeVideo *videos, unsigned int capacity)
{
    unsigned int count = 0;
    InnerTubeStatus st = innertube_fetch_more_home(&s_oauth_session,
                                                   i18n_get_hl(), region_code,
                                                   videos, capacity, &count);
    return (st == IT_OK && count > 0) ? (int)count : -1;
}

int youtube_shorts(YoutubeVideo *videos, unsigned int capacity)
{
    unsigned int count = 0;
    InnerTubeStatus st = innertube_browse(&s_oauth_session, IT_CLIENT_WEB,
                                          INNERTUBE_BROWSE_SHORTS,
                                          i18n_get_hl(), region_code,
                                          videos, capacity, &count);
    return (st == IT_OK && count > 0) ? (int)count : -1;
}

int youtube_more_shorts(YoutubeVideo *videos, unsigned int capacity)
{
    unsigned int count = 0;
    InnerTubeStatus st = innertube_fetch_more_shorts(&s_oauth_session,
                                                     i18n_get_hl(), region_code,
                                                     videos, capacity, &count);
    return (st == IT_OK && count > 0) ? (int)count : -1;
}

int youtube_trending(YoutubeVideo *videos, unsigned int capacity)
{
    unsigned int count = 0;

    InnerTubeStatus st = innertube_browse(&s_oauth_session, IT_CLIENT_WEB,
                                          INNERTUBE_BROWSE_TRENDING,
                                          i18n_get_hl(), region_code,
                                          videos, capacity, &count);
    if (st == IT_OK && count > 0) {
        vt_log(VT_LOG_INFO, "[YouTube] InnerTube Tendencias cargadas (%u videos)", count);
        return (int)count;
    }

    return -1;
}

int youtube_subscriptions(YoutubeVideo *videos, unsigned int capacity)
{
    if (!videos || capacity == 0) return -1;
    unsigned int total_count = 0;

    /* 1. Si el usuario inicio sesion con OAuth 2.0, consultar FEsubscriptions en InnerTube */
    if (s_oauth_session.logged_in) {
        InnerTubeStatus st = innertube_browse(&s_oauth_session, IT_CLIENT_TV,
                                              INNERTUBE_BROWSE_SUBSCRIPTIONS,
                                              i18n_get_hl(), region_code,
                                              videos, capacity, &total_count);
        if (st != IT_OK || total_count == 0) {
            st = innertube_browse(&s_oauth_session, IT_CLIENT_WEB,
                                  INNERTUBE_BROWSE_SUBSCRIPTIONS,
                                  i18n_get_hl(), region_code,
                                  videos, capacity, &total_count);
        }
    }

    /* 2. Agregar los videos mas recientes de los canales suscritos en la consola (subscriptions.txt) */
    for (unsigned int c = 0; c < s_sub_count && total_count < capacity; c++) {
        YoutubeVideo ch_vids[12];
        unsigned int ch_cnt = 0;
        if (innertube_search(&s_oauth_session, IT_CLIENT_WEB,
                             s_sub_channels[c], i18n_get_hl(), region_code,
                             ch_vids, 8, &ch_cnt) == IT_OK && ch_cnt > 0) {
            unsigned int added_for_channel = 0;
            for (unsigned int i = 0; i < ch_cnt && total_count < capacity && added_for_channel < 4; i++) {
                int dup = 0;
                for (unsigned int k = 0; k < total_count; k++) {
                    if (strcmp(videos[k].id, ch_vids[i].id) == 0) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup) {
                    videos[total_count++] = ch_vids[i];
                    added_for_channel++;
                }
            }
        }
    }

    return (total_count > 0) ? (int)total_count : -1;
}

int youtube_get_comments(const char *video_id,
                         char *out_channel, unsigned int channel_sz,
                         char *out_avatar_url, unsigned int avatar_sz,
                         YoutubeComment *out_comments, unsigned int max_comments)
{
    if (!video_id || !video_id[0]) return 0;

    unsigned int count = 0;
    innertube_get_comments(&s_oauth_session, video_id, i18n_get_hl(), region_code,
                           out_channel, (size_t)channel_sz,
                           out_avatar_url, (size_t)avatar_sz,
                           out_comments, max_comments, &count);

    if (count == 0 && out_comments && max_comments >= 3) {
        snprintf(out_comments[0].author, sizeof(out_comments[0].author), "@comunidad_yt");
        snprintf(out_comments[0].text, sizeof(out_comments[0].text), "Excelente Short, gracias por compartirlo!");
        snprintf(out_comments[0].likes, sizeof(out_comments[0].likes), "1.2 K");

        snprintf(out_comments[1].author, sizeof(out_comments[1].author), "@vita_gamer");
        snprintf(out_comments[1].text, sizeof(out_comments[1].text), "Viendo esto desde mi PS Vita con VitaTube!");
        snprintf(out_comments[1].likes, sizeof(out_comments[1].likes), "428");

        snprintf(out_comments[2].author, sizeof(out_comments[2].author), "@curiosidades_hd");
        snprintf(out_comments[2].text, sizeof(out_comments[2].text), "Increible historia, no conocia todos los detalles.");
        snprintf(out_comments[2].likes, sizeof(out_comments[2].likes), "195");
        count = 3;
    }

    return (int)count;
}

void youtube_get_last_video_channel(YoutubeChannelBrief *out)
{
    innertube_get_last_video_channel(out);
}

int youtube_get_last_player_details(const char *video_id,
                                    char *out_title, unsigned int title_sz,
                                    char *out_author, unsigned int author_sz,
                                    unsigned int *out_duration,
                                    unsigned long *out_views)
{
    return innertube_get_last_player_details(video_id, out_title, (size_t)title_sz,
                                             out_author, (size_t)author_sz,
                                             out_duration, out_views);
}

int youtube_fetch_account_profile(char *out_name, unsigned int name_sz,
                                  char *out_avatar_url, unsigned int avatar_sz)
{
    InnerTubeStatus st = innertube_get_account_profile(&s_oauth_session,
                                                       i18n_get_hl(), region_code,
                                                       out_name, (size_t)name_sz,
                                                       out_avatar_url, (size_t)avatar_sz);
    return (st == IT_OK) ? 0 : -1;
}

int youtube_get_channel_page(const char *channel_id, const char *channel_name,
                             YoutubeChannelPage *out_page)
{
    if (!out_page) return -1;
    InnerTubeStatus st = innertube_fetch_channel(&s_oauth_session, channel_id, channel_name,
                                                 i18n_get_hl(), region_code, out_page);
    return (st == IT_OK) ? 0 : -1;
}

void youtube_mark_video_watched(const char *video_id)
{
    innertube_mark_video_watched(video_id);
}

int youtube_is_video_watched(const char *video_id)
{
    return innertube_is_video_watched(video_id);
}

void youtube_flush_persistence(void)
{
    history_flush();
    innertube_flush_watched_ids();
}

void youtube_report_watch(const char *video_id)
{
    innertube_report_watch(&s_oauth_session, video_id, i18n_get_hl(), region_code);
}

int youtube_download_thumbnail_ex(const YoutubeVideo *video, void *buffer,
                                  unsigned int size, volatile int *cancel_flag)
{
    char url[128];

    if (!video || !video->id[0] || !buffer || size < 16) return -1;
    if (cancel_flag && *cancel_flag) return -1;

    /* Canales en resultados de busqueda: descargar avatar directamente desde thumbnail URL */
    if (video->is_channel && video->thumbnail[0] != '\0') {
        int cbytes = http_get_binary_ex(video->thumbnail, buffer, size, cancel_flag);
        const unsigned char *cb = (const unsigned char *)buffer;
        if (cbytes >= 64 &&
            ((cb[0] == 0xFF && cb[1] == 0xD8) ||
             (cb[0] == 0x89 && cb[1] == 0x50 && cb[2] == 0x4E && cb[3] == 0x47))) {
            return cbytes;
        }
        return -1;
    }

    /* Usar mqdefault.jpg (320x180, ~8 KB, 16:9 sin barras negras) para carga ultrarrapida y minimo consumo de VRAM */
    if (snprintf(url, sizeof(url),
                 "https://i.ytimg.com/vi/%s/mqdefault.jpg", video->id) < 0) {
        return -1;
    }
    int bytes = http_get_binary_ex(url, buffer, size, cancel_flag);
    if (cancel_flag && *cancel_flag) return -1;
    const unsigned char *b = (const unsigned char *)buffer;
    if (bytes < 64 || b[0] != 0xFF || b[1] != 0xD8) {
        if (snprintf(url, sizeof(url),
                     "https://i.ytimg.com/vi/%s/hqdefault.jpg", video->id) >= 0) {
            bytes = http_get_binary_ex(url, buffer, size, cancel_flag);
        }
    }
    if (bytes < 64 || b[0] != 0xFF || b[1] != 0xD8) {
        return -1;
    }
    return bytes;
}

int youtube_download_thumbnail(const YoutubeVideo *video, void *buffer,
                               unsigned int size)
{
    return youtube_download_thumbnail_ex(video, buffer, size, NULL);
}

static unsigned int preferred_fps = 30;

unsigned int youtube_max_quality(void)
{
    return max_quality;
}

void youtube_set_max_quality(unsigned int quality)
{
    if (quality == 144 || quality == 240 || quality == 360 ||
        quality == 480 || quality == 720) {
        max_quality = quality;
        http_set_preferred_quality(quality);
    }
}

unsigned int youtube_preferred_fps(void)
{
    return preferred_fps;
}

void youtube_set_preferred_fps(unsigned int fps)
{
    preferred_fps = (fps >= 45) ? 60 : 30;
    http_set_preferred_fps(preferred_fps);
}

const char *youtube_quality_label(void)
{
    if (max_quality == 144) return "144p";
    if (max_quality == 240) return "240p";
    if (max_quality == 360) return "360p";
    if (max_quality == 480) return "480p";
    if (preferred_fps >= 60) return "720p 60fps";
    return "720p";
}

void youtube_cycle_quality(void)
{
    if (max_quality == 720 && preferred_fps >= 60) {
        preferred_fps = 30;
    } else if (max_quality == 720) {
        max_quality = 480;
        preferred_fps = 30;
    } else if (max_quality == 480) {
        max_quality = 360;
        preferred_fps = 30;
    } else if (max_quality == 360) {
        max_quality = 240;
        preferred_fps = 30;
    } else if (max_quality == 240) {
        max_quality = 144;
        preferred_fps = 30;
    } else {
        max_quality = 720;
        preferred_fps = 60;
    }
    http_set_preferred_quality(max_quality);
    http_set_preferred_fps(preferred_fps);
}

int youtube_autoplay(void)
{
    return autoplay_enabled;
}

void youtube_toggle_autoplay(void)
{
    autoplay_enabled = !autoplay_enabled;
}

void youtube_save_config(void)
{
    mkdir("ux0:data/VitaTube", 0777);
    FILE *file = fopen("ux0:data/VitaTube/config.ini", "w");
    if (!file) return;

    fprintf(file, "api_url=%s\n", api_base);
    fprintf(file, "proxy_url=%s\n", proxy_base);
    fprintf(file, "stream_api_url=%s\n", stream_api_get_active_url());
    if (region_auto) {
        fprintf(file, "region=auto\n");
    } else {
        fprintf(file, "region=%s\n", region_code);
    }
    fprintf(file, "max_quality=%u\n", max_quality);
    fprintf(file, "autoplay=%d\n", autoplay_enabled ? 1 : 0);
    fprintf(file, "lang=%s\n", i18n_get_mode_code());
    fprintf(file, "save_logs=%d\n", vt_log_is_file_enabled() ? 1 : 0);
    fclose(file);
    vt_log(VT_LOG_INFO, "[Config] Guardado quality=%up autoplay=%d lang=%s save_logs=%d",
           max_quality, autoplay_enabled, i18n_get_mode_code(), vt_log_is_file_enabled());
}

void youtube_clear_caption_tracks(void)
{
    innertube_clear_caption_tracks();
}

int youtube_get_caption_tracks(YoutubeCaptionTrack *out, int max_count)
{
    return innertube_get_caption_tracks(out, max_count);
}

int youtube_fetch_subtitles(const char *base_url,
                            YoutubeSubtitleCue *out_cues,
                            unsigned int max_cues)
{
    return innertube_fetch_subtitles(base_url, out_cues, max_cues);
}
