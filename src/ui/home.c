#include <vita2d.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/touch.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <ctype.h>
#include <setjmp.h>
#include <jpeglib.h>
#include "log.h"
#include "i18n.h"
#include "home.h"
#include "font_data.h"
#include "button_icons_data.h"
#include "youtube.h"
#include "innertube.h"
#include "history.h"
#include "audio.h"
#include "video_player.h"

#define CARD_COLUMNS 3
#define CARD_ROWS 2
#define SIDEBAR_ITEMS 6
#define ONLINE_VIDEO_CAPACITY 96
#define FEED_FETCH_CAPACITY 24
#define THUMBNAIL_BUFFER_SIZE 131072

static vita2d_pgf *font;

/* 6 instancias dedicadas de vita2d_font (una por tamano entero exacto en pixeles), todas
 * compartiendo el mismo buffer TTF embebido en memoria (sin depender de app0:).
 * libvita2d guarda cada glifo al primer tamano dibujado y reescala los demas; separar por
 * bucket garantiza rasterizacion FreeType 1:1 nativa sin reescalado borroso (~1.5 MB CDRAM). */
#define UI_FONT_BUCKET_COUNT 6
static const unsigned int s_ui_font_px[UI_FONT_BUCKET_COUNT] = { 11, 12, 13, 16, 19, 28 };
static vita2d_font *ui_fonts[UI_FONT_BUCKET_COUNT] = { NULL, NULL, NULL, NULL, NULL, NULL };
static int ui_font = 0; /* 1 cuando los buckets FreeType estan listos */

static int ui_scale_to_bucket(float scale)
{
    if (scale <= 0.46f) return 0; /* 11px: badges de duracion, vistas/fecha, texto pequeno */
    if (scale <= 0.54f) return 1; /* 12px: canales, barra inferior de botones, metadata */
    if (scale <= 0.64f) return 2; /* 13px: titulos de tarjetas de video, teclado, busqueda */
    if (scale <= 0.78f) return 3; /* 16px: Buscar, subtitulos, ajustes, encabezados */
    if (scale <= 0.96f) return 4; /* 19px: titulos de pagina (Inicio, Resultados, reproductor) */
    return 5;                     /* 28px: splash VitaTube, codigo OAuth, iniciales grandes */
}

/* DejaVuSans cubre latin, acentos, simbolos y cirilico (Ruso), pero no CJK/Japones.
 * Solo los bloques CJK/Hangul/Fullwidth reales hacen fallback a la fuente PGF del sistema.
 * Los selectores invisibles (U+FE0F/U+200D) y emojis 4-byte NO deben activar PGF porque
 * PGF los dibuja como guiones bajos '_'. */
static int text_needs_pgf_fallback(const char *s)
{
    if (!ui_font) return 1;
    if (!s) return 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned char c = *p;
        if (c < 0x80) {
            p++;
            continue;
        }
        if ((c & 0xE0) == 0xC0) {
            if (!p[1]) break;
            p += 2;
            continue;
        }
        if ((c & 0xF0) == 0xE0) {
            if (!p[1] || !p[2]) break;
            unsigned int cp = ((unsigned int)(c & 0x0F) << 12) |
                              ((unsigned int)(p[1] & 0x3F) << 6) |
                              ((unsigned int)(p[2] & 0x3F));
            if ((cp >= 0x2E80 && cp <= 0x9FFF) ||
                (cp >= 0xAC00 && cp <= 0xD7AF) ||
                (cp >= 0xF900 && cp <= 0xFAFF) ||
                (cp >= 0xFF00 && cp <= 0xFFEF)) {
                return 1;
            }
            p += 3;
            continue;
        }
        if ((c & 0xF8) == 0xF0) {
            if (!p[1] || !p[2] || !p[3]) break;
            p += 4;
            continue;
        }
        p++;
    }
    return 0;
}

/* Limpia caracteres invisibles (FE0E/FE0F/ZWJ/bidi) y emojis 4-byte que vita2d_font (UCS-2)
 * o PGF dibujarian como '_' o cuadros vacios. Fast-path sin copia para texto ASCII puro. */
static const char *sanitize_text_for_render(const char *src, char *dst, size_t dst_sz)
{
    if (!src || !src[0]) return "";
    const unsigned char *scan = (const unsigned char *)src;
    int needs_clean = 0;
    while (*scan) {
        if (*scan >= 0xE0) {
            needs_clean = 1;
            break;
        }
        scan++;
    }
    if (!needs_clean) return src;

    size_t out = 0;
    const unsigned char *p = (const unsigned char *)src;
    while (*p && out + 4 < dst_sz) {
        unsigned char c = *p;
        if (c < 0x80) {
            dst[out++] = (char)*p++;
        } else if ((c & 0xE0) == 0xC0 && p[1]) {
            dst[out++] = (char)p[0];
            dst[out++] = (char)p[1];
            p += 2;
        } else if ((c & 0xF0) == 0xE0 && p[1] && p[2]) {
            unsigned int cp = ((unsigned int)(c & 0x0F) << 12) |
                              ((unsigned int)(p[1] & 0x3F) << 6) |
                              ((unsigned int)(p[2] & 0x3F));
            if (cp == 0xFE0E || cp == 0xFE0F || cp == 0xFEFF ||
                cp == 0x20E3 || (cp >= 0x200B && cp <= 0x200F) ||
                (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2060 && cp <= 0x206F)) {
                p += 3;
                continue;
            }
            dst[out++] = (char)p[0];
            dst[out++] = (char)p[1];
            dst[out++] = (char)p[2];
            p += 3;
        } else if ((c & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
            /* 4-byte UTF-8 no soportado por UCS-2 de vita2d_font ni por PGF -> omitir limpio */
            p += 4;
        } else {
            p++;
        }
    }
    dst[out] = '\0';
    return dst;
}

static float ui_text_width_raw(float scale, const char *text)
{
    if (!text || !text[0]) return 0.0f;
    char clean_buf[384];
    const char *safe = sanitize_text_for_render(text, clean_buf, sizeof(clean_buf));
    if (!safe[0]) return 0.0f;
    if (!text_needs_pgf_fallback(safe)) {
        int b = ui_scale_to_bucket(scale);
        if (ui_fonts[b]) {
            return (float)vita2d_font_text_width(ui_fonts[b], s_ui_font_px[b], safe);
        }
    }
    if (font) {
        return (float)vita2d_pgf_text_width(font, scale, safe);
    }
    return 0.0f;
}

static void ui_draw_text_raw(float x, float y, unsigned int color, float scale, const char *text)
{
    if (!text || !text[0]) return;
    char clean_buf[384];
    const char *safe = sanitize_text_for_render(text, clean_buf, sizeof(clean_buf));
    if (!safe[0]) return;
    if (!text_needs_pgf_fallback(safe)) {
        int b = ui_scale_to_bucket(scale);
        if (ui_fonts[b]) {
            vita2d_font_draw_text(ui_fonts[b], (int)(x + 0.5f), (int)(y + 0.5f),
                                  color, s_ui_font_px[b], safe);
            return;
        }
    }
    if (font) {
        vita2d_pgf_draw_text(font, (int)(x + 0.5f), (int)(y + 0.5f), color, scale, safe);
    }
}

typedef enum BtnIconId {
    BTN_ICON_CROSS = 0,
    BTN_ICON_CIRCLE,
    BTN_ICON_TRIANGLE,
    BTN_ICON_SQUARE,
    BTN_ICON_DPAD,
    BTN_ICON_SELECT,
    BTN_ICON_START,
    BTN_ICON_L,
    BTN_ICON_R,
    BTN_ICON_COUNT
} BtnIconId;

static vita2d_texture *s_btn_icons[BTN_ICON_COUNT] = {0};
static vita2d_texture *s_ui_icons[UI_ICON_COUNT] = {0};

static const struct {
    const unsigned char *png_data;
    const char *name;
    float crop_x;
    float crop_y;
    float crop_w;
    float crop_h;
    float size_mult;
} s_btn_icon_meta[BTN_ICON_COUNT] = {
    { btn_icon_equis_png,         "equis",         8.0f,  8.0f, 48.0f, 48.0f, 1.00f },
    { btn_icon_circulo_png,       "circulo",       8.0f,  8.0f, 48.0f, 48.0f, 1.00f },
    { btn_icon_triangulo_png,     "triangulo",     0.0f,  8.0f, 48.0f, 48.0f, 1.00f },
    { btn_icon_cuadrado_png,      "cuadrado",      8.0f,  6.0f, 48.0f, 48.0f, 1.00f },
    { btn_icon_direccionales_png, "direccionales", 8.0f,  6.0f, 48.0f, 48.0f, 1.05f },
    { btn_icon_select_png,        "select",        8.0f,  6.0f, 48.0f, 48.0f, 1.25f },
    { btn_icon_start_png,         "start",         8.0f,  8.0f, 48.0f, 48.0f, 1.25f },
    { btn_icon_l_png,             "l",             4.0f, 14.0f, 60.0f, 20.0f, 0.72f },
    { btn_icon_r_png,             "r",             0.0f, 14.0f, 60.0f, 20.0f, 0.72f },
};

static int draw_ui_icon(UiIconId id, float cx, float cy, float max_size, unsigned int color)
{
    if (id < 0 || id >= UI_ICON_COUNT || !s_ui_icons[id]) return 0;
    float cw = s_ui_icon_meta[id].crop_w;
    float ch = s_ui_icon_meta[id].crop_h;
    float max_dim = (cw > ch) ? cw : ch;
    if (max_dim <= 0.0f) return 0;
    float s = max_size / max_dim;
    float dw = cw * s;
    float dh = ch * s;
    vita2d_draw_texture_tint_part_scale(
        s_ui_icons[id],
        cx - dw * 0.5f, cy - dh * 0.5f,
        s_ui_icon_meta[id].crop_x, s_ui_icon_meta[id].crop_y,
        cw, ch, s, s, color
    );
    return 1;
}

static void draw_youtube_logo_icon(float cx, float cy, float width)
{
    if (s_ui_icons[UI_ICON_YOUTUBE]) {
        float h = width * (s_ui_icon_meta[UI_ICON_YOUTUBE].crop_h / s_ui_icon_meta[UI_ICON_YOUTUBE].crop_w);
        /* Fondo blanco central detras del triangulo transparente para conservar el play blanco */
        vita2d_draw_rectangle(cx - width * 0.24f, cy - h * 0.28f, width * 0.48f, h * 0.56f,
                              RGBA8(255, 255, 255, 255));
        draw_ui_icon(UI_ICON_YOUTUBE, cx, cy, width, RGBA8(255, 0, 0, 255));
    }
}

static void load_button_icons(void)
{
    int btn_loaded = 0;
    for (int i = 0; i < BTN_ICON_COUNT; i++) {
        if (!s_btn_icons[i]) {
            vita2d_texture *tex = vita2d_load_PNG_buffer(s_btn_icon_meta[i].png_data);
            if (tex) {
                vita2d_texture_set_filters(tex, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
                s_btn_icons[i] = tex;
                btn_loaded++;
            } else {
                vt_log(VT_LOG_WARN, "[UI] No se pudo decodificar boton embebido: %s", s_btn_icon_meta[i].name);
            }
        }
    }
    int ui_loaded = 0;
    for (int i = 0; i < UI_ICON_COUNT; i++) {
        if (!s_ui_icons[i]) {
            vita2d_texture *tex = vita2d_load_PNG_buffer(s_ui_icon_meta[i].png_data);
            if (tex) {
                vita2d_texture_set_filters(tex, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
                s_ui_icons[i] = tex;
                ui_loaded++;
            } else {
                vt_log(VT_LOG_WARN, "[UI] No se pudo decodificar icono UI embebido: %s", s_ui_icon_meta[i].name);
            }
        }
    }
    vt_log(VT_LOG_INFO, "[UI] Iconos cargados: botones=%d/%d ui=%d/%d",
           btn_loaded, BTN_ICON_COUNT, ui_loaded, UI_ICON_COUNT);
}

static void free_button_icons(void)
{
    for (int i = 0; i < BTN_ICON_COUNT; i++) {
        if (s_btn_icons[i]) {
            vita2d_free_texture(s_btn_icons[i]);
            s_btn_icons[i] = NULL;
        }
    }
    for (int i = 0; i < UI_ICON_COUNT; i++) {
        if (s_ui_icons[i]) {
            vita2d_free_texture(s_ui_icons[i]);
            s_ui_icons[i] = NULL;
        }
    }
}

/* Texturas auxiliares GXM pre-horneadas en home_init (~204 KB CDRAM en total) para
 * reemplazar cientos de primitivas por cuadro (mascaras redondeadas, spinner, anillos y degradados) */
static vita2d_texture *s_corner_mask_tex = NULL; /* 96x96: 4 cuadrantes SDF de 42x42 + margen */
static vita2d_texture *s_circle_tex      = NULL; /* 96x96: disco blanco AA r=46 */
static vita2d_texture *s_ring_tex        = NULL; /* 128x128: anillo blanco AA r_in=55.8..r_out=60 */
static vita2d_texture *s_spinner_tex     = NULL; /* 128x128: pista + arco giratorio YouTube r=48 */
static vita2d_texture *s_grad_atlas_tex  = NULL; /* 16x64: 3 tiras verticales de degradado */

#define PGF_WCACHE_SLOTS   64
#define PGF_WCACHE_MAX_LEN 64

typedef struct {
    uint32_t hash;
    float scale;
    float width;
    unsigned char valid;
    char text[PGF_WCACHE_MAX_LEN];
} PgfWidthCacheEntry;

static PgfWidthCacheEntry s_pgf_wcache[PGF_WCACHE_SLOTS];

/* Cache de layout de subtitulos activos en el reproductor (evita recalcular word-wrap a 60 FPS) */
static const YoutubeSubtitleCue *s_sub_layout_cue = NULL;
static char s_sub_layout_src[256] = {0};
static char s_sub_layout_lines[3][192];
static float s_sub_layout_line_ws[3] = {0.0f, 0.0f, 0.0f};
static float s_sub_layout_max_w = 0.0f;
static int s_sub_layout_count = 0;

/* Cache de medicion de la pildora de entrada de busqueda */
static char s_pill_cached_text[128] = {0};
static float s_pill_cached_pw = -1.0f;
static size_t s_pill_cached_offset = 0;
static float s_pill_cached_txt_w = 0.0f;

static float pgf_text_width_cached(float scale, const char *text)
{
    if ((!ui_font && !font) || !text || !text[0]) return 0.0f;
    uint32_t h = 2166136261u;
    size_t len = 0;
    const unsigned char *p = (const unsigned char *)text;
    while (*p && len < PGF_WCACHE_MAX_LEN) {
        h ^= (uint32_t)(*p++);
        h *= 16777619u;
        len++;
    }
    if (*p != '\0') {
        return ui_text_width_raw(scale, text);
    }
    union { float f; uint32_t u; } sb;
    sb.f = scale;
    h ^= sb.u;
    h *= 16777619u;
    PgfWidthCacheEntry *e = &s_pgf_wcache[h & (PGF_WCACHE_SLOTS - 1)];
    if (e->valid && e->hash == h && e->scale == scale &&
        memcmp(e->text, text, len + 1) == 0) {
        return e->width;
    }
    float w = ui_text_width_raw(scale, text);
    e->hash = h;
    e->scale = scale;
    e->width = w;
    e->valid = 1;
    memcpy(e->text, text, len + 1);
    return w;
}

static void init_gxm_helper_textures(void)
{
    memset(s_pgf_wcache, 0, sizeof(s_pgf_wcache));
    s_pill_cached_pw = -1.0f;
    s_pill_cached_text[0] = '\0';

    /* 1. Atlas 96x96 de 4 esquinas redondeadas SDF (42x42 cada una, separadas por canal transparente de 12px) */
    if (!s_corner_mask_tex) {
        s_corner_mask_tex = vita2d_create_empty_texture_format(96, 96, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
        if (s_corner_mask_tex) {
            uint32_t *buf = (uint32_t *)vita2d_texture_get_datap(s_corner_mask_tex);
            unsigned int stride = vita2d_texture_get_stride(s_corner_mask_tex) / 4;
            for (int y = 0; y < 96; y++) {
                uint32_t *row = buf + (unsigned int)y * stride;
                for (int x = 0; x < 96; x++) {
                    row[x] = RGBA8(255, 255, 255, 0);
                }
            }
            for (int q = 0; q < 4; q++) {
                int ox = (q & 1) ? 54 : 0;
                int oy = (q & 2) ? 54 : 0;
                float cx = (q & 1) ? 54.0f : 42.0f;
                float cy = (q & 2) ? 54.0f : 42.0f;
                for (int dy_i = 0; dy_i < 42; dy_i++) {
                    int y = oy + dy_i;
                    uint32_t *row = buf + (unsigned int)y * stride;
                    float py = (float)y + 0.5f;
                    float qy = (q & 2) ? (py - cy) : (cy - py);
                    if (qy < 0.0f) qy = 0.0f;
                    for (int dx_i = 0; dx_i < 42; dx_i++) {
                        int x = ox + dx_i;
                        float px = (float)x + 0.5f;
                        float qx = (q & 1) ? (px - cx) : (cx - px);
                        if (qx < 0.0f) qx = 0.0f;
                        float sdf = sqrtf(qx * qx + qy * qy) - 42.0f;
                        if (sdf > 0.0f) {
                            float cov = sdf / 1.25f;
                            if (cov > 1.0f) cov = 1.0f;
                            row[x] = RGBA8(255, 255, 255, (unsigned char)(cov * 255.0f + 0.5f));
                        }
                    }
                }
            }
            vita2d_texture_set_filters(s_corner_mask_tex, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
        }
    }

    /* 2. Disco blanco anti-aliased 96x96 (radio base = 46.0f, centro = 48,48) */
    if (!s_circle_tex) {
        s_circle_tex = vita2d_create_empty_texture_format(96, 96, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
        if (s_circle_tex) {
            uint32_t *buf = (uint32_t *)vita2d_texture_get_datap(s_circle_tex);
            unsigned int stride = vita2d_texture_get_stride(s_circle_tex) / 4;
            for (int y = 0; y < 96; y++) {
                uint32_t *row = buf + (unsigned int)y * stride;
                float dy = ((float)y + 0.5f) - 48.0f;
                for (int x = 0; x < 96; x++) {
                    float dx = ((float)x + 0.5f) - 48.0f;
                    float d = sqrtf(dx * dx + dy * dy);
                    float cov = (46.6f - d) / 1.2f;
                    if (cov <= 0.0f) {
                        row[x] = RGBA8(255, 255, 255, 0);
                    } else {
                        if (cov > 1.0f) cov = 1.0f;
                        row[x] = RGBA8(255, 255, 255, (unsigned char)(cov * 255.0f + 0.5f));
                    }
                }
            }
            vita2d_texture_set_filters(s_circle_tex, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
        }
    }

    /* 3. Anillo circular anti-aliased 128x128 (r_in=55.8, r_out=60.0, centro=64,64) */
    if (!s_ring_tex) {
        s_ring_tex = vita2d_create_empty_texture_format(128, 128, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
        if (s_ring_tex) {
            uint32_t *buf = (uint32_t *)vita2d_texture_get_datap(s_ring_tex);
            unsigned int stride = vita2d_texture_get_stride(s_ring_tex) / 4;
            for (int y = 0; y < 128; y++) {
                uint32_t *row = buf + (unsigned int)y * stride;
                float dy = ((float)y + 0.5f) - 64.0f;
                for (int x = 0; x < 128; x++) {
                    float dx = ((float)x + 0.5f) - 64.0f;
                    float d = sqrtf(dx * dx + dy * dy);
                    float c_out = (60.55f - d) / 1.1f;
                    float c_in  = (d - 55.25f) / 1.1f;
                    if (c_out <= 0.0f || c_in <= 0.0f) {
                        row[x] = RGBA8(255, 255, 255, 0);
                    } else {
                        if (c_out > 1.0f) c_out = 1.0f;
                        if (c_in > 1.0f) c_in = 1.0f;
                        float cov = c_out * c_in;
                        row[x] = RGBA8(255, 255, 255, (unsigned char)(cov * 255.0f + 0.5f));
                    }
                }
            }
            vita2d_texture_set_filters(s_ring_tex, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
        }
    }

    /* 4. Spinner giratorio estilo YouTube 128x128 (radio base = 48.0f, stroke base = 11.2f) */
    if (!s_spinner_tex) {
        s_spinner_tex = vita2d_create_empty_texture_format(128, 128, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
        if (s_spinner_tex) {
            uint32_t *buf = (uint32_t *)vita2d_texture_get_datap(s_spinner_tex);
            unsigned int stride = vita2d_texture_get_stride(s_spinner_tex) / 4;
            const float ref_r = 48.0f;
            const float dot_r = 5.6f;
            float trk_x[28], trk_y[28];
            for (int i = 0; i < 28; i++) {
                float a = ((float)i / 28.0f) * 6.2831853f;
                trk_x[i] = 64.0f + cosf(a) * ref_r;
                trk_y[i] = 64.0f + sinf(a) * ref_r;
            }
            float arc_x[26], arc_y[26], arc_rad[26], arc_al[26];
            for (int i = 0; i < 26; i++) {
                float t = (float)i / 25.0f;
                float a = -(1.0f - t) * 4.55f;
                arc_x[i] = 64.0f + cosf(a) * ref_r;
                arc_y[i] = 64.0f + sinf(a) * ref_r;
                arc_rad[i] = dot_r * (0.72f + 0.35f * t);
                arc_al[i] = (45.0f + 210.0f * t * t) / 255.0f;
            }
            const float trk_rad = dot_r * 0.85f;
            const float trk_al  = 42.0f / 255.0f;
            for (int y = 0; y < 128; y++) {
                uint32_t *row = buf + (unsigned int)y * stride;
                float py = (float)y + 0.5f;
                float cdy = py - 64.0f;
                for (int x = 0; x < 128; x++) {
                    float px = (float)x + 0.5f;
                    float cdx = px - 64.0f;
                    float cd2 = cdx * cdx + cdy * cdy;
                    if (cd2 < 38.0f * 38.0f || cd2 > 58.0f * 58.0f) {
                        row[x] = RGBA8(255, 255, 255, 0);
                        continue;
                    }
                    float acc = 0.0f;
                    for (int i = 0; i < 28; i++) {
                        float dx = px - trk_x[i];
                        float dy = py - trk_y[i];
                        float d2 = dx * dx + dy * dy;
                        float lim = trk_rad + 1.0f;
                        if (d2 < lim * lim) {
                            float cov = (trk_rad + 0.5f - sqrtf(d2));
                            if (cov > 1.0f) cov = 1.0f;
                            if (cov > 0.0f) {
                                float sa = trk_al * cov;
                                acc = sa + acc * (1.0f - sa);
                            }
                        }
                    }
                    for (int i = 0; i < 26; i++) {
                        float dx = px - arc_x[i];
                        float dy = py - arc_y[i];
                        float d2 = dx * dx + dy * dy;
                        float r_i = arc_rad[i];
                        float lim = r_i + 1.0f;
                        if (d2 < lim * lim) {
                            float cov = (r_i + 0.5f - sqrtf(d2));
                            if (cov > 1.0f) cov = 1.0f;
                            if (cov > 0.0f) {
                                float sa = arc_al[i] * cov;
                                acc = sa + acc * (1.0f - sa);
                            }
                        }
                    }
                    if (acc > 1.0f) acc = 1.0f;
                    row[x] = RGBA8(255, 255, 255, (unsigned char)(acc * 255.0f + 0.5f));
                }
            }
            vita2d_texture_set_filters(s_spinner_tex, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
        }
    }

    /* 5. Atlas 16x64 de degradados verticales (3 columnas de 4px aisladas para escalado horizontal limpio) */
    if (!s_grad_atlas_tex) {
        s_grad_atlas_tex = vita2d_create_empty_texture_format(16, 64, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
        if (s_grad_atlas_tex) {
            uint32_t *buf = (uint32_t *)vita2d_texture_get_datap(s_grad_atlas_tex);
            unsigned int stride = vita2d_texture_get_stride(s_grad_atlas_tex) / 4;
            for (int y = 0; y < 64; y++) {
                uint32_t *row = buf + (unsigned int)y * stride;
                float f = (float)y / 63.0f;
                float fi = 1.0f - f;
                uint32_t c_top = RGBA8(255, 255, 255, (unsigned char)(255.0f * fi * fi + 0.5f));
                uint32_t c_bot = RGBA8(255, 255, 255, (unsigned char)(255.0f * f * f + 0.5f));
                uint32_t c_ban = RGBA8((unsigned char)(14.0f + f * 6.0f + 0.5f),
                                       (unsigned char)(38.0f - f * 22.0f + 0.5f),
                                       (unsigned char)(110.0f - f * 80.0f + 0.5f), 255);
                for (int x = 0; x < 16; x++) row[x] = 0;
                for (int x = 0; x < 4; x++)  row[x] = c_top;
                for (int x = 6; x < 10; x++) row[x] = c_bot;
                for (int x = 12; x < 16; x++) row[x] = c_ban;
            }
            vita2d_texture_set_filters(s_grad_atlas_tex, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
        }
    }
}

static void free_gxm_helper_textures(void)
{
    if (s_corner_mask_tex) { vita2d_free_texture(s_corner_mask_tex); s_corner_mask_tex = NULL; }
    if (s_circle_tex)      { vita2d_free_texture(s_circle_tex);      s_circle_tex = NULL; }
    if (s_ring_tex)        { vita2d_free_texture(s_ring_tex);        s_ring_tex = NULL; }
    if (s_spinner_tex)     { vita2d_free_texture(s_spinner_tex);     s_spinner_tex = NULL; }
    if (s_grad_atlas_tex)  { vita2d_free_texture(s_grad_atlas_tex);  s_grad_atlas_tex = NULL; }
}

static inline void draw_aa_fill_circle(float cx, float cy, float r, unsigned int color)
{
    if (s_circle_tex && r > 0.5f) {
        float sc = r / 46.0f;
        float half = 48.0f * sc;
        vita2d_draw_texture_tint_part_scale(s_circle_tex, cx - half, cy - half,
                                            0.0f, 0.0f, 96.0f, 96.0f, sc, sc, color);
    } else {
        vita2d_draw_fill_circle(cx, cy, r, color);
    }
}
static unsigned int selected_row;
static unsigned int selected_column;
static unsigned int content_offset;
static unsigned int selected_sidebar;
static unsigned int active_view;
static unsigned int selected_setting = 0;
static unsigned int player_active;
static volatile int player_state;
static int player_thread = -1;
static char player_url[4096];
static char player_audio_url[4096];
static char player_video_id[32];
static char player_video_title[128];
static char player_video_author[64];
static char player_video_published[48];
static unsigned int player_video_duration;
static unsigned int player_quality;
static unsigned int player_volume = 80;
static unsigned int player_fullscreen = 1;
static unsigned int player_overlay_timer = 0;
static unsigned int player_side_tab = 0;

/* Secciones y controles del reproductor estilo YouTube TV */
enum PlayerFocusSection {
    PLAYER_FOCUS_SEEKBAR = 0,
    PLAYER_FOCUS_CONTROLS = 1,
    PLAYER_FOCUS_CAROUSEL = 2
};

enum PlayerCtrlButton {
    PLAYER_BTN_AVATAR = 0,
    PLAYER_BTN_DESC = 1,
    PLAYER_BTN_SUBS = 2,
    PLAYER_BTN_PREV = 3,
    PLAYER_BTN_PLAY = 4,   /* Boton central enfocado por defecto */
    PLAYER_BTN_NEXT = 5,
    PLAYER_BTN_LIKE = 6,
    PLAYER_BTN_DISLIKE = 7,
    PLAYER_BTN_COMMENTS = 8,
    PLAYER_BTN_SAVE = 9,
    PLAYER_BTN_THANKS = 10,
    PLAYER_BTN_SETTINGS = 11,
    PLAYER_BTN_COUNT = 12
};

static int player_focus_section = PLAYER_FOCUS_CONTROLS;
static int player_focus_btn = PLAYER_BTN_PLAY;
static int player_carousel_idx = 0;
static float player_carousel_scroll = 0.0f;
static int player_show_desc = 0;
static int player_show_comments = 0;
static int player_show_channel_card = 0;
static int player_channel_card_btn = 0;
static YoutubeChannelBrief player_channel_brief;
static int player_show_settings = 0;

/* Estado de la vista completa de Canal de YouTube (estilo YouTube TV) */
typedef enum {
    CH_SEC_HEADER = 0,
    CH_SEC_LIVE,
    CH_SEC_VIDEOS_TOP,
    CH_SEC_POSTS,
    CH_SEC_SHORTS,
    CH_SEC_MORE_VIDEOS
} ChannelSectionType;

typedef struct ChannelSection {
    ChannelSectionType type;
    unsigned int start_idx;
    unsigned int count;
} ChannelSection;

#define CHANNEL_MAX_SECTIONS 20
#define CHANNEL_IMG_BUF_SIZE (196 * 1024)

static int channel_view_active = 0;
static volatile int channel_worker_state = 0; /* 0=idle, 1=page, 2=page_ready, 3=img_dl, 4=img_ready, -1=err */
static volatile int channel_worker_cancel = 0;
static SceUID channel_thread = -1;
static char channel_req_id[48] = {0};
static char channel_req_name[96] = {0};
static YoutubeChannelPage channel_page;
static vita2d_texture *channel_banner_tex = NULL;
static vita2d_texture *channel_avatar_tex = NULL;
static vita2d_texture *channel_live_thumbs[CHANNEL_MAX_LIVE];
static vita2d_texture *channel_video_thumbs[CHANNEL_MAX_VIDEOS];
static vita2d_texture *channel_post_thumbs[CHANNEL_MAX_POSTS];
static vita2d_texture *channel_short_thumbs[CHANNEL_MAX_SHORTS];
static unsigned char channel_img_buf[CHANNEL_IMG_BUF_SIZE];
static int channel_img_bytes = 0;
static int channel_img_kind = 0; /* 1=banner, 2=avatar, 3=live, 4=video, 5=post, 6=short */
static unsigned int channel_img_idx = 0;
static ChannelSection channel_sections[CHANNEL_MAX_SECTIONS];
static unsigned int channel_section_count = 0;
static unsigned int channel_focus_sec = 0;
static unsigned int channel_focus_col = 0;
static unsigned int channel_sec_scroll[CHANNEL_MAX_SECTIONS];
static int channel_post_modal_idx = -1;
static int channel_desc_modal = 0;
static int channel_is_subscribed = 0;
static int channel_shorts_active = 0;
static unsigned int saved_feed_shorts_index = 0;
static int player_settings_selected = 0;
static int player_show_quality_list = 0;
static int player_quality_cursor = 0;
static HttpQualityOption player_quality_opts[HTTP_MAX_QUALITIES];
static int player_quality_opt_count = 0;
static int player_show_audio_list = 0;
static int player_audio_cursor = 0;
static int player_audio_scroll = 0;
static HttpAudioTrackOption player_audio_opts[HTTP_MAX_AUDIO_TRACKS];
static int player_audio_opt_count = 0;
static int player_show_sub_list = 0;
static int player_sub_cursor = 0;
static int player_sub_scroll = 0;
static YoutubeCaptionTrack player_sub_tracks[YOUTUBE_MAX_CAPTION_TRACKS];
static int player_sub_track_count = 0;
static int player_sub_active_idx = -1;
static char player_sub_active_label[64] = "Desactivados";
static YoutubeSubtitleCue *player_sub_cues = NULL;
static unsigned int player_sub_cue_count = 0;
static SceUID sub_thread = -1;
static volatile int sub_worker_state = 0; /* 0=idle, 1=loading, 2=done, -1=error */
static char sub_req_url[1536] = {0};
static char sub_req_video_id[32] = {0};
static YoutubeSubtitleCue *sub_worker_cues = NULL;
static volatile unsigned int sub_worker_cue_count = 0;
static char shorts_meta_pending_id[32] = {0};
static unsigned int shorts_meta_defer_frames = 0;
static unsigned int shorts_meta_settle_frames = 0;
static volatile int shorts_meta_want_comments = 0;
static uint64_t player_resume_ms = 0;
static int player_is_subscribed = 0;
static int player_like_state = 0;
static unsigned long player_video_views = 0;
static int player_video_is_live = 0;
static char player_error_msg[160] = {0};
static YoutubeVideo player_related_videos[12];
static unsigned int player_related_count = 0;
static unsigned int search_results_active;
static unsigned int sidebar_active;
static const char *status_message;
static int previous_touch_x = -1;
static int previous_touch_y = -1;
static unsigned int touch_wait_release = 0;

static int sidebar_hit_index(int y)
{
    if (y < 54 || y > 540) return -1;
    if (y < 116) return 0; /* Inicio (y=85) */
    if (y < 178) return 1; /* Shorts (y=147) */
    if (y < 240) return 2; /* Tendencias (y=209) */
    if (y < 302) return 3; /* Suscripciones (y=271) */
    if (y < 395) return 4; /* Biblioteca / Historial (y=333) */
    if (y >= 430) return 5; /* Configuracion (y=485) */
    return -1;
}
static int keyboard_active;
static unsigned int keyboard_row;
static unsigned int keyboard_column;
static unsigned int keyboard_shift;
static unsigned int keyboard_touch_latched;
static unsigned int keyboard_target;
static char keyboard_text[128];
static char search_label[128];
static char account_username[64];
static char account_password[64];
static unsigned int account_view;
static unsigned int account_field;
static char account_confirm_password[64];
static const char *account_status;
static unsigned char search_thumbnail_buffer[THUMBNAIL_BUFFER_SIZE];
static YoutubeVideo online_videos[ONLINE_VIDEO_CAPACITY];
static vita2d_texture *online_thumbnails[ONLINE_VIDEO_CAPACITY];
static unsigned int online_video_count;
static unsigned char startup_thumbnail_buffer[THUMBNAIL_BUFFER_SIZE];
static volatile unsigned int startup_thumbnail_index;
static volatile int startup_worker_state;
static volatile int startup_thumbnail_bytes;
static int startup_thread = -1;
static unsigned int startup_frame;
static YoutubeVideo search_videos[ONLINE_VIDEO_CAPACITY];
static vita2d_texture *search_thumbnails[ONLINE_VIDEO_CAPACITY];
static unsigned int search_video_count;
static unsigned int search_thumbnail_index;
static volatile int search_worker_state;
static volatile int search_thumbnail_bytes;
static int search_thread = -1;
static char search_worker_query[128];
static unsigned int loading_frame;
static int previous_back_touch_y = -1;
static unsigned int anim_tick = 0;
static YoutubeVideo subs_videos[ONLINE_VIDEO_CAPACITY];
static vita2d_texture *subs_thumbnails[ONLINE_VIDEO_CAPACITY];
static unsigned int subs_video_count = 0;
static volatile unsigned int subs_thumbnail_index = 0;
static volatile int subs_thumbnail_bytes = 0;
static unsigned char subs_thumbnail_buffer[THUMBNAIL_BUFFER_SIZE];
static volatile int subs_worker_state = 0;
static int subs_thread = -1;

/* Miniaturas de la Biblioteca (Historial) */
static vita2d_texture *history_thumbnails[ONLINE_VIDEO_CAPACITY];
static char history_thumb_ids[ONLINE_VIDEO_CAPACITY][32];
static volatile unsigned int history_thumbnail_index = 0;
static volatile int history_thumbnail_bytes = 0;
static unsigned char history_thumbnail_buffer[THUMBNAIL_BUFFER_SIZE];
static volatile int history_worker_state = 0;
static int history_thread = -1;

#define HOME_SHORTS_SHELF_COLS 5
#define HOME_SHORTS_CAPACITY 12
static YoutubeVideo home_shorts_videos[HOME_SHORTS_CAPACITY];
static vita2d_texture *home_shorts_thumbnails[ONLINE_VIDEO_CAPACITY];
static unsigned int home_shorts_count = 0;
static volatile unsigned int home_shorts_thumb_idx = 0;
static int home_shorts_thumbs_done = 0;

/* Estado de la vista vertical de YouTube Shorts (active_view == 1) */
enum ShortsFocusButton {
    SHORTS_BTN_PLAY = 0,
    SHORTS_BTN_SUBSCRIBE = 1,
    SHORTS_BTN_LIKE = 2,
    SHORTS_BTN_DISLIKE = 3,
    SHORTS_BTN_COMMENTS = 4,
    SHORTS_BTN_COUNT = 5
};

static int loaded_feed_view = -1;
static unsigned int shorts_index = 0;
static int shorts_playing_index = -1;
static int shorts_focus_btn = SHORTS_BTN_LIKE;
static int shorts_show_comments = 0;
static unsigned int shorts_comment_scroll = 0;
static int shorts_muted = 0;
static int shorts_phone_mode = 0;      /* 0=normal horizontal, 1=modo telefono rotado 90 grados */
static int shorts_phone_clockwise = 0; /* 0=giro antihorario (-90), 1=giro horario (+90) */
static vita2d_texture *s_phone_ui_tex = NULL;
static int s_phone_ui_dirty = 1;
static int shorts_touch_start_x = -1;
static int shorts_touch_start_y = -1;
static int shorts_swipe_handled = 0;

static YoutubeComment shorts_comments[12];
static unsigned int shorts_comment_count = 0;
static volatile int shorts_meta_state = 0; /* 0=idle, 1=cargando, 2=listo */
static int shorts_meta_thread = -1;
static char shorts_meta_video_id[32] = {0};
static int shorts_meta_is_short = 0;
static char shorts_meta_channel[64] = {0};
static char shorts_meta_avatar_url[512] = {0};
static unsigned char shorts_meta_avatar_buf[65536];
static volatile int shorts_meta_avatar_bytes = 0;
static vita2d_texture *player_author_avatar_tex = NULL;

/* Foto de perfil de la cuenta Google/YouTube conectada (cabecera + barra inferior de Shorts) */
static vita2d_texture *user_avatar_tex = NULL;
static char user_account_name[64] = {0};
static unsigned char user_avatar_buf[65536];
static volatile int user_avatar_bytes = 0;
static SceUID user_avatar_thread = -1;
static volatile int user_avatar_state = 0; /* 0=idle, 1=cargando, 2=listo, -1=error */

/* Precarga silenciosa en segundo plano del feed infinito de Shorts */
static YoutubeVideo shorts_prefetch_buf[24];
static unsigned int shorts_prefetch_count = 0;
static volatile int shorts_prefetch_state = 0; /* 0=idle, 1=cargando, 2=listo */
static int shorts_prefetch_thread = -1;
static int shorts_auto_advance_pending = 0;

/* Scroll infinito en segundo plano para la vista de Inicio (active_view == 0) */
static YoutubeVideo home_more_buf[24];
static unsigned int home_more_count = 0;
static volatile int home_more_state = 0; /* 0=idle, 1=cargando, 2=listo */
static int home_more_thread = -1;
static int home_more_auto_scroll_pending = 0;

/* Seguimiento de tiempo real visto para el historial de YouTube (Shorts, Videos y Directos) */
static InnerTubeWatchSession s_watch_session;
static InnerTubeWatchSession s_watch_staged_session;
static YoutubeVideo s_watch_current_video;
static int s_watch_has_video = 0;
static int s_watch_marked_local = 0;
static unsigned int s_watch_max_sec = 0;
static unsigned int s_watch_last_ping_sec = 0;
static unsigned int s_watch_playing_frames = 0;
static unsigned int s_watch_seg_start_sec = 0;
static unsigned int s_watch_last_pos_sec = 0;
static int s_watch_short_completed = 0;

static InnerTubeWatchSession s_ping_job_ws;
static unsigned int s_ping_job_start_sec = 0;
static unsigned int s_ping_job_end_sec = 0;
static int s_ping_job_final = 0;
static volatile int s_ping_busy = 0;
static int s_ping_thread = -1;

/* Estado del flujo OAuth 2.0 Device Flow en segundo plano */
static AuthDeviceCode oauth_device_code;
static volatile int oauth_worker_state = 0; /* 0=idle, 1=solicitando codigo, 2=polling token, 3=exito, -1=error */
static volatile int oauth_cancel_flag = 0;
static int oauth_thread = -1;

enum {
    SEARCH_SECTION_KEYBOARD = 0,
    SEARCH_SECTION_HISTORY = 1,
    SEARCH_SECTION_CAROUSEL = 2,
    SEARCH_SECTION_WATCH_AGAIN = 3
};

#define SEARCH_HISTORY_MAX 5
static char recent_searches[SEARCH_HISTORY_MAX][64];
static unsigned int recent_search_count = 0;
static unsigned int search_section = SEARCH_SECTION_KEYBOARD;
static unsigned int search_history_selected = 0;
static unsigned int search_carousel_selected = 0;
static unsigned int search_rec_scroll = 0;
static unsigned int search_watch_selected = 0;
static unsigned int search_watch_scroll = 0;
static unsigned int search_symbols_mode = 0;

static const char *search_keys_abc[4][8] = {
    { "A", "B", "C", "D", "E", "F", "G", "DEL" },
    { "H", "I", "J", "K", "L", "M", "N", "&123" },
    { "\xC3\x91", "O", "P", "Q", "R", "S", "T", "." },
    { "U", "V", "W", "X", "Y", "Z", "-", "/" }
};

static const char *search_keys_123[4][8] = {
    { "1", "2", "3", "4", "5", "6", "7", "DEL" },
    { "8", "9", "0", "!", "?", ":", ",", "ABC" },
    { "(", ")", "+", "=", "\"", "'", "@", "." },
    { "[", "]", "{", "}", "_", "*", "-", "/" }
};

static volatile int suggestions_worker_state = 0;
static int suggestions_thread = -1;
static char suggestions_query[128] = {0};
static char suggestions_last_fetched[128] = {0};
static char live_suggestions[5][64];
static unsigned int live_suggestions_count = 0;

static int suggestions_worker(SceSize args, void *arg)
{
    (void)args;
    (void)arg;
    while (suggestions_worker_state != -2) {
        if (suggestions_worker_state == 1) {
            char query_copy[128];
            strncpy(query_copy, suggestions_query, sizeof(query_copy) - 1);
            query_copy[sizeof(query_copy) - 1] = 0;

            if (query_copy[0] != 0) {
                char temp[5][64];
                int count = youtube_suggestions(query_copy, temp, 5);
                if (count > 0 && suggestions_worker_state == 1) {
                    for (int i = 0; i < count; i++) {
                        strncpy(live_suggestions[i], temp[i], sizeof(live_suggestions[i]) - 1);
                        live_suggestions[i][sizeof(live_suggestions[i]) - 1] = 0;
                    }
                    live_suggestions_count = (unsigned int)count;
                } else if (count <= 0 && suggestions_worker_state == 1) {
                    live_suggestions_count = 0;
                }
            } else {
                live_suggestions_count = 0;
            }
            strcpy(suggestions_last_fetched, query_copy);
            suggestions_worker_state = 0;
        }
        sceKernelDelayThread(40000);
    }
    return 0;
}

static unsigned int thumb_nav_cooldown = 0;
static unsigned int thumb_decoded_this_frame = 0;
static unsigned int thumb_uploaded_this_frame = 0;

typedef struct DecodedThumbStage {
    uint32_t *rgba;
    unsigned int w;
    unsigned int h;
} DecodedThumbStage;

static DecodedThumbStage startup_decoded_stage = { NULL, 0, 0 };
static DecodedThumbStage search_decoded_stage = { NULL, 0, 0 };
static DecodedThumbStage subs_decoded_stage = { NULL, 0, 0 };
static DecodedThumbStage history_decoded_stage = { NULL, 0, 0 };
static DecodedThumbStage channel_decoded_stage = { NULL, 0, 0 };
static DecodedThumbStage shorts_avatar_decoded_stage = { NULL, 0, 0 };
static DecodedThumbStage user_avatar_decoded_stage = { NULL, 0, 0 };

static uint8_t startup_thumb_attempted[ONLINE_VIDEO_CAPACITY];
static unsigned int startup_thumbs_done = 0;
static uint8_t search_thumb_attempted[ONLINE_VIDEO_CAPACITY];
static unsigned int search_thumbs_done = 0;
static uint8_t subs_thumb_attempted[ONLINE_VIDEO_CAPACITY];

static void stage_free_decoded(DecodedThumbStage *st)
{
    if (!st) return;
    if (st->rgba) {
        free(st->rgba);
        st->rgba = NULL;
    }
    st->w = 0;
    st->h = 0;
}

typedef struct VtJpegErrMgr {
    struct jpeg_error_mgr pub;
    jmp_buf jb;
} VtJpegErrMgr;

static void vt_jpeg_error_exit(j_common_ptr cinfo)
{
    VtJpegErrMgr *err = (VtJpegErrMgr *)cinfo->err;
    longjmp(err->jb, 1);
}

static void vt_jpeg_emit_message(j_common_ptr cinfo, int msg_level)
{
    (void)cinfo;
    (void)msg_level;
}

/* Decodifica JPEG a RGBA8888 en RAM desde el hilo worker (Core 2) usando IDCT entera rapida,
 * evitando bloquear el bucle GXM de 60 FPS en Core 0 ni llamar vita2d_wait_rendering_done(). */
static int stage_decode_jpeg_on_worker(const unsigned char *buf, int bytes,
                                       unsigned int max_w, unsigned int max_h,
                                       DecodedThumbStage *stage,
                                       volatile int *cancel_flag)
{
    if (!stage) return 0;
    stage_free_decoded(stage);
    if (!buf || bytes < 64 || buf[0] != 0xFF || buf[1] != 0xD8) return 0;
    if (cancel_flag && *cancel_flag) return 0;

    struct jpeg_decompress_struct cinfo;
    VtJpegErrMgr jerr;
    uint32_t * volatile rgba = NULL;
    JSAMPROW row_buf = NULL;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = vt_jpeg_error_exit;
    jerr.pub.emit_message = vt_jpeg_emit_message;

    if (setjmp(jerr.jb)) {
        jpeg_destroy_decompress(&cinfo);
        if (row_buf) free(row_buf);
        if (rgba) free(rgba);
        stage->rgba = NULL;
        stage->w = 0;
        stage->h = 0;
        return 0;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, (const unsigned char *)buf, (unsigned long)bytes);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return 0;
    }

    cinfo.dct_method = JDCT_IFAST;
    cinfo.do_fancy_upsampling = FALSE;
    cinfo.out_color_space = JCS_RGB;
    if (max_w > 0 && max_h > 0) {
        if (cinfo.image_width > max_w * 4 || cinfo.image_height > max_h * 4) {
            cinfo.scale_num = 1;
            cinfo.scale_denom = 4;
        } else if (cinfo.image_width > max_w * 2 || cinfo.image_height > max_h * 2) {
            cinfo.scale_num = 1;
            cinfo.scale_denom = 2;
        }
    }

    jpeg_start_decompress(&cinfo);
    unsigned int w = cinfo.output_width;
    unsigned int h = cinfo.output_height;
    if (w == 0 || h == 0 || w > 1280 || h > 1080 || cinfo.output_components != 3) {
        jpeg_destroy_decompress(&cinfo);
        return 0;
    }

    rgba = (uint32_t *)malloc((size_t)w * (size_t)h * sizeof(uint32_t));
    row_buf = (JSAMPROW)malloc((size_t)w * 3);
    if (!rgba || !row_buf) {
        jpeg_destroy_decompress(&cinfo);
        if (row_buf) free(row_buf);
        if (rgba) free(rgba);
        return 0;
    }

    while (cinfo.output_scanline < h) {
        if (cancel_flag && *cancel_flag) {
            jpeg_destroy_decompress(&cinfo);
            free(row_buf);
            free(rgba);
            return 0;
        }
        unsigned int y = cinfo.output_scanline;
        if (jpeg_read_scanlines(&cinfo, &row_buf, 1) != 1) break;
        uint32_t *dst_row = rgba + (size_t)y * w;
        const unsigned char *src = (const unsigned char *)row_buf;
        for (unsigned int x = 0; x < w; x++) {
            dst_row[x] = RGBA8(src[0], src[1], src[2], 255);
            src += 3;
        }
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    free(row_buf);

    stage->rgba = rgba;
    stage->w = w;
    stage->h = h;
    return 1;
}

static int pick_next_visible_thumb_idx(vita2d_texture **textures,
                                       const uint8_t *attempted,
                                       unsigned int count,
                                       unsigned int offset)
{
    if (count == 0) return -1;
    if (count > ONLINE_VIDEO_CAPACITY) count = ONLINE_VIDEO_CAPACITY;

    /* 1. Prioridad maxima: tarjetas visibles en pantalla + 1 fila siguiente (9 tarjetas) */
    unsigned int vis_start = (offset < count) ? offset : 0;
    unsigned int vis_end = vis_start + (CARD_ROWS + 1) * CARD_COLUMNS;
    if (vis_end > count) vis_end = count;
    for (unsigned int i = vis_start; i < vis_end; i++) {
        if (!textures[i] && (!attempted || !attempted[i])) {
            return (int)i;
        }
    }

    /* 2. Fila inmediatamente anterior por si el usuario sube 1 fila */
    if (vis_start >= CARD_COLUMNS) {
        for (unsigned int i = vis_start - CARD_COLUMNS; i < vis_start; i++) {
            if (!textures[i] && (!attempted || !attempted[i])) {
                return (int)i;
            }
        }
    }

    /* 3. Resto de tarjetas de la lista */
    for (unsigned int i = 0; i < count; i++) {
        if (!textures[i] && (!attempted || !attempted[i])) {
            return (int)i;
        }
    }
    return -1;
}

static void start_startup_request(void);
static void start_subs_request(void);
static void start_history_thumbnails(void);
static void start_short_playback(unsigned int idx);
static void switch_to_sidebar_view(unsigned int new_view);

static int can_decode_thumbnail_this_frame(void)
{
    if (player_active || channel_shorts_active) return 0;
    if (!channel_view_active && !(keyboard_active && keyboard_target == 0) &&
        active_view == 1 && !search_results_active) return 0;
    if (thumb_nav_cooldown > 0) return 0;
    if (thumb_decoded_this_frame > 0) return 0;
    if ((anim_tick % 3) != 0) return 0;
    return 1;
}

static int can_upload_thumbnail_this_frame(const DecodedThumbStage *stage)
{
    if (stage && stage->rgba != NULL) {
        if (player_active || channel_shorts_active) return 0;
        if (!channel_view_active && !(keyboard_active && keyboard_target == 0) &&
            active_view == 1 && !search_results_active) return 0;
        return (thumb_uploaded_this_frame < 2) ? 1 : 0;
    }
    return can_decode_thumbnail_this_frame();
}

static void log_event(const char *format, ...)
{
    char buf[384];
    va_list args;

    va_start(args, format);
    vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    vt_log(VT_LOG_INFO, "[Event] %s", buf);
}

static const char *keyboard_rows[] = {
    "1234567890", "qwertyuiop", "asdfghjkl", "zxcvbnm"
};

static const char *row_titles[] = {
    "Recomendados",
    "Tendencias",
    "Gaming y tecnologia"
};

static const char *sidebar_items[] = {
    "Inicio",
    "Shorts",
    "Tendencias",
    "Suscripciones",
    "Biblioteca",
    "Configuracion"
};

static const char *video_titles[CARD_ROWS][CARD_COLUMNS] = {
    {
        "Bienvenido a VitaTube",
        "Novedades de PS Vita",
        "Como crear homebrew"
    },
    {
        "Los videos mas vistos",
        "Noticias de videojuegos",
        "El futuro de las consolas"
    }
};

static void clear_thumbnails(vita2d_texture **textures)
{
    unsigned int i;
    int any_freed = 0;

    for (i = 0; i < ONLINE_VIDEO_CAPACITY; ++i) {
        if (textures[i]) {
            any_freed = 1;
            break;
        }
    }
    if (any_freed) {
        vita2d_wait_rendering_done();
        for (i = 0; i < ONLINE_VIDEO_CAPACITY; ++i) {
            if (textures[i]) {
                vita2d_free_texture(textures[i]);
                textures[i] = NULL;
            }
        }
    }
}

static void trim_inactive_cdram_textures(int for_player)
{
    if (!search_results_active) {
        clear_thumbnails(search_thumbnails);
    }

    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    int low_cdram = 0;
    if (sceKernelGetFreeMemorySize(&info) >= 0 && info.size_cdram < (32 * 1024 * 1024)) {
        low_cdram = 1;
    }
    if (!for_player && !low_cdram) return;

    if (active_view != 3) {
        clear_thumbnails(subs_thumbnails);
    }
    if (active_view != 4 && !(keyboard_active && keyboard_target == 0)) {
        int any_hist = 0;
        for (unsigned int i = 8; i < ONLINE_VIDEO_CAPACITY; i++) {
            if (history_thumbnails[i]) {
                any_hist = 1;
                break;
            }
        }
        if (any_hist) {
            vita2d_wait_rendering_done();
            for (unsigned int i = 8; i < ONLINE_VIDEO_CAPACITY; i++) {
                if (history_thumbnails[i]) {
                    vita2d_free_texture(history_thumbnails[i]);
                    history_thumbnails[i] = NULL;
                    history_thumb_ids[i][0] = '\0';
                }
            }
        }
    }
}

static vita2d_texture *safe_load_jpeg_thumbnail(const unsigned char *buf, int bytes)
{
    if (!buf || bytes < 64) return NULL;
    vita2d_texture *tex = NULL;
    if (buf[0] == 0xFF && buf[1] == 0xD8) {
        vita2d_wait_rendering_done();
        tex = vita2d_load_JPEG_buffer(buf, (unsigned long)bytes);
        vita2d_wait_rendering_done();
        thumb_decoded_this_frame = 1;
    } else if (buf[0] == 0x89 && buf[1] == 0x50 && buf[2] == 0x4E && buf[3] == 0x47) {
        vita2d_wait_rendering_done();
        tex = vita2d_load_PNG_buffer(buf);
        vita2d_wait_rendering_done();
        thumb_decoded_this_frame = 1;
    }
    if (tex) {
        vita2d_texture_set_filters(tex, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
    }
    return tex;
}

static vita2d_texture *upload_staged_or_raw_thumbnail(DecodedThumbStage *stage,
                                                      const unsigned char *raw_buf,
                                                      int raw_bytes)
{
    if (stage && stage->rgba && stage->w > 0 && stage->h > 0) {
        vita2d_texture *tex = vita2d_create_empty_texture(stage->w, stage->h);
        if (tex) {
            uint8_t *dst = (uint8_t *)vita2d_texture_get_datap(tex);
            unsigned int stride = vita2d_texture_get_stride(tex);
            unsigned int row_bytes = stage->w * 4;
            if (stride == row_bytes) {
                memcpy(dst, stage->rgba, (size_t)row_bytes * stage->h);
            } else {
                for (unsigned int y = 0; y < stage->h; y++) {
                    memcpy(dst + (size_t)y * stride,
                           (const uint8_t *)stage->rgba + (size_t)y * row_bytes,
                           row_bytes);
                }
            }
            vita2d_texture_set_filters(tex, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
            thumb_uploaded_this_frame++;
        }
        stage_free_decoded(stage);
        return tex;
    }
    return safe_load_jpeg_thumbnail(raw_buf, raw_bytes);
}

static int oauth_worker(SceSize args, void *arg)
{
    (void)args;
    (void)arg;

    oauth_worker_state = 1;
    if (youtube_oauth_start(&oauth_device_code) != 0) {
        oauth_worker_state = -1;
        return 0;
    }

    oauth_worker_state = 2;
    int poll_res = youtube_oauth_poll(&oauth_device_code, &oauth_cancel_flag);
    if (poll_res == 0) {
        oauth_worker_state = 3;
    } else if (oauth_cancel_flag) {
        oauth_worker_state = 0;
    } else {
        oauth_worker_state = -1;
    }
    return 0;
}

static SceUID create_bg_worker_thread(const char *name,
                                      int (*entry)(SceSize, void *),
                                      int prio, int stack_sz)
{
    SceUID tid = sceKernelCreateThread(name, entry, prio, stack_sz,
                                       0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (tid < 0) {
        tid = sceKernelCreateThread(name, entry, prio, stack_sz, 0, 0, NULL);
    }
    return tid;
}

static void stop_oauth_worker(void)
{
    if (oauth_thread >= 0) {
        oauth_cancel_flag = 1;
        sceKernelWaitThreadEnd(oauth_thread, NULL, NULL);
        sceKernelDeleteThread(oauth_thread);
        oauth_thread = -1;
    }
    oauth_cancel_flag = 0;
}

static void start_oauth_flow(void)
{
    stop_oauth_worker();
    memset(&oauth_device_code, 0, sizeof(oauth_device_code));
    oauth_worker_state = 1;
    account_status = "Solicitando codigo de vinculacion a Google...";

    oauth_thread = create_bg_worker_thread("VitaTubeOAuth", oauth_worker,
                                           176, 128 * 1024);
    if (oauth_thread < 0 || sceKernelStartThread(oauth_thread, 0, NULL) < 0) {
        oauth_worker_state = -1;
        account_status = "Error al iniciar el hilo de autenticacion";
        if (oauth_thread >= 0) {
            sceKernelDeleteThread(oauth_thread);
            oauth_thread = -1;
        }
    }
}

static volatile int startup_worker_cancel = 0;
static volatile int search_worker_cancel = 0;
static volatile int subs_worker_cancel = 0;
static volatile int history_worker_cancel = 0;

static int search_worker(SceSize args, void *arg)
{
    int result;

    (void)args;
    (void)arg;
    innertube_register_cancel_flag(&search_worker_cancel);
    result = youtube_search_videos(search_worker_query, search_videos,
                                   FEED_FETCH_CAPACITY);
    if (search_worker_cancel || search_worker_state == -2) {
        innertube_unregister_cancel_flag();
        return 0;
    }

    int sh_res = youtube_search_shorts(search_worker_query, home_shorts_videos,
                                       HOME_SHORTS_SHELF_COLS);
    if (search_worker_cancel || search_worker_state == -2) {
        innertube_unregister_cancel_flag();
        return 0;
    }

    home_shorts_count = (sh_res > 0) ? (unsigned int)sh_res : 0;
    home_shorts_thumb_idx = 0;
    home_shorts_thumbs_done = (home_shorts_count == 0) ? 1 : 0;

    if (result > 0) {
        search_video_count = (unsigned int)result;
        search_worker_state = 2;
    } else {
        search_video_count = 0;
        search_worker_state = -1;
    }
    while (!search_worker_cancel && search_worker_state != -2) {
        if (search_worker_state == 3 && search_thumbnail_index < search_video_count) {
            int bytes = youtube_download_thumbnail_ex(
                &search_videos[search_thumbnail_index],
                search_thumbnail_buffer, sizeof(search_thumbnail_buffer),
                &search_worker_cancel);
            if (search_worker_cancel || search_worker_state == -2) break;
            if (bytes > 0) {
                stage_decode_jpeg_on_worker(search_thumbnail_buffer, bytes, 480, 360,
                                            &search_decoded_stage, &search_worker_cancel);
            }
            if (search_worker_cancel || search_worker_state == -2) break;
            search_thumbnail_bytes = bytes;
            search_worker_state = bytes > 0 ? 4 : 5;
        } else if (search_worker_state == 6 &&
                   home_shorts_thumb_idx < HOME_SHORTS_SHELF_COLS &&
                   home_shorts_thumb_idx < home_shorts_count) {
            int bytes = youtube_download_thumbnail_ex(
                &home_shorts_videos[home_shorts_thumb_idx],
                search_thumbnail_buffer, sizeof(search_thumbnail_buffer),
                &search_worker_cancel);
            if (search_worker_cancel || search_worker_state == -2) break;
            if (bytes > 0) {
                stage_decode_jpeg_on_worker(search_thumbnail_buffer, bytes, 480, 360,
                                            &search_decoded_stage, &search_worker_cancel);
            }
            if (search_worker_cancel || search_worker_state == -2) break;
            search_thumbnail_bytes = bytes;
            search_worker_state = bytes > 0 ? 7 : 8;
        } else {
            sceKernelDelayThread(15000);
        }
    }
    stage_free_decoded(&search_decoded_stage);
    innertube_unregister_cancel_flag();
    return 0;
}

static int has_home_shorts_shelf(void)
{
    if (content_offset != 0 || home_shorts_count == 0) return 0;
    if (search_results_active) return 1;
    return (active_view == 0 || active_view == 2);
}

static int startup_worker(SceSize args, void *arg)
{
    int result;
    unsigned int target_view = active_view;

    (void)args;
    (void)arg;
    innertube_register_cancel_flag(&startup_worker_cancel);
    youtube_ensure_region_detected();
    if (startup_worker_cancel || startup_worker_state == -2) {
        innertube_unregister_cancel_flag();
        return 0;
    }
    if (target_view == 1) {
        result = youtube_shorts(online_videos, FEED_FETCH_CAPACITY);
    } else if (target_view == 0) {
        result = youtube_home(online_videos, FEED_FETCH_CAPACITY);
        if (startup_worker_cancel || startup_worker_state == -2) {
            innertube_unregister_cancel_flag();
            return 0;
        }
        if (result > 0) {
            loaded_feed_view = (int)target_view;
            online_video_count = (unsigned int)result;
        }
        int sh_res = youtube_shorts(home_shorts_videos, HOME_SHORTS_SHELF_COLS);
        if (startup_worker_cancel || startup_worker_state == -2) {
            innertube_unregister_cancel_flag();
            return 0;
        }
        home_shorts_count = (sh_res > 0) ? (unsigned int)sh_res : 0;
        home_shorts_thumb_idx = 0;
        home_shorts_thumbs_done = (home_shorts_count == 0) ? 1 : 0;
    } else {
        result = youtube_trending(online_videos, FEED_FETCH_CAPACITY);
        if (startup_worker_cancel || startup_worker_state == -2) {
            innertube_unregister_cancel_flag();
            return 0;
        }
        if (result > 0) {
            loaded_feed_view = (int)target_view;
            online_video_count = (unsigned int)result;
        }
        int sh_res = youtube_shorts(home_shorts_videos, HOME_SHORTS_SHELF_COLS);
        if (startup_worker_cancel || startup_worker_state == -2) {
            innertube_unregister_cancel_flag();
            return 0;
        }
        home_shorts_count = (sh_res > 0) ? (unsigned int)sh_res : 0;
        home_shorts_thumb_idx = 0;
        home_shorts_thumbs_done = (home_shorts_count == 0) ? 1 : 0;
    }
    if (startup_worker_cancel || startup_worker_state == -2) {
        innertube_unregister_cancel_flag();
        return 0;
    }
    if (result <= 0) {
        startup_worker_state = -1;
        innertube_unregister_cancel_flag();
        return 0;
    }
    loaded_feed_view = (int)target_view;
    online_video_count = (unsigned int)result;
    log_event("home_trending view=%u videos=%u shorts=%u region=%s",
              target_view, online_video_count, home_shorts_count, youtube_region());
    int first_vis = pick_next_visible_thumb_idx(online_thumbnails, startup_thumb_attempted,
                                                online_video_count, content_offset);
    startup_thumbnail_index = (first_vis >= 0) ? (unsigned int)first_vis : 0;
    if (target_view == 1 || first_vis < 0) {
        /* En Shorts no descargamos las 24 miniaturas en segundo plano para dejar la red y GPU libres al reproductor */
        startup_worker_state = 0;
        innertube_unregister_cancel_flag();
        return 0;
    }
    int visitor_prewarmed = 0;
    startup_worker_state = 3;
    while (!startup_worker_cancel && startup_worker_state != -2) {
        if (!visitor_prewarmed && home_shorts_thumbs_done && startup_thumbs_done >= 3) {
            visitor_prewarmed = 1;
            innertube_prewarm_visitor_data();
            if (startup_worker_cancel || startup_worker_state == -2) break;
        }
        if (startup_worker_state == 3 &&
            startup_thumbnail_index < online_video_count) {
            int bytes = youtube_download_thumbnail_ex(
                &online_videos[startup_thumbnail_index],
                startup_thumbnail_buffer, sizeof(startup_thumbnail_buffer),
                &startup_worker_cancel);
            if (startup_worker_cancel || startup_worker_state == -2) break;
            if (bytes > 0) {
                stage_decode_jpeg_on_worker(startup_thumbnail_buffer, bytes, 480, 360,
                                            &startup_decoded_stage, &startup_worker_cancel);
            }
            if (startup_worker_cancel || startup_worker_state == -2) break;
            startup_thumbnail_bytes = bytes;
            startup_worker_state = bytes > 0 ? 4 : 5;
        } else if (startup_worker_state == 6 &&
                   home_shorts_thumb_idx < HOME_SHORTS_SHELF_COLS &&
                   home_shorts_thumb_idx < home_shorts_count) {
            int bytes = youtube_download_thumbnail_ex(
                &home_shorts_videos[home_shorts_thumb_idx],
                startup_thumbnail_buffer, sizeof(startup_thumbnail_buffer),
                &startup_worker_cancel);
            if (startup_worker_cancel || startup_worker_state == -2) break;
            if (bytes > 0) {
                stage_decode_jpeg_on_worker(startup_thumbnail_buffer, bytes, 480, 360,
                                            &startup_decoded_stage, &startup_worker_cancel);
            }
            if (startup_worker_cancel || startup_worker_state == -2) break;
            startup_thumbnail_bytes = bytes;
            startup_worker_state = bytes > 0 ? 7 : 8;
        } else {
            sceKernelDelayThread(15000);
        }
    }
    stage_free_decoded(&startup_decoded_stage);
    innertube_unregister_cancel_flag();
    return 0;
}

static void stop_startup_worker(void)
{
    if (startup_thread >= 0) {
        startup_worker_cancel = 1;
        startup_worker_state = -2;
        sceKernelWaitThreadEnd(startup_thread, NULL, NULL);
        sceKernelDeleteThread(startup_thread);
        startup_thread = -1;
    }
    stage_free_decoded(&startup_decoded_stage);
    startup_worker_cancel = 0;
    startup_worker_state = 0;
}

static void start_startup_request(void)
{
    stop_startup_worker();
    memset(startup_thumb_attempted, 0, sizeof(startup_thumb_attempted));
    startup_thumbs_done = 0;
    startup_worker_cancel = 0;
    startup_worker_state = 1;
    startup_frame = 0;
    startup_thread = create_bg_worker_thread("VitaTubeStartup",
                                             startup_worker, 172, 256 * 1024);
    if (startup_thread < 0 ||
        sceKernelStartThread(startup_thread, 0, NULL) < 0) {
        startup_worker_state = -1;
        if (startup_thread >= 0) {
            sceKernelDeleteThread(startup_thread);
            startup_thread = -1;
        }
    }
}

static void cancel_search_worker(void)
{
    if (search_thread >= 0) {
        search_worker_cancel = 1;
        search_worker_state = -2;
    } else {
        search_worker_cancel = 0;
        search_worker_state = 0;
    }
}

static void reap_search_worker_if_done(void)
{
    if (search_thread >= 0 && search_worker_cancel) {
        SceUInt timeout = 0;
        if (sceKernelWaitThreadEnd(search_thread, NULL, &timeout) >= 0) {
            sceKernelDeleteThread(search_thread);
            search_thread = -1;
            search_worker_cancel = 0;
            search_worker_state = 0;
        }
    }
}

static void start_search_request(void)
{
    if (search_thread >= 0) {
        search_worker_cancel = 1;
        search_worker_state = -2;
        sceKernelWaitThreadEnd(search_thread, NULL, NULL);
        sceKernelDeleteThread(search_thread);
        search_thread = -1;
    }
    stage_free_decoded(&search_decoded_stage);
    memset(search_thumb_attempted, 0, sizeof(search_thumb_attempted));
    search_thumbs_done = 0;
    search_worker_cancel = 0;
    search_worker_state = 1;
    search_thumbnail_index = 0;
    loading_frame = 0;
    strncpy(search_worker_query, search_label, sizeof(search_worker_query) - 1);
    search_worker_query[sizeof(search_worker_query) - 1] = 0;
    search_thread = create_bg_worker_thread("VitaTubeSearch", search_worker,
                                            172, 256 * 1024);
    if (search_thread < 0 ||
        sceKernelStartThread(search_thread, 0, NULL) < 0) {
        search_worker_state = -1;
        if (search_thread >= 0) {
            sceKernelDeleteThread(search_thread);
            search_thread = -1;
        }
    }
}

static int subs_worker(SceSize args, void *arg)
{
    int result;
    (void)args;
    (void)arg;

    innertube_register_cancel_flag(&subs_worker_cancel);
    result = youtube_subscriptions(subs_videos, FEED_FETCH_CAPACITY);
    if (subs_worker_cancel || subs_worker_state == -2) {
        innertube_unregister_cancel_flag();
        return 0;
    }
    if (result <= 0) {
        subs_worker_state = -1;
        subs_video_count = 0;
        innertube_unregister_cancel_flag();
        return 0;
    }
    subs_video_count = (unsigned int)result;
    subs_thumbnail_index = 0;
    subs_worker_state = 2;
    log_event("subs_loaded count=%u", subs_video_count);

    while (!subs_worker_cancel && subs_worker_state != -2) {
        if (subs_worker_state == 3 && subs_thumbnail_index < subs_video_count) {
            int bytes = youtube_download_thumbnail_ex(
                &subs_videos[subs_thumbnail_index],
                subs_thumbnail_buffer, sizeof(subs_thumbnail_buffer),
                &subs_worker_cancel);
            if (subs_worker_cancel || subs_worker_state == -2) break;
            if (bytes > 0) {
                stage_decode_jpeg_on_worker(subs_thumbnail_buffer, bytes, 480, 360,
                                            &subs_decoded_stage, &subs_worker_cancel);
            }
            if (subs_worker_cancel || subs_worker_state == -2) break;
            subs_thumbnail_bytes = bytes;
            subs_worker_state = bytes > 0 ? 4 : 5;
        } else {
            sceKernelDelayThread(15000);
        }
    }
    stage_free_decoded(&subs_decoded_stage);
    innertube_unregister_cancel_flag();
    return 0;
}

static void start_subs_request(void)
{
    if (!youtube_has_subscriptions()) {
        subs_worker_state = -1;
        subs_video_count = 0;
        return;
    }
    if (subs_thread >= 0) {
        subs_worker_cancel = 1;
        subs_worker_state = -2;
        sceKernelWaitThreadEnd(subs_thread, NULL, NULL);
        sceKernelDeleteThread(subs_thread);
        subs_thread = -1;
    }
    stage_free_decoded(&subs_decoded_stage);
    memset(subs_thumb_attempted, 0, sizeof(subs_thumb_attempted));
    subs_worker_cancel = 0;
    subs_worker_state = 1;
    subs_thread = create_bg_worker_thread("VitaTubeSubs", subs_worker,
                                          172, 256 * 1024);
    if (subs_thread < 0 ||
        sceKernelStartThread(subs_thread, 0, NULL) < 0) {
        subs_worker_state = -1;
        if (subs_thread >= 0) {
            sceKernelDeleteThread(subs_thread);
            subs_thread = -1;
        }
    }
}

static void update_subs_loading(void)
{
    if (subs_worker_state == 2) {
        clear_thumbnails(subs_thumbnails);
        memset(subs_thumb_attempted, 0, sizeof(subs_thumb_attempted));
        int next_idx = pick_next_visible_thumb_idx(subs_thumbnails, subs_thumb_attempted,
                                                   subs_video_count, content_offset);
        if (next_idx >= 0) {
            subs_thumbnail_index = (unsigned int)next_idx;
            subs_worker_state = 3;
        } else {
            subs_worker_state = 0;
        }
    } else if (subs_worker_state == 4) {
        if (!can_upload_thumbnail_this_frame(&subs_decoded_stage)) {
            return;
        }
        if (subs_thumbnail_index < ONLINE_VIDEO_CAPACITY) {
            subs_thumb_attempted[subs_thumbnail_index] = 1;
            if (subs_thumbnails[subs_thumbnail_index]) {
                vita2d_wait_rendering_done();
                vita2d_free_texture(subs_thumbnails[subs_thumbnail_index]);
                subs_thumbnails[subs_thumbnail_index] = NULL;
            }
            subs_thumbnails[subs_thumbnail_index] =
                upload_staged_or_raw_thumbnail(&subs_decoded_stage,
                                               subs_thumbnail_buffer, subs_thumbnail_bytes);
        }
        int next_idx = pick_next_visible_thumb_idx(subs_thumbnails, subs_thumb_attempted,
                                                   subs_video_count, content_offset);
        if (next_idx < 0) {
            subs_worker_state = 0;
            status_message = "Suscripciones listas";
        } else {
            subs_thumbnail_index = (unsigned int)next_idx;
            subs_worker_state = 3;
        }
    } else if (subs_worker_state == 5) {
        stage_free_decoded(&subs_decoded_stage);
        if (subs_thumbnail_index < ONLINE_VIDEO_CAPACITY) {
            subs_thumb_attempted[subs_thumbnail_index] = 1;
        }
        int next_idx = pick_next_visible_thumb_idx(subs_thumbnails, subs_thumb_attempted,
                                                   subs_video_count, content_offset);
        if (next_idx < 0) {
            subs_worker_state = 0;
            status_message = "Suscripciones listas";
        } else {
            subs_thumbnail_index = (unsigned int)next_idx;
            subs_worker_state = 3;
        }
    }
}

static volatile unsigned int history_thumb_limit = ONLINE_VIDEO_CAPACITY;

static int history_worker(SceSize args, void *arg)
{
    (void)args;
    (void)arg;

    while (!history_worker_cancel && history_worker_state != -2) {
        if (history_worker_state == 3) {
            unsigned int hcnt = history_count();
            unsigned int limit = history_thumb_limit;
            if (limit > hcnt) limit = hcnt;
            if (limit > ONLINE_VIDEO_CAPACITY) limit = ONLINE_VIDEO_CAPACITY;
            if (history_thumbnail_index < limit) {
                const YoutubeVideo *hv = history_get(history_thumbnail_index);
                if (hv && hv->id[0]) {
                    int bytes = youtube_download_thumbnail_ex(
                        hv, history_thumbnail_buffer, sizeof(history_thumbnail_buffer),
                        &history_worker_cancel);
                    if (history_worker_cancel || history_worker_state == -2) break;
                    if (bytes > 0) {
                        stage_decode_jpeg_on_worker(history_thumbnail_buffer, bytes, 480, 360,
                                                    &history_decoded_stage, &history_worker_cancel);
                    }
                    if (history_worker_cancel || history_worker_state == -2) break;
                    history_thumbnail_bytes = bytes;
                    history_worker_state = bytes > 0 ? 4 : 5;
                } else {
                    history_worker_state = 5;
                }
            } else {
                history_worker_state = 0;
            }
        } else {
            sceKernelDelayThread(15000);
        }
    }
    stage_free_decoded(&history_decoded_stage);
    return 0;
}

static unsigned int advance_uncached_history_index(unsigned int start_idx, unsigned int limit)
{
    /* Priorizar primero el bloque visible en Biblioteca (content_offset..+9) si estamos en active_view == 4 */
    if (active_view == 4 && !keyboard_active && content_offset < limit) {
        unsigned int vis_end = content_offset + (CARD_ROWS + 1) * CARD_COLUMNS;
        if (vis_end > limit) vis_end = limit;
        for (unsigned int i = (start_idx > content_offset && start_idx < vis_end) ? start_idx : content_offset;
             i < vis_end; i++) {
            const YoutubeVideo *hv = history_get(i);
            if (!hv || !history_thumbnails[i] || strcmp(history_thumb_ids[i], hv->id) != 0) {
                return i;
            }
        }
    }
    for (unsigned int i = start_idx; i < limit; i++) {
        const YoutubeVideo *hv = history_get(i);
        if (!hv || !history_thumbnails[i] || strcmp(history_thumb_ids[i], hv->id) != 0) {
            return i;
        }
    }
    for (unsigned int i = 0; i < start_idx && i < limit; i++) {
        const YoutubeVideo *hv = history_get(i);
        if (!hv || !history_thumbnails[i] || strcmp(history_thumb_ids[i], hv->id) != 0) {
            return i;
        }
    }
    return limit;
}

static void start_history_thumbnails(void)
{
    unsigned int hcnt = history_count();
    unsigned int limit = history_thumb_limit;
    if (hcnt == 0) return;
    if (limit > hcnt) limit = hcnt;
    if (limit > ONLINE_VIDEO_CAPACITY) limit = ONLINE_VIDEO_CAPACITY;

    if (history_thread < 0) {
        history_worker_state = 0;
        history_thread = create_bg_worker_thread("VitaTubeHistThumb", history_worker,
                                                 176, 128 * 1024);
        if (history_thread >= 0) {
            sceKernelStartThread(history_thread, 0, NULL);
        }
    }
    if (history_worker_state == 0) {
        unsigned int next_idx = advance_uncached_history_index(0, limit);
        if (next_idx < limit) {
            history_thumbnail_index = next_idx;
            history_worker_state = 3;
        }
    }
}

static void update_history_loading(void)
{
    int need_hist_thumbs = (keyboard_active && keyboard_target == 0) ||
                           (active_view == 4 && !search_results_active &&
                            !channel_view_active && !player_active);
    if (!need_hist_thumbs) {
        if (history_worker_state == 3 || history_worker_state == 4 || history_worker_state == 5) {
            history_worker_state = 0;
        }
        return;
    }

    unsigned int hcnt = history_count();
    unsigned int limit = history_thumb_limit;
    if (limit > hcnt) limit = hcnt;
    if (limit > ONLINE_VIDEO_CAPACITY) limit = ONLINE_VIDEO_CAPACITY;

    if (history_worker_state == 4) {
        if (!can_upload_thumbnail_this_frame(&history_decoded_stage)) {
            return;
        }
        if (history_thumbnail_index < ONLINE_VIDEO_CAPACITY) {
            if (history_thumbnails[history_thumbnail_index]) {
                vita2d_wait_rendering_done();
                vita2d_free_texture(history_thumbnails[history_thumbnail_index]);
                history_thumbnails[history_thumbnail_index] = NULL;
            }
            const YoutubeVideo *hv = history_get(history_thumbnail_index);
            if (hv) {
                snprintf(history_thumb_ids[history_thumbnail_index],
                         sizeof(history_thumb_ids[0]), "%s", hv->id);
            }
            history_thumbnails[history_thumbnail_index] =
                upload_staged_or_raw_thumbnail(&history_decoded_stage,
                                               history_thumbnail_buffer, history_thumbnail_bytes);
        }
        unsigned int next_idx = advance_uncached_history_index(history_thumbnail_index + 1, limit);
        history_thumbnail_index = next_idx;
        history_worker_state = (next_idx < limit) ? 3 : 0;
    } else if (history_worker_state == 5) {
        stage_free_decoded(&history_decoded_stage);
        unsigned int next_idx = advance_uncached_history_index(history_thumbnail_index + 1, limit);
        history_thumbnail_index = next_idx;
        history_worker_state = (next_idx < limit) ? 3 : 0;
    }
}

static int watch_ping_worker(SceSize args, void *arg)
{
    (void)args;
    (void)arg;
    /* Volcar persistencia diferida (history.dat + watched_ids.txt) en Nucleo 2 sin bloquear GXM */
    youtube_flush_persistence();
    if (s_ping_job_ws.valid) {
        innertube_watch_ping(youtube_auth_session(), &s_ping_job_ws,
                             s_ping_job_start_sec, s_ping_job_end_sec, s_ping_job_final);
    }
    s_ping_busy = 0;
    return 0;
}

static void trigger_watch_ping(unsigned int start_sec, unsigned int end_sec, int is_final)
{
    if (!s_watch_session.valid && !is_final) return;
    if (s_ping_busy) {
        if (!is_final) return;
        /* En el ping final al salir/cambiar, esperar brevemente al hilo anterior para no perder el tiempo visto */
        if (s_ping_thread >= 0) {
            SceUInt timeout = 2500000;
            sceKernelWaitThreadEnd(s_ping_thread, NULL, &timeout);
        }
        if (s_ping_busy) return;
    }
    if (s_ping_thread >= 0) {
        sceKernelWaitThreadEnd(s_ping_thread, NULL, NULL);
        sceKernelDeleteThread(s_ping_thread);
        s_ping_thread = -1;
    }

    s_ping_job_ws = s_watch_session;
    s_ping_job_start_sec = start_sec;
    s_ping_job_end_sec = end_sec;
    s_ping_job_final = is_final;
    s_ping_busy = 1;

    /* Actualizar el estado en el hilo principal para que el proximo st= sea coherente */
    if (s_watch_session.valid) {
        s_watch_session.playback_sent = 1;
        s_watch_session.last_reported_sec = end_sec;
    }

    s_ping_thread = create_bg_worker_thread("VitaTubeWatchPing", watch_ping_worker,
                                            176, 128 * 1024);
    if (s_ping_thread >= 0) {
        if (sceKernelStartThread(s_ping_thread, 0, NULL) < 0) {
            sceKernelDeleteThread(s_ping_thread);
            s_ping_thread = -1;
            s_ping_busy = 0;
        }
    } else {
        s_ping_busy = 0;
    }
}

static void complete_short_watch_once(unsigned int final_sec)
{
    if (!s_watch_has_video || !s_watch_session.is_short || s_watch_short_completed) return;

    unsigned int et = (s_watch_session.length_sec > 0) ? s_watch_session.length_sec : final_sec;
    if (et == 0) et = s_watch_max_sec;

    if (!s_watch_marked_local && s_watch_current_video.id[0]) {
        history_add(&s_watch_current_video);
        youtube_mark_video_watched(s_watch_current_video.id);
        s_watch_marked_local = 1;
    }
    if (s_watch_session.valid && et > 0) {
        unsigned int st = s_watch_seg_start_sec;
        if (st > et) st = et;
        trigger_watch_ping(st, et, 1);
    } else if (s_watch_marked_local) {
        trigger_watch_ping(0, 0, 1);
    }
    s_watch_short_completed = 1;
}

static void flush_watch_progress(void)
{
    if (!s_watch_has_video) return;

    /* Si este Short ya se vio completo una vez y entro en bucle, no reenviar nada mas */
    if (!s_watch_short_completed) {
        unsigned int real_watched = s_watch_playing_frames / 60;
        int is_live_now = (player_video_is_live || s_watch_session.is_live) ? 1 : 0;
        unsigned int cur_sec = is_live_now
            ? real_watched
            : (unsigned int)(video_player_get_current_time() / 1000);
        if (!is_live_now && cur_sec == 0 && s_watch_last_pos_sec > 0) {
            cur_sec = s_watch_last_pos_sec;
        }
        if (!is_live_now && s_watch_session.length_sec > 0 && cur_sec > s_watch_session.length_sec) {
            cur_sec = s_watch_session.length_sec;
        }

        unsigned int min_thresh = s_watch_session.is_short ? 3 : 5;
        if (!is_live_now && s_watch_session.length_sec > 0 && s_watch_session.length_sec < min_thresh) {
            min_thresh = 2;
        }

        if (real_watched >= min_thresh) {
            if (!s_watch_marked_local && s_watch_current_video.id[0]) {
                history_add(&s_watch_current_video);
                youtube_mark_video_watched(s_watch_current_video.id);
                s_watch_marked_local = 1;
            }
            if (s_watch_session.valid) {
                unsigned int st = s_watch_seg_start_sec;
                unsigned int et = cur_sec;
                if (et == 0 && real_watched > 0) et = real_watched;
                if (st > et) st = et;
                trigger_watch_ping(st, et, 1);
            } else if (s_watch_marked_local) {
                trigger_watch_ping(0, 0, 1);
            }
        }
    }

    s_watch_has_video = 0;
    s_watch_marked_local = 0;
    s_watch_max_sec = 0;
    s_watch_last_ping_sec = 0;
    s_watch_playing_frames = 0;
    s_watch_seg_start_sec = 0;
    s_watch_last_pos_sec = 0;
    s_watch_short_completed = 0;
    memset(&s_watch_session, 0, sizeof(s_watch_session));
}

static int shorts_prefetch_worker(SceSize args, void *arg)
{
    (void)args;
    (void)arg;
    int cnt = youtube_more_shorts(shorts_prefetch_buf, 20);
    shorts_prefetch_count = (cnt > 0) ? (unsigned int)cnt : 0;
    shorts_prefetch_state = 2;
    return 0;
}

static int home_more_worker(SceSize args, void *arg)
{
    (void)args;
    (void)arg;
    int cnt = youtube_more_home(home_more_buf, 20);
    home_more_count = (cnt > 0) ? (unsigned int)cnt : 0;
    home_more_state = 2;
    return 0;
}

static void start_home_more_request(void)
{
    if (home_more_state == 1) return;
    if (home_more_thread >= 0) {
        sceKernelWaitThreadEnd(home_more_thread, NULL, NULL);
        sceKernelDeleteThread(home_more_thread);
        home_more_thread = -1;
    }
    home_more_count = 0;
    home_more_state = 1;
    home_more_thread = create_bg_worker_thread("VitaTubeHomeMore", home_more_worker,
                                               175, 256 * 1024);
    if (home_more_thread >= 0) {
        if (sceKernelStartThread(home_more_thread, 0, NULL) < 0) {
            sceKernelDeleteThread(home_more_thread);
            home_more_thread = -1;
            home_more_state = 0;
        }
    } else {
        home_more_state = 0;
    }
}

static void start_shorts_prefetch(void)
{
    if (shorts_prefetch_state == 1) return;
    if (shorts_prefetch_thread >= 0) {
        sceKernelWaitThreadEnd(shorts_prefetch_thread, NULL, NULL);
        sceKernelDeleteThread(shorts_prefetch_thread);
        shorts_prefetch_thread = -1;
    }
    if (home_more_thread >= 0) {
        sceKernelWaitThreadEnd(home_more_thread, NULL, NULL);
        sceKernelDeleteThread(home_more_thread);
        home_more_thread = -1;
    }
    shorts_prefetch_count = 0;
    shorts_prefetch_state = 1;
    shorts_prefetch_thread = create_bg_worker_thread("VitaTubeShortsPrefetch", shorts_prefetch_worker,
                                                     175, 256 * 1024);
    if (shorts_prefetch_thread >= 0) {
        if (sceKernelStartThread(shorts_prefetch_thread, 0, NULL) < 0) {
            sceKernelDeleteThread(shorts_prefetch_thread);
            shorts_prefetch_thread = -1;
            shorts_prefetch_state = 0;
        }
    } else {
        shorts_prefetch_state = 0;
    }
}

static int shorts_meta_worker(SceSize args, void *arg)
{
    (void)args;
    (void)arg;
    char ch_buf[64] = {0};
    char av_url[512] = {0};
    YoutubeComment temp_comments[12];
    memset(temp_comments, 0, sizeof(temp_comments));
    shorts_meta_avatar_bytes = 0;
    int fetch_comments = (shorts_meta_want_comments || player_show_comments || shorts_show_comments) ? 1 : 0;

    /* Preparar sesion de seguimiento solo si aun no fue inicializada para este video */
    if (!s_watch_staged_session.valid ||
        strcmp(s_watch_staged_session.video_id, shorts_meta_video_id) != 0) {
        innertube_watch_init(youtube_auth_session(), shorts_meta_video_id, shorts_meta_is_short,
                             i18n_get_hl(), youtube_region(), &s_watch_staged_session);
    }

    int cnt = youtube_get_comments(shorts_meta_video_id,
                                   ch_buf, sizeof(ch_buf),
                                   av_url, sizeof(av_url),
                                   fetch_comments ? temp_comments : NULL,
                                   fetch_comments ? 12 : 0);
    YoutubeChannelBrief brief;
    memset(&brief, 0, sizeof(brief));
    youtube_get_last_video_channel(&brief);
    player_channel_brief = brief;
    if (ch_buf[0] != '\0') {
        snprintf(shorts_meta_channel, sizeof(shorts_meta_channel), "%s", ch_buf);
    }
    const char *best_av = (brief.avatar_url[0] != '\0') ? brief.avatar_url : av_url;
    if (best_av[0] != '\0' && !player_author_avatar_tex) {
        snprintf(shorts_meta_avatar_url, sizeof(shorts_meta_avatar_url), "%s", best_av);
        int abytes = http_get_binary(best_av, shorts_meta_avatar_buf, sizeof(shorts_meta_avatar_buf));
        if (abytes > 64) {
            stage_decode_jpeg_on_worker(shorts_meta_avatar_buf, abytes, 256, 256,
                                        &shorts_avatar_decoded_stage, NULL);
            shorts_meta_avatar_bytes = abytes;
        }
    }
    if (fetch_comments && cnt > 0) {
        for (int i = 0; i < cnt && i < 12; i++) {
            shorts_comments[i] = temp_comments[i];
        }
        shorts_comment_count = (unsigned int)cnt;
    }
    shorts_meta_state = 2;
    return 0;
}

static void start_shorts_meta_request(const char *video_id)
{
    if (!video_id || !video_id[0]) return;
    int need_comments = (player_show_comments || shorts_show_comments) ? 1 : 0;
    /* No bloquear la UI esperando el hilo del Short anterior: diferirlo a update_player() */
    if (shorts_meta_thread >= 0 && shorts_meta_state == 1) {
        if (need_comments) shorts_meta_want_comments = 1;
        snprintf(shorts_meta_pending_id, sizeof(shorts_meta_pending_id), "%s", video_id);
        return;
    }
    shorts_meta_pending_id[0] = '\0';
    shorts_meta_want_comments = need_comments;
    if (shorts_meta_thread >= 0) {
        sceKernelWaitThreadEnd(shorts_meta_thread, NULL, NULL);
        sceKernelDeleteThread(shorts_meta_thread);
        shorts_meta_thread = -1;
    }
    snprintf(shorts_meta_video_id, sizeof(shorts_meta_video_id), "%s", video_id);
    shorts_meta_is_short = ((active_view == 1 && !player_active) || channel_shorts_active) ? 1 : 0;
    shorts_meta_channel[0] = '\0';
    shorts_meta_avatar_url[0] = '\0';
    shorts_meta_avatar_bytes = 0;
    if (need_comments) {
        shorts_comment_count = 0;
    }
    shorts_meta_state = 1;
    shorts_meta_thread = create_bg_worker_thread("VitaTubeShortsMeta", shorts_meta_worker,
                                                 178, 256 * 1024);
    if (shorts_meta_thread >= 0) {
        if (sceKernelStartThread(shorts_meta_thread, 0, NULL) < 0) {
            sceKernelDeleteThread(shorts_meta_thread);
            shorts_meta_thread = -1;
            shorts_meta_state = 0;
        }
    } else {
        shorts_meta_state = 0;
    }
}

static int player_worker(SceSize args, void *arg)
{
    (void)args;
    (void)arg;
    int res = youtube_get_stream_urls(player_video_id,
                                      player_url, sizeof(player_url),
                                      player_audio_url, sizeof(player_audio_url));
    if (res == 0 && player_url[0] != '\0') {
        player_quality = youtube_max_quality();
        player_state = 2;
    } else {
        player_state = -1;
    }
    return 0;
}

static void queue_deferred_shorts_meta(const char *video_id, unsigned int defer_frames)
{
    if (!video_id || !video_id[0]) return;
    snprintf(shorts_meta_pending_id, sizeof(shorts_meta_pending_id), "%s", video_id);
    shorts_meta_defer_frames = (defer_frames < 600) ? 600 : defer_frames;
    shorts_meta_settle_frames = 180;
    shorts_meta_want_comments = 0;
    memset(&s_watch_staged_session, 0, sizeof(s_watch_staged_session));
    shorts_meta_channel[0] = '\0';
    shorts_meta_avatar_url[0] = '\0';
    shorts_meta_avatar_bytes = 0;
    shorts_comment_count = 0;
}
static void free_author_avatar_texture(void)
{
    if (player_author_avatar_tex) {
        vita2d_wait_rendering_done();
        vita2d_free_texture(player_author_avatar_tex);
        player_author_avatar_tex = NULL;
    }
}

static void free_user_avatar_texture(void)
{
    if (user_avatar_tex) {
        vita2d_wait_rendering_done();
        vita2d_free_texture(user_avatar_tex);
        user_avatar_tex = NULL;
    }
    user_account_name[0] = '\0';
    s_phone_ui_dirty = 1;
}

static int user_avatar_worker(SceSize args, void *arg)
{
    (void)args;
    (void)arg;
    char acc_name[64] = {0};
    char acc_av_url[512] = {0};
    user_avatar_bytes = 0;

    if (youtube_fetch_account_profile(acc_name, sizeof(acc_name),
                                      acc_av_url, sizeof(acc_av_url)) == 0) {
        if (acc_name[0] != '\0') {
            snprintf(user_account_name, sizeof(user_account_name), "%s", acc_name);
        }
        if (acc_av_url[0] != '\0') {
            int bytes = http_get_binary(acc_av_url, user_avatar_buf, sizeof(user_avatar_buf));
            if (bytes > 64) {
                stage_decode_jpeg_on_worker(user_avatar_buf, bytes, 128, 128,
                                            &user_avatar_decoded_stage, NULL);
                user_avatar_bytes = bytes;
                user_avatar_state = 2;
                return 0;
            }
        }
    }
    user_avatar_state = -1;
    return 0;
}

static void start_user_avatar_request(void)
{
    if (!youtube_is_logged_in()) return;
    if (user_avatar_state == 1) return;
    if (user_avatar_thread >= 0) {
        sceKernelWaitThreadEnd(user_avatar_thread, NULL, NULL);
        sceKernelDeleteThread(user_avatar_thread);
        user_avatar_thread = -1;
    }
    user_avatar_state = 1;
    user_avatar_bytes = 0;
    user_avatar_thread = create_bg_worker_thread("VitaTubeUserAv", user_avatar_worker,
                                                 180, 128 * 1024);
    if (user_avatar_thread >= 0) {
        if (sceKernelStartThread(user_avatar_thread, 0, NULL) < 0) {
            sceKernelDeleteThread(user_avatar_thread);
            user_avatar_thread = -1;
            user_avatar_state = 0;
        }
    } else {
        user_avatar_state = 0;
    }
}

static YoutubeVideo *active_shorts_list(void)
{
    return channel_shorts_active ? channel_page.shorts : online_videos;
}

static vita2d_texture **active_shorts_thumbs(void)
{
    return channel_shorts_active ? channel_short_thumbs : online_thumbnails;
}

static unsigned int active_shorts_count(void)
{
    return channel_shorts_active ? channel_page.shorts_count : online_video_count;
}

static void start_short_playback(unsigned int idx)
{
    unsigned int total_sh = active_shorts_count();
    YoutubeVideo *list_sh = active_shorts_list();
    if (idx >= total_sh || !list_sh) return;
    YoutubeVideo *v = &list_sh[idx];

    /* Reportar el tiempo exacto visto del Short anterior antes de cambiar */
    flush_watch_progress();

    shorts_index = idx;
    shorts_playing_index = (int)idx;
    shorts_auto_advance_pending = 0;
    shorts_show_comments = 0;
    shorts_comment_scroll = 0;
    shorts_comment_count = 0;
    shorts_meta_state = 0;

    s_watch_current_video = *v;
    s_watch_has_video = 1;
    s_watch_marked_local = 0;
    s_watch_max_sec = 0;
    s_watch_last_ping_sec = 0;
    s_watch_playing_frames = 0;
    s_watch_seg_start_sec = 0;
    s_watch_last_pos_sec = 0;
    s_watch_short_completed = 0;
    memset(&s_watch_session, 0, sizeof(s_watch_session));
    s_watch_session.is_short = 1;

    video_player_close();
    video_player_set_loop(1);
    free_author_avatar_texture();
    trim_inactive_cdram_textures(1);

    if (player_thread >= 0) {
        player_state = -2;
        sceKernelWaitThreadEnd(player_thread, NULL, NULL);
        sceKernelDeleteThread(player_thread);
        player_thread = -1;
    }

    snprintf(player_video_id, sizeof(player_video_id), "%s", v->id);
    snprintf(player_video_title, sizeof(player_video_title), "%s", v->title);
    snprintf(player_video_author, sizeof(player_video_author), "%s", v->channel);
    /* No fijar el placeholder 45s como duracion definitiva para que s_watch_session.length_sec la reemplace */
    player_video_duration = (v->duration > 0 && v->duration != 45) ? v->duration : 0;
    player_video_views = v->views > 0 ? v->views : 37200;
    player_video_is_live = 0;

    player_is_subscribed = youtube_is_channel_subscribed(player_video_author);
    player_like_state = youtube_get_video_rating(player_video_id);
    player_show_channel_card = 0;
    player_channel_card_btn = 0;
    memset(&player_channel_brief, 0, sizeof(player_channel_brief));
    s_phone_ui_dirty = 1;

    /* En Shorts no activamos player_active de pantalla completa; se dibuja en el marco 9:16 de Shorts */
    player_active = 0;

    /* Diferir /next + avatar + tracking hasta renderizar el primer cuadro GXM del Short */
    queue_deferred_shorts_meta(player_video_id, 150);

    /* Precargar silenciosamente mas Shorts en segundo plano solo en el feed general (nunca dentro de un canal) */
    if (!channel_shorts_active && online_video_count <= idx + 6) {
        start_shorts_prefetch();
    }

    player_url[0] = '\0';
    player_audio_url[0] = '\0';
    player_error_msg[0] = '\0';
    player_quality = youtube_max_quality();
    player_state = 1;

    player_thread = create_bg_worker_thread("VitaTubeStreams", player_worker,
                                            164, 256 * 1024);
    if (player_thread < 0 || sceKernelStartThread(player_thread, 0, NULL) < 0) {
        if (player_thread >= 0) {
            sceKernelDeleteThread(player_thread);
            player_thread = -1;
        }
        player_state = -1;
    }
}

static void refresh_player_quality_list(void)
{
    player_quality_opt_count = http_get_available_qualities(player_quality_opts, HTTP_MAX_QUALITIES);
    if (player_quality_opt_count <= 0) {
        static const unsigned int def_h[] = { 720, 480, 360, 240, 144 };
        player_quality_opt_count = 5;
        for (int i = 0; i < 5; i++) {
            player_quality_opts[i].height = def_h[i];
            player_quality_opts[i].fps = 30;
            snprintf(player_quality_opts[i].label, sizeof(player_quality_opts[i].label), "%up", def_h[i]);
        }
    }

    unsigned int cur_h = youtube_max_quality();
    unsigned int cur_fps = youtube_preferred_fps();
    http_get_active_quality(&cur_h, &cur_fps);

    player_quality_cursor = 0;
    for (int i = 0; i < player_quality_opt_count; i++) {
        if (player_quality_opts[i].height == cur_h &&
            ((cur_fps >= 45 && player_quality_opts[i].fps >= 45) ||
             (cur_fps < 45 && player_quality_opts[i].fps < 45))) {
            player_quality_cursor = i;
            return;
        }
    }
    for (int i = 0; i < player_quality_opt_count; i++) {
        if (player_quality_opts[i].height == cur_h) {
            player_quality_cursor = i;
            return;
        }
    }
}

static void player_switch_quality_ex(unsigned int new_q, unsigned int new_fps)
{
    if (player_video_id[0] == '\0') return;
    youtube_set_max_quality(new_q);
    youtube_set_preferred_fps(new_fps);
    player_quality = new_q;
    player_resume_ms = 0; /* Reiniciar al inicio de la nueva calidad sin provocar cuelgue por seek en datos no descargados */

    video_player_close();

    if (player_thread >= 0) {
        player_state = -2;
        sceKernelWaitThreadEnd(player_thread, NULL, NULL);
        sceKernelDeleteThread(player_thread);
        player_thread = -1;
    }

    player_error_msg[0] = 0;
    player_overlay_timer = 240;

    /* Si ya tenemos la URL maestra HLS de este video, cambiar variante al instante sin repetir /player */
    if (player_url[0] != '\0' && player_audio_url[0] == '\0' &&
        (strstr(player_url, ".m3u8") != NULL ||
         strstr(player_url, "/hls_variant/") != NULL ||
         strstr(player_url, "/hls_playlist/") != NULL ||
         strstr(player_url, "/hls_manifest/") != NULL)) {
        player_state = 0;
        video_player_set_video_id(player_video_id);
        if (video_player_open_av(player_url, NULL) >= 0) {
            video_player_set_volume(player_volume);
            player_overlay_timer = 180;
            return;
        }
    }

    player_url[0] = 0;
    player_audio_url[0] = 0;
    player_state = 1;

    player_thread = create_bg_worker_thread("VitaTubeStreams", player_worker,
                                            164, 256 * 1024);
    if (player_thread < 0 ||
        sceKernelStartThread(player_thread, 0, NULL) < 0) {
        if (player_thread >= 0) {
            sceKernelDeleteThread(player_thread);
            player_thread = -1;
        }
        player_state = -1;
    }
}

static void player_switch_quality(unsigned int new_q)
{
    player_switch_quality_ex(new_q, youtube_preferred_fps());
}

static int subtitle_worker(SceSize args, void *arg)
{
    (void)args;
    (void)arg;
    YoutubeSubtitleCue *cues = (YoutubeSubtitleCue *)calloc(YOUTUBE_MAX_SUBTITLE_CUES, sizeof(YoutubeSubtitleCue));
    if (!cues) {
        sub_worker_cue_count = 0;
        sub_worker_state = -1;
        return 0;
    }
    int cnt = youtube_fetch_subtitles(sub_req_url, cues, YOUTUBE_MAX_SUBTITLE_CUES);
    if (cnt > 0) {
        sub_worker_cues = cues;
        sub_worker_cue_count = (unsigned int)cnt;
        sub_worker_state = 2;
    } else {
        free(cues);
        sub_worker_cues = NULL;
        sub_worker_cue_count = 0;
        sub_worker_state = -1;
    }
    return 0;
}

static void stop_subtitle_worker(void)
{
    if (sub_thread >= 0) {
        sceKernelWaitThreadEnd(sub_thread, NULL, NULL);
        sceKernelDeleteThread(sub_thread);
        sub_thread = -1;
    }
    if (sub_worker_cues) {
        free(sub_worker_cues);
        sub_worker_cues = NULL;
    }
    sub_worker_cue_count = 0;
    sub_worker_state = 0;
}

static void clear_player_subtitles(void)
{
    stop_subtitle_worker();
    if (player_sub_cues) {
        free(player_sub_cues);
        player_sub_cues = NULL;
    }
    player_sub_cue_count = 0;
    player_sub_active_idx = -1;
    s_sub_layout_cue = NULL;
    s_sub_layout_src[0] = '\0';
    s_sub_layout_count = 0;
    snprintf(player_sub_active_label, sizeof(player_sub_active_label), "Desactivados");
    player_sub_track_count = 0;
    player_sub_cursor = 0;
    player_sub_scroll = 0;
}

static void refresh_player_audio_list(void)
{
    player_audio_opt_count = http_get_available_audio_tracks(player_audio_opts, HTTP_MAX_AUDIO_TRACKS);
    player_audio_cursor = 0;
    player_audio_scroll = 0;
    char act_id[64] = {0};
    char act_lbl[64] = {0};
    if (http_get_active_audio_track(act_id, sizeof(act_id), act_lbl, sizeof(act_lbl))) {
        for (int i = 0; i < player_audio_opt_count; i++) {
            if (strcmp(player_audio_opts[i].id, act_id) == 0) {
                player_audio_cursor = i;
                if (player_audio_cursor >= 7) {
                    player_audio_scroll = player_audio_cursor - 6;
                }
                break;
            }
        }
    }
}

static void refresh_player_sub_list(void)
{
    player_sub_track_count = youtube_get_caption_tracks(player_sub_tracks, YOUTUBE_MAX_CAPTION_TRACKS);
    if (player_sub_active_idx >= player_sub_track_count) {
        player_sub_active_idx = -1;
    }
    player_sub_cursor = (player_sub_active_idx >= 0) ? (player_sub_active_idx + 1) : 0;
    player_sub_scroll = (player_sub_cursor >= 7) ? (player_sub_cursor - 6) : 0;
}

static void start_subtitle_load(int track_idx)
{
    stop_subtitle_worker();
    if (player_sub_cues) {
        free(player_sub_cues);
        player_sub_cues = NULL;
    }
    player_sub_cue_count = 0;

    if (track_idx < 0 || track_idx >= player_sub_track_count) {
        player_sub_active_idx = -1;
        snprintf(player_sub_active_label, sizeof(player_sub_active_label), "Desactivados");
        return;
    }

    player_sub_active_idx = track_idx;
    snprintf(player_sub_active_label, sizeof(player_sub_active_label), "%s",
             player_sub_tracks[track_idx].label);
    snprintf(sub_req_url, sizeof(sub_req_url), "%s", player_sub_tracks[track_idx].base_url);
    snprintf(sub_req_video_id, sizeof(sub_req_video_id), "%s", player_video_id);
    sub_worker_state = 1;

    sub_thread = create_bg_worker_thread("VitaTubeSubsCC", subtitle_worker,
                                         170, 128 * 1024);
    if (sub_thread < 0 || sceKernelStartThread(sub_thread, 0, NULL) < 0) {
        if (sub_thread >= 0) {
            sceKernelDeleteThread(sub_thread);
            sub_thread = -1;
        }
        sub_worker_state = 0;
        player_sub_active_idx = -1;
        snprintf(player_sub_active_label, sizeof(player_sub_active_label), "Error al cargar");
    }
}

static void player_switch_audio_track(const char *track_id)
{
    if (player_video_id[0] == '\0') return;
    http_set_preferred_audio_track(track_id ? track_id : "");
    player_resume_ms = 0;

    video_player_close();

    if (player_thread >= 0) {
        player_state = -2;
        sceKernelWaitThreadEnd(player_thread, NULL, NULL);
        sceKernelDeleteThread(player_thread);
        player_thread = -1;
    }

    player_error_msg[0] = 0;
    player_overlay_timer = 240;

    /* Si ya tenemos la URL maestra HLS de este video, cambiar pista de audio al instante desde cache RAM */
    if (player_url[0] != '\0' && player_audio_url[0] == '\0' &&
        (strstr(player_url, ".m3u8") != NULL ||
         strstr(player_url, "/hls_variant/") != NULL ||
         strstr(player_url, "/hls_playlist/") != NULL ||
         strstr(player_url, "/hls_manifest/") != NULL)) {
        player_state = 0;
        video_player_set_video_id(player_video_id);
        if (video_player_open_av(player_url, NULL) >= 0) {
            video_player_set_volume(player_volume);
            player_overlay_timer = 180;
            return;
        }
    }

    player_url[0] = 0;
    player_audio_url[0] = 0;
    player_state = 1;

    player_thread = create_bg_worker_thread("VitaTubeStreams", player_worker,
                                            164, 256 * 1024);
    if (player_thread < 0 ||
        sceKernelStartThread(player_thread, 0, NULL) < 0) {
        if (player_thread >= 0) {
            sceKernelDeleteThread(player_thread);
            player_thread = -1;
        }
        player_state = -1;
    }
}

static void open_player_for_video(const YoutubeVideo *video)
{
    if (!video) return;

    /* Reportar el tiempo exacto visto del video anterior antes de abrir otro */
    flush_watch_progress();

    s_watch_current_video = *video;
    s_watch_has_video = 1;
    s_watch_marked_local = 0;
    s_watch_max_sec = 0;
    s_watch_last_ping_sec = 0;
    s_watch_playing_frames = 0;
    s_watch_seg_start_sec = 0;
    s_watch_last_pos_sec = 0;
    s_watch_short_completed = 0;
    memset(&s_watch_session, 0, sizeof(s_watch_session));
    s_watch_session.is_short = 0;
    s_watch_session.is_live = (video->is_live || video->duration == 0) ? 1 : 0;

    video_player_close();
    video_player_set_loop(0);
    trim_inactive_cdram_textures(1);

    if (player_thread >= 0) {
        player_state = -2;
        sceKernelWaitThreadEnd(player_thread, NULL, NULL);
        sceKernelDeleteThread(player_thread);
        player_thread = -1;
    }

    strncpy(player_video_id, video->id, sizeof(player_video_id) - 1);
    player_video_id[sizeof(player_video_id) - 1] = 0;
    strncpy(player_video_title, video->title, sizeof(player_video_title) - 1);
    player_video_title[sizeof(player_video_title) - 1] = 0;
    strncpy(player_video_author, video->channel, sizeof(player_video_author) - 1);
    player_video_author[sizeof(player_video_author) - 1] = 0;
    strncpy(player_video_published, video->published, sizeof(player_video_published) - 1);
    player_video_published[sizeof(player_video_published) - 1] = 0;
    player_video_duration = video->duration;
    player_video_views = video->views;
    player_video_is_live = (video->is_live || video->duration == 0);

    player_is_subscribed = youtube_is_channel_subscribed(player_video_author);
    player_like_state = youtube_get_video_rating(player_video_id);

    /* En los directos, solicitar 480p 30fps por defecto para máxima fluidez y evitar lag */
    if (player_video_is_live) {
        youtube_set_max_quality(480);
        youtube_set_preferred_fps(30);
    }
    http_clear_available_qualities();
    http_clear_available_audio_tracks();
    http_set_preferred_audio_track("");
    youtube_clear_caption_tracks();
    clear_player_subtitles();

    player_url[0] = 0;
    player_audio_url[0] = 0;
    player_error_msg[0] = 0;
    player_quality = youtube_max_quality();
    player_state = 1;
    player_active = 1;
    player_fullscreen = 1;
    player_overlay_timer = 240;
    player_side_tab = 0;
    player_focus_section = PLAYER_FOCUS_CONTROLS;
    player_focus_btn = PLAYER_BTN_PLAY;
    player_carousel_idx = 0;
    player_carousel_scroll = 0.0f;
    player_show_desc = 0;
    player_show_comments = 0;
    player_show_channel_card = 0;
    player_channel_card_btn = 0;
    memset(&player_channel_brief, 0, sizeof(player_channel_brief));
    shorts_comment_scroll = 0;
    player_show_settings = 0;
    player_settings_selected = 0;
    player_show_quality_list = 0;
    player_quality_cursor = 0;
    player_quality_opt_count = 0;
    player_show_audio_list = 0;
    player_audio_cursor = 0;
    player_audio_scroll = 0;
    player_audio_opt_count = 0;
    player_show_sub_list = 0;
    player_sub_cursor = 0;
    player_sub_scroll = 0;
    player_resume_ms = 0;

    free_author_avatar_texture();
    /* Diferir /next + avatar + tracking hasta el primer cuadro GXM para dar 100% de Wi-Fi al arranque */
    queue_deferred_shorts_meta(player_video_id, 180);

    /* Cargar videos relacionados inmediatamente desde los disponibles en linea */
    player_related_count = 0;
    for (unsigned int o = 0; o < online_video_count && player_related_count < 10; ++o) {
        if (strcmp(online_videos[o].id, video->id) != 0) {
            player_related_videos[player_related_count] = online_videos[o];
            player_related_count++;
        }
    }

    player_thread = create_bg_worker_thread("VitaTubeStreams", player_worker,
                                            164, 256 * 1024);
    if (player_thread < 0 ||
        sceKernelStartThread(player_thread, 0, NULL) < 0) {
        if (player_thread >= 0) {
            sceKernelDeleteThread(player_thread);
            player_thread = -1;
        }
        player_state = -1;
    }
}

static void update_player(void)
{
    if (!s_ping_busy && s_ping_thread >= 0) {
        sceKernelWaitThreadEnd(s_ping_thread, NULL, NULL);
        sceKernelDeleteThread(s_ping_thread);
        s_ping_thread = -1;
    }
    if (home_more_state == 2 && home_more_thread >= 0) {
        sceKernelWaitThreadEnd(home_more_thread, NULL, NULL);
        sceKernelDeleteThread(home_more_thread);
        home_more_thread = -1;
    }
    if (user_avatar_state == 2 || user_avatar_state == -1) {
        int u_st = user_avatar_state;
        user_avatar_state = 0;
        if (user_avatar_thread >= 0) {
            sceKernelWaitThreadEnd(user_avatar_thread, NULL, NULL);
            sceKernelDeleteThread(user_avatar_thread);
            user_avatar_thread = -1;
        }
        if (u_st == 2 && user_avatar_bytes > 64) {
            if (user_avatar_tex) {
                vita2d_wait_rendering_done();
                vita2d_free_texture(user_avatar_tex);
                user_avatar_tex = NULL;
            }
            user_avatar_tex = upload_staged_or_raw_thumbnail(
                &user_avatar_decoded_stage, user_avatar_buf, user_avatar_bytes);
            user_avatar_bytes = 0;
            s_phone_ui_dirty = 1;
        } else {
            stage_free_decoded(&user_avatar_decoded_stage);
        }
    }

    /* Incorporar silenciosamente los nuevos Shorts precargados en segundo plano sin reiniciar la vista */
    if (shorts_prefetch_state == 2) {
        shorts_prefetch_state = 0;
        if (shorts_prefetch_thread >= 0) {
            sceKernelWaitThreadEnd(shorts_prefetch_thread, NULL, NULL);
            sceKernelDeleteThread(shorts_prefetch_thread);
            shorts_prefetch_thread = -1;
        }
        if (active_view == 1 && !search_results_active && shorts_prefetch_count > 0) {
            /* Si la lista esta cerca del limite y ya avanzamos varios Shorts, liberar los primeros */
            if (online_video_count + 10 >= ONLINE_VIDEO_CAPACITY && shorts_index > 10) {
                unsigned int drop = 10;
                int any_sh_drop = 0;
                for (unsigned int i = 0; i < drop; i++) {
                    if (online_thumbnails[i]) { any_sh_drop = 1; break; }
                }
                if (any_sh_drop) vita2d_wait_rendering_done();
                for (unsigned int i = 0; i < drop; i++) {
                    if (online_thumbnails[i]) {
                        vita2d_free_texture(online_thumbnails[i]);
                        online_thumbnails[i] = NULL;
                    }
                }
                for (unsigned int i = drop; i < online_video_count; i++) {
                    online_videos[i - drop] = online_videos[i];
                    online_thumbnails[i - drop] = online_thumbnails[i];
                    online_thumbnails[i] = NULL;
                }
                online_video_count -= drop;
                shorts_index -= drop;
                if (shorts_playing_index >= (int)drop) {
                    shorts_playing_index -= (int)drop;
                }
            }

            unsigned int appended = 0;
            for (unsigned int i = 0; i < shorts_prefetch_count && online_video_count < ONLINE_VIDEO_CAPACITY; i++) {
                int dup = 0;
                for (unsigned int j = 0; j < online_video_count; j++) {
                    if (strcmp(online_videos[j].id, shorts_prefetch_buf[i].id) == 0) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup) {
                    online_videos[online_video_count] = shorts_prefetch_buf[i];
                    online_thumbnails[online_video_count] = NULL;
                    online_video_count++;
                    appended++;
                }
            }
            if (appended > 0) {
                vt_log(VT_LOG_INFO, "[Shorts] Precarga silenciosa: +%u Shorts (total=%u)",
                       appended, online_video_count);
                if (shorts_auto_advance_pending && shorts_index + 1 < online_video_count) {
                    shorts_auto_advance_pending = 0;
                    start_short_playback(shorts_index + 1);
                    status_message = "Siguiente Short";
                }
            } else {
                shorts_auto_advance_pending = 0;
            }
        } else {
            shorts_auto_advance_pending = 0;
        }
    }

    if (sub_worker_state == 2 || sub_worker_state == -1) {
        int res_st = sub_worker_state;
        YoutubeSubtitleCue *ready_cues = sub_worker_cues;
        unsigned int ready_cnt = sub_worker_cue_count;
        sub_worker_cues = NULL;
        sub_worker_cue_count = 0;
        sub_worker_state = 0;
        if (sub_thread >= 0) {
            sceKernelWaitThreadEnd(sub_thread, NULL, NULL);
            sceKernelDeleteThread(sub_thread);
            sub_thread = -1;
        }
        if (res_st == 2 && ready_cues && ready_cnt > 0 &&
            player_active && player_sub_active_idx >= 0 &&
            strcmp(sub_req_video_id, player_video_id) == 0) {
            if (player_sub_cues) free(player_sub_cues);
            player_sub_cues = ready_cues;
            player_sub_cue_count = ready_cnt;
        } else {
            if (ready_cues) free(ready_cues);
            if (res_st == -1 && player_active && player_sub_active_idx >= 0 &&
                strcmp(sub_req_video_id, player_video_id) == 0) {
                player_sub_active_idx = -1;
                snprintf(player_sub_active_label, sizeof(player_sub_active_label), "No disponibles");
            }
        }
    }

    if (shorts_meta_pending_id[0] != '\0' && shorts_meta_state != 1) {
        if (shorts_meta_defer_frames > 0) shorts_meta_defer_frames--;
        int has_frame = video_player_has_frame();
        int rebuf = video_player_is_rebuffering();
        if (has_frame && !rebuf && shorts_meta_settle_frames > 0) {
            shorts_meta_settle_frames--;
        }
        int buffer_comfortable = has_frame && !rebuf &&
                                 (video_player_is_download_complete() ||
                                  shorts_meta_settle_frames == 0);
        int user_opened_panel = (player_show_comments || shorts_show_comments ||
                                 player_show_channel_card || player_show_desc);
        int launch_meta_now = buffer_comfortable ||
                              user_opened_panel ||
                              player_error_msg[0] != '\0' ||
                              (!rebuf && shorts_meta_defer_frames == 0);
        if (launch_meta_now) {
            char next_id[32];
            snprintf(next_id, sizeof(next_id), "%s", shorts_meta_pending_id);
            shorts_meta_pending_id[0] = '\0';
            shorts_meta_defer_frames = 0;
            shorts_meta_settle_frames = 0;
            if (strcmp(next_id, player_video_id) == 0) {
                start_shorts_meta_request(next_id);
            }
        }
    }

    if (shorts_meta_state == 2) {
        shorts_meta_state = 0;
        if (shorts_meta_thread >= 0) {
            sceKernelWaitThreadEnd(shorts_meta_thread, NULL, NULL);
            sceKernelDeleteThread(shorts_meta_thread);
            shorts_meta_thread = -1;
        }
        if (shorts_meta_pending_id[0] != '\0') {
            char next_id[32];
            snprintf(next_id, sizeof(next_id), "%s", shorts_meta_pending_id);
            shorts_meta_pending_id[0] = '\0';
            if (strcmp(next_id, player_video_id) == 0) {
                start_shorts_meta_request(next_id);
            }
        } else if (strcmp(player_video_id, shorts_meta_video_id) == 0) {
            if (strcmp(s_watch_staged_session.video_id, player_video_id) == 0 &&
                (!s_watch_session.valid || strcmp(s_watch_session.video_id, player_video_id) != 0)) {
                s_watch_session = s_watch_staged_session;
                if (s_watch_session.is_live) {
                    player_video_is_live = 1;
                }
                if (s_watch_session.length_sec > 0) {
                    player_video_duration = s_watch_session.length_sec;
                    s_watch_current_video.duration = s_watch_session.length_sec;
                    if (active_view == 1 && shorts_index < online_video_count &&
                        strcmp(online_videos[shorts_index].id, shorts_meta_video_id) == 0) {
                        online_videos[shorts_index].duration = s_watch_session.length_sec;
                    }
                }
                /* Si el Short vino de reel_watch_sequence con titulo generico, actualizar con el real */
                if (s_watch_session.title[0] != '\0') {
                    YoutubeVideo *list_sh = active_shorts_list();
                    unsigned int total_sh = active_shorts_count();
                    if (player_video_title[0] == '\0' || strcmp(player_video_title, "YouTube Short") == 0) {
                        snprintf(player_video_title, sizeof(player_video_title), "%s", s_watch_session.title);
                        snprintf(s_watch_current_video.title, sizeof(s_watch_current_video.title), "%s", s_watch_session.title);
                    }
                    if (list_sh && shorts_index < total_sh &&
                        strcmp(list_sh[shorts_index].id, shorts_meta_video_id) == 0 &&
                        (list_sh[shorts_index].title[0] == '\0' ||
                         strcmp(list_sh[shorts_index].title, "YouTube Short") == 0)) {
                        snprintf(list_sh[shorts_index].title,
                                 sizeof(list_sh[shorts_index].title), "%s", s_watch_session.title);
                    }
                }
                if (shorts_meta_channel[0] == '\0' && s_watch_session.author[0] != '\0') {
                    snprintf(shorts_meta_channel, sizeof(shorts_meta_channel), "%s", s_watch_session.author);
                }
                if (s_watch_session.view_count > 0) {
                    YoutubeVideo *list_sh = active_shorts_list();
                    unsigned int total_sh = active_shorts_count();
                    player_video_views = s_watch_session.view_count;
                    s_watch_current_video.views = s_watch_session.view_count;
                    if (list_sh && shorts_index < total_sh &&
                        strcmp(list_sh[shorts_index].id, shorts_meta_video_id) == 0) {
                        list_sh[shorts_index].views = s_watch_session.view_count;
                    }
                }
            }
            if (shorts_meta_channel[0] != '\0') {
                YoutubeVideo *list_sh = active_shorts_list();
                unsigned int total_sh = active_shorts_count();
                snprintf(player_video_author, sizeof(player_video_author), "%s", shorts_meta_channel);
                snprintf(s_watch_current_video.channel, sizeof(s_watch_current_video.channel), "%s", shorts_meta_channel);
                player_is_subscribed = youtube_is_channel_subscribed(player_video_author);
                if (list_sh && shorts_index < total_sh &&
                    strcmp(list_sh[shorts_index].id, shorts_meta_video_id) == 0) {
                    snprintf(list_sh[shorts_index].channel,
                             sizeof(list_sh[shorts_index].channel), "%s", shorts_meta_channel);
                }
            }
            if (shorts_meta_avatar_bytes > 64) {
                free_author_avatar_texture();
                player_author_avatar_tex = upload_staged_or_raw_thumbnail(
                    &shorts_avatar_decoded_stage,
                    shorts_meta_avatar_buf, shorts_meta_avatar_bytes);
                shorts_meta_avatar_bytes = 0;
            }
        } else {
            stage_free_decoded(&shorts_avatar_decoded_stage);
        }
        s_phone_ui_dirty = 1;
    }

    /* Seguimiento de tiempo real visto para reportar al historial de YouTube solo segun lo visto */
    if (s_watch_has_video && video_player_has_frame() &&
        !(s_watch_session.is_short && s_watch_short_completed) &&
        (player_active || channel_shorts_active || (active_view == 1 && !search_results_active))) {
        VideoPlayerStatus vst = video_player_get_status();
        int is_live_now = (player_video_is_live || s_watch_session.is_live) ? 1 : 0;

        if (vst == VPLAYER_PLAYING) {
            s_watch_playing_frames++;
        }

        if (vst == VPLAYER_PLAYING || vst == VPLAYER_PAUSED) {
            unsigned int real_watched = s_watch_playing_frames / 60;
            unsigned int cur_sec = is_live_now
                ? real_watched
                : (unsigned int)(video_player_get_current_time() / 1000);
            if (!is_live_now && s_watch_session.length_sec > 0 && cur_sec > s_watch_session.length_sec) {
                cur_sec = s_watch_session.length_sec;
            }

            /* En Shorts en bucle: si el tiempo regresa al inicio desde el final o alcanza el ultimo
             * segundo, reportar 1 sola vez como visto completo y no volver a reportar en bucles. */
            if (s_watch_session.is_short && !is_live_now) {
                int looped_back = (s_watch_last_pos_sec >= 3 && cur_sec + 3 < s_watch_last_pos_sec);
                int reached_end = (s_watch_session.length_sec >= 3 &&
                                   real_watched >= 2 &&
                                   cur_sec + 1 >= s_watch_session.length_sec);
                if (looped_back || reached_end) {
                    unsigned int end_mark = (s_watch_session.length_sec > 0)
                        ? s_watch_session.length_sec
                        : (s_watch_max_sec > s_watch_last_pos_sec ? s_watch_max_sec : s_watch_last_pos_sec);
                    complete_short_watch_once(end_mark);
                    goto watch_tracking_done;
                }
            }

            /* Si el usuario adelanto o retrocedio manualmente el video, reiniciar inicio de segmento */
            if (!is_live_now && (cur_sec + 3 < s_watch_last_pos_sec || cur_sec > s_watch_last_pos_sec + 5)) {
                s_watch_seg_start_sec = cur_sec;
                s_watch_last_ping_sec = real_watched;
            }
            s_watch_last_pos_sec = cur_sec;
            if (cur_sec > s_watch_max_sec) {
                s_watch_max_sec = cur_sec;
            }

            unsigned int min_thresh = s_watch_session.is_short ? 3 : 5;
            if (!is_live_now && s_watch_session.length_sec > 0 && s_watch_session.length_sec < min_thresh) {
                min_thresh = 2;
            }
            if (real_watched >= min_thresh) {
                if (!s_watch_marked_local && s_watch_current_video.id[0]) {
                    history_add(&s_watch_current_video);
                    youtube_mark_video_watched(s_watch_current_video.id);
                    s_watch_marked_local = 1;
                }
                if (s_watch_session.valid) {
                    if (!s_watch_session.playback_sent) {
                        unsigned int st = s_watch_seg_start_sec;
                        if (st > cur_sec) st = 0;
                        trigger_watch_ping(st, cur_sec, 0);
                        s_watch_seg_start_sec = cur_sec;
                        s_watch_last_ping_sec = real_watched;
                    } else if (real_watched >= s_watch_last_ping_sec + 15) {
                        unsigned int st = s_watch_seg_start_sec;
                        if (st > cur_sec) st = cur_sec;
                        trigger_watch_ping(st, cur_sec, 0);
                        s_watch_seg_start_sec = cur_sec;
                        s_watch_last_ping_sec = real_watched;
                    }
                }
            }
        } else if (vst == VPLAYER_COMPLETED && !is_live_now) {
            if (s_watch_session.is_short) {
                complete_short_watch_once(s_watch_max_sec);
            } else if (player_active) {
                if (s_watch_session.length_sec > 0) {
                    s_watch_last_pos_sec = s_watch_session.length_sec;
                }
                flush_watch_progress();
            }
        }
    }
watch_tracking_done: ;

    if (player_state == 2) {
        player_state = 0;
        if (player_thread >= 0) {
            sceKernelWaitThreadEnd(player_thread, NULL, NULL);
            sceKernelDeleteThread(player_thread);
            player_thread = -1;
        }
        /* Aplicar de inmediato titulo, autor, duracion y vistas capturados de /player
         * (evita que los Shorts de reel_watch_sequence se queden mostrando "YouTube Short") */
        {
            char pd_title[128] = {0};
            char pd_author[96] = {0};
            unsigned int pd_dur = 0;
            unsigned long pd_views = 0;
            if (youtube_get_last_player_details(player_video_id,
                                                pd_title, sizeof(pd_title),
                                                pd_author, sizeof(pd_author),
                                                &pd_dur, &pd_views)) {
                YoutubeVideo *list_sh = active_shorts_list();
                unsigned int total_sh = active_shorts_count();
                int match_short = (list_sh && shorts_index < total_sh &&
                                   strcmp(list_sh[shorts_index].id, player_video_id) == 0);
                if (pd_title[0] != '\0' &&
                    (player_video_title[0] == '\0' || strcmp(player_video_title, "YouTube Short") == 0)) {
                    snprintf(player_video_title, sizeof(player_video_title), "%s", pd_title);
                    snprintf(s_watch_current_video.title, sizeof(s_watch_current_video.title), "%s", pd_title);
                    if (match_short) {
                        snprintf(list_sh[shorts_index].title, sizeof(list_sh[shorts_index].title), "%s", pd_title);
                    }
                    s_phone_ui_dirty = 1;
                }
                if (pd_author[0] != '\0' &&
                    (player_video_author[0] == '\0' || strcmp(player_video_author, "YouTube Shorts") == 0)) {
                    snprintf(player_video_author, sizeof(player_video_author), "%s", pd_author);
                    snprintf(s_watch_current_video.channel, sizeof(s_watch_current_video.channel), "%s", pd_author);
                    player_is_subscribed = youtube_is_channel_subscribed(player_video_author);
                    if (match_short) {
                        snprintf(list_sh[shorts_index].channel, sizeof(list_sh[shorts_index].channel), "%s", pd_author);
                    }
                    s_phone_ui_dirty = 1;
                }
                if (pd_dur > 0 && (player_video_duration == 0 || player_video_duration == 45)) {
                    player_video_duration = pd_dur;
                    s_watch_current_video.duration = pd_dur;
                    if (match_short) list_sh[shorts_index].duration = pd_dur;
                }
                if (pd_views > 0) {
                    player_video_views = pd_views;
                    s_watch_current_video.views = pd_views;
                    if (match_short) list_sh[shorts_index].views = pd_views;
                }
            }
        }
        player_error_msg[0] = '\0';
        status_message = "Reproduciendo video";
        log_event("player_stream video=%s quality=%up",
                  player_video_id, player_quality);
        video_player_set_video_id(player_video_id);
        if (video_player_open_av(player_url, player_audio_url) < 0) {
            const char *verr = video_player_get_error();
            snprintf(player_error_msg, sizeof(player_error_msg), "%s",
                     (verr && verr[0]) ? verr : "No se pudo abrir el reproductor");
            status_message = player_error_msg;
            player_overlay_timer = 240;
        } else {
            player_resume_ms = 0;
            video_player_set_volume(shorts_muted && (channel_shorts_active || (active_view == 1 && !player_active)) ? 0 : player_volume);
            player_overlay_timer = 180;
        }
    } else if (player_state == -1) {
        if (player_thread >= 0) {
            sceKernelWaitThreadEnd(player_thread, NULL, NULL);
            sceKernelDeleteThread(player_thread);
            player_thread = -1;
        }
        snprintf(player_error_msg, sizeof(player_error_msg), "%s",
                 player_video_is_live
                     ? "No se pudo cargar este directo. Revisa tu conexion o intenta de nuevo."
                     : "No se pudo obtener el stream del video.");
        status_message = player_error_msg;
        log_event("player_stream_failed video=%s", player_video_id);
        player_state = 0;
        player_overlay_timer = 240;
    }

    if ((player_active || (active_view == 1 && !search_results_active)) &&
        player_error_msg[0] == '\0' &&
        video_player_get_status() == VPLAYER_ERROR) {
        const char *verr = video_player_get_error();
        snprintf(player_error_msg, sizeof(player_error_msg), "%s",
                 (verr && verr[0]) ? verr : "Error al cargar o reproducir el video");
        status_message = player_error_msg;
        log_event("player_playback_error video=%s msg=%s", player_video_id, player_error_msg);
        player_overlay_timer = 240;
    }
}

static void update_search_loading(void)
{
    if (!search_results_active && search_thread >= 0 && !search_worker_cancel) {
        cancel_search_worker();
    }
    reap_search_worker_if_done();
    if (search_worker_cancel || !search_results_active) {
        return;
    }

    if (search_worker_state == 2) {
        clear_thumbnails(search_thumbnails);
        clear_thumbnails(home_shorts_thumbnails);
        memset(search_thumb_attempted, 0, sizeof(search_thumb_attempted));
        search_thumbs_done = 0;
        int next_idx = pick_next_visible_thumb_idx(search_thumbnails, search_thumb_attempted,
                                                   search_video_count, content_offset);
        if (next_idx >= 0) {
            search_thumbnail_index = (unsigned int)next_idx;
            search_worker_state = 3;
        } else {
            search_worker_state = (home_shorts_count > 0) ? 6 : 0;
        }
        status_message = "Cargando miniaturas...";
        log_event("youtube_search videos=%u shorts=%u", search_video_count, home_shorts_count);
    }

    if (search_worker_state == 4) {
        if (!can_upload_thumbnail_this_frame(&search_decoded_stage)) {
            return;
        }
        if (search_thumbnail_index < ONLINE_VIDEO_CAPACITY) {
            search_thumb_attempted[search_thumbnail_index] = 1;
            if (search_thumbnails[search_thumbnail_index]) {
                vita2d_wait_rendering_done();
                vita2d_free_texture(search_thumbnails[search_thumbnail_index]);
                search_thumbnails[search_thumbnail_index] = NULL;
            }
            search_thumbnails[search_thumbnail_index] =
                upload_staged_or_raw_thumbnail(&search_decoded_stage,
                                               search_thumbnail_buffer,
                                               search_thumbnail_bytes);
        }
        ++search_thumbs_done;
        int next_idx = pick_next_visible_thumb_idx(search_thumbnails, search_thumb_attempted,
                                                   search_video_count, content_offset);
        if (!home_shorts_thumbs_done && content_offset == 0 &&
            (search_thumbs_done == 3 || next_idx < 0)) {
            home_shorts_thumb_idx = 0;
            search_worker_state = 6;
        } else if (next_idx < 0) {
            search_worker_state = 0;
            status_message = "Resultados de InnerTube listos";
            log_event("youtube_search thumbnails_loaded=%u", search_video_count);
        } else {
            search_thumbnail_index = (unsigned int)next_idx;
            search_worker_state = 3;
        }
    } else if (search_worker_state == 5) {
        stage_free_decoded(&search_decoded_stage);
        if (search_thumbnail_index < ONLINE_VIDEO_CAPACITY) {
            search_thumb_attempted[search_thumbnail_index] = 1;
        }
        ++search_thumbs_done;
        int next_idx = pick_next_visible_thumb_idx(search_thumbnails, search_thumb_attempted,
                                                   search_video_count, content_offset);
        if (!home_shorts_thumbs_done && content_offset == 0 &&
            (search_thumbs_done == 3 || next_idx < 0)) {
            home_shorts_thumb_idx = 0;
            search_worker_state = 6;
        } else if (next_idx < 0) {
            search_worker_state = 0;
            status_message = "Resultados de InnerTube listos";
        } else {
            search_thumbnail_index = (unsigned int)next_idx;
            search_worker_state = 3;
        }
    } else if (search_worker_state == 7) {
        if (!can_upload_thumbnail_this_frame(&search_decoded_stage)) {
            return;
        }
        if (home_shorts_thumb_idx < HOME_SHORTS_SHELF_COLS &&
            home_shorts_thumb_idx < ONLINE_VIDEO_CAPACITY) {
            if (home_shorts_thumbnails[home_shorts_thumb_idx]) {
                vita2d_wait_rendering_done();
                vita2d_free_texture(home_shorts_thumbnails[home_shorts_thumb_idx]);
                home_shorts_thumbnails[home_shorts_thumb_idx] = NULL;
            }
            home_shorts_thumbnails[home_shorts_thumb_idx] =
                upload_staged_or_raw_thumbnail(&search_decoded_stage,
                                               search_thumbnail_buffer, search_thumbnail_bytes);
        }
        ++home_shorts_thumb_idx;
        unsigned int max_sh = home_shorts_count < HOME_SHORTS_SHELF_COLS ? home_shorts_count : HOME_SHORTS_SHELF_COLS;
        if (home_shorts_thumb_idx >= max_sh) {
            home_shorts_thumbs_done = 1;
            int next_idx = pick_next_visible_thumb_idx(search_thumbnails, search_thumb_attempted,
                                                       search_video_count, content_offset);
            if (next_idx >= 0) {
                search_thumbnail_index = (unsigned int)next_idx;
                search_worker_state = 3;
            } else {
                search_worker_state = 0;
                status_message = "Resultados de InnerTube listos";
            }
        } else {
            search_worker_state = 6;
        }
    } else if (search_worker_state == 8) {
        stage_free_decoded(&search_decoded_stage);
        ++home_shorts_thumb_idx;
        unsigned int max_sh = home_shorts_count < HOME_SHORTS_SHELF_COLS ? home_shorts_count : HOME_SHORTS_SHELF_COLS;
        if (home_shorts_thumb_idx >= max_sh) {
            home_shorts_thumbs_done = 1;
            int next_idx = pick_next_visible_thumb_idx(search_thumbnails, search_thumb_attempted,
                                                       search_video_count, content_offset);
            if (next_idx >= 0) {
                search_thumbnail_index = (unsigned int)next_idx;
                search_worker_state = 3;
            } else {
                search_worker_state = 0;
                status_message = "Resultados de InnerTube listos";
            }
        } else {
            search_worker_state = 6;
        }
    } else if (search_worker_state == -1) {
        search_worker_state = 0;
        status_message = "Sin conexion; mostrando resultados locales";
        log_event("youtube_search failed");
    }
    ++loading_frame;
}

static void free_channel_textures(void)
{
    int any_freed = (channel_banner_tex != NULL || channel_avatar_tex != NULL);
    for (unsigned int i = 0; !any_freed && i < CHANNEL_MAX_LIVE; i++) {
        if (channel_live_thumbs[i]) any_freed = 1;
    }
    for (unsigned int i = 0; !any_freed && i < CHANNEL_MAX_VIDEOS; i++) {
        if (channel_video_thumbs[i]) any_freed = 1;
    }
    for (unsigned int i = 0; !any_freed && i < CHANNEL_MAX_POSTS; i++) {
        if (channel_post_thumbs[i]) any_freed = 1;
    }
    for (unsigned int i = 0; !any_freed && i < CHANNEL_MAX_SHORTS; i++) {
        if (channel_short_thumbs[i]) any_freed = 1;
    }
    if (!any_freed) return;

    vita2d_wait_rendering_done();
    if (channel_banner_tex) {
        vita2d_free_texture(channel_banner_tex);
        channel_banner_tex = NULL;
    }
    if (channel_avatar_tex) {
        vita2d_free_texture(channel_avatar_tex);
        channel_avatar_tex = NULL;
    }
    for (unsigned int i = 0; i < CHANNEL_MAX_LIVE; i++) {
        if (channel_live_thumbs[i]) {
            vita2d_free_texture(channel_live_thumbs[i]);
            channel_live_thumbs[i] = NULL;
        }
    }
    for (unsigned int i = 0; i < CHANNEL_MAX_VIDEOS; i++) {
        if (channel_video_thumbs[i]) {
            vita2d_free_texture(channel_video_thumbs[i]);
            channel_video_thumbs[i] = NULL;
        }
    }
    for (unsigned int i = 0; i < CHANNEL_MAX_POSTS; i++) {
        if (channel_post_thumbs[i]) {
            vita2d_free_texture(channel_post_thumbs[i]);
            channel_post_thumbs[i] = NULL;
        }
    }
    for (unsigned int i = 0; i < CHANNEL_MAX_SHORTS; i++) {
        if (channel_short_thumbs[i]) {
            vita2d_free_texture(channel_short_thumbs[i]);
            channel_short_thumbs[i] = NULL;
        }
    }
}

static void stop_channel_worker(void)
{
    if (channel_thread >= 0) {
        channel_worker_cancel = 1;
        channel_worker_state = -2;
        sceKernelWaitThreadEnd(channel_thread, NULL, NULL);
        sceKernelDeleteThread(channel_thread);
        channel_thread = -1;
    }
    stage_free_decoded(&channel_decoded_stage);
    channel_worker_cancel = 0;
    channel_worker_state = 0;
}

static void rebuild_channel_sections(void)
{
    channel_section_count = 0;
    memset(channel_sec_scroll, 0, sizeof(channel_sec_scroll));

    /* 0. Cabecera / Hero del canal (banner + tarjeta + botones Mirar en vivo/Reproducir y Suscribirse) */
    channel_sections[channel_section_count].type = CH_SEC_HEADER;
    channel_sections[channel_section_count].start_idx = 0;
    channel_sections[channel_section_count].count = 2;
    channel_section_count++;

    /* 1. Si el canal esta en directo, la transmision aparece PRIMERO antes de los demas videos */
    if (channel_page.live_count > 0 && channel_section_count < CHANNEL_MAX_SECTIONS) {
        channel_sections[channel_section_count].type = CH_SEC_LIVE;
        channel_sections[channel_section_count].start_idx = 0;
        channel_sections[channel_section_count].count = channel_page.live_count;
        channel_section_count++;
    }

    /* 2. Primera fila de videos normales del canal (hasta 6 en estanteria horizontal) */
    if (channel_page.video_count > 0 && channel_section_count < CHANNEL_MAX_SECTIONS) {
        unsigned int top_cnt = channel_page.video_count > 6 ? 6 : channel_page.video_count;
        channel_sections[channel_section_count].type = CH_SEC_VIDEOS_TOP;
        channel_sections[channel_section_count].start_idx = 0;
        channel_sections[channel_section_count].count = top_cnt;
        channel_section_count++;
    }

    /* 3. Fila de Publicaciones de comunidad (si no tiene publicaciones, se salta directo a Shorts) */
    if (channel_page.post_count > 0 && channel_section_count < CHANNEL_MAX_SECTIONS) {
        channel_sections[channel_section_count].type = CH_SEC_POSTS;
        channel_sections[channel_section_count].start_idx = 0;
        channel_sections[channel_section_count].count = channel_page.post_count;
        channel_section_count++;
    }

    /* 4. Fila de Shorts del canal */
    if (channel_page.shorts_count > 0 && channel_section_count < CHANNEL_MAX_SECTIONS) {
        channel_sections[channel_section_count].type = CH_SEC_SHORTS;
        channel_sections[channel_section_count].start_idx = 0;
        channel_sections[channel_section_count].count = channel_page.shorts_count;
        channel_section_count++;
    }

    /* 5. Resto de videos del canal en filas de 3 tarjetas */
    if (channel_page.video_count > 6) {
        unsigned int off = 6;
        while (off < channel_page.video_count && channel_section_count < CHANNEL_MAX_SECTIONS) {
            unsigned int rem = channel_page.video_count - off;
            channel_sections[channel_section_count].type = CH_SEC_MORE_VIDEOS;
            channel_sections[channel_section_count].start_idx = off;
            channel_sections[channel_section_count].count = rem > 3 ? 3 : rem;
            channel_section_count++;
            off += 3;
        }
    }
}

static int channel_download_and_stage_url(const char *url, int kind, unsigned int idx)
{
    if (channel_worker_cancel || !url || !url[0]) return 0;
    int bytes = http_get_binary_ex(url, channel_img_buf, sizeof(channel_img_buf), &channel_worker_cancel);
    if (channel_worker_cancel) return 0;
    if (bytes > 64) {
        unsigned int mw = (kind == 1) ? 960 : (kind == 5 ? 512 : 360);
        unsigned int mh = (kind == 1) ? 320 : (kind == 5 ? 512 : 360);
        stage_decode_jpeg_on_worker(channel_img_buf, bytes, mw, mh,
                                    &channel_decoded_stage, &channel_worker_cancel);
        if (channel_worker_cancel) {
            stage_free_decoded(&channel_decoded_stage);
            return 0;
        }
        channel_img_bytes = bytes;
        channel_img_kind = kind;
        channel_img_idx = idx;
        channel_worker_state = 4;
        while (channel_worker_state == 4 && !channel_worker_cancel) {
            sceKernelDelayThread(8000);
        }
        return 1;
    }
    return 0;
}

static int channel_download_and_stage_video(const YoutubeVideo *v, int kind, unsigned int idx)
{
    if (channel_worker_cancel || !v || !v->id[0]) return 0;
    int bytes = youtube_download_thumbnail_ex(v, channel_img_buf, sizeof(channel_img_buf), &channel_worker_cancel);
    if (channel_worker_cancel) return 0;
    if (bytes > 64) {
        stage_decode_jpeg_on_worker(channel_img_buf, bytes, 480, 360,
                                    &channel_decoded_stage, &channel_worker_cancel);
        if (channel_worker_cancel) {
            stage_free_decoded(&channel_decoded_stage);
            return 0;
        }
        channel_img_bytes = bytes;
        channel_img_kind = kind;
        channel_img_idx = idx;
        channel_worker_state = 4;
        while (channel_worker_state == 4 && !channel_worker_cancel) {
            sceKernelDelayThread(8000);
        }
        return 1;
    }
    return 0;
}

static int channel_worker(SceSize args, void *arg)
{
    (void)args;
    (void)arg;

    innertube_register_cancel_flag(&channel_worker_cancel);
    YoutubeChannelPage *tmp_page = (YoutubeChannelPage *)calloc(1, sizeof(YoutubeChannelPage));
    if (!tmp_page) {
        channel_worker_state = -1;
        innertube_unregister_cancel_flag();
        return 0;
    }
    int rc = youtube_get_channel_page(channel_req_id, channel_req_name, tmp_page);
    if (channel_worker_cancel) {
        free(tmp_page);
        innertube_unregister_cancel_flag();
        return 0;
    }

    if (rc < 0) {
        free(tmp_page);
        channel_worker_state = -1;
        innertube_unregister_cancel_flag();
        return 0;
    }

    channel_page = *tmp_page;
    free(tmp_page);
    channel_worker_state = 2;
    while (channel_worker_state == 2 && !channel_worker_cancel) {
        sceKernelDelayThread(10000);
    }
    if (channel_worker_cancel) {
        innertube_unregister_cancel_flag();
        return 0;
    }

    /* Descargar imagenes en orden de prioridad visual */
    if (channel_page.banner_url[0]) {
        channel_download_and_stage_url(channel_page.banner_url, 1, 0);
    }
    if (channel_page.avatar_url[0]) {
        channel_download_and_stage_url(channel_page.avatar_url, 2, 0);
    }
    for (unsigned int i = 0; i < channel_page.live_count && !channel_worker_cancel; i++) {
        channel_download_and_stage_video(&channel_page.live_videos[i], 3, i);
    }
    unsigned int first_vids = channel_page.video_count > 6 ? 6 : channel_page.video_count;
    for (unsigned int i = 0; i < first_vids && !channel_worker_cancel; i++) {
        channel_download_and_stage_video(&channel_page.videos[i], 4, i);
    }
    for (unsigned int i = 0; i < channel_page.post_count && !channel_worker_cancel; i++) {
        if (channel_page.posts[i].image_url[0]) {
            channel_download_and_stage_url(channel_page.posts[i].image_url, 5, i);
        }
    }
    for (unsigned int i = 0; i < channel_page.shorts_count && !channel_worker_cancel; i++) {
        channel_download_and_stage_video(&channel_page.shorts[i], 6, i);
    }
    for (unsigned int i = first_vids; i < channel_page.video_count && !channel_worker_cancel; i++) {
        channel_download_and_stage_video(&channel_page.videos[i], 4, i);
    }

    if (!channel_worker_cancel) {
        channel_worker_state = 0;
    }
    innertube_unregister_cancel_flag();
    return 0;
}

static void open_channel_view(const char *channel_id, const char *channel_name,
                              const char *handle, const char *subscribers)
{
    /* Si ya esta abierto este mismo canal, solo regresar a el sin recargarlo */
    if (channel_view_active && channel_worker_state != -1 &&
        ((channel_id && channel_id[0] && strcmp(channel_page.channel_id, channel_id) == 0) ||
         (channel_name && channel_name[0] && strcmp(channel_page.name, channel_name) == 0))) {
        channel_is_subscribed = youtube_is_channel_subscribed(
            channel_page.name[0] ? channel_page.name : channel_req_name);
        return;
    }

    stop_channel_worker();
    free_channel_textures();
    trim_inactive_cdram_textures(0);
    memset(&channel_page, 0, sizeof(channel_page));

    snprintf(channel_req_id, sizeof(channel_req_id), "%s", channel_id ? channel_id : "");
    snprintf(channel_req_name, sizeof(channel_req_name), "%s", channel_name ? channel_name : "");

    /* Pre-rellenar datos breves conocidos para que la cabecera muestre el canal de inmediato */
    if (channel_name && channel_name[0]) {
        snprintf(channel_page.name, sizeof(channel_page.name), "%s", channel_name);
    }
    if (handle && handle[0]) {
        snprintf(channel_page.handle, sizeof(channel_page.handle), "%s", handle);
    }
    if (subscribers && subscribers[0]) {
        snprintf(channel_page.subscribers, sizeof(channel_page.subscribers), "%s", subscribers);
    }
    channel_is_subscribed = youtube_is_channel_subscribed(channel_req_name);

    channel_view_active = 1;
    channel_focus_sec = 0;
    channel_focus_col = 0;
    channel_post_modal_idx = -1;
    channel_desc_modal = 0;
    rebuild_channel_sections();

    channel_worker_cancel = 0;
    channel_worker_state = 1;
    channel_thread = create_bg_worker_thread("VitaTubeChannel", channel_worker,
                                             172, 256 * 1024);
    if (channel_thread < 0 || sceKernelStartThread(channel_thread, 0, NULL) < 0) {
        if (channel_thread >= 0) {
            sceKernelDeleteThread(channel_thread);
            channel_thread = -1;
        }
        channel_worker_state = -1;
    }
    status_message = "Cargando canal...";
}

static void close_channel_shorts(void)
{
    if (!channel_shorts_active) return;
    flush_watch_progress();
    video_player_close();
    channel_shorts_active = 0;
    shorts_index = saved_feed_shorts_index;
    shorts_playing_index = -1;
    shorts_show_comments = 0;
    shorts_phone_mode = 0;
    player_show_channel_card = 0;
    player_error_msg[0] = '\0';
    status_message = channel_page.name[0] ? channel_page.name : "Canal";
}

static void open_channel_short_at(unsigned int idx)
{
    if (idx >= channel_page.shorts_count) return;
    if (!channel_shorts_active) {
        saved_feed_shorts_index = shorts_index;
    }
    channel_shorts_active = 1;
    shorts_phone_mode = 0;
    shorts_show_comments = 0;
    shorts_focus_btn = SHORTS_BTN_LIKE;
    player_show_channel_card = 0;
    sidebar_active = 0;
    start_short_playback(idx);
    status_message = "Shorts del canal";
}

static void close_channel_view(void)
{
    if (channel_shorts_active) {
        close_channel_shorts();
    }
    stop_channel_worker();
    free_channel_textures();
    channel_view_active = 0;
    channel_post_modal_idx = -1;
    channel_desc_modal = 0;
    status_message = i18n_str(STR_SELECT_VIDEO_HINT);
}

static void update_channel_loading(void)
{
    if (!channel_view_active) return;

    if (channel_worker_state == 2) {
        rebuild_channel_sections();
        channel_is_subscribed = youtube_is_channel_subscribed(
            channel_page.name[0] ? channel_page.name : channel_req_name);
        status_message = channel_page.name[0] ? channel_page.name : "Canal cargado";
        channel_worker_state = 3;
    } else if (channel_worker_state == 4) {
        if (!can_upload_thumbnail_this_frame(&channel_decoded_stage)) return;
        vita2d_texture *tex = upload_staged_or_raw_thumbnail(&channel_decoded_stage,
                                                             channel_img_buf, channel_img_bytes);
        if (tex) {
            if (channel_img_kind == 1) {
                if (channel_banner_tex) { vita2d_wait_rendering_done(); vita2d_free_texture(channel_banner_tex); }
                channel_banner_tex = tex;
            } else if (channel_img_kind == 2) {
                if (channel_avatar_tex) { vita2d_wait_rendering_done(); vita2d_free_texture(channel_avatar_tex); }
                channel_avatar_tex = tex;
            } else if (channel_img_kind == 3 && channel_img_idx < CHANNEL_MAX_LIVE) {
                if (channel_live_thumbs[channel_img_idx]) { vita2d_wait_rendering_done(); vita2d_free_texture(channel_live_thumbs[channel_img_idx]); }
                channel_live_thumbs[channel_img_idx] = tex;
            } else if (channel_img_kind == 4 && channel_img_idx < CHANNEL_MAX_VIDEOS) {
                if (channel_video_thumbs[channel_img_idx]) { vita2d_wait_rendering_done(); vita2d_free_texture(channel_video_thumbs[channel_img_idx]); }
                channel_video_thumbs[channel_img_idx] = tex;
            } else if (channel_img_kind == 5 && channel_img_idx < CHANNEL_MAX_POSTS) {
                if (channel_post_thumbs[channel_img_idx]) { vita2d_wait_rendering_done(); vita2d_free_texture(channel_post_thumbs[channel_img_idx]); }
                channel_post_thumbs[channel_img_idx] = tex;
            } else if (channel_img_kind == 6 && channel_img_idx < CHANNEL_MAX_SHORTS) {
                if (channel_short_thumbs[channel_img_idx]) { vita2d_wait_rendering_done(); vita2d_free_texture(channel_short_thumbs[channel_img_idx]); }
                channel_short_thumbs[channel_img_idx] = tex;
            } else {
                vita2d_free_texture(tex);
            }
        }
        channel_img_bytes = 0;
        channel_worker_state = 3;
    }
}

static void update_startup_loading(void)
{
    /* Incorporar silenciosamente los nuevos videos de Inicio del scroll infinito */
    if (home_more_state == 2) {
        home_more_state = 0;
        if (active_view == 0 && !search_results_active && loaded_feed_view == 0 && home_more_count > 0) {
            /* Si estamos cerca del tope del arreglo y ya bajamos varias filas, liberar las 12 tarjetas mas viejas */
            if (online_video_count + 18 >= ONLINE_VIDEO_CAPACITY && content_offset >= 18 &&
                startup_worker_state == 0) {
                unsigned int drop = 12;
                int any_home_drop = 0;
                for (unsigned int i = 0; i < drop; i++) {
                    if (online_thumbnails[i]) { any_home_drop = 1; break; }
                }
                if (any_home_drop) vita2d_wait_rendering_done();
                for (unsigned int i = 0; i < drop; i++) {
                    if (online_thumbnails[i]) {
                        vita2d_free_texture(online_thumbnails[i]);
                        online_thumbnails[i] = NULL;
                    }
                }
                for (unsigned int i = drop; i < online_video_count; i++) {
                    online_videos[i - drop] = online_videos[i];
                    online_thumbnails[i - drop] = online_thumbnails[i];
                    online_thumbnails[i] = NULL;
                    startup_thumb_attempted[i - drop] = startup_thumb_attempted[i];
                    startup_thumb_attempted[i] = 0;
                }
                online_video_count -= drop;
                content_offset -= drop;
                if (startup_thumbnail_index >= drop) {
                    startup_thumbnail_index -= drop;
                } else {
                    startup_thumbnail_index = 0;
                }
            }

            unsigned int appended = 0;
            for (unsigned int i = 0; i < home_more_count && online_video_count < ONLINE_VIDEO_CAPACITY; i++) {
                int dup = 0;
                for (unsigned int j = 0; j < online_video_count; j++) {
                    if (strcmp(online_videos[j].id, home_more_buf[i].id) == 0) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup) {
                    online_videos[online_video_count] = home_more_buf[i];
                    online_thumbnails[online_video_count] = NULL;
                    startup_thumb_attempted[online_video_count] = 0;
                    online_video_count++;
                    appended++;
                }
            }

            if (appended > 0) {
                vt_log(VT_LOG_INFO, "[Inicio] Scroll infinito: +%u videos (total=%u)",
                       appended, online_video_count);
                if (home_more_auto_scroll_pending &&
                    content_offset + CARD_ROWS * CARD_COLUMNS < online_video_count) {
                    content_offset += CARD_COLUMNS;
                    selected_row = CARD_ROWS - 1;
                    status_message = "Mas videos cargados";
                }
                /* Despertar al hilo de miniaturas priorizando las tarjetas visibles */
                if (startup_worker_state == 0 && startup_thread >= 0) {
                    int next_vis = pick_next_visible_thumb_idx(online_thumbnails, startup_thumb_attempted,
                                                               online_video_count, content_offset);
                    if (next_vis >= 0) {
                        startup_thumbnail_index = (unsigned int)next_vis;
                        startup_worker_state = 3;
                    }
                }
            } else if (home_more_auto_scroll_pending) {
                status_message = "Sin mas videos nuevos por ahora";
            }
        } else if (home_more_auto_scroll_pending) {
            status_message = "Sin mas videos nuevos por ahora";
        }
        home_more_auto_scroll_pending = 0;
    }

    if (!channel_view_active && !player_active && active_view == 1 && !search_results_active &&
        startup_worker_state == 0 &&
        loaded_feed_view == 1 && online_video_count > 0 && shorts_playing_index < 0) {
        start_short_playback(shorts_index < online_video_count ? shorts_index : 0);
        return;
    }

    if (startup_worker_state == 4) {
        if (!can_upload_thumbnail_this_frame(&startup_decoded_stage)) {
            return;
        }
        if (startup_thumbnail_index < ONLINE_VIDEO_CAPACITY) {
            startup_thumb_attempted[startup_thumbnail_index] = 1;
            vt_log(VT_LOG_DEBUG, "[Inicio] Subiendo miniatura %u bytes=%d",
                   startup_thumbnail_index, startup_thumbnail_bytes);
            if (online_thumbnails[startup_thumbnail_index]) {
                vita2d_wait_rendering_done();
                vita2d_free_texture(online_thumbnails[startup_thumbnail_index]);
                online_thumbnails[startup_thumbnail_index] = NULL;
            }
            online_thumbnails[startup_thumbnail_index] =
                upload_staged_or_raw_thumbnail(&startup_decoded_stage,
                                               startup_thumbnail_buffer,
                                               startup_thumbnail_bytes);
            vt_log(VT_LOG_DEBUG, "[Inicio] Miniatura %u textura=%s",
                   startup_thumbnail_index,
                   online_thumbnails[startup_thumbnail_index] ? "ok" : "null");
        }
        ++startup_thumbs_done;
        int next_idx = pick_next_visible_thumb_idx(online_thumbnails, startup_thumb_attempted,
                                                   online_video_count, content_offset);
        /* En Inicio y Tendencias, apenas cargan las 3 primeras miniaturas de arriba, cargar las 5 de la fila de Shorts */
        if ((active_view == 0 || active_view == 2) && content_offset == 0 && !home_shorts_thumbs_done &&
            (startup_thumbs_done == 3 || next_idx < 0)) {
            home_shorts_thumb_idx = 0;
            startup_worker_state = 6;
        } else if (next_idx < 0) {
            startup_worker_state = 0;
            status_message = i18n_str(STR_SELECT_VIDEO_HINT);
            log_event("home_thumbnails_loaded=%u", online_video_count);
        } else {
            startup_thumbnail_index = (unsigned int)next_idx;
            startup_worker_state = 3;
        }
    } else if (startup_worker_state == 5) {
        stage_free_decoded(&startup_decoded_stage);
        if (startup_thumbnail_index < ONLINE_VIDEO_CAPACITY) {
            startup_thumb_attempted[startup_thumbnail_index] = 1;
        }
        ++startup_thumbs_done;
        int next_idx = pick_next_visible_thumb_idx(online_thumbnails, startup_thumb_attempted,
                                                   online_video_count, content_offset);
        if ((active_view == 0 || active_view == 2) && content_offset == 0 && !home_shorts_thumbs_done &&
            (startup_thumbs_done == 3 || next_idx < 0)) {
            home_shorts_thumb_idx = 0;
            startup_worker_state = 6;
        } else if (next_idx < 0) {
            startup_worker_state = 0;
            status_message = i18n_str(STR_SELECT_VIDEO_HINT);
        } else {
            startup_thumbnail_index = (unsigned int)next_idx;
            startup_worker_state = 3;
        }
    } else if (startup_worker_state == 7) {
        if (!can_upload_thumbnail_this_frame(&startup_decoded_stage)) {
            return;
        }
        if (home_shorts_thumb_idx < HOME_SHORTS_SHELF_COLS &&
            home_shorts_thumb_idx < ONLINE_VIDEO_CAPACITY) {
            if (home_shorts_thumbnails[home_shorts_thumb_idx]) {
                vita2d_wait_rendering_done();
                vita2d_free_texture(home_shorts_thumbnails[home_shorts_thumb_idx]);
                home_shorts_thumbnails[home_shorts_thumb_idx] = NULL;
            }
            home_shorts_thumbnails[home_shorts_thumb_idx] =
                upload_staged_or_raw_thumbnail(&startup_decoded_stage,
                                               startup_thumbnail_buffer, startup_thumbnail_bytes);
        }
        ++home_shorts_thumb_idx;
        unsigned int max_sh = home_shorts_count < HOME_SHORTS_SHELF_COLS ? home_shorts_count : HOME_SHORTS_SHELF_COLS;
        if (home_shorts_thumb_idx >= max_sh) {
            home_shorts_thumbs_done = 1;
            int next_idx = pick_next_visible_thumb_idx(online_thumbnails, startup_thumb_attempted,
                                                       online_video_count, content_offset);
            if (next_idx >= 0) {
                startup_thumbnail_index = (unsigned int)next_idx;
                startup_worker_state = 3;
            } else {
                startup_worker_state = 0;
                status_message = i18n_str(STR_SELECT_VIDEO_HINT);
                log_event("home_thumbnails_loaded=%u", online_video_count);
            }
        } else {
            startup_worker_state = 6;
        }
    } else if (startup_worker_state == 8) {
        stage_free_decoded(&startup_decoded_stage);
        ++home_shorts_thumb_idx;
        unsigned int max_sh = home_shorts_count < HOME_SHORTS_SHELF_COLS ? home_shorts_count : HOME_SHORTS_SHELF_COLS;
        if (home_shorts_thumb_idx >= max_sh) {
            home_shorts_thumbs_done = 1;
            int next_idx = pick_next_visible_thumb_idx(online_thumbnails, startup_thumb_attempted,
                                                       online_video_count, content_offset);
            if (next_idx >= 0) {
                startup_thumbnail_index = (unsigned int)next_idx;
                startup_worker_state = 3;
            } else {
                startup_worker_state = 0;
                status_message = i18n_str(STR_SELECT_VIDEO_HINT);
            }
        } else {
            startup_worker_state = 6;
        }
    } else if (startup_worker_state == -1) {
        startup_worker_state = 0;
        status_message = (active_view == 1) ? "No se pudieron cargar los Shorts"
                       : (active_view == 2) ? "No se pudieron cargar las Tendencias"
                       : "Sin conexion; mostrando inicio local";
        log_event("home_feed_failed view=%u", active_view);
        vt_log(VT_LOG_ERROR, "[Feed] No se pudo cargar la seccion (view=%u)", active_view);
    }
    ++startup_frame;
}

static const unsigned int thumbnail_colors[CARD_COLUMNS] = {
    RGBA8(70, 105, 165, 255),
    RGBA8(160, 70, 80, 255),
    RGBA8(70, 135, 105, 255)
};

static void save_recent_searches(void)
{
    mkdir("ux0:data/VitaTube", 0777);
    FILE *f = fopen("ux0:data/VitaTube/searches.txt", "w");
    if (!f) return;
    for (unsigned int i = 0; i < recent_search_count; i++) {
        fprintf(f, "%s\n", recent_searches[i]);
    }
    fclose(f);
}

static void load_recent_searches(void)
{
    FILE *f = fopen("ux0:data/VitaTube/searches.txt", "r");
    if (!f) return;
    char line[128];
    unsigned int count = 0;
    while (fgets(line, sizeof(line), f) && count < SEARCH_HISTORY_MAX) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) {
            line[len - 1] = 0;
            len--;
        }
        if (len > 0) {
            strncpy(recent_searches[count], line, sizeof(recent_searches[0]) - 1);
            recent_searches[count][sizeof(recent_searches[0]) - 1] = 0;
            count++;
        }
    }
    if (count > 0) {
        recent_search_count = count;
    }
    fclose(f);
}

static void add_recent_search(const char *query)
{
    if (!query || !query[0]) return;
    for (unsigned int i = 0; i < recent_search_count; i++) {
        if (strcmp(recent_searches[i], query) == 0) {
            char tmp[64];
            strncpy(tmp, recent_searches[i], sizeof(tmp) - 1);
            tmp[sizeof(tmp) - 1] = 0;
            for (unsigned int j = i; j > 0; j--) {
                strcpy(recent_searches[j], recent_searches[j - 1]);
            }
            strcpy(recent_searches[0], tmp);
            save_recent_searches();
            return;
        }
    }
    for (unsigned int j = SEARCH_HISTORY_MAX - 1; j > 0; j--) {
        strcpy(recent_searches[j], recent_searches[j - 1]);
    }
    strncpy(recent_searches[0], query, sizeof(recent_searches[0]) - 1);
    recent_searches[0][sizeof(recent_searches[0]) - 1] = 0;
    if (recent_search_count < SEARCH_HISTORY_MAX) recent_search_count++;
    save_recent_searches();
}

static void keyboard_backspace(void)
{
    size_t len = strlen(keyboard_text);
    if (len == 0) return;
    if ((unsigned char)keyboard_text[len - 1] >= 0x80 && (unsigned char)keyboard_text[len - 1] <= 0xBF) {
        if (len >= 2) {
            keyboard_text[len - 2] = 0;
            return;
        }
    }
    keyboard_text[len - 1] = 0;
}

static void append_search_key_lowercase(const char *k)
{
    if (!k || !k[0]) return;
    size_t cur_len = strlen(keyboard_text);
    /* Convertir letra Ñ (UTF-8 C3 91) a ñ (C3 B1) y A-Z a a-z */
    if ((unsigned char)k[0] == 0xC3 && (unsigned char)k[1] == 0x91) {
        if (cur_len + 2 < sizeof(keyboard_text)) {
            keyboard_text[cur_len] = (char)0xC3;
            keyboard_text[cur_len + 1] = (char)0xB1;
            keyboard_text[cur_len + 2] = '\0';
        }
        return;
    }
    size_t klen = strlen(k);
    if (cur_len + klen >= sizeof(keyboard_text)) return;
    for (size_t i = 0; i < klen; i++) {
        unsigned char c = (unsigned char)k[i];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        keyboard_text[cur_len + i] = (char)c;
    }
    keyboard_text[cur_len + klen] = '\0';
}

static float measure_text_width_with_spaces(float scale, const char *s)
{
    if (!s || !s[0]) return 0.0f;
    if (!font) return (float)strlen(s) * 8.0f * scale;
    char probe[160];
    snprintf(probe, sizeof(probe), "%s|", s);
    float w_all = pgf_text_width_cached(scale, probe);
    float w_bar = pgf_text_width_cached(scale, "|");
    float w = w_all - w_bar;
    return (w > 0.0f) ? w : 0.0f;
}

static void open_search_dialog(void)
{
    if (keyboard_active) {
        return;
    }

    /* Detener inmediatamente la descarga de resultados/miniaturas de una busqueda anterior */
    cancel_search_worker();
    if (status_message &&
        (strcmp(status_message, "Cargando miniaturas...") == 0 ||
         strcmp(status_message, "Buscando...") == 0)) {
        status_message = "Escribe para buscar";
    }

    keyboard_text[0] = 0;
    keyboard_row = 0;
    keyboard_column = 0;
    keyboard_shift = 0;
    keyboard_touch_latched = 0;
    keyboard_active = 1;
    keyboard_target = 0;
    search_section = SEARCH_SECTION_KEYBOARD;
    search_history_selected = 0;
    search_carousel_selected = 0;
    search_rec_scroll = 0;
    search_watch_selected = 0;
    search_watch_scroll = 0;
    search_symbols_mode = 0;
    live_suggestions_count = 0;
    suggestions_last_fetched[0] = 0;
    suggestions_query[0] = 0;
    suggestions_worker_state = 0;
    /* Descargar solo las hasta 12 miniaturas visibles en "Ver de nuevo" al abrir Buscar */
    history_thumb_limit = 12;
    start_history_thumbnails();
    log_event("keyboard_open");
}

static void open_account_keyboard(unsigned int field)
{
    keyboard_text[0] = 0;
    keyboard_row = 0;
    keyboard_column = 0;
    keyboard_shift = 0;
    keyboard_touch_latched = 0;
    keyboard_target = field + 1;
    keyboard_active = 1;
}

static void submit_account(void)
{
    int result;
    unsigned int account_operation = account_view;

    if (!account_username[0] || !account_password[0] ||
        (account_view == 2 &&
         strcmp(account_password, account_confirm_password) != 0)) {
        account_status = "Completa los campos y confirma la contrasena";
        return;
    }
    account_status = account_view == 1 ? "Iniciando sesion..." :
        "Registrando cuenta...";
    result = account_view == 1
        ? youtube_login(account_username, account_password)
        : youtube_register(account_username, account_password);
    if (result == 0) {
        account_status = "Sesion iniciada correctamente";
        account_view = 0;
        active_view = 0;
        content_offset = 0;
        selected_row = 0;
        selected_column = 0;
        clear_thumbnails(online_thumbnails);
        online_video_count = 0;
        subs_video_count = 0;
        subs_worker_state = 0;
        start_startup_request();
        log_event("account_success mode=%u user=%s", account_operation,
                  account_username);
    } else {
        account_status = account_view == 1
            ? "No se pudo iniciar sesion"
            : "No se pudo registrar la cuenta";
        log_event("account_failed mode=%u result=%d", account_operation, result);
    }
}

static void draw_text(float x, float y, unsigned int color, float scale,
                      const char *text)
{
    ui_draw_text_raw(x, y, color, scale, text);
}

static void draw_text_with_buttons(float x, float y, unsigned int color, float scale,
                                   const char *text)
{
    if ((!ui_font && !font) || !text) return;

    /* Determinar si el color de texto es oscuro (ej. boton blanco) para invertir el tinte del icono */
    unsigned int r = color & 0xFF;
    unsigned int g = (color >> 8) & 0xFF;
    unsigned int b = (color >> 16) & 0xFF;
    int dark_text = ((r + g + b) / 3 < 100);
    unsigned int icon_tint = dark_text ? RGBA8(35, 35, 42, 255) : RGBA8(245, 245, 250, 255);

    float cur_x = x;
    const char *p = text;
    char seg[160];

    while (*p) {
        const char *br = strchr(p, '[');
        if (!br) {
            ui_draw_text_raw(cur_x, y, color, scale, p);
            break;
        }

        if (br > p) {
            size_t len = (size_t)(br - p);
            if (len >= sizeof(seg)) len = sizeof(seg) - 1;
            memcpy(seg, p, len);
            seg[len] = '\0';
            ui_draw_text_raw(cur_x, y, color, scale, seg);
            cur_x += pgf_text_width_cached(scale, seg);
        }

        int icon_id = -1;
        size_t tok_len = 0;
        const char *fallback = NULL;

        if (strncmp(br, "[X]", 3) == 0) {
            icon_id = BTN_ICON_CROSS; tok_len = 3; fallback = "X";
        } else if (strncmp(br, "[O]", 3) == 0) {
            icon_id = BTN_ICON_CIRCLE; tok_len = 3; fallback = "O";
        } else if (strncmp(br, "[T]", 3) == 0) {
            icon_id = BTN_ICON_TRIANGLE; tok_len = 3; fallback = "TRIANGULO";
        } else if (strncmp(br, "[S]", 3) == 0) {
            icon_id = BTN_ICON_SQUARE; tok_len = 3; fallback = "CUADRADO";
        } else if (strncmp(br, "[D]", 3) == 0) {
            icon_id = BTN_ICON_DPAD; tok_len = 3; fallback = "Cruceta";
        } else if (strncmp(br, "[SEL]", 5) == 0) {
            icon_id = BTN_ICON_SELECT; tok_len = 5; fallback = "SELECT";
        } else if (strncmp(br, "[STA]", 5) == 0) {
            icon_id = BTN_ICON_START; tok_len = 5; fallback = "START";
        } else if (strncmp(br, "[L]", 3) == 0) {
            icon_id = BTN_ICON_L; tok_len = 3; fallback = "L";
        } else if (strncmp(br, "[R]", 3) == 0) {
            icon_id = BTN_ICON_R; tok_len = 3; fallback = "R";
        }

        if (icon_id >= 0) {
            vita2d_texture *tex = s_btn_icons[icon_id];
            if (tex) {
                float base_sz = scale * 33.0f;
                if (base_sz < 15.0f) base_sz = 15.0f;
                if (base_sz > 24.0f) base_sz = 24.0f;
                float draw_sz = base_sz * s_btn_icon_meta[icon_id].size_mult;
                float s = draw_sz / s_btn_icon_meta[icon_id].crop_h;
                float draw_w = s_btn_icon_meta[icon_id].crop_w * s;
                /* Centrar verticalmente el icono respecto a la altura de mayusculas de PGF */
                float icon_y = y - (scale * 9.5f) - (draw_sz * 0.5f);

                if (dark_text) {
                    vita2d_draw_texture_tint_part_scale(
                        tex, cur_x, icon_y,
                        s_btn_icon_meta[icon_id].crop_x,
                        s_btn_icon_meta[icon_id].crop_y,
                        s_btn_icon_meta[icon_id].crop_w,
                        s_btn_icon_meta[icon_id].crop_h,
                        s, s, icon_tint);
                } else {
                    vita2d_draw_texture_part_scale(
                        tex, cur_x, icon_y,
                        s_btn_icon_meta[icon_id].crop_x,
                        s_btn_icon_meta[icon_id].crop_y,
                        s_btn_icon_meta[icon_id].crop_w,
                        s_btn_icon_meta[icon_id].crop_h,
                        s, s);
                }
                cur_x += draw_w + 3.0f;
            } else if (fallback) {
                ui_draw_text_raw(cur_x, y, color, scale, fallback);
                cur_x += pgf_text_width_cached(scale, fallback);
            }
            p = br + tok_len;
        } else {
            /* Corchete normal que no es un token de boton */
            char ch[2] = { '[', '\0' };
            ui_draw_text_raw(cur_x, y, color, scale, ch);
            cur_x += pgf_text_width_cached(scale, ch);
            p = br + 1;
        }
    }
}

static void keyboard_add_char(char value)
{
    size_t length = strlen(keyboard_text);

    if (length + 1 < sizeof(keyboard_text)) {
        keyboard_text[length] = keyboard_shift
            && value >= 'a' && value <= 'z' ? value - ('a' - 'A') : value;
        keyboard_text[length + 1] = 0;
    }
}

static void keyboard_confirm(void)
{
    if (keyboard_target != 0) {
        if (keyboard_target == 1) {
            strncpy(account_username, keyboard_text,
                    sizeof(account_username) - 1);
            account_username[sizeof(account_username) - 1] = 0;
        } else if (keyboard_target == 2) {
            strncpy(account_password, keyboard_text,
                    sizeof(account_password) - 1);
            account_password[sizeof(account_password) - 1] = 0;
        } else {
            strncpy(account_confirm_password, keyboard_text,
                    sizeof(account_confirm_password) - 1);
            account_confirm_password[sizeof(account_confirm_password) - 1] = 0;
        }
        keyboard_active = 0;
        account_field = keyboard_target;
        account_status = "Campo actualizado";
        return;
    }
    strcpy(search_label, keyboard_text);
    search_results_active = search_label[0] != 0;
    if (search_results_active) {
        add_recent_search(search_label);
        if (channel_view_active) {
            close_channel_view();
        }
    }
    keyboard_active = 0;
    active_view = 0;
    selected_row = 0;
    selected_column = 0;
    content_offset = 0;
    if (search_results_active) {
        clear_thumbnails(search_thumbnails);
        search_video_count = 0;
        status_message = "Buscando...";
        start_search_request();
        log_event("youtube_search_started value=%s", search_label);
    } else {
        clear_thumbnails(search_thumbnails);
        search_video_count = 0;
        status_message = "Escribe algo para buscar";
    }
    log_event("keyboard_confirm value=%s", search_label);
}

static void keyboard_press(void)
{
    unsigned int length = keyboard_row < 4
        ? (unsigned int)strlen(keyboard_rows[keyboard_row]) : 0;

    if (keyboard_row < 4 && keyboard_column < length) {
        keyboard_add_char(keyboard_rows[keyboard_row][keyboard_column]);
        return;
    }

    if (keyboard_row == 4 && keyboard_column == 0) {
        if (strlen(keyboard_text) > 0) {
            keyboard_text[strlen(keyboard_text) - 1] = 0;
        }
    } else if (keyboard_row == 4 && keyboard_column == 1) {
        keyboard_add_char(' ');
    } else if (keyboard_row == 4 && keyboard_column == 2) {
        keyboard_shift = !keyboard_shift;
    } else if (keyboard_row == 4 && keyboard_column == 3) {
        keyboard_confirm();
    } else if (keyboard_row == 4 && keyboard_column == 4) {
        keyboard_active = 0;
        account_status = keyboard_target != 0 ? "Edicion cancelada" :
            account_status;
        status_message = keyboard_target == 0 ? "Busqueda cancelada" : status_message;
    }
}

static void draw_keyboard(void)
{
    unsigned int row;

    vita2d_draw_rectangle(0, 270, 960, 274, RGBA8(20, 20, 20, 250));
    const char *keyboard_title = keyboard_target == 0 ? "Buscar en VitaTube"
        : keyboard_target == 1 ? "Escribe tu usuario"
        : keyboard_target == 2 ? "Escribe tu contrasena"
        : "Confirma tu contrasena";
    const char *keyboard_action = keyboard_target == 0 ? "BUSCAR" : "ACEPTAR";
    draw_text(35, 278, RGBA8(235, 238, 245, 255), 0.72f,
              keyboard_title);
    vita2d_draw_rectangle(35, 285, 890, 38, RGBA8(50, 53, 64, 255));
    draw_text(52, 311, RGBA8(245, 245, 248, 255), 0.8f,
              keyboard_text[0] ? keyboard_text :
              (keyboard_target == 0 ? "Escribe tu busqueda" : "Escribe aqui"));

    for (row = 0; row < 4; ++row) {
        unsigned int column;
        unsigned int length = (unsigned int)strlen(keyboard_rows[row]);
        float width = row == 0 ? 75.0f : 82.0f;
        float start = row == 0 ? 105.0f : 70.0f;

        for (column = 0; column < length; ++column) {
            char label[2] = {keyboard_rows[row][column], 0};
            float x = start + column * width;
            unsigned int color = row == keyboard_row &&
                                 column == keyboard_column
                ? RGBA8(235, 35, 50, 255) : RGBA8(58, 61, 72, 255);
            vita2d_draw_rectangle(x, 325 + row * 36, width - 6, 30, color);
            draw_text(x + 27, 347 + row * 36, RGBA8(245, 245, 248, 255),
                      0.78f, label);
        }
    }

    vita2d_draw_rectangle(35, 470, 175, 42, RGBA8(58, 61, 72, 255));
    vita2d_draw_rectangle(220, 470, 175, 42, RGBA8(58, 61, 72, 255));
    vita2d_draw_rectangle(405, 470, 175, 42, RGBA8(58, 61, 72, 255));
    vita2d_draw_rectangle(590, 470, 175, 42, RGBA8(205, 35, 48, 255));
    vita2d_draw_rectangle(775, 470, 150, 42, RGBA8(58, 61, 72, 255));
    draw_text(70, 497, RGBA8(220, 223, 230, 255), 0.7f, "Borrar");
    draw_text(260, 497, RGBA8(220, 223, 230, 255), 0.7f, "Espacio");
    draw_text(460, 497, RGBA8(220, 223, 230, 255), 0.7f,
              keyboard_shift ? "Mayus: SI" : "Mayus: NO");
    draw_text(650, 497, RGBA8(255, 255, 255, 255), 0.7f, keyboard_action);
    draw_text(820, 497, RGBA8(220, 223, 230, 255), 0.7f, "CERRAR");
}

static void draw_rounded_rectangle(float x, float y, float w, float h, float r, unsigned int color)
{
    if (r <= 1.0f || w < 6.0f || h < 6.0f) {
        vita2d_draw_rectangle(x, y, w, h, color);
        return;
    }
    if (r * 2.0f > w) r = w * 0.5f;
    if (r * 2.0f > h) r = h * 0.5f;

    float step1 = r * 0.65f;
    float step2 = r * 0.30f;
    vita2d_draw_rectangle(x + step1, y, w - 2.0f * step1, step2, color);
    vita2d_draw_rectangle(x + step2, y + step2, w - 2.0f * step2, step1 - step2, color);
    vita2d_draw_rectangle(x, y + step1, w, h - 2.0f * step1, color);
    vita2d_draw_rectangle(x + step2, y + h - step1, w - 2.0f * step2, step1 - step2, color);
    vita2d_draw_rectangle(x + step1, y + h - step2, w - 2.0f * step1, step2, color);
}

static void draw_rounded_outline(float x, float y, float w, float h, float r, float thickness, unsigned int color)
{
    if (r * 2.0f > w) r = w * 0.5f;
    if (r * 2.0f > h) r = h * 0.5f;
    float c = r * 0.55f;
    vita2d_draw_rectangle(x + c, y, w - 2.0f * c, thickness, color);
    vita2d_draw_rectangle(x + c, y + h - thickness, w - 2.0f * c, thickness, color);
    vita2d_draw_rectangle(x, y + c, thickness, h - 2.0f * c, color);
    vita2d_draw_rectangle(x + w - thickness, y + c, thickness, h - 2.0f * c, color);

    vita2d_draw_line(x + c, y, x, y + c, color);
    vita2d_draw_line(x + w - c, y, x + w, y + c, color);
    vita2d_draw_line(x, y + h - c, x + c, y + h, color);
    vita2d_draw_line(x + w - c, y + h, x + w, y + h - c, color);
}

static void draw_circle_outline(float cx, float cy, float radius, float thickness, unsigned int color)
{
    float outer_r = radius + thickness;
    if (s_ring_tex && outer_r > 4.0f && thickness > 0.0f) {
        float ratio = thickness / outer_r;
        if (ratio >= 0.035f && ratio <= 0.13f) {
            float sc = outer_r / 60.0f;
            float half = 64.0f * sc;
            vita2d_draw_texture_tint_part_scale(s_ring_tex, cx - half, cy - half,
                                                0.0f, 0.0f, 128.0f, 128.0f, sc, sc, color);
            return;
        }
    }

    const int segments = 48;
    const float two_pi = 6.28318530718f;
    float r_end = radius + thickness;

    for (float r = radius; r <= r_end + 0.01f; r += 0.8f) {
        float prev_x = cx + r;
        float prev_y = cy;
        for (int i = 1; i <= segments; ++i) {
            float ang = (two_pi * (float)i) / (float)segments;
            float nx = cx + cosf(ang) * r;
            float ny = cy + sinf(ang) * r;
            vita2d_draw_line(prev_x, prev_y, nx, ny, color);
            prev_x = nx;
            prev_y = ny;
        }
    }
}

static void draw_rounded_corner_mask(float x, float y, float w, float h, float r, unsigned int bg_color)
{
    if (r <= 0.5f || w <= 1.0f || h <= 1.0f) return;
    if (r * 2.0f > w) r = w * 0.5f;
    if (r * 2.0f > h) r = h * 0.5f;

    if (s_corner_mask_tex) {
        float sc = r / 42.0f;
        vita2d_draw_texture_tint_part_scale(s_corner_mask_tex, x, y,
                                            0.0f, 0.0f, 42.0f, 42.0f, sc, sc, bg_color);
        vita2d_draw_texture_tint_part_scale(s_corner_mask_tex, x + w - r, y,
                                            54.0f, 0.0f, 42.0f, 42.0f, sc, sc, bg_color);
        vita2d_draw_texture_tint_part_scale(s_corner_mask_tex, x, y + h - r,
                                            0.0f, 54.0f, 42.0f, 42.0f, sc, sc, bg_color);
        vita2d_draw_texture_tint_part_scale(s_corner_mask_tex, x + w - r, y + h - r,
                                            54.0f, 54.0f, 42.0f, 42.0f, sc, sc, bg_color);
        return;
    }

    float r2 = r * r;
    float step = (r > 18.0f) ? 1.0f : 2.0f;
    for (float dy = 0.0f; dy < r; dy += step) {
        float val = r2 - (r - dy) * (r - dy);
        float dx = val > 0.0f ? r - sqrtf(val) : r;
        float strip_h = (dy + step <= r) ? step : (r - dy);
        if (dx > 0.5f && strip_h > 0.0f) {
            vita2d_draw_rectangle(x, y + dy, dx, strip_h, bg_color);
            vita2d_draw_rectangle(x + w - dx, y + dy, dx, strip_h, bg_color);
            vita2d_draw_rectangle(x, y + h - dy - strip_h, dx, strip_h, bg_color);
            vita2d_draw_rectangle(x + w - dx, y + h - dy - strip_h, dx, strip_h, bg_color);
        }
    }
}

static void draw_user_avatar_circle(float cx, float cy, float r, unsigned int mask_bg)
{
    if (user_avatar_tex) {
        float tw = (float)vita2d_texture_get_width(user_avatar_tex);
        float th = (float)vita2d_texture_get_height(user_avatar_tex);
        if (tw > 0.0f && th > 0.0f) {
            float d = r * 2.0f;
            vita2d_draw_texture_scale(user_avatar_tex, cx - r, cy - r, d / tw, d / th);
            draw_rounded_corner_mask(cx - r, cy - r, d, d, r, mask_bg);
            return;
        }
    }
    draw_aa_fill_circle(cx, cy, r, RGBA8(220, 85, 20, 255));
    char init_ch[2] = { 'A', '\0' };
    if (user_account_name[0] && isalnum((unsigned char)user_account_name[0])) {
        init_ch[0] = (char)toupper((unsigned char)user_account_name[0]);
    } else if (youtube_is_logged_in() && youtube_username()[0]) {
        init_ch[0] = 'U';
    }
    float iw = (ui_font || font) ? pgf_text_width_cached(0.65f, init_ch) : 9.0f;
    draw_text(cx - iw * 0.5f, cy + 5.5f, RGBA8(255, 255, 255, 255), 0.65f, init_ch);
}

static void draw_sidebar_icon(unsigned int index, float y, unsigned int color, int filled)
{
    float cx = 28.0f;
    float cy = y;
    UiIconId id = UI_ICON_CONFIGURACIONES;

    if (index == 0) {
        id = filled ? UI_ICON_CASA : UI_ICON_CASA_LINEAS;
    } else if (index == 1) {
        id = filled ? UI_ICON_SHORTS : UI_ICON_SHORTS_LINEAS;
    } else if (index == 2) {
        id = filled ? UI_ICON_TENDENCIA : UI_ICON_TENDENCIA_LINEAS;
    } else if (index == 3) {
        /* En assets/buttons, suscripciones_lineas.png es la version rellena y suscripciones.png el contorno */
        id = filled ? UI_ICON_SUSCRIPCIONES_LINEAS : UI_ICON_SUSCRIPCIONES;
    } else if (index == 4) {
        id = UI_ICON_HISTORIAL;
    } else {
        id = filled ? UI_ICON_CONFIGURACIONES : UI_ICON_CONFIGURACIONES_LINEAS;
    }

    draw_ui_icon(id, cx, cy, 20.0f, color);
}

static void shorten_title(const char *source, char *target,
                          unsigned int target_size)
{
    unsigned int length;

    if (target_size == 0) return;
    if (!source) {
        target[0] = 0;
        return;
    }

    length = (unsigned int)strlen(source);
    if (length + 1 < target_size) {
        strcpy(target, source);
        return;
    }
    if (target_size < 4) {
        strncpy(target, source, target_size - 1);
        target[target_size - 1] = 0;
        return;
    }

    unsigned int max_len = target_size - 4;
    while (max_len > 0 && ((unsigned char)source[max_len] & 0xC0) == 0x80) {
        max_len--;
    }
    if (max_len > 0 && ((unsigned char)source[max_len] & 0x80) != 0) {
        max_len--;
    }

    memcpy(target, source, max_len);
    target[max_len] = '.';
    target[max_len + 1] = '.';
    target[max_len + 2] = '.';
    target[max_len + 3] = 0;
}

static float draw_vector_emoji(float x, float y, float scale, unsigned int cp)
{
    float s = scale / 0.60f;
    if (s < 0.70f) s = 0.70f;
    if (s > 1.80f) s = 1.80f;

    /* 1. Control de videojuegos 🎮 / 🕹️ */
    if (cp == 0x1F3AE || cp == 0x1F579) {
        float w = 16.0f * s, h = 11.0f * s, ey = y - 10.0f * s;
        draw_rounded_rectangle(x, ey, w, h, 3.5f * s, RGBA8(142, 68, 173, 255));
        vita2d_draw_rectangle(x + 2.5f * s, ey + 4.0f * s, 5.0f * s, 2.0f * s, RGBA8(255, 255, 255, 255));
        vita2d_draw_rectangle(x + 4.0f * s, ey + 2.5f * s, 2.0f * s, 5.0f * s, RGBA8(255, 255, 255, 255));
        vita2d_draw_fill_circle(x + w - 4.0f * s, ey + 3.8f * s, 1.0f * s, RGBA8(255, 255, 255, 255));
        vita2d_draw_fill_circle(x + w - 2.3f * s, ey + 5.6f * s, 1.0f * s, RGBA8(255, 255, 255, 255));
        vita2d_draw_fill_circle(x + w - 5.7f * s, ey + 5.6f * s, 1.0f * s, RGBA8(255, 255, 255, 255));
        vita2d_draw_fill_circle(x + w - 4.0f * s, ey + 7.4f * s, 1.0f * s, RGBA8(255, 255, 255, 255));
        return w + 3.0f * s;
    }

    /* 2. Circulos de color 🔴🟠🟡🟢🔵🟣⚫⚪ */
    if (cp == 0x1F534 || cp == 0x1F535 || (cp >= 0x1F7E0 && cp <= 0x1F7E4) ||
        cp == 0x26AB || cp == 0x26AA) {
        unsigned int col = RGBA8(235, 35, 45, 255);
        if (cp == 0x1F7E0) col = RGBA8(245, 130, 32, 255);
        else if (cp == 0x1F7E1) col = RGBA8(250, 210, 40, 255);
        else if (cp == 0x1F7E2) col = RGBA8(46, 204, 113, 255);
        else if (cp == 0x1F535) col = RGBA8(52, 152, 219, 255);
        else if (cp == 0x1F7E3) col = RGBA8(155, 89, 182, 255);
        else if (cp == 0x1F7E4) col = RGBA8(150, 95, 55, 255);
        else if (cp == 0x26AB)  col = RGBA8(45, 45, 52, 255);
        else if (cp == 0x26AA)  col = RGBA8(235, 235, 240, 255);
        float r = 4.8f * s;
        draw_aa_fill_circle(x + r, y - 5.2f * s, r, col);
        return r * 2.0f + 3.0f * s;
    }

    /* 3. Fuego 🔥 */
    if (cp == 0x1F525) {
        float r = 5.0f * s;
        draw_aa_fill_circle(x + r, y - 4.2f * s, r, RGBA8(255, 95, 10, 255));
        vita2d_draw_fill_circle(x + r, y - 7.8f * s, 3.0f * s, RGBA8(255, 135, 15, 255));
        draw_aa_fill_circle(x + r, y - 3.6f * s, 2.8f * s, RGBA8(255, 225, 45, 255));
        return r * 2.0f + 3.0f * s;
    }

    /* 4. Corazones ❤️🧡💛💚💙💜🖤🤍💔💕💖💘 */
    if (cp == 0x2764 || cp == 0x2665 || cp == 0x2763 ||
        (cp >= 0x1F493 && cp <= 0x1F49F) || cp == 0x1F5A4 ||
        cp == 0x1F9E1 || cp == 0x1F90D || cp == 0x1F90E ||
        (cp >= 0x1FA75 && cp <= 0x1FA77)) {
        unsigned int col = RGBA8(235, 40, 65, 255);
        if (cp == 0x1F9E1) col = RGBA8(255, 135, 30, 255);
        else if (cp == 0x1F49B) col = RGBA8(250, 215, 40, 255);
        else if (cp == 0x1F49A) col = RGBA8(50, 200, 100, 255);
        else if (cp == 0x1F499 || cp == 0x1FA75) col = RGBA8(55, 155, 240, 255);
        else if (cp == 0x1F49C) col = RGBA8(165, 85, 215, 255);
        else if (cp == 0x1F5A4) col = RGBA8(60, 60, 68, 255);
        else if (cp == 0x1F90D) col = RGBA8(245, 245, 250, 255);
        else if (cp == 0x1FA77 || cp == 0x1F497 || cp == 0x1F496) col = RGBA8(255, 105, 165, 255);
        float cx = x + 5.5f * s, cy = y - 5.5f * s;
        draw_aa_fill_circle(cx - 2.4f * s, cy - 1.4f * s, 3.0f * s, col);
        draw_aa_fill_circle(cx + 2.4f * s, cy - 1.4f * s, 3.0f * s, col);
        vita2d_draw_rectangle(cx - 3.6f * s, cy - 0.5f * s, 7.2f * s, 2.5f * s, col);
        vita2d_draw_rectangle(cx - 2.2f * s, cy + 1.5f * s, 4.4f * s, 2.0f * s, col);
        vita2d_draw_rectangle(cx - 1.0f * s, cy + 3.0f * s, 2.0f * s, 1.4f * s, col);
        return 12.5f * s;
    }

    /* 5. Trofeo / Corona / Medallas 🏆👑🥇🥈🥉 */
    if (cp == 0x1F3C6 || cp == 0x1F451 || (cp >= 0x1F947 && cp <= 0x1F949)) {
        unsigned int col = (cp == 0x1F948) ? RGBA8(195, 205, 215, 255)
                         : (cp == 0x1F949) ? RGBA8(205, 130, 65, 255)
                         : RGBA8(250, 200, 35, 255);
        draw_rounded_rectangle(x + 1.0f * s, y - 9.5f * s, 9.5f * s, 6.5f * s, 2.0f * s, col);
        vita2d_draw_rectangle(x + 4.5f * s, y - 3.0f * s, 2.5f * s, 2.2f * s, col);
        vita2d_draw_rectangle(x + 2.5f * s, y - 1.2f * s, 6.5f * s, 1.5f * s, col);
        return 12.5f * s;
    }

    /* 6. Estrella / Destellos ⭐🌟✨💫 */
    if (cp == 0x2B50 || cp == 0x2605 || cp == 0x1F31F || cp == 0x2728 || cp == 0x1F4AB) {
        float cx = x + 5.2f * s, cy = y - 5.2f * s;
        unsigned int col = RGBA8(255, 215, 45, 255);
        vita2d_draw_rectangle(cx - 1.2f * s, cy - 4.8f * s, 2.4f * s, 9.6f * s, col);
        vita2d_draw_rectangle(cx - 4.8f * s, cy - 1.2f * s, 9.6f * s, 2.4f * s, col);
        draw_aa_fill_circle(cx, cy, 2.8f * s, RGBA8(255, 238, 120, 255));
        return 12.0f * s;
    }

    /* 7. Check verde ✅ */
    if (cp == 0x2705) {
        float sz = 10.5f * s, ey = y - 9.8f * s;
        draw_rounded_rectangle(x, ey, sz, sz, 2.5f * s, RGBA8(40, 195, 85, 255));
        vita2d_draw_line(x + 2.2f * s, ey + 5.4f * s, x + 4.5f * s, ey + 7.8f * s, RGBA8(255, 255, 255, 255));
        vita2d_draw_line(x + 4.5f * s, ey + 7.8f * s, x + 8.4f * s, ey + 2.8f * s, RGBA8(255, 255, 255, 255));
        return sz + 3.0f * s;
    }

    /* 8. Cruz roja ❌ / ❎ */
    if (cp == 0x274C || cp == 0x274E) {
        float sz = 9.0f * s, ey = y - 9.0f * s;
        unsigned int col = (cp == 0x274C) ? RGBA8(235, 50, 60, 255) : RGBA8(45, 195, 90, 255);
        vita2d_draw_line(x + 1.0f * s, ey + 1.0f * s, x + sz, ey + sz, col);
        vita2d_draw_line(x + 1.0f * s, ey + 2.0f * s, x + sz - 1.0f * s, ey + sz, col);
        vita2d_draw_line(x + sz, ey + 1.0f * s, x + 1.0f * s, ey + sz, col);
        vita2d_draw_line(x + sz - 1.0f * s, ey + 1.0f * s, x + 1.0f * s, ey + sz - 1.0f * s, col);
        return sz + 3.5f * s;
    }

    /* 9. Alerta ⚠️ / Rayo ⚡ / Nieve ❄️ / Calavera 💀☠️ */
    if (cp == 0x26A0) {
        draw_rounded_rectangle(x + 0.5f * s, y - 9.8f * s, 10.5f * s, 9.8f * s, 2.5f * s, RGBA8(245, 195, 30, 255));
        vita2d_draw_rectangle(x + 4.8f * s, y - 8.0f * s, 1.8f * s, 4.2f * s, RGBA8(20, 20, 20, 255));
        vita2d_draw_rectangle(x + 4.8f * s, y - 2.6f * s, 1.8f * s, 1.6f * s, RGBA8(20, 20, 20, 255));
        return 13.0f * s;
    }
    if (cp == 0x26A1) {
        unsigned int col = RGBA8(255, 215, 30, 255);
        vita2d_draw_rectangle(x + 4.0f * s, y - 10.0f * s, 3.5f * s, 4.5f * s, col);
        vita2d_draw_rectangle(x + 2.0f * s, y - 6.0f * s, 6.5f * s, 2.2f * s, col);
        vita2d_draw_rectangle(x + 3.2f * s, y - 4.0f * s, 3.5f * s, 4.2f * s, col);
        return 11.0f * s;
    }
    if (cp == 0x2744) {
        float cx = x + 5.0f * s, cy = y - 5.2f * s;
        unsigned int col = RGBA8(105, 210, 255, 255);
        vita2d_draw_line(cx - 4.5f * s, cy, cx + 4.5f * s, cy, col);
        vita2d_draw_line(cx, cy - 4.5f * s, cx, cy + 4.5f * s, col);
        vita2d_draw_line(cx - 3.2f * s, cy - 3.2f * s, cx + 3.2f * s, cy + 3.2f * s, col);
        vita2d_draw_line(cx - 3.2f * s, cy + 3.2f * s, cx + 3.2f * s, cy - 3.2f * s, col);
        return 12.0f * s;
    }
    if (cp == 0x1F480 || cp == 0x2620) {
        float r = 4.6f * s, cx = x + r + 0.5f * s, cy = y - 5.5f * s;
        draw_aa_fill_circle(cx, cy, r, RGBA8(235, 238, 245, 255));
        vita2d_draw_rectangle(cx - 2.6f * s, cy + 2.5f * s, 5.2f * s, 2.5f * s, RGBA8(235, 238, 245, 255));
        vita2d_draw_fill_circle(cx - 1.7f * s, cy - 0.5f * s, 1.2f * s, RGBA8(20, 20, 25, 255));
        vita2d_draw_fill_circle(cx + 1.7f * s, cy - 0.5f * s, 1.2f * s, RGBA8(20, 20, 25, 255));
        return r * 2.0f + 3.5f * s;
    }

    /* 10. Caritas / Expresiones 😂🤣😭😱😡😎😍🤔😁... */
    if ((cp >= 0x1F600 && cp <= 0x1F64F) || (cp >= 0x1F910 && cp <= 0x1F92F) ||
        (cp >= 0x1F970 && cp <= 0x1F97A)) {
        float r = 5.2f * s, cx = x + r, cy = y - 5.2f * s;
        unsigned int face_col = RGBA8(255, 208, 45, 255);
        if (cp == 0x1F620 || cp == 0x1F621 || cp == 0x1F92C) face_col = RGBA8(235, 65, 50, 255);
        else if (cp == 0x1F976) face_col = RGBA8(110, 195, 255, 255);
        draw_aa_fill_circle(cx, cy, r, face_col);
        if (cp == 0x1F60E) {
            /* 😎 Lentes oscuros */
            vita2d_draw_rectangle(cx - 4.0f * s, cy - 2.2f * s, 3.4f * s, 2.2f * s, RGBA8(20, 20, 25, 255));
            vita2d_draw_rectangle(cx + 0.6f * s, cy - 2.2f * s, 3.4f * s, 2.2f * s, RGBA8(20, 20, 25, 255));
            vita2d_draw_rectangle(cx - 0.8f * s, cy - 1.7f * s, 1.6f * s, 0.9f * s, RGBA8(20, 20, 25, 255));
        } else if (cp == 0x1F60D || cp == 0x1F970) {
            /* 😍 Ojos de corazon */
            draw_aa_fill_circle(cx - 1.9f * s, cy - 1.2f * s, 1.4f * s, RGBA8(230, 35, 60, 255));
            draw_aa_fill_circle(cx + 1.9f * s, cy - 1.2f * s, 1.4f * s, RGBA8(230, 35, 60, 255));
        } else {
            draw_aa_fill_circle(cx - 1.9f * s, cy - 1.3f * s, 1.0f * s, RGBA8(30, 25, 20, 255));
            draw_aa_fill_circle(cx + 1.9f * s, cy - 1.3f * s, 1.0f * s, RGBA8(30, 25, 20, 255));
        }
        if (cp == 0x1F602 || cp == 0x1F923 || cp == 0x1F62D || cp == 0x1F622) {
            /* Lagrimas azules */
            draw_aa_fill_circle(cx - 3.6f * s, cy + 0.6f * s, 1.2f * s, RGBA8(60, 175, 255, 255));
            draw_aa_fill_circle(cx + 3.6f * s, cy + 0.6f * s, 1.2f * s, RGBA8(60, 175, 255, 255));
        }
        if (cp == 0x1F631 || cp == 0x1F62E || cp == 0x1F632 || cp == 0x1F92F) {
            draw_aa_fill_circle(cx, cy + 2.0f * s, 1.7f * s, RGBA8(35, 25, 20, 255));
        } else {
            vita2d_draw_rectangle(cx - 2.3f * s, cy + 1.6f * s, 4.6f * s, 1.4f * s, RGBA8(40, 30, 20, 255));
        }
        return r * 2.0f + 3.0f * s;
    }

    /* 11. Explosion 💥 / Diamante 💎 / Cohete 🚀 / Musica 🎵🎶 / Pulgar 👍👎 */
    if (cp == 0x1F4A5) {
        draw_aa_fill_circle(x + 5.2f * s, y - 5.2f * s, 5.0f * s, RGBA8(255, 110, 20, 255));
        draw_aa_fill_circle(x + 5.2f * s, y - 5.2f * s, 2.8f * s, RGBA8(255, 230, 60, 255));
        return 12.5f * s;
    }
    if (cp == 0x1F48E) {
        draw_rounded_rectangle(x + 1.0f * s, y - 9.0f * s, 9.0f * s, 7.5f * s, 2.0f * s, RGBA8(80, 210, 255, 255));
        return 12.0f * s;
    }
    if (cp == 0x1F3B5 || cp == 0x1F3B6) {
        unsigned int col = RGBA8(95, 205, 255, 255);
        draw_aa_fill_circle(x + 3.0f * s, y - 2.2f * s, 2.2f * s, col);
        vita2d_draw_rectangle(x + 4.4f * s, y - 9.5f * s, 1.5f * s, 7.5f * s, col);
        vita2d_draw_rectangle(x + 4.4f * s, y - 9.5f * s, 4.5f * s, 1.8f * s, col);
        return 11.0f * s;
    }
    if (cp == 0x1F44D || cp == 0x1F44E) {
        draw_rounded_rectangle(x + 1.0f * s, y - 8.5f * s, 8.5f * s, 7.0f * s, 2.5f * s, RGBA8(255, 205, 65, 255));
        return 11.5f * s;
    }

    /* Cualquier otro emoji 4-byte poco comun: omitir limpiamente sin mostrar '_' ni caja azul */
    return 0.0f;
}

static void draw_title_with_emojis(float x, float y, unsigned int color, float scale, const char *text)
{
    if ((!ui_font && !font) || !text || !text[0]) return;

    float cur_x = x;
    char buffer[160];
    unsigned int buf_len = 0;
    const unsigned char *p = (const unsigned char *)text;

    while (*p) {
        unsigned int emoji_cp = 0;
        int skip_bytes = 0;

        if (*p >= 0xF0 && *p <= 0xF4 && p[1] && p[2] && p[3]) {
            emoji_cp = (((unsigned int)(p[0] & 0x07)) << 18) |
                       (((unsigned int)(p[1] & 0x3F)) << 12) |
                       (((unsigned int)(p[2] & 0x3F)) << 6) |
                       ((unsigned int)(p[3] & 0x3F));
            skip_bytes = 4;
            /* Omitir modificadores de tono de piel (1F3FB..1F3FF) sin dibujar nada */
            if (emoji_cp >= 0x1F3FB && emoji_cp <= 0x1F3FF) {
                p += 4;
                continue;
            }
        } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
            unsigned int cp3 = ((unsigned int)(p[0] & 0x0F) << 12) |
                               ((unsigned int)(p[1] & 0x3F) << 6) |
                               ((unsigned int)(p[2] & 0x3F));
            /* Ignorar selectores de variacion / ZWJ invisibles que causan '_' */
            if (cp3 == 0xFE0E || cp3 == 0xFE0F || cp3 == 0xFEFF ||
                cp3 == 0x20E3 || (cp3 >= 0x200B && cp3 <= 0x200F)) {
                p += 3;
                continue;
            }
            if (cp3 == 0x2764 || cp3 == 0x2665 || cp3 == 0x2763 ||
                cp3 == 0x2B50 || cp3 == 0x2605 || cp3 == 0x2728 ||
                cp3 == 0x2705 || cp3 == 0x274C || cp3 == 0x274E ||
                cp3 == 0x26A0 || cp3 == 0x26A1 || cp3 == 0x2744 ||
                cp3 == 0x2620 || cp3 == 0x26AA || cp3 == 0x26AB) {
                emoji_cp = cp3;
                skip_bytes = 3;
            }
        }

        if (skip_bytes > 0) {
            if (buf_len > 0) {
                buffer[buf_len] = 0;
                ui_draw_text_raw(cur_x, y, color, scale, buffer);
                cur_x += pgf_text_width_cached(scale, buffer);
                buf_len = 0;
            }
            p += skip_bytes;
            /* Consumir selector FE0F/FE0E o tono de piel pegado al emoji */
            while ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
                unsigned int nxt = ((unsigned int)(p[0] & 0x0F) << 12) |
                                   ((unsigned int)(p[1] & 0x3F) << 6) |
                                   ((unsigned int)(p[2] & 0x3F));
                if (nxt == 0xFE0E || nxt == 0xFE0F || nxt == 0x200D || nxt == 0x20E3) {
                    p += 3;
                } else {
                    break;
                }
            }
            cur_x += draw_vector_emoji(cur_x, y, scale, emoji_cp);
        } else {
            if (buf_len + 1 < sizeof(buffer)) {
                buffer[buf_len++] = (char)*p;
            }
            p++;
        }
    }

    if (buf_len > 0) {
        buffer[buf_len] = 0;
        ui_draw_text_raw(cur_x, y, color, scale, buffer);
    }
}

static void format_duration(unsigned int seconds, char *output,
                            unsigned int output_size)
{
    if (seconds >= 3600) {
        snprintf(output, output_size, "%u:%02u:%02u", seconds / 3600,
                 (seconds / 60) % 60, seconds % 60);
    } else {
        snprintf(output, output_size, "%u:%02u", seconds / 60,
                 seconds % 60);
    }
}

static void format_views(unsigned long views, char *output,
                         unsigned int output_size)
{
    if (views >= 1000000) {
        snprintf(output, output_size, "%.1f M", views / 1000000.0);
    } else if (views >= 1000) {
        snprintf(output, output_size, "%.1f K", views / 1000.0);
    } else {
        snprintf(output, output_size, "%lu", views);
    }
}

static vita2d_texture *find_history_card_texture(unsigned int video_index, const YoutubeVideo *hv)
{
    if (!hv || !hv->id[0]) return NULL;
    if (video_index < ONLINE_VIDEO_CAPACITY &&
        history_thumbnails[video_index] &&
        strcmp(history_thumb_ids[video_index], hv->id) == 0) {
        return history_thumbnails[video_index];
    }
    for (unsigned int i = 0; i < ONLINE_VIDEO_CAPACITY; i++) {
        if (history_thumbnails[i] && strcmp(history_thumb_ids[i], hv->id) == 0) {
            return history_thumbnails[i];
        }
    }
    for (unsigned int i = 0; i < home_shorts_count && i < ONLINE_VIDEO_CAPACITY; i++) {
        if (home_shorts_thumbnails[i] && strcmp(home_shorts_videos[i].id, hv->id) == 0) {
            return home_shorts_thumbnails[i];
        }
    }
    for (unsigned int i = 0; i < online_video_count; i++) {
        if (online_thumbnails[i] && strcmp(online_videos[i].id, hv->id) == 0) {
            return online_thumbnails[i];
        }
    }
    for (unsigned int i = 0; i < subs_video_count; i++) {
        if (subs_thumbnails[i] && strcmp(subs_videos[i].id, hv->id) == 0) {
            return subs_thumbnails[i];
        }
    }
    for (unsigned int i = 0; i < search_video_count; i++) {
        if (search_thumbnails[i] && strcmp(search_videos[i].id, hv->id) == 0) {
            return search_thumbnails[i];
        }
    }
    return NULL;
}

static void open_home_short_at(unsigned int short_idx)
{
    if (short_idx >= home_shorts_count) return;
    stop_startup_worker();
    clear_thumbnails(online_thumbnails);
    for (unsigned int i = 0; i < home_shorts_count && i < ONLINE_VIDEO_CAPACITY; i++) {
        online_videos[i] = home_shorts_videos[i];
        online_thumbnails[i] = home_shorts_thumbnails[i];
        home_shorts_thumbnails[i] = NULL;
    }
    online_video_count = home_shorts_count;
    loaded_feed_view = 1;
    active_view = 1;
    selected_sidebar = 1;
    sidebar_active = 0;
    cancel_search_worker();
    search_results_active = 0;
    clear_thumbnails(search_thumbnails);
    status_message = "Reproduciendo Shorts";
    start_short_playback(short_idx);
    start_shorts_prefetch();
}

static void draw_home_shorts_shelf(void)
{
    /* Cabecera "Shorts" con icono rojo de YouTube Shorts a la izquierda */
    float hx = 76.0f;
    float hy = 258.0f;
    vita2d_draw_rectangle(hx + 4.0f, hy + 5.0f, 7.5f, 8.0f, RGBA8(255, 255, 255, 255));
    draw_ui_icon(UI_ICON_SHORTS, hx + 8.0f, hy + 9.0f, 19.0f, RGBA8(255, 0, 35, 255));
    draw_text(hx + 22.0f, hy + 15.0f, RGBA8(255, 255, 255, 255), 0.68f, "Shorts");

    /* 3 puntos verticales a la derecha del encabezado Shorts */
    draw_ui_icon(UI_ICON_TRES_PUNTOS, 934.0f, hy + 10.0f, 14.0f, RGBA8(200, 200, 200, 255));

    unsigned int cols = home_shorts_count < HOME_SHORTS_SHELF_COLS
        ? home_shorts_count : HOME_SHORTS_SHELF_COLS;

    for (unsigned int c = 0; c < cols; c++) {
        float sx = 76.0f + (float)c * 174.0f;
        float sy = 282.0f;
        float sw = 162.0f;
        float sh = 190.0f;
        int is_sel = (!sidebar_active && selected_row == 1 && selected_column == c);

        if (is_sel) {
            draw_rounded_outline(sx - 3.0f, sy - 3.0f, sw + 6.0f, sh + 6.0f, 11.0f, 2.5f,
                                 RGBA8(255, 255, 255, 255));
        }

        const YoutubeVideo *sv = &home_shorts_videos[c];
        vita2d_texture *stex = home_shorts_thumbnails[c];

        if (stex) {
            float tw = (float)vita2d_texture_get_width(stex);
            float th = (float)vita2d_texture_get_height(stex);
            if (tw > 0.0f && th > 0.0f) {
                /* Recortar la franja central vertical 9:16 de la miniatura 16:9 para llenar la tarjeta */
                float target_aspect = sw / sh;
                float crop_w = th * target_aspect;
                if (crop_w > tw) crop_w = tw;
                float crop_x = (tw - crop_w) * 0.5f;
                vita2d_draw_texture_part_scale(stex, sx, sy, crop_x, 0.0f, crop_w, th,
                                               sw / crop_w, sh / th);
            }
        } else {
            draw_rounded_rectangle(sx, sy, sw, sh, 9.0f, RGBA8(32, 32, 36, 255));
            vita2d_draw_fill_circle(sx + sw * 0.5f, sy + sh * 0.5f, 16.0f, RGBA8(48, 48, 54, 255));
            draw_ui_icon(UI_ICON_PLAY, sx + sw * 0.5f + 1.0f, sy + sh * 0.5f, 13.0f, RGBA8(150, 150, 155, 255));
        }

        draw_rounded_corner_mask(sx, sy, sw, sh, 9.0f, RGBA8(15, 15, 15, 255));

        /* Titulo en 2 lineas compactas + 3 puntos a la derecha + visualizaciones */
        const char *raw_t = sv->title[0] ? sv->title : "YouTube Short";
        char l1[24] = {0};
        char l2[24] = {0};
        size_t tlen = strlen(raw_t);
        if (tlen <= 20) {
            snprintf(l1, sizeof(l1), "%s", raw_t);
        } else {
            size_t sp = 20;
            while (sp > 10 && raw_t[sp] != ' ') sp--;
            if (raw_t[sp] != ' ') sp = 20;
            memcpy(l1, raw_t, sp);
            l1[sp] = '\0';
            const char *rem = raw_t + sp;
            while (*rem == ' ') rem++;
            shorten_title(rem, l2, 21);
        }

        draw_title_with_emojis(sx + 2.0f, sy + sh + 15.0f, RGBA8(255, 255, 255, 255),
                               is_sel ? 0.50f : 0.48f, l1);
        /* Icono 3 puntos de cada tarjeta Short */
        draw_ui_icon(UI_ICON_TRES_PUNTOS, sx + sw - 5.0f, sy + sh + 13.0f, 12.0f, RGBA8(190, 190, 190, 255));

        float v_y = sy + sh + 28.0f;
        if (l2[0] != '\0') {
            draw_title_with_emojis(sx + 2.0f, sy + sh + 28.0f, RGBA8(255, 255, 255, 255),
                                   is_sel ? 0.50f : 0.48f, l2);
            v_y = sy + sh + 41.0f;
        }

        char v_num[24];
        char v_line[44];
        format_views(sv->views > 0 ? sv->views : 37200, v_num, sizeof(v_num));
        snprintf(v_line, sizeof(v_line), "%s visualizaciones", v_num);
        draw_text(sx + 2.0f, v_y, RGBA8(165, 165, 165, 255), 0.43f, v_line);
    }
}

static void draw_card(unsigned int row, unsigned int column)
{
    int shelf_active = has_home_shorts_shelf();
    const float card_w = 274.0f;
    const float card_h = shelf_active ? 126.0f : 154.0f;
    const float x = 76.0f + column * 292.0f;
    const float y = shelf_active ? 80.0f : (88.0f + row * 216.0f);
    const unsigned int selected =
        row == selected_row && column == selected_column && !sidebar_active;

    unsigned int video_index = content_offset + row * CARD_COLUMNS + column;
    const unsigned int remote_view = active_view <= 2;
    const unsigned int is_subs_view = (active_view == 3 && !search_results_active);
    const unsigned int is_history_view = (active_view == 4 && !search_results_active);
    YoutubeVideo *videos = search_results_active ? search_videos : online_videos;
    vita2d_texture **textures = search_results_active
        ? search_thumbnails : online_thumbnails;
    unsigned int video_count = search_results_active
        ? search_video_count : (remote_view ? online_video_count : (is_subs_view ? subs_video_count : (is_history_view ? history_count() : 0)));
    const YoutubeVideo *hist_video = (is_history_view && video_index < video_count) ? history_get(video_index) : NULL;
    const YoutubeVideo *subs_video = (is_subs_view && video_index < video_count) ? &subs_videos[video_index] : NULL;
    const YoutubeVideo *card_video = hist_video ? hist_video : (subs_video ? subs_video : (video_index < video_count ? &videos[video_index] : NULL));

    /* En filas finales parciales, no dibujar tarjetas de relleno falsas */
    if (video_count > 0 && !card_video) {
        return;
    }

    /* Tarjeta de Canal en resultados de busqueda (logo circular grande, nombre, @handle y suscriptores) */
    if (card_video && card_video->is_channel) {
        vita2d_texture *av_tex = (video_index < video_count) ? textures[video_index] : NULL;
        float cx = x + card_w * 0.5f;
        float av_r = shelf_active ? 50.0f : 60.0f;
        float av_cy = shelf_active ? (y + 58.0f) : (y + 70.0f);
        float name_y = shelf_active ? (y + 132.0f) : (y + 154.0f);
        float handle_y = shelf_active ? (y + 148.0f) : (y + 172.0f);
        float subs_y = shelf_active ? (y + 162.0f) : (y + 188.0f);
        float name_scale = shelf_active ? 0.70f : 0.76f;
        float handle_scale = shelf_active ? 0.47f : 0.50f;
        float subs_scale = shelf_active ? 0.45f : 0.48f;

        if (av_tex) {
            float tw = (float)vita2d_texture_get_width(av_tex);
            float th = (float)vita2d_texture_get_height(av_tex);
            if (tw > 0.0f && th > 0.0f) {
                vita2d_draw_texture_scale(av_tex, cx - av_r, av_cy - av_r,
                                          (av_r * 2.0f) / tw, (av_r * 2.0f) / th);
                draw_rounded_corner_mask(cx - av_r, av_cy - av_r, av_r * 2.0f, av_r * 2.0f,
                                         av_r, RGBA8(15, 15, 15, 255));
            }
        } else {
            vita2d_draw_fill_circle(cx, av_cy, av_r, RGBA8(52, 95, 175, 255));
            char ci[2] = { card_video->title[0] ? (char)toupper((unsigned char)card_video->title[0]) : 'C', '\0' };
            float iscale = shelf_active ? 1.55f : 1.80f;
            float iw = (ui_font || font) ? pgf_text_width_cached(iscale, ci) : 24.0f;
            draw_text(cx - iw * 0.5f, av_cy + (shelf_active ? 14.0f : 18.0f),
                      RGBA8(255, 255, 255, 255), iscale, ci);
        }

        /* Anillo circular blanco continuo rodeando solo el logo del canal cuando tiene el foco */
        if (selected) {
            draw_circle_outline(cx, av_cy, av_r - 0.5f, 3.0f, RGBA8(255, 255, 255, 255));
        }

        char ch_name[34];
        shorten_title(card_video->title[0] ? card_video->title : "Canal", ch_name, sizeof(ch_name));
        float nw = (ui_font || font) ? pgf_text_width_cached(name_scale, ch_name) : 90.0f;
        draw_title_with_emojis(cx - nw * 0.5f, name_y, RGBA8(255, 255, 255, 255), name_scale, ch_name);

        if (card_video->channel[0]) {
            char ch_h[36];
            shorten_title(card_video->channel, ch_h, sizeof(ch_h));
            float hw = (ui_font || font) ? pgf_text_width_cached(handle_scale, ch_h) : 70.0f;
            draw_text(cx - hw * 0.5f, handle_y, RGBA8(170, 173, 182, 255), handle_scale, ch_h);
        }
        if (card_video->published[0]) {
            char ch_s[36];
            shorten_title(card_video->published, ch_s, sizeof(ch_s));
            float sw = (ui_font || font) ? pgf_text_width_cached(subs_scale, ch_s) : 80.0f;
            draw_text(cx - sw * 0.5f, subs_y, RGBA8(150, 153, 162, 255), subs_scale, ch_s);
        }
        return;
    }

    /* Contorno blanco fino si está enfocado (YouTube TV style) */
    if (selected) {
        draw_rounded_outline(x - 3.0f, y - 3.0f, card_w + 6.0f, card_h + 6.0f, 13.0f, 2.5f,
                             RGBA8(255, 255, 255, 255));
    }
    const char *title = card_video
        ? card_video->title
        : (active_view == 3 ? "Suscribete a un canal o inicia sesion"
           : active_view == 4 ? "No hay video en esta posicion"
           : video_titles[row][column]);
    char visible_title[42];
    char duration_text[16] = {0};
    char views_text[24];
    char metadata[96];
    char visible_metadata[64];
    const char *channel = (card_video && card_video->channel[0])
        ? card_video->channel : "Canal desconocido";

    vita2d_texture *card_tex = NULL;
    if (is_history_view && hist_video) {
        card_tex = find_history_card_texture(video_index, hist_video);
    } else if (is_subs_view && video_index < subs_video_count) {
        card_tex = subs_thumbnails[video_index];
    } else if (!is_history_view && !is_subs_view && video_index < video_count) {
        card_tex = textures[video_index];
    }

    /* Dibujar miniatura con esquinas redondeadas */
    if (card_tex) {
        float texture_width = (float)vita2d_texture_get_width(card_tex);
        float texture_height = (float)vita2d_texture_get_height(card_tex);
        float scale_x = texture_width > 0.0f ? card_w / texture_width : 1.0f;
        float scale_y = texture_height > 0.0f ? card_h / texture_height : 1.0f;
        vita2d_draw_texture_scale(card_tex, x, y, scale_x, scale_y);
    } else {
        draw_rounded_rectangle(x, y, card_w, card_h, 10.0f, RGBA8(32, 32, 32, 255));
    }

    /* Redondear esquinas de la miniatura usando máscara del color de fondo (#0f0f0f) */
    draw_rounded_corner_mask(x, y, card_w, card_h, 10.0f, RGBA8(15, 15, 15, 255));

    if (!card_tex) {
        vita2d_draw_fill_circle(x + card_w * 0.5f, y + card_h * 0.5f, 18.0f, RGBA8(48, 48, 48, 255));
        draw_ui_icon(UI_ICON_PLAY, x + card_w * 0.5f + 1.0f, y + card_h * 0.5f, 14.0f, RGBA8(135, 135, 140, 255));
    }

    if (active_view == 1 && card_video) {
        draw_rounded_rectangle(x + 8.0f, y + 8.0f, 60.0f, 20.0f, 4.0f, RGBA8(204, 0, 0, 230));
        draw_text(x + 14.0f, y + 23.0f, RGBA8(255, 255, 255, 255), 0.48f, "SHORTS");
    }

    /* Badge de duracion o EN VIVO en la esquina inferior derecha */
    if (card_video) {
        if (card_video->is_live) {
            float badge_w = 78.0f;
            float badge_h = 20.0f;
            float badge_x = x + card_w - badge_w - 6.0f;
            float badge_y = y + card_h - badge_h - 6.0f;
            draw_rounded_rectangle(badge_x, badge_y, badge_w, badge_h, 4.0f,
                                  RGBA8(220, 10, 35, 255));
            draw_ui_icon(UI_ICON_DIRECTO, badge_x + 12.0f, badge_y + 10.0f, 14.0f, RGBA8(255, 255, 255, 255));
            draw_text(badge_x + 22.0f, badge_y + 14.5f, RGBA8(255, 255, 255, 255),
                      0.52f, "EN VIVO");
        } else if (card_video->duration > 0 && card_video->duration < 86400) {
            format_duration(card_video->duration, duration_text, sizeof(duration_text));
            float tw = pgf_text_width_cached(0.44f, duration_text);
            float badge_w = tw + 10.0f;
            float badge_h = 16.0f;
            float badge_x = x + card_w - badge_w - 6.0f;
            float badge_y = y + card_h - badge_h - 6.0f;
            draw_rounded_rectangle(badge_x, badge_y, badge_w, badge_h, 3.5f, RGBA8(0, 0, 0, 225));
            draw_text(badge_x + 5.0f, badge_y + 12.0f, RGBA8(255, 255, 255, 255),
                      0.44f, duration_text);
        }
    }

    /* Jerarquía tipográfica de YouTube TV: Título blanco puro, canal y vistas + tiempo de subida */
    char stats_line[96] = {0};
    char visible_stats[56] = {0};
    char ch_short[22] = {0};
    shorten_title(channel, ch_short, sizeof(ch_short));

    if (card_video) {
        format_views(card_video->views, views_text, sizeof(views_text));
        if (card_video->is_live) {
            snprintf(metadata, sizeof(metadata), "%s  *  %s %s", ch_short, views_text, i18n_str(STR_PLAYER_VIEWERS));
        } else if (card_video->published[0] != '\0') {
            snprintf(metadata, sizeof(metadata), "%s", ch_short);
            snprintf(stats_line, sizeof(stats_line), "%s %s  *  %s", views_text, i18n_str(STR_PLAYER_VIEWS), card_video->published);
        } else {
            snprintf(metadata, sizeof(metadata), "%s  *  %s %s", ch_short, views_text, i18n_str(STR_PLAYER_VIEWS));
        }
    } else {
        snprintf(metadata, sizeof(metadata), "%s", ch_short);
    }

    shorten_title(title, visible_title, sizeof(visible_title));
    float title_y = y + card_h + 17.0f;
    draw_title_with_emojis(x + 2.0f, title_y, RGBA8(255, 255, 255, 255),
                           selected ? 0.62f : 0.58f, visible_title);

    shorten_title(metadata, visible_metadata, sizeof(visible_metadata));
    float meta_y = title_y + 16.0f;
    draw_text(x + 2.0f, meta_y, RGBA8(170, 170, 170, 255),
              0.48f, visible_metadata);

    if (stats_line[0] != '\0') {
        shorten_title(stats_line, visible_stats, sizeof(visible_stats));
        draw_text(x + 2.0f, meta_y + 14.0f, RGBA8(142, 145, 155, 255),
                  0.45f, visible_stats);
    }
}

static void draw_account_view(void)
{
    vita2d_draw_rectangle(0, 0, 960, 544, RGBA8(15, 15, 15, 255));

    draw_rounded_rectangle(140.0f, 54.0f, 680.0f, 436.0f, 16.0f, RGBA8(24, 24, 28, 255));
    draw_rounded_outline(140.0f, 54.0f, 680.0f, 436.0f, 16.0f, 2.0f, RGBA8(55, 55, 65, 255));

    /* Cabecera YouTube OAuth 2.0 */
    draw_youtube_logo_icon(201.0f, 99.0f, 42.0f);
    draw_text(236.0f, 108.0f, RGBA8(255, 255, 255, 255), 0.88f,
              i18n_str(STR_OAUTH_TITLE));

    if (youtube_is_logged_in()) {
        draw_text(180.0f, 165.0f, RGBA8(120, 230, 145, 255), 0.74f,
                  i18n_str(STR_OAUTH_ACTIVE));
        draw_text(180.0f, 205.0f, RGBA8(190, 193, 205, 255), 0.62f,
                  "ux0:data/vitatube/auth.json");

        draw_rounded_rectangle(180.0f, 320.0f, 260.0f, 52.0f, 10.0f, RGBA8(220, 35, 45, 255));
        draw_text_with_buttons(210.0f, 354.0f, RGBA8(255, 255, 255, 255), 0.64f, i18n_str(STR_OAUTH_SIGNOUT));

        char back_btn[48];
        snprintf(back_btn, sizeof(back_btn), "[O] %s", i18n_str(STR_PLAYER_BACK));
        draw_rounded_rectangle(460.0f, 320.0f, 240.0f, 52.0f, 10.0f, RGBA8(48, 50, 60, 255));
        draw_text_with_buttons(515.0f, 354.0f, RGBA8(235, 238, 245, 255), 0.64f, back_btn);
        return;
    }

    if (oauth_worker_state == 1) {
        draw_text(180.0f, 190.0f, RGBA8(235, 238, 245, 255), 0.78f,
                  i18n_str(STR_OAUTH_CONNECTING));
    } else if (oauth_worker_state == 2 && oauth_device_code.user_code[0] != '\0') {
        draw_text(180.0f, 155.0f, RGBA8(220, 223, 232, 255), 0.66f,
                  i18n_str(STR_OAUTH_STEP1));
        draw_text(200.0f, 192.0f, RGBA8(95, 185, 255, 255), 0.86f,
                  oauth_device_code.verification_url[0]
                      ? oauth_device_code.verification_url
                      : "https://www.google.com/device");

        draw_text(180.0f, 240.0f, RGBA8(220, 223, 232, 255), 0.66f,
                  i18n_str(STR_OAUTH_STEP2));

        draw_rounded_rectangle(260.0f, 258.0f, 440.0f, 68.0f, 12.0f, RGBA8(38, 40, 50, 255));
        draw_rounded_outline(260.0f, 258.0f, 440.0f, 68.0f, 12.0f, 2.0f, RGBA8(255, 255, 255, 255));
        draw_text(355.0f, 305.0f, RGBA8(255, 255, 255, 255), 1.22f,
                  oauth_device_code.user_code);

        static const char *wait_dots[] = {
            "...", "..", "."
        };
        unsigned int d = (anim_tick / 15) % 3;
        draw_text(180.0f, 368.0f, RGBA8(180, 220, 190, 255), 0.60f, wait_dots[d]);
    } else {
        draw_text(180.0f, 165.0f, RGBA8(230, 232, 240, 255), 0.70f,
                  i18n_str(STR_OAUTH_INTRO));
        draw_text(180.0f, 200.0f, RGBA8(165, 168, 178, 255), 0.58f,
                  "Google OAuth 2.0 Device Flow");

        draw_rounded_rectangle(180.0f, 295.0f, 360.0f, 54.0f, 10.0f, RGBA8(220, 30, 45, 255));
        draw_text_with_buttons(205.0f, 330.0f, RGBA8(255, 255, 255, 255), 0.66f,
                               i18n_str(STR_OAUTH_GENERATE));
    }

    draw_text_with_buttons(180.0f, 455.0f, RGBA8(145, 148, 158, 255), 0.56f,
                           i18n_str(STR_OAUTH_FOOTER));
}

static void draw_history_icon(float cx, float cy, float r, unsigned int color)
{
    (void)r;
    draw_ui_icon(UI_ICON_HISTORIAL, cx, cy, 15.0f, color);
}

static void draw_backspace_icon(float cx, float cy, unsigned int color)
{
    draw_ui_icon(UI_ICON_BORRAR_LINEAS, cx, cy, 18.0f, color);
}

static unsigned int get_search_recommended_count(void)
{
    if (online_video_count > 0) return online_video_count > 12 ? 12 : online_video_count;
    if (subs_video_count > 0) return subs_video_count > 12 ? 12 : subs_video_count;
    return 0;
}

static const YoutubeVideo *get_search_recommended_item(unsigned int idx, vita2d_texture **out_tex)
{
    if (out_tex) *out_tex = NULL;
    if (online_video_count > 0) {
        if (idx >= online_video_count) return NULL;
        const YoutubeVideo *v = &online_videos[idx];
        if (out_tex) *out_tex = online_thumbnails[idx];
        return v;
    }
    if (subs_video_count > 0) {
        if (idx >= subs_video_count) return NULL;
        const YoutubeVideo *v = &subs_videos[idx];
        if (out_tex) *out_tex = subs_thumbnails[idx];
        return v;
    }
    return NULL;
}

static void draw_search_shelf_row(const char *heading, float title_y, int is_watch_again,
                                  int is_row_focused, unsigned int sel_idx, unsigned int scroll_off)
{
    draw_text(34.0f, title_y, RGBA8(255, 255, 255, 255), 0.78f, heading);

    unsigned int total = is_watch_again ? history_count() : get_search_recommended_count();
    if (total > 12) total = 12;

    float cy = title_y + 14.0f;
    float cw = 274.0f;
    float ch = 154.0f;

    if (total == 0) {
        draw_text(34.0f, cy + 40.0f, RGBA8(145, 148, 158, 255), 0.56f,
                  is_watch_again ? "Aun no tienes videos vistos recientemente" : "Cargando recomendaciones...");
        return;
    }

    for (unsigned int k = 0; k < 4 && (scroll_off + k) < total; ++k) {
        unsigned int idx = scroll_off + k;
        float cx = 34.0f + (float)k * 294.0f;
        if (cx >= 956.0f) break;

        int is_peek = (k == 3);
        int is_card_focused = (is_row_focused && !is_peek && sel_idx == idx);
        if (is_card_focused) {
            draw_rounded_outline(cx - 3.0f, cy - 3.0f, cw + 6.0f, ch + 6.0f, 12.0f, 2.5f,
                                 RGBA8(255, 255, 255, 255));
        }

        const YoutubeVideo *v = NULL;
        vita2d_texture *t = NULL;
        if (is_watch_again) {
            v = history_get(idx);
            if (v) t = find_history_card_texture(idx, v);
        } else {
            v = get_search_recommended_item(idx, &t);
            if (!t && v) t = find_history_card_texture(idx, v);
        }

        if (t) {
            float tw = (float)vita2d_texture_get_width(t);
            float th = (float)vita2d_texture_get_height(t);
            vita2d_draw_texture_scale(t, cx, cy,
                                      tw > 0.0f ? cw / tw : 1.0f,
                                      th > 0.0f ? ch / th : 1.0f);
        } else {
            draw_rounded_rectangle(cx, cy, cw, ch, 8.0f, RGBA8(32, 32, 32, 255));
            vita2d_draw_fill_circle(cx + cw * 0.5f, cy + ch * 0.5f, 18.0f, RGBA8(48, 48, 48, 255));
            draw_ui_icon(UI_ICON_PLAY, cx + cw * 0.5f + 1.0f, cy + ch * 0.5f, 16.0f, RGBA8(130, 130, 130, 255));
        }

        draw_rounded_corner_mask(cx, cy, cw, ch, 8.0f, RGBA8(15, 15, 15, 255));
        if (is_peek) continue;

        if (v && v->is_live) {
            float bw = 78.0f, b_h = 20.0f;
            float bx = cx + cw - bw - 6.0f, b_y = cy + ch - b_h - 6.0f;
            draw_rounded_rectangle(bx, b_y, bw, b_h, 4.0f, RGBA8(220, 10, 35, 255));
            draw_ui_icon(UI_ICON_DIRECTO, bx + 12.0f, b_y + 10.0f, 14.0f, RGBA8(255, 255, 255, 255));
            draw_text(bx + 22.0f, b_y + 14.5f, RGBA8(255, 255, 255, 255), 0.52f, "EN VIVO");
        } else if (v && v->duration > 0 && v->duration < 86400) {
            char dur[16] = {0};
            format_duration(v->duration, dur, sizeof(dur));
            float tw = font ? pgf_text_width_cached(0.44f, dur) : 28.0f;
            float bw = tw + 10.0f;
            float b_h = 16.0f;
            float bx = cx + cw - bw - 6.0f, b_y = cy + ch - b_h - 6.0f;
            draw_rounded_rectangle(bx, b_y, bw, b_h, 3.5f, RGBA8(0, 0, 0, 225));
            draw_text(bx + 5.0f, b_y + 12.0f, RGBA8(255, 255, 255, 255), 0.44f, dur);
        }

        const char *raw_title = (v && v->title[0]) ? v->title : "Video";
        const char *raw_chan = (v && v->channel[0]) ? v->channel : "VitaTube";
        char card_title[40];
        char card_chan[32];
        shorten_title(raw_title, card_title, sizeof(card_title));
        shorten_title(raw_chan, card_chan, sizeof(card_chan));
        draw_title_with_emojis(cx, cy + ch + 18.0f, RGBA8(255, 255, 255, 255), 0.62f, card_title);
        draw_text(cx, cy + ch + 36.0f, RGBA8(160, 160, 160, 255), 0.50f, card_chan);
    }
}

static void draw_search_input_pill(float px, float py, float pw)
{
    draw_rounded_rectangle(px, py, pw, 34.0f, 17.0f, RGBA8(38, 38, 38, 255));
    if (keyboard_text[0] != 0) {
        /* Cachear recorte visible y ancho del cursor para no medir UTF-8 en bucle a 60 FPS */
        if (pw != s_pill_cached_pw || strcmp(keyboard_text, s_pill_cached_text) != 0) {
            snprintf(s_pill_cached_text, sizeof(s_pill_cached_text), "%s", keyboard_text);
            s_pill_cached_pw = pw;
            const char *vis = s_pill_cached_text;
            float max_txt_w = pw - 36.0f;
            float w = measure_text_width_with_spaces(0.70f, vis);
            while (*vis && w > max_txt_w) {
                unsigned char ch = (unsigned char)*vis;
                if ((ch & 0xE0) == 0xC0) vis += 2;
                else if ((ch & 0xF0) == 0xE0) vis += 3;
                else if ((ch & 0xF8) == 0xF0) vis += 4;
                else vis += 1;
                w = measure_text_width_with_spaces(0.70f, vis);
            }
            s_pill_cached_offset = (size_t)(vis - s_pill_cached_text);
            s_pill_cached_txt_w = w;
        }
        const char *vis_start = keyboard_text + s_pill_cached_offset;
        draw_text(px + 18.0f, py + 25.0f, RGBA8(245, 245, 245, 255), 0.70f, vis_start);
        if ((anim_tick / 20) % 2 == 0) {
            float cursor_x = px + 18.0f + s_pill_cached_txt_w + 1.0f;
            if (cursor_x > px + pw - 14.0f) cursor_x = px + pw - 14.0f;
            vita2d_draw_rectangle(cursor_x, py + 7.0f, 2.0f, 20.0f, RGBA8(255, 255, 255, 255));
        }
    } else {
        draw_text(px + 18.0f, py + 25.0f, RGBA8(140, 140, 140, 255), 0.70f, i18n_str(STR_SEARCH_PLACEHOLDER));
    }
}

static void draw_search_view(void)
{
    vita2d_draw_rectangle(0, 0, 960, 544, RGBA8(15, 15, 15, 255));

    if (search_section == SEARCH_SECTION_WATCH_AGAIN) {
        /* Vista desplazada hacia abajo: pildora Buscar arriba + "De las busquedas recomendadas" + "Ver de nuevo" */
        draw_search_input_pill(34.0f, 12.0f, 280.0f);

        draw_search_shelf_row(i18n_str(STR_SEARCH_RECOMMENDED), 68.0f, 0, 0,
                              search_carousel_selected, search_rec_scroll);
        draw_search_shelf_row(i18n_str(STR_SEARCH_WATCH_AGAIN), 296.0f, 1, 1,
                              search_watch_selected, search_watch_scroll);

        vita2d_draw_rectangle(0, 508, 960, 36, RGBA8(15, 15, 15, 238));
        draw_text_with_buttons(34.0f, 530.0f, RGBA8(120, 120, 120, 255), 0.48f,
                               i18n_str(STR_HINT_SEARCH_SCREEN));
        return;
    }

    /* 1. Barra superior: Pildora Buscar con cursor exacto */
    draw_search_input_pill(34.0f, 14.0f, 280.0f);

    /* 2. Columna izquierda: Sugerencias si el usuario escribe, o historial si esta vacio */
    int is_showing_suggestions = (keyboard_text[0] != 0 && live_suggestions_count > 0);
    unsigned int item_count = is_showing_suggestions ? live_suggestions_count : recent_search_count;
    if (item_count > 5) item_count = 5;

    for (unsigned int i = 0; i < item_count; ++i) {
        float hy = 58.0f + (float)i * 36.0f;
        int is_hist_focused = (search_section == SEARCH_SECTION_HISTORY && search_history_selected == i);

        if (is_hist_focused) {
            draw_rounded_rectangle(34.0f, hy, 280.0f, 32.0f, 16.0f, RGBA8(255, 255, 255, 255));
        }

        unsigned int icon_color = is_hist_focused ? RGBA8(15, 15, 15, 255) : RGBA8(160, 160, 160, 255);
        unsigned int text_color = is_hist_focused ? RGBA8(15, 15, 15, 255) : RGBA8(210, 210, 210, 255);

        if (is_showing_suggestions) {
            draw_ui_icon(UI_ICON_BUSCAR, 50.0f, hy + 16.0f, 14.0f, icon_color);
        } else {
            draw_history_icon(50.0f, hy + 16.0f, 5.5f, icon_color);
        }

        const char *item_text = is_showing_suggestions ? live_suggestions[i] : recent_searches[i];
        char hist_disp[36];
        shorten_title(item_text, hist_disp, sizeof(hist_disp));
        draw_text(66.0f, hy + 22.0f, text_color, 0.58f, hist_disp);
    }

    /* 3. Teclado Leanback (8 columnas x 4 filas) */
    const char *(*keys)[8] = search_symbols_mode ? search_keys_123 : search_keys_abc;
    for (unsigned int r = 0; r < 4; ++r) {
        for (unsigned int c = 0; c < 8; ++c) {
            float kx = 340.0f + (float)c * 40.0f;
            float ky = 26.0f + (float)r * 38.0f;
            int is_key_focused = (search_section == SEARCH_SECTION_KEYBOARD &&
                                  keyboard_row == r && keyboard_column == c);
            const char *k = keys[r][c];

            if (is_key_focused) {
                draw_rounded_rectangle(kx, ky, 34.0f, 32.0f, 6.0f, RGBA8(255, 255, 255, 255));
            }

            unsigned int k_color = is_key_focused ? RGBA8(15, 15, 15, 255) : RGBA8(230, 230, 230, 255);

            if (strcmp(k, "DEL") == 0) {
                draw_backspace_icon(kx + 17.0f, ky + 16.0f, k_color);
            } else if (strcmp(k, "&123") == 0 || strcmp(k, "ABC") == 0) {
                draw_text(kx + 3.0f, ky + 21.0f, k_color, 0.50f, k);
            } else {
                draw_text(kx + 11.0f, ky + 23.0f, k_color, 0.72f, k);
            }
        }
    }

    /* 4. Fila 4: Botones de accion [ESPACIO] [BORRAR] [BUSCAR] */
    float by = 180.0f;
    float bh = 32.0f;
    float btn_x[3] = { 340.0f, 444.0f, 548.0f };
    float btn_w[3] = { 96.0f, 96.0f, 112.0f };
    const char *btn_labels[3] = {
        i18n_str(STR_KEY_SPACE),
        i18n_str(STR_KEY_DELETE),
        i18n_str(STR_KEY_SEARCH)
    };

    for (unsigned int b = 0; b < 3; ++b) {
        int is_btn_focused = (search_section == SEARCH_SECTION_KEYBOARD &&
                              keyboard_row == 4 && keyboard_column == b);

        if (is_btn_focused) {
            draw_rounded_rectangle(btn_x[b], by, btn_w[b], bh, 6.0f, RGBA8(255, 255, 255, 255));
        } else {
            draw_rounded_rectangle(btn_x[b], by, btn_w[b], bh, 6.0f, RGBA8(38, 38, 38, 255));
        }

        unsigned int b_color = is_btn_focused ? RGBA8(15, 15, 15, 255) : RGBA8(210, 210, 210, 255);
        float lw = (ui_font || font) ? pgf_text_width_cached(0.56f, btn_labels[b]) : 50.0f;
        float tx_off = (btn_w[b] - lw) * 0.5f;
        if (tx_off < 4.0f) tx_off = 4.0f;
        draw_text(btn_x[b] + tx_off, by + 22.0f, b_color, 0.56f, btn_labels[b]);
    }

    /* 5. Fila 1 inferior: "De las busquedas recomendadas" (con miniaturas reales) */
    draw_search_shelf_row(i18n_str(STR_SEARCH_RECOMMENDED), 246.0f, 0,
                          (search_section == SEARCH_SECTION_CAROUSEL),
                          search_carousel_selected, search_rec_scroll);

    /* Asomo sutil del titulo de la fila 2 "Ver de nuevo" debajo si hay historial */
    if (history_count() > 0) {
        draw_text(34.0f, 496.0f, RGBA8(155, 158, 168, 255), 0.66f, i18n_str(STR_SEARCH_WATCH_AGAIN));
    }

    /* 6. Barra inferior con atajos de botones */
    vita2d_draw_rectangle(0, 508, 960, 36, RGBA8(15, 15, 15, 238));
    draw_text_with_buttons(34.0f, 530.0f, RGBA8(120, 120, 120, 255), 0.48f,
                           i18n_str(STR_HINT_SEARCH_SCREEN));
}

static void advance_to_next_short(void)
{
    unsigned int total_sh = active_shorts_count();
    if (total_sh == 0) return;
    if (shorts_index + 1 < total_sh) {
        shorts_auto_advance_pending = 0;
        start_short_playback(shorts_index + 1);
        status_message = channel_shorts_active ? "Siguiente Short del canal" : "Siguiente Short";
    } else if (channel_shorts_active) {
        /* En Shorts de un canal nunca mezclar Shorts globales: avisar fin de lista del canal */
        status_message = "Ultimo Short del canal";
    } else {
        /* Nunca borrar la pantalla ni reiniciar la interfaz de Shorts: precargar mas y avanzar automaticamente al llegar */
        shorts_auto_advance_pending = 1;
        if (shorts_prefetch_state == 0) {
            start_shorts_prefetch();
        }
        status_message = "Cargando mas Shorts...";
    }
}

static void switch_to_sidebar_view(unsigned int new_view)
{
    if (channel_shorts_active) {
        close_channel_shorts();
    }
    if (channel_view_active) {
        close_channel_view();
    }
    unsigned int prev_view = active_view;
    if (prev_view == 1 && new_view != 1 && !player_active) {
        flush_watch_progress();
        video_player_close();
        shorts_playing_index = -1;
        shorts_show_comments = 0;
        shorts_phone_mode = 0;
    }

    active_view = new_view;
    selected_sidebar = new_view;
    home_more_auto_scroll_pending = 0;
    cancel_search_worker();
    search_results_active = 0;
    clear_thumbnails(search_thumbnails);
    search_label[0] = 0;
    sidebar_active = 0;
    content_offset = 0;
    selected_row = 0;
    selected_column = 0;
    shorts_touch_start_x = -1;
    shorts_touch_start_y = -1;
    shorts_swipe_handled = 0;

    if (new_view == 1 && loaded_feed_view == 1 && online_video_count > 0) {
        /* Filtrar cualquier Short que ya haya sido visto antes de volver a mostrar el feed */
        unsigned int write_idx = 0;
        for (unsigned int i = 0; i < online_video_count; i++) {
            if (!youtube_is_video_watched(online_videos[i].id)) {
                if (write_idx != i) {
                    online_videos[write_idx] = online_videos[i];
                    online_thumbnails[write_idx] = online_thumbnails[i];
                    online_thumbnails[i] = NULL;
                }
                write_idx++;
            } else if (online_thumbnails[i]) {
                vita2d_wait_rendering_done();
                vita2d_free_texture(online_thumbnails[i]);
                online_thumbnails[i] = NULL;
            }
        }
        online_video_count = write_idx;
        shorts_index = 0;
        shorts_playing_index = -1;
        if (online_video_count < 4) {
            online_video_count = 0;
        }
    }

    if (new_view == 0 || new_view == 1 || new_view == 2) {
        if (loaded_feed_view != (int)new_view || online_video_count == 0) {
            /* Si ya estamos cargando esta misma vista, no cancelar ni duplicar la peticion */
            if (prev_view == new_view && startup_worker_state == 1) {
                return;
            }
            stop_startup_worker();
            clear_thumbnails(online_thumbnails);
            if (new_view == 0 || new_view == 2) {
                clear_thumbnails(home_shorts_thumbnails);
                home_shorts_count = 0;
                home_shorts_thumbs_done = 0;
            }
            online_video_count = 0;
            shorts_index = 0;
            shorts_playing_index = -1;
            shorts_show_comments = 0;
            status_message = (new_view == 1) ? i18n_str(STR_LOADING_SHORTS)
                           : (new_view == 2) ? i18n_str(STR_LOADING_TRENDING)
                           : i18n_str(STR_LOADING_HOME);
            start_startup_request();
        } else if (new_view == 1 && online_video_count > 0) {
            status_message = "Reproduciendo Shorts";
            if (shorts_playing_index != (int)shorts_index) {
                start_short_playback(shorts_index < online_video_count ? shorts_index : 0);
            }
        } else {
            status_message = i18n_str(STR_SELECT_VIDEO_HINT);
        }
    } else if (new_view == 3) {
        if (youtube_has_subscriptions()) {
            if (subs_video_count == 0 && subs_worker_state != 1) {
                status_message = "Cargando suscripciones...";
                start_subs_request();
            } else {
                if (subs_worker_state == 0 && subs_thread >= 0) {
                    memset(subs_thumb_attempted, 0, sizeof(subs_thumb_attempted));
                    int next_sub = pick_next_visible_thumb_idx(subs_thumbnails, subs_thumb_attempted,
                                                               subs_video_count, content_offset);
                    if (next_sub >= 0) {
                        subs_thumbnail_index = (unsigned int)next_sub;
                        subs_worker_state = 3;
                    }
                }
                status_message = "Suscripciones";
            }
        } else {
            status_message = "Suscribete a un canal o inicia sesion";
        }
    } else if (new_view == 4) {
        history_thumb_limit = ONLINE_VIDEO_CAPACITY;
        start_history_thumbnails();
        status_message = "Biblioteca y videos vistos";
    } else if (new_view == 5) {
        status_message = i18n_str(STR_SET_TITLE);
    }
}

void home_init(void)
{
    log_event("home_init");
    font = vita2d_load_default_pgf();
    int loaded_buckets = 0;
    for (int i = 0; i < UI_FONT_BUCKET_COUNT; i++) {
        ui_fonts[i] = vita2d_load_font_mem(g_ui_font_ttf, g_ui_font_ttf_size);
        if (ui_fonts[i]) loaded_buckets++;
    }
    ui_font = (loaded_buckets == UI_FONT_BUCKET_COUNT) ? 1 : 0;
    int test_w = (ui_font && ui_fonts[5]) ? vita2d_font_text_width(ui_fonts[5], s_ui_font_px[5], "VitaTube") : -1;
    vt_log(VT_LOG_INFO, "[UI] Fuente FreeType DejaVuSans (mem): %d/%d buckets (test_w=%d)",
           loaded_buckets, UI_FONT_BUCKET_COUNT, test_w);
    load_button_icons();
    init_gxm_helper_textures();
    selected_row = 0;
    selected_column = 0;
    content_offset = 0;
    selected_sidebar = 0;
    active_view = 0;
    player_active = 0;
    search_results_active = 0;
    sidebar_active = 0;
    status_message = i18n_str(STR_SELECT_VIDEO_HINT);
    keyboard_active = 0;
    keyboard_text[0] = 0;
    search_label[0] = 0;
    strncpy(account_username, youtube_username(), sizeof(account_username) - 1);
    account_username[sizeof(account_username) - 1] = 0;
    account_password[0] = 0;
    account_view = 0;
    account_confirm_password[0] = 0;
    account_field = 0;
    account_status = youtube_is_logged_in()
        ? "Sesion guardada en esta consola"
        : "Inicia sesion con Google";
    online_video_count = 0;
    search_video_count = 0;
    subs_video_count = 0;
    subs_worker_state = 0;
    loaded_feed_view = -1;
    shorts_index = 0;
    shorts_playing_index = -1;
    shorts_focus_btn = SHORTS_BTN_LIKE;
    shorts_show_comments = 0;
    shorts_phone_mode = 0;
    shorts_phone_clockwise = 0;
    s_phone_ui_dirty = 1;
    home_shorts_count = 0;
    home_shorts_thumbs_done = 0;
    anim_tick = 0;
    thumb_nav_cooldown = 0;
    thumb_decoded_this_frame = 0;
    previous_back_touch_y = -1;
    previous_touch_x = -1;
    previous_touch_y = -1;
    touch_wait_release = 0;
    memset(online_thumbnails, 0, sizeof(online_thumbnails));
    memset(home_shorts_thumbnails, 0, sizeof(home_shorts_thumbnails));
    memset(search_thumbnails, 0, sizeof(search_thumbnails));
    memset(subs_thumbnails, 0, sizeof(subs_thumbnails));
    memset(history_thumbnails, 0, sizeof(history_thumbnails));
    memset(history_thumb_ids, 0, sizeof(history_thumb_ids));
    memset(channel_live_thumbs, 0, sizeof(channel_live_thumbs));
    memset(channel_video_thumbs, 0, sizeof(channel_video_thumbs));
    memset(channel_post_thumbs, 0, sizeof(channel_post_thumbs));
    memset(channel_short_thumbs, 0, sizeof(channel_short_thumbs));
    memset(&channel_page, 0, sizeof(channel_page));
    memset(&player_channel_brief, 0, sizeof(player_channel_brief));
    channel_view_active = 0;
    channel_shorts_active = 0;
    saved_feed_shorts_index = 0;
    player_show_channel_card = 0;
    load_recent_searches();
    start_startup_request();
    start_user_avatar_request();
    if (suggestions_thread < 0) {
        suggestions_worker_state = 0;
        suggestions_thread = create_bg_worker_thread("VitaTubeSuggestions", suggestions_worker,
                                                     178, 64 * 1024);
        if (suggestions_thread >= 0) {
            sceKernelStartThread(suggestions_thread, 0, NULL);
        }
    }
}

void home_update(unsigned int pressed, const SceTouchData *touch, const SceTouchData *touch_back)
{
    ++anim_tick;
    thumb_decoded_this_frame = 0;
    thumb_uploaded_this_frame = 0;
    if (touch_wait_release) {
        if (!touch || touch->reportNum == 0) {
            touch_wait_release = 0;
            previous_touch_x = -1;
            previous_touch_y = -1;
            shorts_touch_start_x = -1;
            shorts_touch_start_y = -1;
            shorts_swipe_handled = 0;
            keyboard_touch_latched = 0;
        } else {
            touch = NULL;
        }
    }
    int back_touch_enabled = !((channel_shorts_active || (active_view == 1 && !search_results_active)) && shorts_phone_mode);
    if (pressed != 0 || (touch && touch->reportNum > 0) || (back_touch_enabled && touch_back && touch_back->reportNum > 0)) {
        thumb_nav_cooldown = 18;
    } else if (thumb_nav_cooldown > 0) {
        thumb_nav_cooldown--;
    }
    update_startup_loading();
    update_search_loading();
    update_subs_loading();
    update_history_loading();
    update_channel_loading();
    update_player();
    video_player_update();
    if (player_active || channel_shorts_active || (active_view == 1 && !search_results_active)) {
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF);
    }
    if (player_overlay_timer > 0) player_overlay_timer--;

    if (keyboard_active) {
        if (keyboard_target == 0) {
            /* Actualizar sugerencias automaticas de Piped */
            if (keyboard_text[0] == 0) {
                live_suggestions_count = 0;
                suggestions_last_fetched[0] = 0;
                suggestions_query[0] = 0;
            } else if (strcmp(keyboard_text, suggestions_last_fetched) != 0 && suggestions_worker_state == 0) {
                strncpy(suggestions_query, keyboard_text, sizeof(suggestions_query) - 1);
                suggestions_query[sizeof(suggestions_query) - 1] = 0;
                suggestions_worker_state = 1;
            }

            /* Navegacion estilo YouTube TV para la pantalla de busqueda */
            if (pressed & SCE_CTRL_CIRCLE) {
                audio_play_cancel();
                keyboard_active = 0;
                status_message = "Busqueda cancelada";
                return;
            }

            if (pressed & SCE_CTRL_START) {
                if (keyboard_text[0] != 0) {
                    audio_play_select();
                    keyboard_confirm();
                }
                return;
            }

            if (pressed & SCE_CTRL_SQUARE) {
                keyboard_backspace();
                audio_play_nav();
                return;
            }

            if (search_section == SEARCH_SECTION_KEYBOARD) {
                if (pressed & SCE_CTRL_LEFT) {
                    audio_play_nav();
                    if (keyboard_column > 0) {
                        keyboard_column--;
                    } else {
                        search_section = SEARCH_SECTION_HISTORY;
                        int is_showing_sugg = (keyboard_text[0] != 0 && live_suggestions_count > 0);
                        unsigned int cnt = is_showing_sugg ? live_suggestions_count : recent_search_count;
                        if (cnt > 5) cnt = 5;
                        search_history_selected = keyboard_row < cnt ? keyboard_row : (cnt > 0 ? cnt - 1 : 0);
                    }
                } else if (pressed & SCE_CTRL_RIGHT) {
                    audio_play_nav();
                    unsigned int max_col = (keyboard_row == 4) ? 2 : 7;
                    if (keyboard_column < max_col) {
                        keyboard_column++;
                    }
                } else if (pressed & SCE_CTRL_UP) {
                    audio_play_nav();
                    if (keyboard_row == 4) {
                        keyboard_row = 3;
                        keyboard_column = (keyboard_column == 0) ? 1 : (keyboard_column == 1 ? 4 : 6);
                    } else if (keyboard_row > 0) {
                        keyboard_row--;
                    }
                } else if (pressed & SCE_CTRL_DOWN) {
                    audio_play_nav();
                    if (keyboard_row < 3) {
                        keyboard_row++;
                    } else if (keyboard_row == 3) {
                        keyboard_row = 4;
                        if (keyboard_column <= 2) keyboard_column = 0;
                        else if (keyboard_column <= 4) keyboard_column = 1;
                        else keyboard_column = 2;
                    } else if (keyboard_row == 4) {
                        unsigned int rec_cnt = get_search_recommended_count();
                        if (rec_cnt > 0) {
                            search_section = SEARCH_SECTION_CAROUSEL;
                            unsigned int want = search_rec_scroll + (keyboard_column < 3 ? keyboard_column : 2);
                            search_carousel_selected = want < rec_cnt ? want : (rec_cnt - 1);
                        } else if (history_count() > 0) {
                            search_section = SEARCH_SECTION_WATCH_AGAIN;
                            search_watch_selected = 0;
                            search_watch_scroll = 0;
                        }
                    }
                } else if (pressed & SCE_CTRL_CROSS) {
                    audio_play_select();
                    if (keyboard_row < 4) {
                        const char *(*keys)[8] = search_symbols_mode ? search_keys_123 : search_keys_abc;
                        const char *k = keys[keyboard_row][keyboard_column];
                        if (strcmp(k, "DEL") == 0) {
                            keyboard_backspace();
                        } else if (strcmp(k, "&123") == 0) {
                            search_symbols_mode = 1;
                        } else if (strcmp(k, "ABC") == 0) {
                            search_symbols_mode = 0;
                        } else {
                            append_search_key_lowercase(k);
                        }
                    } else if (keyboard_row == 4) {
                        if (keyboard_column == 0) {
                            size_t cur_len = strlen(keyboard_text);
                            if (cur_len + 1 < sizeof(keyboard_text)) {
                                keyboard_text[cur_len] = ' ';
                                keyboard_text[cur_len + 1] = 0;
                            }
                        } else if (keyboard_column == 1) {
                            keyboard_backspace();
                        } else if (keyboard_column == 2) {
                            if (keyboard_text[0] != 0) {
                                keyboard_confirm();
                            }
                        }
                    }
                }
            } else if (search_section == SEARCH_SECTION_HISTORY) {
                int is_showing_sugg = (keyboard_text[0] != 0 && live_suggestions_count > 0);
                unsigned int cnt = is_showing_sugg ? live_suggestions_count : recent_search_count;
                if (cnt > 5) cnt = 5;

                if (pressed & SCE_CTRL_UP) {
                    audio_play_nav();
                    if (search_history_selected > 0) {
                        search_history_selected--;
                    }
                } else if (pressed & SCE_CTRL_DOWN) {
                    audio_play_nav();
                    if (search_history_selected + 1 < cnt) {
                        search_history_selected++;
                    } else {
                        unsigned int rec_cnt = get_search_recommended_count();
                        if (rec_cnt > 0) {
                            search_section = SEARCH_SECTION_CAROUSEL;
                            search_carousel_selected = search_rec_scroll < rec_cnt ? search_rec_scroll : 0;
                        } else if (history_count() > 0) {
                            search_section = SEARCH_SECTION_WATCH_AGAIN;
                            search_watch_selected = 0;
                            search_watch_scroll = 0;
                        }
                    }
                } else if (pressed & SCE_CTRL_RIGHT) {
                    audio_play_nav();
                    search_section = SEARCH_SECTION_KEYBOARD;
                    keyboard_row = search_history_selected < 4 ? search_history_selected : 3;
                    keyboard_column = 0;
                } else if (pressed & SCE_CTRL_CROSS) {
                    if (cnt > 0 && search_history_selected < cnt) {
                        audio_play_select();
                        const char *picked = is_showing_sugg
                            ? live_suggestions[search_history_selected]
                            : recent_searches[search_history_selected];
                        strncpy(keyboard_text, picked, sizeof(keyboard_text) - 1);
                        keyboard_text[sizeof(keyboard_text) - 1] = 0;
                        keyboard_confirm();
                    }
                }
            } else if (search_section == SEARCH_SECTION_CAROUSEL) {
                unsigned int rec_cnt = get_search_recommended_count();
                if (pressed & SCE_CTRL_LEFT) {
                    audio_play_nav();
                    if (search_carousel_selected > 0) {
                        search_carousel_selected--;
                        if (search_carousel_selected < search_rec_scroll) {
                            search_rec_scroll = search_carousel_selected;
                        }
                    }
                } else if (pressed & SCE_CTRL_RIGHT) {
                    audio_play_nav();
                    if (rec_cnt > 0 && search_carousel_selected + 1 < rec_cnt) {
                        search_carousel_selected++;
                        if (search_carousel_selected >= search_rec_scroll + 3) {
                            search_rec_scroll = search_carousel_selected - 2;
                        }
                    }
                } else if (pressed & SCE_CTRL_UP) {
                    audio_play_nav();
                    search_section = SEARCH_SECTION_KEYBOARD;
                    keyboard_row = 4;
                    keyboard_column = (search_carousel_selected - search_rec_scroll) < 3
                        ? (search_carousel_selected - search_rec_scroll) : 2;
                } else if (pressed & SCE_CTRL_DOWN) {
                    if (history_count() > 0) {
                        audio_play_nav();
                        search_section = SEARCH_SECTION_WATCH_AGAIN;
                        unsigned int hcnt = history_count();
                        if (hcnt > 12) hcnt = 12;
                        if (search_watch_selected >= hcnt) search_watch_selected = 0;
                        if (search_watch_scroll > search_watch_selected) search_watch_scroll = search_watch_selected;
                    }
                } else if (pressed & SCE_CTRL_CROSS) {
                    const YoutubeVideo *target_vid = get_search_recommended_item(search_carousel_selected, NULL);
                    if (target_vid) {
                        audio_play_select();
                        keyboard_active = 0;
                        open_player_for_video(target_vid);
                        status_message = "Consultando streams...";
                    }
                }
            } else if (search_section == SEARCH_SECTION_WATCH_AGAIN) {
                unsigned int hcnt = history_count();
                if (hcnt > 12) hcnt = 12;
                if (pressed & SCE_CTRL_LEFT) {
                    audio_play_nav();
                    if (search_watch_selected > 0) {
                        search_watch_selected--;
                        if (search_watch_selected < search_watch_scroll) {
                            search_watch_scroll = search_watch_selected;
                        }
                    }
                } else if (pressed & SCE_CTRL_RIGHT) {
                    audio_play_nav();
                    if (hcnt > 0 && search_watch_selected + 1 < hcnt) {
                        search_watch_selected++;
                        if (search_watch_selected >= search_watch_scroll + 3) {
                            search_watch_scroll = search_watch_selected - 2;
                        }
                    }
                } else if (pressed & SCE_CTRL_UP) {
                    audio_play_nav();
                    search_section = SEARCH_SECTION_CAROUSEL;
                } else if (pressed & SCE_CTRL_CROSS) {
                    if (search_watch_selected < hcnt) {
                        const YoutubeVideo *target_vid = history_get(search_watch_selected);
                        if (target_vid) {
                            audio_play_select();
                            keyboard_active = 0;
                            open_player_for_video(target_vid);
                            status_message = "Consultando streams...";
                        }
                    }
                }
            }

            /* Soporte tactil en busqueda */
            if (touch && touch->reportNum > 0 && !keyboard_touch_latched) {
                int tx = touch->report[0].x / 2;
                int ty = touch->report[0].y / 2;
                keyboard_touch_latched = 1;

                if (search_section == SEARCH_SECTION_WATCH_AGAIN) {
                    if (ty < 60) {
                        audio_play_nav();
                        search_section = SEARCH_SECTION_KEYBOARD;
                        return;
                    }
                    if (ty >= 82 && ty <= 268) {
                        for (unsigned int k = 0; k < 3; k++) {
                            float cx = 34.0f + (float)k * 294.0f;
                            if (tx >= cx && tx <= cx + 274.0f) {
                                unsigned int idx = search_rec_scroll + k;
                                const YoutubeVideo *tv = get_search_recommended_item(idx, NULL);
                                if (tv) {
                                    audio_play_select();
                                    search_section = SEARCH_SECTION_CAROUSEL;
                                    search_carousel_selected = idx;
                                    keyboard_active = 0;
                                    open_player_for_video(tv);
                                    status_message = "Consultando streams...";
                                }
                                return;
                            }
                        }
                    }
                    if (ty >= 308 && ty <= 496) {
                        unsigned int hcnt = history_count();
                        if (hcnt > 12) hcnt = 12;
                        for (unsigned int k = 0; k < 3; k++) {
                            float cx = 34.0f + (float)k * 294.0f;
                            if (tx >= cx && tx <= cx + 274.0f) {
                                unsigned int idx = search_watch_scroll + k;
                                if (idx < hcnt) {
                                    const YoutubeVideo *tv = history_get(idx);
                                    if (tv) {
                                        audio_play_select();
                                        search_watch_selected = idx;
                                        keyboard_active = 0;
                                        open_player_for_video(tv);
                                        status_message = "Consultando streams...";
                                    }
                                }
                                return;
                            }
                        }
                    }
                    return;
                }

                if (tx >= 34 && tx <= 314 && ty >= 58 && ty <= 238) {
                    unsigned int h_idx = (unsigned int)((ty - 58) / 36);
                    int is_showing_sugg = (keyboard_text[0] != 0 && live_suggestions_count > 0);
                    unsigned int cnt = is_showing_sugg ? live_suggestions_count : recent_search_count;
                    if (cnt > 5) cnt = 5;

                    if (h_idx < cnt) {
                        search_section = SEARCH_SECTION_HISTORY;
                        search_history_selected = h_idx;
                        const char *picked = is_showing_sugg
                            ? live_suggestions[h_idx]
                            : recent_searches[h_idx];
                        strncpy(keyboard_text, picked, sizeof(keyboard_text) - 1);
                        keyboard_text[sizeof(keyboard_text) - 1] = 0;
                        keyboard_confirm();
                        return;
                    }
                }

                if (tx >= 340 && tx < 660 && ty >= 26 && ty < 178) {
                    unsigned int r = (unsigned int)((ty - 26) / 38);
                    unsigned int c = (unsigned int)((tx - 340) / 40);
                    if (r < 4 && c < 8) {
                        search_section = SEARCH_SECTION_KEYBOARD;
                        keyboard_row = r;
                        keyboard_column = c;
                        const char *(*keys)[8] = search_symbols_mode ? search_keys_123 : search_keys_abc;
                        const char *k = keys[r][c];
                        if (strcmp(k, "DEL") == 0) {
                            keyboard_backspace();
                        } else if (strcmp(k, "&123") == 0) {
                            search_symbols_mode = 1;
                        } else if (strcmp(k, "ABC") == 0) {
                            search_symbols_mode = 0;
                        } else {
                            append_search_key_lowercase(k);
                        }
                        return;
                    }
                }

                if (tx >= 340 && tx <= 660 && ty >= 180 && ty <= 212) {
                    search_section = SEARCH_SECTION_KEYBOARD;
                    keyboard_row = 4;
                    if (tx < 440) {
                        keyboard_column = 0;
                        size_t cur_len = strlen(keyboard_text);
                        if (cur_len + 1 < sizeof(keyboard_text)) {
                            keyboard_text[cur_len] = ' ';
                            keyboard_text[cur_len + 1] = 0;
                        }
                    } else if (tx < 544) {
                        keyboard_column = 1;
                        keyboard_backspace();
                    } else {
                        keyboard_column = 2;
                        if (keyboard_text[0] != 0) {
                            keyboard_confirm();
                        }
                    }
                    return;
                }

                if (ty >= 260 && ty <= 462) {
                    for (unsigned int k = 0; k < 3; k++) {
                        float cx = 34.0f + (float)k * 294.0f;
                        if (tx >= cx && tx <= cx + 274.0f) {
                            unsigned int idx = search_rec_scroll + k;
                            const YoutubeVideo *target_vid = get_search_recommended_item(idx, NULL);
                            if (target_vid) {
                                audio_play_select();
                                search_section = SEARCH_SECTION_CAROUSEL;
                                search_carousel_selected = idx;
                                keyboard_active = 0;
                                open_player_for_video(target_vid);
                                status_message = "Consultando streams...";
                            }
                            return;
                        }
                    }
                } else if (ty > 470 && history_count() > 0) {
                    audio_play_nav();
                    search_section = SEARCH_SECTION_WATCH_AGAIN;
                    return;
                }
            } else if (touch && touch->reportNum == 0) {
                keyboard_touch_latched = 0;
            }
            return;
        }

        if (pressed & SCE_CTRL_LEFT) {
            keyboard_column = keyboard_column == 0 ? 9 : keyboard_column - 1;
        } else if (pressed & SCE_CTRL_RIGHT) {
            keyboard_column = (keyboard_column + 1) % 10;
        } else if (pressed & SCE_CTRL_UP) {
            keyboard_row = keyboard_row == 0 ? 4 : keyboard_row - 1;
        } else if (pressed & SCE_CTRL_DOWN) {
            keyboard_row = (keyboard_row + 1) % 5;
        } else if (pressed & SCE_CTRL_CROSS) {
            keyboard_press();
        } else if (pressed & SCE_CTRL_CIRCLE) {
            audio_play_cancel();
            keyboard_active = 0;
            status_message = "Busqueda cancelada";
        }

        if (touch && touch->reportNum == 0) {
            keyboard_touch_latched = 0;
        } else if (touch && touch->reportNum > 0 &&
                   !keyboard_touch_latched) {
            int x = touch->report[0].x / 2;
            int y = touch->report[0].y / 2;
            int start;
            keyboard_touch_latched = 1;
            if (y >= 325 && y < 464) {
                keyboard_row = (unsigned int)((y - 325) / 36);
                start = keyboard_row == 0 ? 105 : 70;
                if (x < start) {
                    return;
                }

                keyboard_column = (unsigned int)((x - start) /
                    (keyboard_row == 0 ? 75 : 82));
                if (keyboard_row < 4) {
                    unsigned int row_length =
                        (unsigned int)strlen(keyboard_rows[keyboard_row]);
                    if (keyboard_column < row_length) {
                        keyboard_press();
                    }
                }
            } else if (y >= 470 && y < 530) {
                if (x < 220) {
                    keyboard_row = 4; keyboard_column = 0; keyboard_press();
                } else if (x < 410) {
                    keyboard_row = 4; keyboard_column = 1; keyboard_press();
                } else if (x < 600) {
                    keyboard_row = 4; keyboard_column = 2; keyboard_press();
                } else if (x < 790) {
                    keyboard_row = 4; keyboard_column = 3; keyboard_press();
                } else {
                    keyboard_active = 0;
                }
            }
        }
        return;
    }

    if (account_view) {
        if (oauth_worker_state == 3) {
            oauth_worker_state = 0;
            account_view = 0;
            status_message = "Cuenta de Google vinculada con exito";
            clear_thumbnails(online_thumbnails);
            online_video_count = 0;
            subs_video_count = 0;
            subs_worker_state = 0;
            start_startup_request();
            start_user_avatar_request();
            if (active_view == 3) {
                start_subs_request();
            }
            return;
        }

        if (pressed & SCE_CTRL_CIRCLE) {
            stop_oauth_worker();
            oauth_worker_state = 0;
            account_view = 0;
            audio_play_cancel();
            return;
        }

        if (pressed & SCE_CTRL_CROSS) {
            audio_play_select();
            if (youtube_is_logged_in()) {
                youtube_logout();
                free_user_avatar_texture();
                subs_video_count = 0;
                subs_worker_state = 0;
                status_message = "Sesion cerrada";
            } else if (oauth_worker_state != 1 && oauth_worker_state != 2) {
                start_oauth_flow();
            }
            return;
        }

        if (touch && touch->reportNum > 0 && previous_touch_x < 0) {
            int tx = touch->report[0].x / 2;
            int ty = touch->report[0].y / 2;
            if (youtube_is_logged_in()) {
                if (ty >= 316 && ty <= 376 && tx >= 176 && tx <= 444) {
                    audio_play_select();
                    youtube_logout();
                    free_user_avatar_texture();
                    subs_video_count = 0;
                    subs_worker_state = 0;
                    status_message = "Sesion cerrada";
                    touch_wait_release = 1;
                } else if (ty >= 316 && ty <= 376 && tx >= 456 && tx <= 704) {
                    stop_oauth_worker();
                    oauth_worker_state = 0;
                    account_view = 0;
                    audio_play_cancel();
                    touch_wait_release = 1;
                }
            } else if (oauth_worker_state != 1 && oauth_worker_state != 2 &&
                       ty >= 290 && ty <= 354 && tx >= 176 && tx <= 524) {
                audio_play_select();
                start_oauth_flow();
                touch_wait_release = 1;
            }
            previous_touch_x = tx;
            previous_touch_y = ty;
        } else if (!touch || touch->reportNum == 0) {
            previous_touch_x = -1;
            previous_touch_y = -1;
        }
        return;
    }

    if (pressed & SCE_CTRL_SELECT) {
        if ((channel_shorts_active || (active_view == 1 && !search_results_active && !sidebar_active)) && shorts_phone_mode) {
            shorts_phone_clockwise = !shorts_phone_clockwise;
            s_phone_ui_dirty = 1;
            audio_play_nav();
            status_message = "Orientacion vertical invertida";
            return;
        }
        log_event("search_open_source=select");
        open_search_dialog();
        return;
    }

    if (player_active) {
        /* Si ocurrio un error al cargar el video/directo, permitir Reintentar o Volver */
        if (player_error_msg[0] != '\0' || video_player_get_status() == VPLAYER_ERROR) {
            player_show_settings = 0;
            player_show_desc = 0;
            if (pressed & SCE_CTRL_CIRCLE) {
                video_player_close();
                player_active = 0;
                player_error_msg[0] = '\0';
                status_message = "Video detenido";
                audio_play_cancel();
                return;
            }
            if (pressed & SCE_CTRL_CROSS) {
                audio_play_select();
                innertube_invalidate_stream_cache();
                http_invalidate_hls_manifest_cache();
                player_url[0] = '\0';
                player_switch_quality(player_quality);
                return;
            }
            if (touch && touch->reportNum > 0 && previous_touch_x < 0) {
                int tx = touch->report[0].x / 2;
                int ty = touch->report[0].y / 2;
                if (ty >= 235 && ty <= 280) {
                    if (tx >= 260 && tx <= 460) {
                        audio_play_select();
                        innertube_invalidate_stream_cache();
                        http_invalidate_hls_manifest_cache();
                        player_url[0] = '\0';
                        player_switch_quality(player_quality);
                    } else if (tx >= 500 && tx <= 700) {
                        video_player_close();
                        player_active = 0;
                        player_error_msg[0] = '\0';
                        status_message = "Video detenido";
                        audio_play_cancel();
                    }
                }
            }
            return;
        }

        /* Descartar overlay de configuracion si esta abierto */
        if (player_show_settings) {
            if (player_show_quality_list) {
                if (pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_LEFT)) {
                    player_show_quality_list = 0;
                    player_overlay_timer = 240;
                    audio_play_cancel();
                    return;
                }
                if (pressed & SCE_CTRL_UP) {
                    if (player_quality_opt_count > 0) {
                        player_quality_cursor = (player_quality_cursor - 1 + player_quality_opt_count) % player_quality_opt_count;
                        audio_play_nav();
                    }
                    player_overlay_timer = 240;
                    return;
                }
                if (pressed & SCE_CTRL_DOWN) {
                    if (player_quality_opt_count > 0) {
                        player_quality_cursor = (player_quality_cursor + 1) % player_quality_opt_count;
                        audio_play_nav();
                    }
                    player_overlay_timer = 240;
                    return;
                }
                if (pressed & SCE_CTRL_CROSS) {
                    if (player_quality_opt_count > 0 &&
                        player_quality_cursor >= 0 &&
                        player_quality_cursor < player_quality_opt_count) {
                        HttpQualityOption sel = player_quality_opts[player_quality_cursor];
                        player_show_quality_list = 0;
                        player_show_settings = 0;
                        player_switch_quality_ex(sel.height, sel.fps);
                        audio_play_select();
                    }
                    player_overlay_timer = 240;
                    return;
                }
                return;
            }

            if (player_show_audio_list) {
                if (pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_LEFT)) {
                    player_show_audio_list = 0;
                    player_overlay_timer = 240;
                    audio_play_cancel();
                    return;
                }
                if (pressed & SCE_CTRL_UP) {
                    if (player_audio_opt_count > 0) {
                        player_audio_cursor = (player_audio_cursor - 1 + player_audio_opt_count) % player_audio_opt_count;
                        if (player_audio_cursor < player_audio_scroll) {
                            player_audio_scroll = player_audio_cursor;
                        } else if (player_audio_cursor >= player_audio_scroll + 7) {
                            player_audio_scroll = player_audio_cursor - 6;
                        }
                        audio_play_nav();
                    }
                    player_overlay_timer = 240;
                    return;
                }
                if (pressed & SCE_CTRL_DOWN) {
                    if (player_audio_opt_count > 0) {
                        player_audio_cursor = (player_audio_cursor + 1) % player_audio_opt_count;
                        if (player_audio_cursor < player_audio_scroll) {
                            player_audio_scroll = player_audio_cursor;
                        } else if (player_audio_cursor >= player_audio_scroll + 7) {
                            player_audio_scroll = player_audio_cursor - 6;
                        }
                        audio_play_nav();
                    }
                    player_overlay_timer = 240;
                    return;
                }
                if (pressed & SCE_CTRL_CROSS) {
                    if (player_audio_opt_count > 0 &&
                        player_audio_cursor >= 0 &&
                        player_audio_cursor < player_audio_opt_count) {
                        HttpAudioTrackOption sel = player_audio_opts[player_audio_cursor];
                        char act_id[64] = {0};
                        http_get_active_audio_track(act_id, sizeof(act_id), NULL, 0);
                        player_show_audio_list = 0;
                        player_show_settings = 0;
                        if (strcmp(act_id, sel.id) != 0) {
                            player_switch_audio_track(sel.id);
                        }
                        audio_play_select();
                    }
                    player_overlay_timer = 240;
                    return;
                }
                return;
            }

            if (player_show_sub_list) {
                int total_sub_items = player_sub_track_count + 1; /* 0 = Desactivados, 1..N = pistas */
                if (pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_LEFT)) {
                    player_show_sub_list = 0;
                    player_overlay_timer = 240;
                    audio_play_cancel();
                    return;
                }
                if (pressed & SCE_CTRL_UP) {
                    if (total_sub_items > 1) {
                        player_sub_cursor = (player_sub_cursor - 1 + total_sub_items) % total_sub_items;
                        if (player_sub_cursor < player_sub_scroll) {
                            player_sub_scroll = player_sub_cursor;
                        } else if (player_sub_cursor >= player_sub_scroll + 7) {
                            player_sub_scroll = player_sub_cursor - 6;
                        }
                        audio_play_nav();
                    }
                    player_overlay_timer = 240;
                    return;
                }
                if (pressed & SCE_CTRL_DOWN) {
                    if (total_sub_items > 1) {
                        player_sub_cursor = (player_sub_cursor + 1) % total_sub_items;
                        if (player_sub_cursor < player_sub_scroll) {
                            player_sub_scroll = player_sub_cursor;
                        } else if (player_sub_cursor >= player_sub_scroll + 7) {
                            player_sub_scroll = player_sub_cursor - 6;
                        }
                        audio_play_nav();
                    }
                    player_overlay_timer = 240;
                    return;
                }
                if (pressed & SCE_CTRL_CROSS) {
                    int chosen = player_sub_cursor - 1; /* -1 = Desactivados */
                    player_show_sub_list = 0;
                    player_show_settings = 0;
                    start_subtitle_load(chosen);
                    audio_play_select();
                    player_overlay_timer = 240;
                    return;
                }
                return;
            }

            if (pressed & SCE_CTRL_CIRCLE) {
                player_show_settings = 0;
                player_show_quality_list = 0;
                player_show_audio_list = 0;
                player_show_sub_list = 0;
                player_overlay_timer = 240;
                audio_play_cancel();
                return;
            }
            if (pressed & SCE_CTRL_UP) {
                player_settings_selected = (player_settings_selected + 3) % 4;
                audio_play_nav();
                player_overlay_timer = 240;
                return;
            }
            if (pressed & SCE_CTRL_DOWN) {
                player_settings_selected = (player_settings_selected + 1) % 4;
                audio_play_nav();
                player_overlay_timer = 240;
                return;
            }
            if (player_settings_selected == 0) {
                /* Abrir lista real de calidades disponibles del video */
                if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_RIGHT)) {
                    refresh_player_quality_list();
                    player_show_quality_list = 1;
                    audio_play_select();
                    player_overlay_timer = 240;
                    return;
                }
            } else if (player_settings_selected == 1) {
                /* Abrir lista de pistas de audio / idiomas disponibles */
                if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_RIGHT)) {
                    refresh_player_audio_list();
                    player_show_audio_list = 1;
                    audio_play_select();
                    player_overlay_timer = 240;
                    return;
                }
            } else if (player_settings_selected == 2) {
                /* Abrir lista de subtitulos disponibles */
                if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_RIGHT)) {
                    refresh_player_sub_list();
                    player_show_sub_list = 1;
                    audio_play_select();
                    player_overlay_timer = 240;
                    return;
                }
            } else if (player_settings_selected == 3) {
                /* Tiempo de reproduccion */
                if (pressed & SCE_CTRL_LEFT) {
                    video_player_seek(-30);
                    audio_play_nav();
                    player_overlay_timer = 240;
                    return;
                } else if (pressed & SCE_CTRL_RIGHT) {
                    video_player_seek(30);
                    audio_play_nav();
                    player_overlay_timer = 240;
                    return;
                } else if (pressed & SCE_CTRL_CROSS) {
                    video_player_seek_to(0);
                    audio_play_select();
                    player_overlay_timer = 240;
                    return;
                }
            }
            return;
        }

        /* Descartar overlay de descripcion con Circulo o Cruz si esta abierto */
        if (player_show_desc) {
            if (pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_CROSS)) {
                player_show_desc = 0;
                player_overlay_timer = 240;
                audio_play_cancel();
                return;
            }
            return;
        }

        /* Navegar y descartar overlay de comentarios en el reproductor de video */
        if (player_show_comments) {
            if (pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_CROSS | SCE_CTRL_SQUARE)) {
                player_show_comments = 0;
                player_overlay_timer = 240;
                audio_play_cancel();
                return;
            }
            if ((pressed & SCE_CTRL_DOWN) && shorts_comment_scroll + 1 < shorts_comment_count) {
                shorts_comment_scroll++;
                audio_play_nav();
            } else if ((pressed & SCE_CTRL_UP) && shorts_comment_scroll > 0) {
                shorts_comment_scroll--;
                audio_play_nav();
            }
            player_overlay_timer = 240;
            return;
        }

        /* Tarjeta emergente de canal sobre el video (estilo YouTube TV: Suscribirse / Ir al canal) */
        if (player_show_channel_card) {
            if (pressed & SCE_CTRL_CIRCLE) {
                player_show_channel_card = 0;
                player_overlay_timer = 240;
                audio_play_cancel();
                return;
            }
            if (pressed & (SCE_CTRL_UP | SCE_CTRL_DOWN)) {
                player_channel_card_btn = !player_channel_card_btn;
                audio_play_nav();
                return;
            }
            if (pressed & SCE_CTRL_CROSS) {
                audio_play_select();
                if (player_channel_card_btn == 0) {
                    const char *ch_nm = player_channel_brief.name[0]
                        ? player_channel_brief.name : player_video_author;
                    player_is_subscribed = youtube_toggle_channel_subscription(ch_nm);
                    subs_video_count = 0;
                    subs_worker_state = 0;
                } else {
                    YoutubeChannelBrief go_brief = player_channel_brief;
                    char go_name[96];
                    snprintf(go_name, sizeof(go_name), "%s",
                             go_brief.name[0] ? go_brief.name : player_video_author);
                    flush_watch_progress();
                    video_player_close();
                    player_active = 0;
                    player_show_channel_card = 0;
                    player_error_msg[0] = '\0';
                    open_channel_view(go_brief.channel_id, go_name,
                                      go_brief.handle, go_brief.subscribers);
                    touch_wait_release = 1;
                }
                return;
            }
            if (touch && touch->reportNum > 0 && previous_touch_x < 0) {
                int tx = touch->report[0].x / 2;
                int ty = touch->report[0].y / 2;
                if (tx < 600) {
                    player_show_channel_card = 0;
                    player_overlay_timer = 240;
                    audio_play_cancel();
                    touch_wait_release = 1;
                } else if (tx >= 624 && tx <= 920 && ty >= 262 && ty <= 314) {
                    player_channel_card_btn = 0;
                    audio_play_select();
                    const char *ch_nm = player_channel_brief.name[0]
                        ? player_channel_brief.name : player_video_author;
                    player_is_subscribed = youtube_toggle_channel_subscription(ch_nm);
                    subs_video_count = 0;
                    subs_worker_state = 0;
                    touch_wait_release = 1;
                } else if (tx >= 624 && tx <= 920 && ty >= 320 && ty <= 372) {
                    player_channel_card_btn = 1;
                    audio_play_select();
                    YoutubeChannelBrief go_brief = player_channel_brief;
                    char go_name[96];
                    snprintf(go_name, sizeof(go_name), "%s",
                             go_brief.name[0] ? go_brief.name : player_video_author);
                    flush_watch_progress();
                    video_player_close();
                    player_active = 0;
                    player_show_channel_card = 0;
                    player_error_msg[0] = '\0';
                    open_channel_view(go_brief.channel_id, go_name,
                                      go_brief.handle, go_brief.subscribers);
                    touch_wait_release = 1;
                }
                previous_touch_x = tx;
                previous_touch_y = ty;
            } else if (!touch || touch->reportNum == 0) {
                previous_touch_x = -1;
                previous_touch_y = -1;
            }
            return;
        }

        /* Salir del reproductor con Circulo */
        if (pressed & SCE_CTRL_CIRCLE) {
            flush_watch_progress();
            clear_player_subtitles();
            video_player_close();
            player_active = 0;
            player_error_msg[0] = '\0';
            status_message = "Video detenido";
            audio_play_cancel();
            return;
        }

        /* Toggle OSD manual con Cuadrado */
        if (pressed & SCE_CTRL_SQUARE) {
            if (player_overlay_timer > 0) player_overlay_timer = 0;
            else player_overlay_timer = 240;
            return;
        }

        /* Seek rapido con L / R Triggers */
        if (pressed & SCE_CTRL_LTRIGGER) {
            video_player_seek(-10);
            player_overlay_timer = 240;
        } else if (pressed & SCE_CTRL_RTRIGGER) {
            video_player_seek(10);
            player_overlay_timer = 240;
        }

        /* Si el overlay esta apagado, cualquier boton direccional o Cruz lo despierta primero */
        if (player_overlay_timer == 0 && (pressed & (SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT | SCE_CTRL_CROSS))) {
            player_overlay_timer = 240;
            return;
        }

        /* Navegacion por secciones */
        if (player_focus_section == PLAYER_FOCUS_SEEKBAR) {
            if (pressed & SCE_CTRL_LEFT) {
                video_player_seek(-10);
                audio_play_nav();
                player_overlay_timer = 240;
            } else if (pressed & SCE_CTRL_RIGHT) {
                video_player_seek(10);
                audio_play_nav();
                player_overlay_timer = 240;
            } else if (pressed & SCE_CTRL_DOWN) {
                player_focus_section = PLAYER_FOCUS_CONTROLS;
                audio_play_nav();
                player_overlay_timer = 240;
            } else if (pressed & SCE_CTRL_UP) {
                player_overlay_timer = 0;
            } else if (pressed & SCE_CTRL_CROSS) {
                video_player_toggle_pause();
                audio_play_select();
                player_overlay_timer = 240;
            }
        } else if (player_focus_section == PLAYER_FOCUS_CONTROLS) {
            if (pressed & SCE_CTRL_LEFT) {
                if (player_focus_btn > 0) {
                    player_focus_btn--;
                    audio_play_nav();
                }
                player_overlay_timer = 240;
            } else if (pressed & SCE_CTRL_RIGHT) {
                if (player_focus_btn < PLAYER_BTN_COUNT - 1) {
                    player_focus_btn++;
                    audio_play_nav();
                }
                player_overlay_timer = 240;
            } else if (pressed & SCE_CTRL_UP) {
                player_focus_section = PLAYER_FOCUS_SEEKBAR;
                audio_play_nav();
                player_overlay_timer = 240;
            } else if (pressed & SCE_CTRL_DOWN) {
                if (player_related_count > 0) {
                    player_focus_section = PLAYER_FOCUS_CAROUSEL;
                    audio_play_nav();
                    player_overlay_timer = 240;
                }
            } else if (pressed & SCE_CTRL_CROSS) {
                audio_play_select();
                player_overlay_timer = 240;
                switch (player_focus_btn) {
                    case PLAYER_BTN_AVATAR:
                        player_show_channel_card = 1;
                        player_channel_card_btn = 0;
                        player_show_desc = 0;
                        player_show_comments = 0;
                        player_show_settings = 0;
                        break;
                    case PLAYER_BTN_DESC:
                        player_show_desc = !player_show_desc;
                        player_show_comments = 0;
                        player_show_settings = 0;
                        player_show_channel_card = 0;
                        break;
                    case PLAYER_BTN_SUBS:
                        player_is_subscribed = youtube_toggle_channel_subscription(player_video_author);
                        subs_video_count = 0;
                        subs_worker_state = 0;
                        break;
                    case PLAYER_BTN_PREV: {
                        uint64_t cur_sec = video_player_get_current_time() / 1000;
                        if (cur_sec > 3) {
                            video_player_seek(-(int64_t)cur_sec);
                        } else if (history_count() > 1) {
                            const YoutubeVideo *prev = history_get(1);
                            if (prev) {
                                YoutubeVideo v = *prev;
                                open_player_for_video(&v);
                            }
                        }
                        break;
                    }
                    case PLAYER_BTN_PLAY:
                        video_player_toggle_pause();
                        break;
                    case PLAYER_BTN_NEXT: {
                        if (player_related_count > 0) {
                            YoutubeVideo next_v = player_related_videos[0];
                            open_player_for_video(&next_v);
                        }
                        break;
                    }
                    case PLAYER_BTN_LIKE:
                        player_like_state = (player_like_state == 1) ? 0 : 1;
                        youtube_set_video_rating(player_video_id, player_like_state);
                        break;
                    case PLAYER_BTN_DISLIKE:
                        player_like_state = (player_like_state == -1) ? 0 : -1;
                        youtube_set_video_rating(player_video_id, player_like_state);
                        break;
                    case PLAYER_BTN_COMMENTS:
                        player_show_comments = !player_show_comments;
                        player_show_desc = 0;
                        player_show_settings = 0;
                        shorts_comment_scroll = 0;
                        if (player_show_comments && shorts_comment_count == 0 && shorts_meta_state != 1) {
                            start_shorts_meta_request(player_video_id);
                        }
                        break;
                    case PLAYER_BTN_SAVE:
                        if (player_related_count > 0) {
                            history_add(&player_related_videos[0]);
                        }
                        break;
                    case PLAYER_BTN_THANKS:
                        player_like_state = 1;
                        youtube_set_video_rating(player_video_id, 1);
                        break;
                    case PLAYER_BTN_SETTINGS:
                        player_show_settings = !player_show_settings;
                        player_show_quality_list = 0;
                        player_show_audio_list = 0;
                        player_show_sub_list = 0;
                        player_show_desc = 0;
                        player_show_comments = 0;
                        player_settings_selected = 0;
                        break;
                    default:
                        break;
                }
            }
        } else if (player_focus_section == PLAYER_FOCUS_CAROUSEL) {
            if (pressed & SCE_CTRL_LEFT) {
                if (player_carousel_idx > 0) {
                    player_carousel_idx--;
                    audio_play_nav();
                }
                player_overlay_timer = 240;
            } else if (pressed & SCE_CTRL_RIGHT) {
                if (player_carousel_idx < player_related_count - 1) {
                    player_carousel_idx++;
                    audio_play_nav();
                }
                player_overlay_timer = 240;
            } else if (pressed & SCE_CTRL_UP) {
                player_focus_section = PLAYER_FOCUS_CONTROLS;
                audio_play_nav();
                player_overlay_timer = 240;
            } else if (pressed & SCE_CTRL_CROSS) {
                if (player_carousel_idx < player_related_count) {
                    audio_play_select();
                    YoutubeVideo selected = player_related_videos[player_carousel_idx];
                    open_player_for_video(&selected);
                }
            }
        }

        /* Soporte Touch en el reproductor */
        if (touch && touch->reportNum > 0) {
            if (previous_touch_x < 0) {
                player_overlay_timer = 240;
                int touch_x = touch->report[0].x / 2;
                int touch_y = touch->report[0].y / 2;

                /* Tocar centro de video: Play/Pause */
                if (touch_y < 330) {
                    video_player_toggle_pause();
                } else if (touch_y >= 335 && touch_y <= 360 && touch_x >= 34 && touch_x <= 926) {
                    /* Barra de progreso */
                    float p = (float)(touch_x - 34) / 892.0f;
                    if (p < 0.0f) p = 0.0f;
                    if (p > 1.0f) p = 1.0f;
                    uint64_t dur_ms = video_player_get_duration();
                    unsigned int total_sec = (player_video_duration > 0) ? player_video_duration : ((dur_ms > 0) ? (unsigned int)(dur_ms / 1000) : 0);
                    if (total_sec > 0 && !player_video_is_live) {
                        video_player_seek_to((uint64_t)(p * total_sec * 1000.0f));
                    }
                } else if (touch_y >= 370 && touch_y <= 415) {
                    /* Boton de Play/Pause */
                    if (touch_x >= 455 && touch_x <= 515) {
                        video_player_toggle_pause();
                    } else if (touch_x >= 415 && touch_x <= 455) {
                        video_player_seek(-10);
                    } else if (touch_x >= 515 && touch_x <= 555) {
                        if (player_related_count > 0) {
                            YoutubeVideo next_v = player_related_videos[0];
                            open_player_for_video(&next_v);
                        }
                    } else if (touch_x >= 28 && touch_x <= 72) {
                        player_show_channel_card = 1;
                        player_channel_card_btn = 0;
                        player_show_desc = 0;
                        player_show_comments = 0;
                        player_show_settings = 0;
                        touch_wait_release = 1;
                    } else if (touch_x >= 74 && touch_x <= 170) {
                        player_show_desc = !player_show_desc;
                        player_show_comments = 0;
                        player_show_settings = 0;
                        player_show_channel_card = 0;
                    } else if (touch_x >= 178 && touch_x <= 276) {
                        player_is_subscribed = youtube_toggle_channel_subscription(player_video_author);
                        subs_video_count = 0;
                        subs_worker_state = 0;
                    } else if (touch_x >= 660 && touch_x <= 702) {
                        player_like_state = (player_like_state == 1) ? 0 : 1;
                        youtube_set_video_rating(player_video_id, player_like_state);
                    } else if (touch_x >= 704 && touch_x <= 746) {
                        player_like_state = (player_like_state == -1) ? 0 : -1;
                        youtube_set_video_rating(player_video_id, player_like_state);
                    } else if (touch_x >= 748 && touch_x <= 790) {
                        player_show_comments = !player_show_comments;
                        player_show_desc = 0;
                        player_show_settings = 0;
                        shorts_comment_scroll = 0;
                        if (player_show_comments && shorts_comment_count == 0 && shorts_meta_state != 1) {
                            start_shorts_meta_request(player_video_id);
                        }
                    }
                } else if (touch_y >= 435 && touch_y <= 526) {
                    /* Tocar tarjeta de video relacionado */
                    for (unsigned int c = 0; c < player_related_count; ++c) {
                        float cx = 34.0f + (float)c * 170.0f - player_carousel_scroll;
                        if (touch_x >= cx && touch_x <= cx + 156.0f) {
                            YoutubeVideo selected = player_related_videos[c];
                            open_player_for_video(&selected);
                            break;
                        }
                    }
                }
            }
            previous_touch_x = touch->report[0].x;
            previous_touch_y = touch->report[0].y;
        } else {
            previous_touch_x = -1;
            previous_touch_y = -1;
        }
        return;
    }

    /* =========================================================================
     * VISTA COMPLETA DE CANAL (Estilo YouTube TV: Banner, En vivo, Videos, Publicaciones, Shorts)
     * ========================================================================= */
    if (channel_view_active && !channel_shorts_active) {
        if (channel_post_modal_idx >= 0) {
            if (pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_CROSS)) {
                channel_post_modal_idx = -1;
                audio_play_cancel();
                return;
            }
            if (touch && touch->reportNum > 0 && previous_touch_x < 0) {
                channel_post_modal_idx = -1;
                audio_play_cancel();
                touch_wait_release = 1;
            } else if (!touch || touch->reportNum == 0) {
                previous_touch_x = -1;
                previous_touch_y = -1;
            }
            return;
        }

        if (channel_desc_modal) {
            if (pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_CROSS | SCE_CTRL_SQUARE)) {
                channel_desc_modal = 0;
                audio_play_cancel();
                return;
            }
            if (touch && touch->reportNum > 0 && previous_touch_x < 0) {
                channel_desc_modal = 0;
                audio_play_cancel();
                touch_wait_release = 1;
            } else if (!touch || touch->reportNum == 0) {
                previous_touch_x = -1;
                previous_touch_y = -1;
            }
            return;
        }

        if (pressed & SCE_CTRL_CIRCLE) {
            audio_play_cancel();
            close_channel_view();
            return;
        }

        if (channel_section_count > 0) {
            if (channel_focus_sec >= channel_section_count) {
                channel_focus_sec = channel_section_count - 1;
            }
            ChannelSection *cur = &channel_sections[channel_focus_sec];

            if (pressed & SCE_CTRL_UP) {
                if (channel_focus_sec > 0) {
                    channel_focus_sec--;
                    ChannelSection *ns = &channel_sections[channel_focus_sec];
                    if (channel_focus_col >= ns->count) {
                        channel_focus_col = ns->count > 0 ? (ns->count - 1) : 0;
                    }
                    audio_play_nav();
                }
            } else if (pressed & SCE_CTRL_DOWN) {
                if (channel_focus_sec + 1 < channel_section_count) {
                    channel_focus_sec++;
                    ChannelSection *ns = &channel_sections[channel_focus_sec];
                    if (channel_focus_col >= ns->count) {
                        channel_focus_col = ns->count > 0 ? (ns->count - 1) : 0;
                    }
                    audio_play_nav();
                }
            } else if (pressed & SCE_CTRL_LEFT) {
                if (channel_focus_col > 0) {
                    channel_focus_col--;
                    if (channel_focus_col < channel_sec_scroll[channel_focus_sec]) {
                        channel_sec_scroll[channel_focus_sec] = channel_focus_col;
                    }
                    audio_play_nav();
                }
            } else if (pressed & SCE_CTRL_RIGHT) {
                if (channel_focus_col + 1 < cur->count) {
                    channel_focus_col++;
                    unsigned int vis = (cur->type == CH_SEC_SHORTS) ? 5 : 3;
                    if (cur->type != CH_SEC_HEADER && cur->type != CH_SEC_MORE_VIDEOS) {
                        if (channel_focus_col >= channel_sec_scroll[channel_focus_sec] + vis) {
                            channel_sec_scroll[channel_focus_sec] = channel_focus_col - vis + 1;
                        }
                    }
                    audio_play_nav();
                }
            } else if ((pressed & SCE_CTRL_SQUARE) && cur->type == CH_SEC_HEADER &&
                       channel_page.description[0] != '\0') {
                channel_desc_modal = 1;
                audio_play_select();
            } else if (pressed & SCE_CTRL_CROSS) {
                audio_play_select();
                if (cur->type == CH_SEC_HEADER) {
                    if (channel_focus_col == 0) {
                        if (channel_page.live_count > 0) {
                            open_player_for_video(&channel_page.live_videos[0]);
                        } else if (channel_page.video_count > 0) {
                            open_player_for_video(&channel_page.videos[0]);
                        } else if (channel_page.shorts_count > 0) {
                            open_channel_short_at(0);
                        } else {
                            status_message = "No hay videos disponibles";
                        }
                    } else {
                        const char *ch_nm = channel_page.name[0] ? channel_page.name : channel_req_name;
                        channel_is_subscribed = youtube_toggle_channel_subscription(ch_nm);
                        subs_video_count = 0;
                        subs_worker_state = 0;
                        status_message = channel_is_subscribed ? "Suscrito al canal" : "Suscripcion cancelada";
                    }
                } else if (cur->type == CH_SEC_LIVE) {
                    unsigned int idx = cur->start_idx + channel_focus_col;
                    if (idx < channel_page.live_count) {
                        open_player_for_video(&channel_page.live_videos[idx]);
                    }
                } else if (cur->type == CH_SEC_VIDEOS_TOP || cur->type == CH_SEC_MORE_VIDEOS) {
                    unsigned int idx = cur->start_idx + channel_focus_col;
                    if (idx < channel_page.video_count) {
                        open_player_for_video(&channel_page.videos[idx]);
                    }
                } else if (cur->type == CH_SEC_POSTS) {
                    unsigned int idx = cur->start_idx + channel_focus_col;
                    if (idx < channel_page.post_count) {
                        channel_post_modal_idx = (int)idx;
                    }
                } else if (cur->type == CH_SEC_SHORTS) {
                    unsigned int idx = cur->start_idx + channel_focus_col;
                    if (idx < channel_page.shorts_count) {
                        open_channel_short_at(idx);
                    }
                }
            }
        }

        /* Soporte tactil en Vista de Canal */
        if (touch && touch->reportNum > 0) {
            int tx = touch->report[0].x / 2;
            int ty = touch->report[0].y / 2;
            if (previous_touch_x < 0) {
                if (tx >= 36 && tx <= 290 && ty <= 58) {
                    audio_play_select();
                    open_search_dialog();
                    touch_wait_release = 1;
                } else if (channel_focus_sec == 0) {
                    /* Botones dentro de la tarjeta flotante del canal */
                    if (ty >= 308 && ty <= 362 && tx >= 50 && tx <= 228) {
                        channel_focus_col = 0;
                        audio_play_select();
                        if (channel_page.live_count > 0) open_player_for_video(&channel_page.live_videos[0]);
                        else if (channel_page.video_count > 0) open_player_for_video(&channel_page.videos[0]);
                        else if (channel_page.shorts_count > 0) open_channel_short_at(0);
                        touch_wait_release = 1;
                    } else if (ty >= 308 && ty <= 362 && tx >= 232 && tx <= 380) {
                        channel_focus_col = 1;
                        audio_play_select();
                        const char *ch_nm = channel_page.name[0] ? channel_page.name : channel_req_name;
                        channel_is_subscribed = youtube_toggle_channel_subscription(ch_nm);
                        subs_video_count = 0;
                        subs_worker_state = 0;
                        touch_wait_release = 1;
                    } else if (ty >= 232 && ty <= 304 && tx >= 40 && tx <= 495 &&
                               channel_page.description[0] != '\0') {
                        channel_desc_modal = 1;
                        audio_play_select();
                        touch_wait_release = 1;
                    } else if (ty >= 405 && channel_section_count > 1) {
                        channel_focus_sec = 1;
                        channel_focus_col = 0;
                        audio_play_nav();
                        touch_wait_release = 1;
                    }
                } else if (channel_focus_sec < channel_section_count) {
                    ChannelSection *cur = &channel_sections[channel_focus_sec];
                    if (ty >= 95 && ty <= 405) {
                        unsigned int sc = channel_sec_scroll[channel_focus_sec];
                        unsigned int step = (cur->type == CH_SEC_SHORTS) ? 174 : 292;
                        unsigned int col = (tx > 36) ? (unsigned int)((tx - 36) / step) : 0;
                        unsigned int target = sc + col;
                        if (target < cur->count) {
                            if (channel_focus_col == target) {
                                audio_play_select();
                                if (cur->type == CH_SEC_LIVE) open_player_for_video(&channel_page.live_videos[cur->start_idx + target]);
                                else if (cur->type == CH_SEC_VIDEOS_TOP || cur->type == CH_SEC_MORE_VIDEOS) open_player_for_video(&channel_page.videos[cur->start_idx + target]);
                                else if (cur->type == CH_SEC_POSTS) channel_post_modal_idx = (int)(cur->start_idx + target);
                                else if (cur->type == CH_SEC_SHORTS) open_channel_short_at(cur->start_idx + target);
                                touch_wait_release = 1;
                            } else {
                                channel_focus_col = target;
                                audio_play_nav();
                            }
                        }
                    } else if (ty > 420 && channel_focus_sec + 1 < channel_section_count) {
                        channel_focus_sec++;
                        channel_focus_col = 0;
                        audio_play_nav();
                        touch_wait_release = 1;
                    }
                }
            } else {
                int dy = ty - previous_touch_y;
                if (dy < -42 && channel_focus_sec + 1 < channel_section_count) {
                    channel_focus_sec++;
                    channel_focus_col = 0;
                    audio_play_nav();
                    touch_wait_release = 1;
                } else if (dy > 42 && channel_focus_sec > 0) {
                    channel_focus_sec--;
                    channel_focus_col = 0;
                    audio_play_nav();
                    touch_wait_release = 1;
                }
            }
            previous_touch_x = tx;
            previous_touch_y = ty;
        } else {
            previous_touch_x = -1;
            previous_touch_y = -1;
        }
        return;
    }

    /* =========================================================================
     * MODO SHORTS VERTICAL (Feed general o Shorts exclusivos del Canal actual)
     * ========================================================================= */
    if (channel_shorts_active || (active_view == 1 && !search_results_active && !sidebar_active)) {
        /* Tarjeta emergente de canal en Shorts */
        if (player_show_channel_card) {
            if (pressed & SCE_CTRL_CIRCLE) {
                player_show_channel_card = 0;
                audio_play_cancel();
                return;
            }
            if (pressed & (SCE_CTRL_UP | SCE_CTRL_DOWN)) {
                player_channel_card_btn = !player_channel_card_btn;
                audio_play_nav();
                return;
            }
            if (pressed & SCE_CTRL_CROSS) {
                audio_play_select();
                if (player_channel_card_btn == 0) {
                    const char *ch_nm = player_channel_brief.name[0]
                        ? player_channel_brief.name : player_video_author;
                    player_is_subscribed = youtube_toggle_channel_subscription(ch_nm);
                    subs_video_count = 0;
                    subs_worker_state = 0;
                } else {
                    YoutubeChannelBrief go_brief = player_channel_brief;
                    char go_name[96];
                    snprintf(go_name, sizeof(go_name), "%s",
                             go_brief.name[0] ? go_brief.name : player_video_author);
                    flush_watch_progress();
                    video_player_close();
                    channel_shorts_active = 0;
                    shorts_playing_index = -1;
                    shorts_show_comments = 0;
                    shorts_phone_mode = 0;
                    player_show_channel_card = 0;
                    open_channel_view(go_brief.channel_id, go_name,
                                      go_brief.handle, go_brief.subscribers);
                    touch_wait_release = 1;
                }
                return;
            }
            if (touch && touch->reportNum > 0 && previous_touch_x < 0) {
                int tx = touch->report[0].x / 2;
                int ty = touch->report[0].y / 2;
                if (tx < 600) {
                    player_show_channel_card = 0;
                    audio_play_cancel();
                    touch_wait_release = 1;
                } else if (tx >= 624 && tx <= 920 && ty >= 262 && ty <= 314) {
                    player_channel_card_btn = 0;
                    audio_play_select();
                    const char *ch_nm = player_channel_brief.name[0]
                        ? player_channel_brief.name : player_video_author;
                    player_is_subscribed = youtube_toggle_channel_subscription(ch_nm);
                    subs_video_count = 0;
                    subs_worker_state = 0;
                    touch_wait_release = 1;
                } else if (tx >= 624 && tx <= 920 && ty >= 320 && ty <= 372) {
                    player_channel_card_btn = 1;
                    audio_play_select();
                    YoutubeChannelBrief go_brief = player_channel_brief;
                    char go_name[96];
                    snprintf(go_name, sizeof(go_name), "%s",
                             go_brief.name[0] ? go_brief.name : player_video_author);
                    flush_watch_progress();
                    video_player_close();
                    channel_shorts_active = 0;
                    shorts_playing_index = -1;
                    shorts_show_comments = 0;
                    shorts_phone_mode = 0;
                    player_show_channel_card = 0;
                    open_channel_view(go_brief.channel_id, go_name,
                                      go_brief.handle, go_brief.subscribers);
                    touch_wait_release = 1;
                }
                previous_touch_x = tx;
                previous_touch_y = ty;
            } else if (!touch || touch->reportNum == 0) {
                previous_touch_x = -1;
                previous_touch_y = -1;
            }
            return;
        }
        /* Combinacion L + R o boton START: Alternar Modo Telefono Vertical (90 grados) */
        SceCtrlData pad_now;
        memset(&pad_now, 0, sizeof(pad_now));
        sceCtrlPeekBufferPositive(0, &pad_now, 1);
        int lr_combo = ((pressed & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) != 0) &&
                       ((pad_now.buttons & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) ==
                        (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER));
        if ((pressed & SCE_CTRL_START) || lr_combo) {
            shorts_phone_mode = !shorts_phone_mode;
            s_phone_ui_dirty = 1;
            audio_play_select();
            status_message = shorts_phone_mode
                ? "Modo Telefono Vertical (START o L+R: Salir | SELECT: Girar)"
                : "Vista estandar de Shorts";
            return;
        }

        /* Cuando el Short termina de reproducirse, repetir desde el principio usando el buffer ya descargado */
        if (video_player_get_status() == VPLAYER_COMPLETED) {
            video_player_restart_from_buffer();
        }

        if (shorts_show_comments) {
            if (pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_CROSS | SCE_CTRL_SQUARE)) {
                shorts_show_comments = 0;
                s_phone_ui_dirty = 1;
                audio_play_cancel();
            } else if (pressed & (SCE_CTRL_UP | SCE_CTRL_LEFT)) {
                if (shorts_comment_scroll > 0) {
                    shorts_comment_scroll--;
                    s_phone_ui_dirty = 1;
                    audio_play_nav();
                }
            } else if (pressed & (SCE_CTRL_DOWN | SCE_CTRL_RIGHT)) {
                if (shorts_comment_scroll + 3 < shorts_comment_count) {
                    shorts_comment_scroll++;
                    s_phone_ui_dirty = 1;
                    audio_play_nav();
                }
            }

            if (touch && touch->reportNum > 0 && previous_touch_x < 0) {
                int tx = touch->report[0].x / 2;
                int ty = touch->report[0].y / 2;
                if (shorts_phone_mode || tx < 625 || (tx >= 890 && ty <= 70)) {
                    shorts_show_comments = 0;
                    s_phone_ui_dirty = 1;
                    audio_play_cancel();
                }
                previous_touch_x = tx;
                previous_touch_y = ty;
            } else if (!touch || touch->reportNum == 0) {
                previous_touch_x = -1;
                previous_touch_y = -1;
            }
            return;
        }

        /* Si esta en Modo Telefono Vertical, mapear la cruceta segun como se sujeta la PS Vita */
        unsigned int btn_next_short = SCE_CTRL_DOWN;
        unsigned int btn_prev_short = SCE_CTRL_UP;
        unsigned int btn_nav_left   = SCE_CTRL_LEFT;
        unsigned int btn_nav_right  = SCE_CTRL_RIGHT;
        if (shorts_phone_mode) {
            if (shorts_phone_clockwise) {
                /* Rotado 90° horario (cruceta arriba al sujetar como telefono):
                 * Fisico IZQUIERDA = Abajo en telefono (Siguiente Short)
                 * Fisico DERECHA   = Arriba en telefono (Short anterior) */
                btn_next_short = SCE_CTRL_DOWN | SCE_CTRL_LEFT;
                btn_prev_short = SCE_CTRL_UP;
                btn_nav_left   = 0;
                btn_nav_right  = SCE_CTRL_RIGHT;
            } else {
                btn_next_short = SCE_CTRL_DOWN | SCE_CTRL_RIGHT;
                btn_prev_short = SCE_CTRL_UP;
                btn_nav_left   = SCE_CTRL_LEFT;
                btn_nav_right  = 0;
            }
        }

        /* Siguiente Short */
        if (pressed & btn_next_short) {
            if (active_shorts_count() > 0) {
                audio_play_nav();
                advance_to_next_short();
            }
            return;
        }

        /* Short anterior */
        if (pressed & btn_prev_short) {
            if (active_shorts_count() > 0 && shorts_index > 0) {
                audio_play_nav();
                start_short_playback(shorts_index - 1);
                status_message = channel_shorts_active ? "Short anterior del canal" : "Short anterior";
            }
            return;
        }

        /* Navegar entre Barra Lateral, Suscribirse, Play, Like, Dislike (solo horizontal), Comentarios */
        if (btn_nav_left && (pressed & btn_nav_left)) {
            audio_play_nav();
            if (shorts_focus_btn == SHORTS_BTN_SUBSCRIBE) {
                if (!shorts_phone_mode && !channel_shorts_active) {
                    sidebar_active = 1;
                    selected_sidebar = 1;
                } else {
                    shorts_focus_btn = SHORTS_BTN_COMMENTS;
                }
            } else if (shorts_focus_btn == SHORTS_BTN_PLAY) {
                shorts_focus_btn = SHORTS_BTN_SUBSCRIBE;
            } else if (shorts_focus_btn > SHORTS_BTN_PLAY) {
                shorts_focus_btn--;
                if (shorts_phone_mode && shorts_focus_btn == SHORTS_BTN_DISLIKE) {
                    shorts_focus_btn = SHORTS_BTN_LIKE;
                }
            }
            s_phone_ui_dirty = 1;
            return;
        }

        if (btn_nav_right && (pressed & btn_nav_right)) {
            audio_play_nav();
            if (shorts_focus_btn == SHORTS_BTN_SUBSCRIBE) {
                shorts_focus_btn = SHORTS_BTN_PLAY;
            } else if (shorts_focus_btn < SHORTS_BTN_COUNT - 1) {
                shorts_focus_btn++;
                if (shorts_phone_mode && shorts_focus_btn == SHORTS_BTN_DISLIKE) {
                    shorts_focus_btn = SHORTS_BTN_COMMENTS;
                }
            } else {
                shorts_focus_btn = SHORTS_BTN_SUBSCRIBE;
            }
            s_phone_ui_dirty = 1;
            return;
        }

        /* Atajos rapidos en Shorts: CUADRADO = Comentarios, L = Like, R = Suscribirse */
        if (pressed & SCE_CTRL_SQUARE) {
            audio_play_select();
            shorts_show_comments = !shorts_show_comments;
            shorts_comment_scroll = 0;
            s_phone_ui_dirty = 1;
            if (shorts_show_comments && shorts_comment_count == 0 && shorts_meta_state != 1) {
                start_shorts_meta_request(player_video_id);
            }
            return;
        }
        if (pressed & SCE_CTRL_LTRIGGER) {
            audio_play_select();
            player_like_state = (player_like_state == 1) ? 0 : 1;
            youtube_set_video_rating(player_video_id, player_like_state);
            s_phone_ui_dirty = 1;
            status_message = (player_like_state == 1) ? "Te gusta este Short" : "Like eliminado";
            return;
        }
        if (pressed & SCE_CTRL_RTRIGGER) {
            audio_play_select();
            player_is_subscribed = youtube_toggle_channel_subscription(player_video_author);
            subs_video_count = 0;
            subs_worker_state = 0;
            s_phone_ui_dirty = 1;
            status_message = player_is_subscribed ? "Suscrito al canal" : "Suscripcion cancelada";
            return;
        }

        /* Boton X: Ejecutar accion del boton enfocado en el Short */
        if (pressed & SCE_CTRL_CROSS) {
            audio_play_select();
            if (player_error_msg[0] != '\0') {
                innertube_invalidate_stream_cache();
                http_invalidate_hls_manifest_cache();
                start_short_playback(shorts_index);
                return;
            }
            if (shorts_phone_mode && video_player_get_status() == VPLAYER_PAUSED) {
                video_player_play();
                s_phone_ui_dirty = 1;
                return;
            }
            switch (shorts_focus_btn) {
                case SHORTS_BTN_PLAY:
                    video_player_toggle_pause();
                    break;
                case SHORTS_BTN_SUBSCRIBE:
                    player_is_subscribed = youtube_toggle_channel_subscription(player_video_author);
                    subs_video_count = 0;
                    subs_worker_state = 0;
                    status_message = player_is_subscribed ? "Suscrito al canal" : "Suscripcion cancelada";
                    break;
                case SHORTS_BTN_LIKE:
                    player_like_state = (player_like_state == 1) ? 0 : 1;
                    youtube_set_video_rating(player_video_id, player_like_state);
                    status_message = (player_like_state == 1) ? "Te gusta este Short" : "Like eliminado";
                    break;
                case SHORTS_BTN_DISLIKE:
                    player_like_state = (player_like_state == -1) ? 0 : -1;
                    youtube_set_video_rating(player_video_id, player_like_state);
                    status_message = (player_like_state == -1) ? "No te gusta este Short" : "Dislike eliminado";
                    break;
                case SHORTS_BTN_COMMENTS:
                    shorts_show_comments = !shorts_show_comments;
                    shorts_comment_scroll = 0;
                    if (shorts_show_comments && shorts_comment_count == 0 && shorts_meta_state != 1) {
                        start_shorts_meta_request(player_video_id);
                    }
                    break;
                default:
                    break;
            }
            s_phone_ui_dirty = 1;
            return;
        }

        if (pressed & SCE_CTRL_CIRCLE) {
            audio_play_cancel();
            if (shorts_phone_mode) {
                shorts_phone_mode = 0;
                s_phone_ui_dirty = 1;
                status_message = "Vista estandar de Shorts";
            } else if (channel_shorts_active) {
                close_channel_shorts();
            } else {
                sidebar_active = 1;
                selected_sidebar = 1;
            }
            return;
        }

        /* Soporte Touch y Deslizamiento en Modo Telefono Vertical vs Modo Estandar */
        if (touch && touch->reportNum > 0) {
            int tx = touch->report[0].x / 2;
            int ty = touch->report[0].y / 2;

            if (shorts_phone_mode) {
                /* Coordenadas en el espacio del telefono (px: 0..544 ancho, py: 0..960 alto) */
                int px = shorts_phone_clockwise ? ty : (544 - ty);
                int py = shorts_phone_clockwise ? (960 - tx) : tx;

                if (shorts_touch_start_y < 0) {
                    shorts_touch_start_x = px;
                    shorts_touch_start_y = py;
                    shorts_swipe_handled = 0;

                    if (py >= 16 && py <= 64 && px >= 320 && px <= 385) {
                        /* Icono Bocina/Mute en Modo Telefono */
                        shorts_muted = !shorts_muted;
                        video_player_set_volume(shorts_muted ? 0 : player_volume);
                        s_phone_ui_dirty = 1;
                        shorts_swipe_handled = 1;
                    } else if (py >= 16 && py <= 64 && px >= 395 && px <= 460) {
                        /* Icono Lupa (Buscar) en Modo Telefono */
                        shorts_phone_mode = 0;
                        open_search_dialog();
                        touch_wait_release = 1;
                        shorts_swipe_handled = 1;
                    } else if (py >= 16 && py <= 64 && px >= 470 && px <= 540) {
                        /* Icono Menu (...) -> Salir de Modo Telefono */
                        shorts_phone_mode = 0;
                        s_phone_ui_dirty = 1;
                        touch_wait_release = 1;
                        shorts_swipe_handled = 1;
                    } else if (py >= 72 && py <= 122 && px >= 16 && px <= 245) {
                        /* Pill "Suscripciones" arriba */
                        shorts_phone_mode = 0;
                        switch_to_sidebar_view(3);
                        touch_wait_release = 1;
                        shorts_swipe_handled = 1;
                    } else if (px >= 445 && px <= 540 && py >= 555 && py <= 658) {
                        /* Boton Corazon (Like) */
                        audio_play_select();
                        shorts_focus_btn = SHORTS_BTN_LIKE;
                        player_like_state = (player_like_state == 1) ? 0 : 1;
                        youtube_set_video_rating(player_video_id, player_like_state);
                        s_phone_ui_dirty = 1;
                        shorts_swipe_handled = 1;
                    } else if (px >= 445 && px <= 540 && py >= 670 && py <= 775) {
                        /* Boton Comentarios */
                        audio_play_select();
                        shorts_focus_btn = SHORTS_BTN_COMMENTS;
                        shorts_show_comments = !shorts_show_comments;
                        shorts_comment_scroll = 0;
                        if (shorts_show_comments && shorts_comment_count == 0 && shorts_meta_state != 1) {
                            start_shorts_meta_request(player_video_id);
                        }
                        s_phone_ui_dirty = 1;
                        shorts_swipe_handled = 1;
                    } else if (py >= 760 && py <= 838 && px >= 20 && px <= 380) {
                        /* Boton Suscribirse blanco abajo */
                        audio_play_select();
                        shorts_focus_btn = SHORTS_BTN_SUBSCRIBE;
                        player_is_subscribed = youtube_toggle_channel_subscription(player_video_author);
                        subs_video_count = 0;
                        subs_worker_state = 0;
                        s_phone_ui_dirty = 1;
                        shorts_swipe_handled = 1;
                    } else if (py >= 890 && px <= 140) {
                        /* Barra inferior: Home */
                        shorts_phone_mode = 0;
                        switch_to_sidebar_view(0);
                        touch_wait_release = 1;
                        shorts_swipe_handled = 1;
                    } else if (py >= 890 && px >= 400) {
                        /* Barra inferior: Perfil */
                        shorts_phone_mode = 0;
                        account_view = 1;
                        touch_wait_release = 1;
                        shorts_swipe_handled = 1;
                    }
                } else if (!shorts_swipe_handled) {
                    int dpy = py - shorts_touch_start_y;
                    if (dpy < -50) {
                        shorts_swipe_handled = 1;
                        if (active_shorts_count() > 0) {
                            audio_play_nav();
                            advance_to_next_short();
                        }
                    } else if (dpy > 50) {
                        shorts_swipe_handled = 1;
                        if (active_shorts_count() > 0 && shorts_index > 0) {
                            audio_play_nav();
                            start_short_playback(shorts_index - 1);
                        }
                    }
                }
                previous_touch_x = tx;
                previous_touch_y = ty;
                return;
            }

            if (shorts_touch_start_y < 0) {
                shorts_touch_start_x = tx;
                shorts_touch_start_y = ty;
                shorts_swipe_handled = 0;

                /* Verificar toques directos en botones */
                int sb_hit = (tx < 74) ? sidebar_hit_index(ty) : -1;
                if (tx < 52 && ty < 54) {
                    audio_play_select();
                    account_view = 1;
                    sidebar_active = 0;
                    touch_wait_release = 1;
                    shorts_swipe_handled = 1;
                } else if (sb_hit >= 0) {
                    vt_log(VT_LOG_DEBUG, "[Touch] shorts sidebar tap x=%d y=%d -> %d", tx, ty, sb_hit);
                    audio_play_select();
                    switch_to_sidebar_view((unsigned int)sb_hit);
                    touch_wait_release = 1;
                    shorts_swipe_handled = 1;
                } else if (tx >= 584 && tx <= 628 && ty >= 14 && ty <= 56) {
                    /* Boton Expandir [↗] arriba a la derecha del Short -> Modo Telefono Vertical */
                    audio_play_select();
                    shorts_phone_mode = 1;
                    s_phone_ui_dirty = 1;
                    status_message = "Modo Telefono Vertical (START o L+R: Salir)";
                    shorts_swipe_handled = 1;
                } else if (tx >= 60 && tx <= 200 && ty >= 395 && ty <= 442) {
                    /* Tocar icono o nombre del canal en Shorts -> abrir tarjeta de canal */
                    audio_play_select();
                    player_show_channel_card = 1;
                    player_channel_card_btn = 0;
                    touch_wait_release = 1;
                    shorts_swipe_handled = 1;
                } else if (tx >= 202 && tx <= 325 && ty >= 395 && ty <= 442) {
                    /* Boton Suscribirse (abajo a la izquierda) */
                    audio_play_select();
                    shorts_focus_btn = SHORTS_BTN_SUBSCRIBE;
                    player_is_subscribed = youtube_toggle_channel_subscription(player_video_author);
                    subs_video_count = 0;
                    subs_worker_state = 0;
                    status_message = player_is_subscribed ? "Suscrito al canal" : "Suscripcion cancelada";
                    shorts_swipe_handled = 1;
                } else if (tx >= 624 && tx <= 690 && ty >= 218 && ty <= 284) {
                    /* Boton Like */
                    audio_play_select();
                    shorts_focus_btn = SHORTS_BTN_LIKE;
                    player_like_state = (player_like_state == 1) ? 0 : 1;
                    youtube_set_video_rating(player_video_id, player_like_state);
                    shorts_swipe_handled = 1;
                } else if (tx >= 624 && tx <= 690 && ty >= 294 && ty <= 360) {
                    /* Boton Dislike */
                    audio_play_select();
                    shorts_focus_btn = SHORTS_BTN_DISLIKE;
                    player_like_state = (player_like_state == -1) ? 0 : -1;
                    youtube_set_video_rating(player_video_id, player_like_state);
                    shorts_swipe_handled = 1;
                } else if (tx >= 624 && tx <= 690 && ty >= 370 && ty <= 436) {
                    /* Boton Comentarios */
                    audio_play_select();
                    shorts_focus_btn = SHORTS_BTN_COMMENTS;
                    shorts_show_comments = !shorts_show_comments;
                    shorts_comment_scroll = 0;
                    if (shorts_show_comments && shorts_comment_count == 0 && shorts_meta_state != 1) {
                        start_shorts_meta_request(player_video_id);
                    }
                    shorts_swipe_handled = 1;
                } else if (tx >= 880 && tx <= 948 && ty >= 245 && ty <= 310) {
                    /* Boton flecha abajo (Siguiente Short) a la derecha */
                    if (active_shorts_count() > 0) {
                        audio_play_nav();
                        advance_to_next_short();
                    }
                    shorts_swipe_handled = 1;
                } else if (tx >= 384 && tx <= 426 && ty >= 16 && ty <= 56) {
                    /* Boton Volumen/Mute arriba a la izquierda del Short */
                    shorts_muted = !shorts_muted;
                    video_player_set_volume(shorts_muted ? 0 : player_volume);
                    shorts_swipe_handled = 1;
                }
            } else if (!shorts_swipe_handled) {
                int dy = ty - shorts_touch_start_y;
                if (dy < -36) {
                    /* Deslizamiento de abajo hacia arriba -> Siguiente Short */
                    shorts_swipe_handled = 1;
                    if (active_shorts_count() > 0) {
                        audio_play_nav();
                        advance_to_next_short();
                    }
                } else if (dy > 36) {
                    /* Deslizamiento de arriba hacia abajo -> Short anterior */
                    shorts_swipe_handled = 1;
                    if (active_shorts_count() > 0 && shorts_index > 0) {
                        audio_play_nav();
                        start_short_playback(shorts_index - 1);
                        status_message = channel_shorts_active ? "Short anterior del canal" : "Short anterior";
                    }
                }
            }
            previous_touch_x = tx;
            previous_touch_y = ty;
        } else {
            /* Si solto el toque en el centro del video sin deslizar -> Play/Pause */
            if (shorts_touch_start_y >= 0 && !shorts_swipe_handled) {
                if (shorts_phone_mode) {
                    if (shorts_touch_start_x >= 30 && shorts_touch_start_x <= 420 &&
                        shorts_touch_start_y >= 140 && shorts_touch_start_y <= 740) {
                        video_player_toggle_pause();
                        s_phone_ui_dirty = 1;
                    }
                } else if (shorts_touch_start_x >= 340 && shorts_touch_start_x <= 630 &&
                           shorts_touch_start_y >= 10 && shorts_touch_start_y <= 526) {
                    video_player_toggle_pause();
                }
            }
            shorts_touch_start_x = -1;
            shorts_touch_start_y = -1;
            shorts_swipe_handled = 0;
            previous_touch_x = -1;
            previous_touch_y = -1;
        }

        /* Panel tactil trasero para deslizar Shorts (deshabilitado en Modo Telefono / Pantalla Completa) */
        if (!shorts_phone_mode && touch_back && touch_back->reportNum > 0) {
            int back_y = touch_back->report[0].y;
            if (previous_back_touch_y >= 0) {
                int delta_back_y = back_y - previous_back_touch_y;
                if (delta_back_y < -80 && active_shorts_count() > 0) {
                    advance_to_next_short();
                    audio_play_nav();
                    previous_back_touch_y = back_y;
                } else if (delta_back_y > 80 && active_shorts_count() > 0 && shorts_index > 0) {
                    start_short_playback(shorts_index - 1);
                    audio_play_nav();
                    previous_back_touch_y = back_y;
                }
            } else {
                previous_back_touch_y = back_y;
            }
        } else {
            previous_back_touch_y = -1;
        }
        return;
    }

    if (sidebar_active) {
        if (pressed & SCE_CTRL_UP) {
            audio_play_nav();
            if (selected_sidebar == 0) {
                account_view = 1;
                sidebar_active = 0;
                account_status = youtube_is_logged_in()
                    ? "Sesion guardada en esta consola"
                    : "Inicia sesion o registrate";
            } else {
                --selected_sidebar;
            }
        } else if (pressed & SCE_CTRL_DOWN) {
            audio_play_nav();
            selected_sidebar = (selected_sidebar + 1) % SIDEBAR_ITEMS;
        } else if (pressed & SCE_CTRL_RIGHT) {
            audio_play_nav();
            sidebar_active = 0;
        } else if (pressed & SCE_CTRL_CROSS) {
            audio_play_select();
            switch_to_sidebar_view(selected_sidebar);
        }
    } else {
        if (active_view == 5) {
            if (pressed & SCE_CTRL_UP) {
                selected_setting = selected_setting == 0 ? 5 : selected_setting - 1;
                audio_play_nav();
            } else if (pressed & SCE_CTRL_DOWN) {
                selected_setting = (selected_setting + 1) % 6;
                audio_play_nav();
            } else if (pressed & SCE_CTRL_LEFT) {
                sidebar_active = 1;
                audio_play_nav();
            }
        } else {
            unsigned int row_cols = (has_home_shorts_shelf() && selected_row == 1)
                ? (home_shorts_count < HOME_SHORTS_SHELF_COLS ? home_shorts_count : HOME_SHORTS_SHELF_COLS)
                : CARD_COLUMNS;
            if (row_cols == 0) row_cols = 1;

            if (pressed & SCE_CTRL_UP) {
                audio_play_nav();
                if (selected_row == 0 && content_offset >= CARD_COLUMNS) {
                    content_offset -= CARD_COLUMNS;
                    if (has_home_shorts_shelf()) {
                        selected_row = 1;
                    }
                } else {
                    selected_row = selected_row == 0 ? CARD_ROWS - 1 : selected_row - 1;
                }
                unsigned int new_cols = (has_home_shorts_shelf() && selected_row == 1)
                    ? (home_shorts_count < HOME_SHORTS_SHELF_COLS ? home_shorts_count : HOME_SHORTS_SHELF_COLS)
                    : CARD_COLUMNS;
                if (selected_column >= new_cols) selected_column = new_cols - 1;
            } else if (pressed & SCE_CTRL_DOWN) {
                audio_play_nav();
                unsigned int total_active = search_results_active ? search_video_count :
                    (active_view == 3 ? subs_video_count :
                    (active_view == 4 ? history_count() : online_video_count));
                if (has_home_shorts_shelf() && selected_row == 1 && total_active > CARD_COLUMNS) {
                    content_offset = CARD_COLUMNS;
                    selected_row = 0;
                    if (selected_column >= CARD_COLUMNS) selected_column = CARD_COLUMNS - 1;
                } else if (selected_row == CARD_ROWS - 1 &&
                    content_offset + CARD_ROWS * CARD_COLUMNS < total_active) {
                    content_offset += CARD_COLUMNS;
                    /* Precarga anticipada en Inicio cuando faltan 2 filas para llegar al final */
                    if (active_view == 0 && !search_results_active &&
                        content_offset + (CARD_ROWS + 2) * CARD_COLUMNS >= online_video_count) {
                        start_home_more_request();
                    }
                } else if (active_view == 0 && !search_results_active && selected_row == CARD_ROWS - 1 &&
                    total_active > 0) {
                    /* Llego a la ultima fila de Inicio: cargar mas videos (y Shorts) sin regresar arriba */
                    home_more_auto_scroll_pending = 1;
                    start_home_more_request();
                    status_message = "Cargando mas videos...";
                } else {
                    selected_row = (selected_row + 1) % CARD_ROWS;
                }
                unsigned int new_cols = (has_home_shorts_shelf() && selected_row == 1)
                    ? (home_shorts_count < HOME_SHORTS_SHELF_COLS ? home_shorts_count : HOME_SHORTS_SHELF_COLS)
                    : CARD_COLUMNS;
                if (selected_column >= new_cols) selected_column = new_cols - 1;
            }

            if (pressed & SCE_CTRL_LEFT) {
                audio_play_nav();
                if (selected_column == 0) {
                    sidebar_active = 1;
                } else {
                    --selected_column;
                }
            } else if (pressed & SCE_CTRL_RIGHT) {
                audio_play_nav();
                selected_column = (selected_column + 1) % row_cols;
            }
        }
    }

    if ((pressed & SCE_CTRL_SQUARE) && !sidebar_active && active_view == 4 && !search_results_active) {
        history_clear();
        clear_thumbnails(history_thumbnails);
        memset(history_thumb_ids, 0, sizeof(history_thumb_ids));
        audio_play_cancel();
        content_offset = 0;
        selected_row = 0;
        selected_column = 0;
        status_message = "Historial borrado";
    }

    if ((pressed & SCE_CTRL_CROSS) && !sidebar_active) {
        if (active_view == 5) {
            if (selected_setting == 0) {
                youtube_cycle_quality();
                youtube_save_config();
                audio_play_select();
                status_message = i18n_str(STR_STATUS_QUALITY_UPD);
            } else if (selected_setting == 1) {
                youtube_toggle_autoplay();
                youtube_save_config();
                audio_play_select();
                status_message = youtube_autoplay() ? i18n_str(STR_STATUS_AUTOPLAY_ON) : i18n_str(STR_STATUS_AUTOPLAY_OFF);
            } else if (selected_setting == 2) {
                i18n_cycle_lang();
                youtube_save_config();
                audio_play_select();
                status_message = i18n_str(STR_STATUS_LANG_UPD);
            } else if (selected_setting == 3) {
                vt_log_set_file_enabled(!vt_log_is_file_enabled());
                youtube_save_config();
                audio_play_select();
                status_message = vt_log_is_file_enabled() ? i18n_str(STR_STATUS_LOGS_ON) : i18n_str(STR_STATUS_LOGS_OFF);
            } else if (selected_setting == 4) {
                audio_play_nav();
                status_message = i18n_str(STR_STATUS_DARK_ONLY);
            } else if (selected_setting == 5) {
                account_view = 1;
                audio_play_select();
                status_message = i18n_str(STR_SET_ACCOUNT);
            }
        } else if (has_home_shorts_shelf() && selected_row == 1) {
            open_home_short_at(selected_column);
        } else if (active_view == 4 && !search_results_active) {
            unsigned int count = history_count();
            unsigned int video_index = content_offset +
                selected_row * CARD_COLUMNS + selected_column;
            if (video_index < count) {
                const YoutubeVideo *hvid = history_get(video_index);
                if (hvid) {
                    audio_play_select();
                    open_player_for_video(hvid);
                    status_message = "Consultando streams...";
                }
            } else {
                audio_play_cancel();
                status_message = "No hay video en esta posicion";
            }
        } else if (active_view == 3 && !search_results_active) {
            if (!youtube_has_subscriptions()) {
                account_view = 1;
                audio_play_select();
                status_message = "Inicia sesion con Google o suscribete a un canal";
            } else {
                unsigned int video_index = content_offset +
                    selected_row * CARD_COLUMNS + selected_column;
                if (video_index < subs_video_count) {
                    audio_play_select();
                    open_player_for_video(&subs_videos[video_index]);
                    status_message = "Consultando streams...";
                } else {
                    audio_play_cancel();
                    status_message = "No hay video en esta posicion";
                }
            }
        } else {
            YoutubeVideo *videos = search_results_active
                ? search_videos : online_videos;
            unsigned int count = search_results_active
                ? search_video_count : online_video_count;
            unsigned int video_index = content_offset +
                selected_row * CARD_COLUMNS + selected_column;
            if (video_index < count) {
                audio_play_select();
                if (videos[video_index].is_channel) {
                    open_channel_view(videos[video_index].id, videos[video_index].title,
                                      videos[video_index].channel, videos[video_index].published);
                } else {
                    open_player_for_video(&videos[video_index]);
                    status_message = "Consultando streams...";
                }
            } else {
                audio_play_cancel();
                status_message = "No hay video disponible";
            }
        }
    }

    if (pressed & SCE_CTRL_CIRCLE) {
        audio_play_cancel();
        if (search_results_active) {
            cancel_search_worker();
            search_results_active = 0;
            clear_thumbnails(search_thumbnails);
            search_label[0] = 0;
            status_message = "Resultados cerrados";
        } else if (!sidebar_active) {
            sidebar_active = 1;
            selected_sidebar = active_view;
        } else if (active_view != 0) {
            switch_to_sidebar_view(0);
        } else {
            sidebar_active = 0;
            status_message = i18n_str(STR_SELECT_VIDEO_HINT);
        }
    }

    if (touch && touch->reportNum > 0) {
        int x = touch->report[0].x / 2;
        int y = touch->report[0].y / 2;

        if (previous_touch_x >= 0) {
            int delta_x = x - previous_touch_x;
            int delta_y = y - previous_touch_y;
            unsigned int total_active = search_results_active ? search_video_count :
                (active_view == 3 ? subs_video_count :
                (active_view == 4 ? history_count() : online_video_count));
            if (delta_x > 45) {
                sidebar_active = 0;
            } else if (delta_x < -45) {
                sidebar_active = 1;
            } else if (delta_y > 35) {
                if (selected_row == CARD_ROWS - 1 &&
                    content_offset + CARD_ROWS * CARD_COLUMNS < total_active) {
                    content_offset += CARD_COLUMNS;
                    if (active_view == 0 && !search_results_active &&
                        content_offset + (CARD_ROWS + 2) * CARD_COLUMNS >= online_video_count) {
                        start_home_more_request();
                    }
                } else if (active_view == 0 && !search_results_active && selected_row == CARD_ROWS - 1 &&
                    total_active > 0) {
                    home_more_auto_scroll_pending = 1;
                    start_home_more_request();
                    status_message = "Cargando mas videos...";
                } else {
                    selected_row = (selected_row + 1) % CARD_ROWS;
                }
            } else if (delta_y < -35) {
                if (selected_row == 0 && content_offset >= CARD_COLUMNS) {
                    content_offset -= CARD_COLUMNS;
                } else {
                    selected_row = selected_row == 0
                        ? CARD_ROWS - 1 : selected_row - 1;
                }
            }
        } else {
            int has_header_search = !(active_view == 1 && !search_results_active);
            int sb_hit = (x < 74) ? sidebar_hit_index(y) : -1;
            vt_log(VT_LOG_DEBUG, "[Touch] home tap x=%d y=%d view=%u sb=%d", x, y, active_view, sb_hit);

            if (x < 48 && y < 54) {
                audio_play_select();
                account_view = 1;
                account_status = youtube_is_logged_in()
                    ? "Sesion guardada en esta consola"
                    : "Inicia sesion o registrate";
                sidebar_active = 0;
                touch_wait_release = 1;
            } else if (has_header_search &&
                       ((x >= 48 && x <= 300 && y < 54) ||
                        (x >= 74 && x <= 300 && y < 70))) {
                audio_play_select();
                log_event("search_open_source=touch x=%d y=%d", x, y);
                open_search_dialog();
                touch_wait_release = 1;
            } else if (sb_hit >= 0) {
                audio_play_select();
                switch_to_sidebar_view((unsigned int)sb_hit);
                touch_wait_release = 1;
            } else if (x >= 74 && y >= 82 && y < 516) {
                sidebar_active = 0;
                if (active_view == 5) {
                    if (y >= 110 && y < 156) {
                        selected_setting = 0;
                        youtube_cycle_quality();
                        youtube_save_config();
                        audio_play_select();
                        status_message = i18n_str(STR_STATUS_QUALITY_UPD);
                    } else if (y >= 162 && y < 208) {
                        selected_setting = 1;
                        youtube_toggle_autoplay();
                        youtube_save_config();
                        audio_play_select();
                        status_message = youtube_autoplay() ? i18n_str(STR_STATUS_AUTOPLAY_ON) : i18n_str(STR_STATUS_AUTOPLAY_OFF);
                    } else if (y >= 214 && y < 260) {
                        selected_setting = 2;
                        i18n_cycle_lang();
                        youtube_save_config();
                        audio_play_select();
                        status_message = i18n_str(STR_STATUS_LANG_UPD);
                    } else if (y >= 266 && y < 312) {
                        selected_setting = 3;
                        vt_log_set_file_enabled(!vt_log_is_file_enabled());
                        youtube_save_config();
                        audio_play_select();
                        status_message = vt_log_is_file_enabled() ? i18n_str(STR_STATUS_LOGS_ON) : i18n_str(STR_STATUS_LOGS_OFF);
                    } else if (y >= 318 && y < 364) {
                        selected_setting = 4;
                        audio_play_nav();
                        status_message = i18n_str(STR_STATUS_DARK_ONLY);
                    } else if (y >= 370 && y < 416) {
                        selected_setting = 5;
                        account_view = 1;
                        touch_wait_release = 1;
                        audio_play_select();
                    }
                } else if (has_home_shorts_shelf() && y >= 280) {
                    unsigned int max_cols = home_shorts_count < HOME_SHORTS_SHELF_COLS
                        ? home_shorts_count : HOME_SHORTS_SHELF_COLS;
                    unsigned int tapped_col = (unsigned int)((x - 74) / 174);
                    if (tapped_col >= max_cols) tapped_col = max_cols - 1;
                    if (selected_row == 1 && selected_column == tapped_col) {
                        open_home_short_at(tapped_col);
                        touch_wait_release = 1;
                    } else {
                        selected_row = 1;
                        selected_column = tapped_col;
                        audio_play_nav();
                    }
                } else {
                    unsigned int tapped_col = (unsigned int)((x - 74) / 292);
                    unsigned int tapped_row = (unsigned int)((y - 82) / 216);
                    if (tapped_col >= CARD_COLUMNS) tapped_col = CARD_COLUMNS - 1;
                    if (tapped_row >= CARD_ROWS) tapped_row = CARD_ROWS - 1;
                    if (selected_column == tapped_col && selected_row == tapped_row) {
                        /* Segundo toque sobre la misma tarjeta abre el video */
                        unsigned int video_index = content_offset + tapped_row * CARD_COLUMNS + tapped_col;
                        if (active_view == 4 && !search_results_active) {
                            const YoutubeVideo *hv = history_get(video_index);
                            if (hv) { open_player_for_video(hv); touch_wait_release = 1; }
                        } else if (active_view == 3 && !search_results_active) {
                            if (video_index < subs_video_count) { open_player_for_video(&subs_videos[video_index]); touch_wait_release = 1; }
                        } else {
                            YoutubeVideo *videos = search_results_active ? search_videos : online_videos;
                            unsigned int count = search_results_active ? search_video_count : online_video_count;
                            if (video_index < count) {
                                if (videos[video_index].is_channel) {
                                    open_channel_view(videos[video_index].id, videos[video_index].title,
                                                      videos[video_index].channel, videos[video_index].published);
                                } else {
                                    open_player_for_video(&videos[video_index]);
                                }
                                touch_wait_release = 1;
                            }
                        }
                    } else {
                        selected_column = tapped_col;
                        selected_row = tapped_row;
                        audio_play_nav();
                    }
                }
            }
        }

        previous_touch_x = x;
        previous_touch_y = y;
    } else {
        previous_touch_x = -1;
        previous_touch_y = -1;
    }

    if (touch_back && touch_back->reportNum > 0) {
        int back_y = touch_back->report[0].y;
        if (previous_back_touch_y >= 0) {
            int delta_back_y = back_y - previous_back_touch_y;
            unsigned int total_active = search_results_active ? search_video_count :
                (active_view == 3 ? subs_video_count :
                (active_view == 4 ? history_count() : online_video_count));
            if (delta_back_y > 80) {
                if (content_offset + CARD_ROWS * CARD_COLUMNS < total_active) {
                    content_offset += CARD_COLUMNS;
                    audio_play_nav();
                    previous_back_touch_y = back_y;
                    if (active_view == 0 && !search_results_active &&
                        content_offset + (CARD_ROWS + 2) * CARD_COLUMNS >= online_video_count) {
                        start_home_more_request();
                    }
                } else if (active_view == 0 && !search_results_active && total_active > 0) {
                    home_more_auto_scroll_pending = 1;
                    start_home_more_request();
                    status_message = "Cargando mas videos...";
                    previous_back_touch_y = back_y;
                }
            } else if (delta_back_y < -80) {
                if (content_offset >= CARD_COLUMNS) {
                    content_offset -= CARD_COLUMNS;
                    audio_play_nav();
                    previous_back_touch_y = back_y;
                }
            }
        } else {
            previous_back_touch_y = back_y;
        }
    } else {
        previous_back_touch_y = -1;
    }
}

static unsigned int s_spinner_tick = 0;

/* Animacion circular giratoria estilo YouTube para carga inicial y espera de buffer */
static void draw_loading_spinner(float cx, float cy, float radius, float stroke, const char *label)
{
    draw_aa_fill_circle(cx, cy, radius + 12.0f, RGBA8(10, 10, 14, 175));

    float head_angle = (float)s_spinner_tick * 0.14f;
    if (s_spinner_tex && radius > 2.0f) {
        float sp_scale = radius / 48.0f;
        vita2d_draw_texture_scale_rotate_hotspot(
            s_spinner_tex, cx, cy, sp_scale, sp_scale, head_angle, 64.0f, 64.0f);
    } else {
        const int track_steps = 28;
        float dot_r = stroke * 0.5f;
        if (dot_r < 2.0f) dot_r = 2.0f;
        for (int i = 0; i < track_steps; i++) {
            float a = ((float)i / (float)track_steps) * 6.2831853f;
            vita2d_draw_fill_circle(cx + cosf(a) * radius, cy + sinf(a) * radius,
                                    dot_r * 0.85f, RGBA8(255, 255, 255, 42));
        }
        const int arc_steps = 26;
        const float arc_sweep = 4.55f;
        for (int i = 0; i < arc_steps; i++) {
            float t = (float)i / (float)(arc_steps - 1);
            float a = head_angle - (1.0f - t) * arc_sweep;
            unsigned char alpha = (unsigned char)(45.0f + 210.0f * t * t);
            float r_dot = dot_r * (0.72f + 0.35f * t);
            vita2d_draw_fill_circle(cx + cosf(a) * radius, cy + sinf(a) * radius,
                                    r_dot, RGBA8(255, 255, 255, alpha));
        }
    }

    if (label && label[0]) {
        float lw = font ? pgf_text_width_cached(0.54f, label) : 140.0f;
        float pw = lw + 28.0f;
        float px = cx - pw * 0.5f;
        float py = cy + radius + 20.0f;
        draw_rounded_rectangle(px, py, pw, 28.0f, 14.0f, RGBA8(10, 10, 14, 190));
        draw_text(cx - lw * 0.5f, py + 19.5f, RGBA8(245, 245, 250, 255), 0.54f, label);
    }
}

/* Dibuja texto con salto de linea por palabras hasta max_lines; retorna lineas dibujadas */
static int draw_wrapped_lines(float x, float y, float line_h, float max_w, float scale,
                              unsigned int color, const char *text, int max_lines, int add_more_hint)
{
    if (!text || !text[0] || max_lines <= 0) return 0;
    const char *p = text;
    int drawn = 0;

    while (*p && drawn < max_lines) {
        while (*p == ' ' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;

        char line[160];
        size_t len = 0;
        const char *last_space = NULL;
        size_t last_space_len = 0;
        const char *q = p;

        while (*q && *q != '\n' && *q != '\r' && len < sizeof(line) - 8) {
            unsigned char ch = (unsigned char)*q;
            size_t clen = 1;
            if ((ch & 0xE0) == 0xC0) clen = 2;
            else if ((ch & 0xF0) == 0xE0) clen = 3;
            else if ((ch & 0xF8) == 0xF0) clen = 4;

            if (len + clen >= sizeof(line) - 8) break;
            memcpy(line + len, q, clen);
            line[len + clen] = '\0';

            float w = (ui_font || font) ? pgf_text_width_cached(scale, line) : ((float)(len + clen) * 8.0f * scale);
            if (w > max_w && len > 0) {
                line[len] = '\0';
                break;
            }
            len += clen;
            if (*q == ' ') {
                last_space = q;
                last_space_len = len - 1;
            }
            q += clen;
        }

        if (*q && *q != '\n' && *q != '\r' && last_space && last_space_len > 0 && drawn + 1 < max_lines) {
            line[last_space_len] = '\0';
            p = last_space + 1;
        } else {
            p = q;
        }

        while (*p == ' ') p++;
        if (drawn + 1 == max_lines && *p != '\0') {
            const char *suf = add_more_hint ? "...mas" : "...";
            size_t slen = strlen(suf);
            while (len > 4) {
                if (len + slen < sizeof(line)) {
                    strcpy(line + len, suf);
                    float w = (ui_font || font) ? pgf_text_width_cached(scale, line) : 0.0f;
                    if (w <= max_w) break;
                }
                len--;
                while (len > 0 && ((unsigned char)line[len] & 0xC0) == 0x80) len--;
                line[len] = '\0';
            }
        }

        draw_title_with_emojis(x, y + (float)drawn * line_h, color, scale, line);
        drawn++;
    }
    return drawn;
}

/* Tarjeta emergente de canal sobre el video (estilo YouTube TV: avatar grande, nombre, @handle, subs, Suscribirse, Ir al canal) */
static void draw_channel_popup_card(void)
{
    const float cx = 602.0f;
    const float cy = 18.0f;
    const float cw = 340.0f;
    const float ch = 508.0f;
    const float mid_x = cx + cw * 0.5f;

    /* Fondo oscuro sutil en el borde derecho + tarjeta redondeada */
    draw_rounded_rectangle(cx, cy, cw, ch, 16.0f, RGBA8(22, 22, 24, 248));
    draw_rounded_outline(cx, cy, cw, ch, 16.0f, 1.5f, RGBA8(52, 52, 58, 210));

    const char *ch_name = player_channel_brief.name[0]
        ? player_channel_brief.name
        : (player_video_author[0] ? player_video_author : "Canal de YouTube");

    /* Avatar circular grande centrado */
    const float av_r = 58.0f;
    const float av_cy = cy + 96.0f;
    if (player_author_avatar_tex) {
        float tw = (float)vita2d_texture_get_width(player_author_avatar_tex);
        float th = (float)vita2d_texture_get_height(player_author_avatar_tex);
        if (tw > 0.0f && th > 0.0f) {
            vita2d_draw_texture_scale(player_author_avatar_tex, mid_x - av_r, av_cy - av_r,
                                      (av_r * 2.0f) / tw, (av_r * 2.0f) / th);
            draw_rounded_corner_mask(mid_x - av_r, av_cy - av_r, av_r * 2.0f, av_r * 2.0f, av_r,
                                     RGBA8(22, 22, 24, 248));
        }
    } else {
        vita2d_draw_fill_circle(mid_x, av_cy, av_r, RGBA8(55, 105, 195, 255));
        char init[2] = { (char)toupper((unsigned char)ch_name[0]), '\0' };
        float iw = (ui_font || font) ? pgf_text_width_cached(1.8f, init) : 24.0f;
        draw_text(mid_x - iw * 0.5f, av_cy + 18.0f, RGBA8(255, 255, 255, 255), 1.8f, init);
    }

    /* Nombre del canal centrado */
    char short_nm[36];
    shorten_title(ch_name, short_nm, sizeof(short_nm));
    float nm_w = (ui_font || font) ? pgf_text_width_cached(0.88f, short_nm) : 120.0f;
    draw_title_with_emojis(mid_x - nm_w * 0.5f, cy + 188.0f, RGBA8(255, 255, 255, 255), 0.88f, short_nm);

    /* Etiqueta (@handle) + suscriptores */
    char handle_disp[64];
    if (player_channel_brief.handle[0]) {
        snprintf(handle_disp, sizeof(handle_disp), "%s", player_channel_brief.handle);
    } else {
        char tmp_h[32];
        shorten_title(ch_name, tmp_h, 24);
        for (int i = 0; tmp_h[i]; i++) {
            if (tmp_h[i] == ' ') tmp_h[i] = '_';
        }
        snprintf(handle_disp, sizeof(handle_disp), "@%s", tmp_h);
    }

    char sub_line[128];
    if (player_channel_brief.subscribers[0]) {
        snprintf(sub_line, sizeof(sub_line), "%s  *  %s", handle_disp, player_channel_brief.subscribers);
    } else {
        snprintf(sub_line, sizeof(sub_line), "%s", handle_disp);
    }
    char short_sub[48];
    shorten_title(sub_line, short_sub, sizeof(short_sub));
    float sw = (ui_font || font) ? pgf_text_width_cached(0.54f, short_sub) : 140.0f;
    draw_text(mid_x - sw * 0.5f, cy + 216.0f, RGBA8(165, 168, 178, 255), 0.54f, short_sub);

    /* Boton 0: Suscribirse / Suscrito */
    float bx = cx + 24.0f;
    float bw = cw - 48.0f;
    float bh = 46.0f;
    float b0_y = cy + 248.0f;
    int foc0 = (player_channel_card_btn == 0);
    draw_rounded_rectangle(bx, b0_y, bw, bh, 10.0f,
                           foc0 ? RGBA8(242, 242, 245, 255) : RGBA8(46, 46, 50, 255));
    draw_text(bx + 18.0f, b0_y + 29.0f,
              foc0 ? RGBA8(15, 15, 15, 255) : RGBA8(240, 240, 245, 255),
              0.66f, player_is_subscribed ? "Suscrito" : "Suscribirse");

    /* Boton 1: Ir al canal */
    float b1_y = b0_y + 58.0f;
    int foc1 = (player_channel_card_btn == 1);
    draw_rounded_rectangle(bx, b1_y, bw, bh, 10.0f,
                           foc1 ? RGBA8(242, 242, 245, 255) : RGBA8(46, 46, 50, 255));
    draw_text(bx + 18.0f, b1_y + 29.0f,
              foc1 ? RGBA8(15, 15, 15, 255) : RGBA8(240, 240, 245, 255),
              0.66f, "Ir al canal");

    /* Pie informativo dentro de la tarjeta */
    draw_text_with_buttons(bx + 16.0f, cy + ch - 20.0f, RGBA8(145, 148, 158, 255), 0.48f,
                           "[X] Seleccionar    [O] Cerrar");
}

static void draw_channel_video_card(const YoutubeVideo *v, vita2d_texture *tex,
                                    float x, float y, float w, float h, int focused, int peek_only)
{
    if (!v) return;
    if (focused && !peek_only) {
        draw_rounded_outline(x - 3.0f, y - 3.0f, w + 6.0f, h + 6.0f, 11.0f, 3.0f, RGBA8(255, 255, 255, 255));
    }
    if (tex) {
        float tw = (float)vita2d_texture_get_width(tex);
        float th = (float)vita2d_texture_get_height(tex);
        vita2d_draw_texture_scale(tex, x, y,
                                  tw > 0.0f ? w / tw : 1.0f,
                                  th > 0.0f ? h / th : 1.0f);
    } else {
        draw_rounded_rectangle(x, y, w, h, 8.0f, RGBA8(32, 32, 36, 255));
        vita2d_draw_fill_circle(x + w * 0.5f, y + h * 0.5f, 18.0f, RGBA8(48, 48, 54, 255));
        draw_ui_icon(UI_ICON_PLAY, x + w * 0.5f + 1.0f, y + h * 0.5f, 16.0f, RGBA8(135, 135, 145, 255));
    }
    draw_rounded_corner_mask(x, y, w, h, 8.0f, RGBA8(15, 15, 15, 255));

    if (peek_only) return;

    if (v->is_live) {
        float bw = 78.0f, bh = 20.0f;
        float bx = x + w - bw - 6.0f, by = y + h - bh - 6.0f;
        draw_rounded_rectangle(bx, by, bw, bh, 4.0f, RGBA8(220, 10, 35, 255));
        draw_ui_icon(UI_ICON_DIRECTO, bx + 12.0f, by + 10.0f, 14.0f, RGBA8(255, 255, 255, 255));
        draw_text(bx + 22.0f, by + 14.5f, RGBA8(255, 255, 255, 255), 0.52f, "EN VIVO");
    } else if (v->duration > 0 && v->duration < 86400) {
        char dur[16] = {0};
        format_duration(v->duration, dur, sizeof(dur));
        float dw = font ? pgf_text_width_cached(0.44f, dur) : 26.0f;
        float bw = dw + 10.0f;
        draw_rounded_rectangle(x + w - bw - 6.0f, y + h - 22.0f, bw, 16.0f, 3.5f, RGBA8(0, 0, 0, 225));
        draw_text(x + w - bw - 1.0f, y + h - 10.0f, RGBA8(255, 255, 255, 255), 0.44f, dur);
    }

    char short_t[42];
    shorten_title(v->title[0] ? v->title : "Video", short_t, sizeof(short_t));
    draw_title_with_emojis(x, y + h + 20.0f, RGBA8(255, 255, 255, 255), 0.60f, short_t);

    char sub_meta[64];
    if (v->is_live) {
        char vs[24];
        format_views(v->views, vs, sizeof(vs));
        snprintf(sub_meta, sizeof(sub_meta), "En directo  *  %s", vs);
    } else if (v->views > 0 && v->published[0]) {
        char vs[24];
        format_views(v->views, vs, sizeof(vs));
        snprintf(sub_meta, sizeof(sub_meta), "%s vistas  *  %s", vs, v->published);
    } else if (v->published[0]) {
        snprintf(sub_meta, sizeof(sub_meta), "%s", v->published);
    } else if (v->views > 0) {
        char vs[24];
        format_views(v->views, vs, sizeof(vs));
        snprintf(sub_meta, sizeof(sub_meta), "%s vistas", vs);
    } else {
        snprintf(sub_meta, sizeof(sub_meta), "%s", channel_page.name[0] ? channel_page.name : "YouTube");
    }
    draw_text(x, y + h + 38.0f, RGBA8(155, 158, 168, 255), 0.48f, sub_meta);
}

static void draw_channel_post_card(const YoutubeChannelPost *p, vita2d_texture *tex,
                                   float x, float y, float w, float h, int focused, int peek_only)
{
    if (!p) return;
    unsigned int card_bg = RGBA8(28, 28, 32, 255);
    draw_rounded_rectangle(x, y, w, h, 12.0f, card_bg);

    if (tex) {
        float img_h = peek_only ? h : 178.0f;
        float tw = (float)vita2d_texture_get_width(tex);
        float th = (float)vita2d_texture_get_height(tex);
        vita2d_draw_texture_scale(tex, x, y,
                                  tw > 0.0f ? w / tw : 1.0f,
                                  th > 0.0f ? img_h / th : 1.0f);
        draw_rounded_corner_mask(x, y, w, img_h, 12.0f, RGBA8(15, 15, 15, 255));
        if (!peek_only) {
            /* Cubrir borde inferior redondeado para que la transicion al bloque de texto sea limpia */
            vita2d_draw_rectangle(x, y + img_h - 10.0f, w, 12.0f, card_bg);
        }
        if (p->image_count > 1) {
            char badge[16];
            snprintf(badge, sizeof(badge), "1/%d", p->image_count);
            draw_rounded_rectangle(x + w - 44.0f, y + 8.0f, 36.0f, 18.0f, 5.0f, RGBA8(12, 12, 16, 220));
            draw_text(x + w - 36.0f, y + 21.0f, RGBA8(255, 255, 255, 255), 0.44f, badge);
        }
    } else if (!peek_only) {
        /* Publicacion solo texto: cabecera oscura con texto amplio */
        draw_wrapped_lines(x + 14.0f, y + 32.0f, 22.0f, w - 28.0f, 0.58f,
                           RGBA8(235, 238, 245, 255), p->text[0] ? p->text : "Publicacion de comunidad", 7, 0);
    }

    if (!peek_only) {
        if (tex) {
            draw_wrapped_lines(x + 12.0f, y + 198.0f, 18.0f, w - 24.0f, 0.50f,
                               focused ? RGBA8(255, 255, 255, 255) : RGBA8(205, 208, 215, 255),
                               p->text[0] ? p->text : "Publicacion", 2, 0);
        }
        /* Pie de tarjeta: fecha + likes + comentarios (estilo captura Publicaciones) */
        float fy = y + h - 16.0f;
        char pub_s[24];
        shorten_title(p->published[0] ? p->published : "Reciente", pub_s, 18);
        draw_text(x + 12.0f, fy, RGBA8(150, 152, 162, 255), 0.44f, pub_s);

        float cur_x = x + 124.0f;
        draw_ui_icon(UI_ICON_CORAZON_LINEAS, cur_x, fy - 5.0f, 12.0f, RGBA8(165, 168, 178, 255));
        draw_text(cur_x + 10.0f, fy, RGBA8(165, 168, 178, 255), 0.44f, p->likes[0] ? p->likes : "0");

        if (p->comments[0]) {
            float cm_x = x + 188.0f;
            draw_ui_icon(UI_ICON_COMENTARIO_LINEAS, cm_x, fy - 5.0f, 12.0f, RGBA8(165, 168, 178, 255));
            draw_text(cm_x + 10.0f, fy, RGBA8(165, 168, 178, 255), 0.44f, p->comments);
        }
    }

    if (focused && !peek_only) {
        draw_rounded_outline(x - 2.0f, y - 2.0f, w + 4.0f, h + 4.0f, 13.0f, 3.0f, RGBA8(255, 255, 255, 255));
    }
}

static void draw_channel_short_card(const YoutubeVideo *v, vita2d_texture *tex,
                                    float x, float y, float w, float h, int focused, int peek_only)
{
    if (!v) return;
    if (focused && !peek_only) {
        draw_rounded_outline(x - 3.0f, y - 3.0f, w + 6.0f, h + 6.0f, 12.0f, 3.0f, RGBA8(255, 255, 255, 255));
    }
    if (tex) {
        float tw = (float)vita2d_texture_get_width(tex);
        float th = (float)vita2d_texture_get_height(tex);
        if (tw > 0.0f && th > 0.0f) {
            /* Recortar franja central 9:16 sin deformar ni dejar barras laterales */
            float target_aspect = w / h;
            float tex_aspect = tw / th;
            if (tex_aspect > target_aspect) {
                float crop_w = th * target_aspect;
                if (crop_w > tw) crop_w = tw;
                float crop_x = (tw - crop_w) * 0.5f;
                vita2d_draw_texture_part_scale(tex, x, y, crop_x, 0.0f, crop_w, th,
                                               w / crop_w, h / th);
            } else {
                float crop_h = tw / target_aspect;
                if (crop_h > th) crop_h = th;
                float crop_y = (th - crop_h) * 0.5f;
                vita2d_draw_texture_part_scale(tex, x, y, 0.0f, crop_y, tw, crop_h,
                                               w / tw, h / crop_h);
            }
        }
    } else {
        draw_rounded_rectangle(x, y, w, h, 10.0f, RGBA8(32, 32, 36, 255));
        draw_ui_icon(UI_ICON_SHORTS, x + w * 0.5f, y + h * 0.5f, 26.0f, RGBA8(120, 120, 130, 255));
    }
    draw_rounded_corner_mask(x, y, w, h, 10.0f, RGBA8(15, 15, 15, 255));

    if (!peek_only) {
        char st[28];
        shorten_title(v->title[0] ? v->title : "Short", st, sizeof(st));
        draw_title_with_emojis(x + 2.0f, y + h + 18.0f, RGBA8(245, 245, 250, 255), 0.52f, st);
        if (v->views > 0) {
            char vs[24];
            format_views(v->views, vs, sizeof(vs));
            char vl[40];
            snprintf(vl, sizeof(vl), "%s vistas", vs);
            draw_text(x + 2.0f, y + h + 34.0f, RGBA8(150, 152, 162, 255), 0.44f, vl);
        }
    }
}

static void draw_channel_section_block(unsigned int sec_idx, float start_y, int is_focused_sec, int peek_only)
{
    if (sec_idx >= channel_section_count) return;
    const ChannelSection *sec = &channel_sections[sec_idx];

    const char *title = i18n_str(STR_CH_VIDEOS);
    if (sec->type == CH_SEC_LIVE) title = i18n_str(STR_CH_LIVE);
    else if (sec->type == CH_SEC_VIDEOS_TOP) title = i18n_str(STR_CH_VIDEOS);
    else if (sec->type == CH_SEC_POSTS) title = i18n_str(STR_CH_POSTS);
    else if (sec->type == CH_SEC_SHORTS) title = i18n_str(STR_CH_SHORTS);
    else if (sec->type == CH_SEC_MORE_VIDEOS) title = (sec->start_idx == 6) ? i18n_str(STR_CH_MORE_VIDEOS) : "";

    float card_y = start_y;
    if (title[0] != '\0') {
        if (sec->type == CH_SEC_SHORTS) {
            vita2d_draw_rectangle(42.0f, start_y - 12.0f, 8.0f, 10.0f, RGBA8(255, 255, 255, 255));
            draw_ui_icon(UI_ICON_SHORTS, 46.0f, start_y - 7.0f, 18.0f, RGBA8(255, 0, 0, 255));
            draw_text(62.0f, start_y, RGBA8(245, 245, 250, 255), 0.72f, title);
        } else if (sec->type == CH_SEC_LIVE) {
            draw_ui_icon(UI_ICON_DIRECTO, 46.0f, start_y - 7.0f, 17.0f, RGBA8(235, 35, 50, 255));
            draw_text(62.0f, start_y, RGBA8(245, 245, 250, 255), 0.72f, title);
        } else {
            draw_text(36.0f, start_y, RGBA8(245, 245, 250, 255), 0.72f, title);
        }
        card_y = start_y + 14.0f;
    }

    unsigned int scroll = channel_sec_scroll[sec_idx];
    if (sec->type == CH_SEC_LIVE) {
        unsigned int max_show = 4;
        for (unsigned int k = 0; k < max_show && (scroll + k) < sec->count; k++) {
            unsigned int idx = sec->start_idx + scroll + k;
            float cx = 36.0f + (float)k * 292.0f;
            if (cx >= 956.0f) break;
            int foc = (is_focused_sec && (scroll + k) == channel_focus_col);
            draw_channel_video_card(&channel_page.live_videos[idx], channel_live_thumbs[idx],
                                    cx, card_y, 274.0f, peek_only ? 115.0f : 154.0f, foc, peek_only);
        }
    } else if (sec->type == CH_SEC_VIDEOS_TOP || sec->type == CH_SEC_MORE_VIDEOS) {
        unsigned int max_show = (sec->type == CH_SEC_VIDEOS_TOP) ? 4 : 3;
        for (unsigned int k = 0; k < max_show && (scroll + k) < sec->count; k++) {
            unsigned int idx = sec->start_idx + scroll + k;
            float cx = 36.0f + (float)k * 292.0f;
            if (cx >= 956.0f) break;
            int foc = (is_focused_sec && (scroll + k) == channel_focus_col);
            draw_channel_video_card(&channel_page.videos[idx], channel_video_thumbs[idx],
                                    cx, card_y, 274.0f, peek_only ? 115.0f : 154.0f, foc, peek_only);
        }
    } else if (sec->type == CH_SEC_POSTS) {
        for (unsigned int k = 0; k < 4 && (scroll + k) < sec->count; k++) {
            unsigned int idx = sec->start_idx + scroll + k;
            float cx = 36.0f + (float)k * 284.0f;
            if (cx >= 956.0f) break;
            int foc = (is_focused_sec && (scroll + k) == channel_focus_col);
            draw_channel_post_card(&channel_page.posts[idx], channel_post_thumbs[idx],
                                   cx, card_y, 268.0f, peek_only ? 110.0f : 276.0f, foc, peek_only);
        }
    } else if (sec->type == CH_SEC_SHORTS) {
        for (unsigned int k = 0; k < 6 && (scroll + k) < sec->count; k++) {
            unsigned int idx = sec->start_idx + scroll + k;
            float cx = 36.0f + (float)k * 176.0f;
            if (cx >= 956.0f) break;
            int foc = (is_focused_sec && (scroll + k) == channel_focus_col);
            draw_channel_short_card(&channel_page.shorts[idx], channel_short_thumbs[idx],
                                    cx, card_y, 162.0f, peek_only ? 110.0f : 244.0f, foc, peek_only);
        }
    }
}

static void draw_channel_view(void)
{
    vita2d_draw_rectangle(0, 0, 960, 544, RGBA8(15, 15, 15, 255));

    const char *ch_name = channel_page.name[0]
        ? channel_page.name
        : (channel_req_name[0] ? channel_req_name : "Canal de YouTube");

    if (channel_focus_sec == 0) {
        /* 1. Banner superior a pantalla completa (y=0..396) estilo YouTube TV */
        if (channel_banner_tex) {
            float bw = (float)vita2d_texture_get_width(channel_banner_tex);
            float bh = (float)vita2d_texture_get_height(channel_banner_tex);
            if (bw > 0.0f && bh > 0.0f) {
                vita2d_draw_texture_scale(channel_banner_tex, 0.0f, 0.0f, 960.0f / bw, 396.0f / bh);
            }
        } else if (s_grad_atlas_tex) {
            /* Degradado azul oscuro en 1 solo quad GXM */
            vita2d_draw_texture_part_scale(s_grad_atlas_tex, 0.0f, 0.0f,
                                           13.0f, 0.0f, 2.0f, 64.0f,
                                           960.0f / 2.0f, 396.0f / 64.0f);
        } else {
            /* Degradado azul oscuro elegante mientras carga o si el canal no tiene banner */
            for (int y = 0; y < 396; y += 6) {
                float f = (float)y / 396.0f;
                unsigned char r = (unsigned char)(14 + f * 6);
                unsigned char g = (unsigned char)(38 - f * 22);
                unsigned char b = (unsigned char)(110 - f * 80);
                vita2d_draw_rectangle(0, y, 960, 6, RGBA8(r, g, b, 255));
            }
        }
        /* Difuminado suave inferior hacia el fondo negro #0f0f0f */
        if (s_grad_atlas_tex) {
            vita2d_draw_texture_tint_part_scale(s_grad_atlas_tex, 0.0f, 316.0f,
                                                7.0f, 0.0f, 2.0f, 64.0f,
                                                960.0f / 2.0f, 84.0f / 64.0f,
                                                RGBA8(15, 15, 15, 255));
        } else {
            for (int y = 316; y < 400; y += 4) {
                float f = (float)(y - 316) / 84.0f;
                unsigned char a = (unsigned char)(255.0f * f * f);
                vita2d_draw_rectangle(0, y, 960, 4, RGBA8(15, 15, 15, a));
            }
        }

        /* Pildora superior "Buscar" */
        draw_rounded_rectangle(46.0f, 16.0f, 232.0f, 34.0f, 17.0f, RGBA8(42, 42, 46, 225));
        draw_ui_icon(UI_ICON_BUSCAR, 66.0f, 33.0f, 14.0f, RGBA8(225, 225, 230, 255));
        draw_text(82.0f, 39.0f, RGBA8(225, 225, 230, 255), 0.64f, i18n_str(STR_SEARCH_PLACEHOLDER));

        /* Tarjeta flotante oscura a la izquierda (igual a las capturas de YouTube TV) */
        const float hx = 36.0f;
        const float hy = 152.0f;
        const float hw = 472.0f;
        const float hh = 224.0f;
        draw_rounded_rectangle(hx, hy, hw, hh, 8.0f, RGBA8(18, 18, 20, 246));

        /* Avatar circular del canal dentro de la tarjeta */
        vita2d_texture *av_tex = channel_avatar_tex ? channel_avatar_tex : player_author_avatar_tex;
        float av_x = hx + 20.0f, av_y = hy + 18.0f, av_d = 44.0f;
        if (av_tex) {
            float tw = (float)vita2d_texture_get_width(av_tex);
            float th = (float)vita2d_texture_get_height(av_tex);
            if (tw > 0.0f && th > 0.0f) {
                vita2d_draw_texture_scale(av_tex, av_x, av_y, av_d / tw, av_d / th);
                draw_rounded_corner_mask(av_x, av_y, av_d, av_d, av_d * 0.5f, RGBA8(18, 18, 20, 246));
            }
        } else {
            vita2d_draw_fill_circle(av_x + 22.0f, av_y + 22.0f, 22.0f, RGBA8(55, 105, 195, 255));
            char ci[2] = { (char)toupper((unsigned char)ch_name[0]), '\0' };
            draw_text(av_x + 15.0f, av_y + 29.0f, RGBA8(255, 255, 255, 255), 0.80f, ci);
        }

        char sh_nm[34];
        shorten_title(ch_name, sh_nm, sizeof(sh_nm));
        draw_title_with_emojis(av_x + 56.0f, av_y + 20.0f, RGBA8(255, 255, 255, 255), 0.84f, sh_nm);

        char hline[128];
        if (channel_page.handle[0] && channel_page.subscribers[0]) {
            snprintf(hline, sizeof(hline), "%s  *  %s", channel_page.handle, channel_page.subscribers);
        } else if (channel_page.handle[0]) {
            snprintf(hline, sizeof(hline), "%s", channel_page.handle);
        } else if (channel_page.subscribers[0]) {
            snprintf(hline, sizeof(hline), "%s", channel_page.subscribers);
        } else {
            snprintf(hline, sizeof(hline), "Canal oficial de YouTube");
        }
        char sh_hl[48];
        shorten_title(hline, sh_hl, sizeof(sh_hl));
        draw_text(av_x + 56.0f, av_y + 40.0f, RGBA8(165, 168, 178, 255), 0.50f, sh_hl);

        /* Descripcion del canal (hasta 3 lineas + ...mas) */
        const char *desc_txt = channel_page.description[0]
            ? channel_page.description
            : (channel_worker_state == 1 ? "Obteniendo informacion y videos del canal..." : "Sin descripcion del canal.");
        draw_wrapped_lines(hx + 20.0f, hy + 90.0f, 20.0f, hw - 40.0f, 0.54f,
                           RGBA8(225, 228, 235, 255), desc_txt, 3, 1);

        /* Botones de accion: [Mirar en vivo / Reproducir] y [Suscribirse] */
        float btn_y = hy + hh - 56.0f;
        float b0_x = hx + 20.0f, b0_w = 172.0f, btn_h = 38.0f;
        int foc0 = (channel_focus_col == 0);
        draw_rounded_rectangle(b0_x, btn_y, b0_w, btn_h, 19.0f,
                               foc0 ? RGBA8(245, 245, 248, 255) : RGBA8(46, 46, 50, 255));
        unsigned int b0_fg = foc0 ? RGBA8(15, 15, 15, 255) : RGBA8(240, 240, 245, 255);
        if (channel_page.live_count > 0) {
            draw_ui_icon(UI_ICON_DIRECTO, b0_x + 24.0f, btn_y + 19.0f, 16.0f, b0_fg);
            draw_text(b0_x + 40.0f, btn_y + 24.5f, b0_fg, 0.56f, i18n_str(STR_CH_LIVE));
        } else {
            draw_ui_icon(UI_ICON_PLAY, b0_x + 26.0f, btn_y + 19.0f, 14.0f, b0_fg);
            draw_text(b0_x + 42.0f, btn_y + 24.5f, b0_fg, 0.56f, i18n_str(STR_PLAYER_PLAY));
        }

        float b1_x = b0_x + b0_w + 14.0f, b1_w = 148.0f;
        int foc1 = (channel_focus_col == 1);
        draw_rounded_rectangle(b1_x, btn_y, b1_w, btn_h, 19.0f,
                               foc1 ? RGBA8(245, 245, 248, 255) : RGBA8(46, 46, 50, 255));
        unsigned int b1_fg = foc1 ? RGBA8(15, 15, 15, 255) : RGBA8(240, 240, 245, 255);
        const char *csub = channel_is_subscribed ? i18n_str(STR_PLAYER_SUBSCRIBED) : i18n_str(STR_PLAYER_SUBSCRIBE);
        float csub_w = font ? pgf_text_width_cached(0.54f, csub) : 70.0f;
        draw_text(b1_x + (b1_w - csub_w) * 0.5f, btn_y + 24.5f, b1_fg, 0.54f, csub);

        /* Asomar primera fila de contenido debajo del banner (En vivo si esta en directo, o Videos) */
        if (channel_section_count > 1) {
            draw_channel_section_block(1, 422.0f, 0, 1);
        } else if (channel_worker_state == 1) {
            draw_loading_spinner(735.0f, 256.0f, 24.0f, 5.5f, i18n_str(STR_CH_LOADING));
        } else if (channel_worker_state == -1) {
            draw_text(36.0f, 445.0f, RGBA8(245, 110, 110, 255), 0.68f,
                      "No se pudo cargar este canal. Presiona [O] para volver.");
        }
    } else {
        /* 2. Vista desplazada hacia las secciones (Videos -> Publicaciones -> Shorts -> Mas videos) */
        draw_rounded_rectangle(46.0f, 12.0f, 224.0f, 32.0f, 16.0f, RGBA8(38, 38, 42, 255));
        draw_ui_icon(UI_ICON_BUSCAR, 65.0f, 28.0f, 14.0f, RGBA8(185, 188, 198, 255));
        draw_text(80.0f, 34.0f, RGBA8(185, 188, 198, 255), 0.60f, i18n_str(STR_SEARCH_PLACEHOLDER));

        /* Mini identificador del canal arriba a la derecha */
        char top_ch[32];
        shorten_title(ch_name, top_ch, sizeof(top_ch));
        float tcw = font ? pgf_text_width_cached(0.58f, top_ch) : 90.0f;
        draw_title_with_emojis(924.0f - tcw, 34.0f, RGBA8(230, 232, 240, 255), 0.58f, top_ch);
        vita2d_texture *av_tex = channel_avatar_tex ? channel_avatar_tex : player_author_avatar_tex;
        if (av_tex) {
            float tw = (float)vita2d_texture_get_width(av_tex);
            float th = (float)vita2d_texture_get_height(av_tex);
            float ax = 924.0f - tcw - 32.0f;
            if (tw > 0.0f && th > 0.0f && ax > 300.0f) {
                vita2d_draw_texture_scale(av_tex, ax, 16.0f, 24.0f / tw, 24.0f / th);
                draw_rounded_corner_mask(ax, 16.0f, 24.0f, 24.0f, 12.0f, RGBA8(15, 15, 15, 255));
            }
        }

        /* Dibujar seccion enfocada actual */
        draw_channel_section_block(channel_focus_sec, 78.0f, 1, 0);

        /* Asomar la siguiente seccion debajo (igual a Shorts asomandose bajo Publicaciones) */
        if (channel_focus_sec + 1 < channel_section_count) {
            ChannelSectionType cur_t = channel_sections[channel_focus_sec].type;
            float next_y = (cur_t == CH_SEC_POSTS) ? 404.0f
                         : (cur_t == CH_SEC_SHORTS) ? 396.0f
                         : 318.0f;
            draw_channel_section_block(channel_focus_sec + 1, next_y, 0, 1);
        }
    }

    /* Barra inferior de controles (cubriendo la base limpiamente) */
    vita2d_draw_rectangle(0, 514, 960, 30, RGBA8(15, 15, 15, 235));
    draw_text_with_buttons(36.0f, 534.0f, RGBA8(140, 142, 152, 255), 0.48f,
                           i18n_str(STR_CH_FOOTER_HINT));

    /* Modal lector completo de Publicacion de Comunidad */
    if (channel_post_modal_idx >= 0 && (unsigned int)channel_post_modal_idx < channel_page.post_count) {
        const YoutubeChannelPost *p = &channel_page.posts[channel_post_modal_idx];
        vita2d_texture *ptex = channel_post_thumbs[channel_post_modal_idx];
        vita2d_draw_rectangle(0, 0, 960, 544, RGBA8(0, 0, 0, 175));
        float mx = 74.0f, my = 48.0f, mw = 812.0f, mh = 446.0f;
        draw_rounded_rectangle(mx, my, mw, mh, 14.0f, RGBA8(22, 22, 26, 252));
        draw_rounded_outline(mx, my, mw, mh, 14.0f, 2.0f, RGBA8(68, 68, 78, 255));

        draw_title_with_emojis(mx + 22.0f, my + 34.0f, RGBA8(255, 255, 255, 255), 0.72f, ch_name);
        draw_text(mx + 22.0f, my + 54.0f, RGBA8(155, 158, 168, 255), 0.48f,
                  p->published[0] ? p->published : "Publicacion");

        float text_x = mx + 22.0f;
        float text_w = mw - 44.0f;
        if (ptex) {
            float iw = 340.0f, ih = 320.0f;
            float tw = (float)vita2d_texture_get_width(ptex);
            float th = (float)vita2d_texture_get_height(ptex);
            vita2d_draw_texture_scale(ptex, mx + 22.0f, my + 72.0f,
                                      tw > 0.0f ? iw / tw : 1.0f,
                                      th > 0.0f ? ih / th : 1.0f);
            draw_rounded_corner_mask(mx + 22.0f, my + 72.0f, iw, ih, 10.0f, RGBA8(22, 22, 26, 252));
            text_x = mx + 382.0f;
            text_w = mw - 404.0f;
        }
        draw_wrapped_lines(text_x, my + 90.0f, 22.0f, text_w, 0.56f,
                           RGBA8(240, 242, 248, 255), p->text[0] ? p->text : "(Sin texto)", 13, 0);

        float fy = my + mh - 20.0f;
        draw_ui_icon(UI_ICON_CORAZON_LINEAS, mx + 28.0f, fy - 5.0f, 14.0f, RGBA8(200, 204, 212, 255));
        draw_text(mx + 42.0f, fy, RGBA8(200, 204, 212, 255), 0.50f, p->likes[0] ? p->likes : "0");
        if (p->comments[0]) {
            draw_ui_icon(UI_ICON_COMENTARIO_LINEAS, mx + 122.0f, fy - 5.0f, 14.0f, RGBA8(200, 204, 212, 255));
            draw_text(mx + 136.0f, fy, RGBA8(200, 204, 212, 255), 0.50f, p->comments);
        }
        draw_text_with_buttons(mx + mw - 140.0f, fy, RGBA8(190, 194, 204, 255), 0.52f, "[O] Cerrar");
    }

    /* Modal de descripcion completa del canal */
    if (channel_desc_modal) {
        vita2d_draw_rectangle(0, 0, 960, 544, RGBA8(0, 0, 0, 175));
        float mx = 120.0f, my = 80.0f, mw = 720.0f, mh = 380.0f;
        draw_rounded_rectangle(mx, my, mw, mh, 14.0f, RGBA8(22, 22, 26, 252));
        draw_rounded_outline(mx, my, mw, mh, 14.0f, 2.0f, RGBA8(68, 68, 78, 255));
        draw_title_with_emojis(mx + 24.0f, my + 38.0f, RGBA8(255, 255, 255, 255), 0.80f, ch_name);
        draw_wrapped_lines(mx + 24.0f, my + 74.0f, 22.0f, mw - 48.0f, 0.56f,
                           RGBA8(230, 232, 240, 255), channel_page.description, 12, 0);
        draw_text_with_buttons(mx + mw - 140.0f, my + mh - 20.0f, RGBA8(190, 194, 204, 255), 0.52f, "[O] Cerrar");
    }
}

static void draw_player_subtitles(int show_osd)
{
    if (!font || player_sub_active_idx < 0 || !player_sub_cues || player_sub_cue_count == 0) {
        return;
    }

    uint64_t cur_ms = video_player_get_current_time();

    /* Busqueda binaria del ultimo cue cuyo start_ms <= cur_ms */
    int lo = 0;
    int hi = (int)player_sub_cue_count - 1;
    int cand = -1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if ((uint64_t)player_sub_cues[mid].start_ms <= cur_ms) {
            cand = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    if (cand < 0) return;

    /* Revisar hacia atras unos pocos cues por si hay solapamiento menor */
    const YoutubeSubtitleCue *active = NULL;
    for (int i = cand; i >= 0 && i >= cand - 4; i--) {
        if ((uint64_t)player_sub_cues[i].start_ms <= cur_ms &&
            cur_ms <= (uint64_t)player_sub_cues[i].end_ms) {
            active = &player_sub_cues[i];
            break;
        }
    }
    if (!active || !active->text[0]) return;

    const float scale = 0.72f;
    const float max_w = 800.0f;

    /* Reutilizar layout y mediciones PGF mientras el cue activo no cambie (~2-5s = 120-300 cuadros) */
    if (active != s_sub_layout_cue ||
        strncmp(active->text, s_sub_layout_src, sizeof(s_sub_layout_src) - 1) != 0) {
        s_sub_layout_cue = active;
        snprintf(s_sub_layout_src, sizeof(s_sub_layout_src), "%s", active->text);
        s_sub_layout_count = 0;
        s_sub_layout_max_w = 0.0f;

        const char *p = active->text;
        while (*p && s_sub_layout_count < 3) {
            while (*p == ' ') p++;
            if (!*p) break;

            char cur[192];
            cur[0] = '\0';
            size_t clen = 0;

            while (*p) {
                if (*p == '\n') {
                    p++;
                    break;
                }
                const char *wstart = p;
                while (*p && *p != ' ' && *p != '\n') p++;
                size_t wlen = (size_t)(p - wstart);

                char probe[192];
                size_t plen = 0;
                if (clen > 0) {
                    memcpy(probe, cur, clen);
                    probe[clen] = ' ';
                    plen = clen + 1;
                }
                if (plen + wlen >= sizeof(probe)) {
                    wlen = sizeof(probe) - 1 - plen;
                }
                if (wlen > 0) {
                    memcpy(probe + plen, wstart, wlen);
                    plen += wlen;
                }
                probe[plen] = '\0';

                float tw = ui_text_width_raw(scale, probe);
                if (tw > max_w && clen > 0) {
                    p = wstart;
                    break;
                }
                memcpy(cur, probe, plen + 1);
                clen = plen;
                while (*p == ' ') p++;
                if (*p == '\n') {
                    p++;
                    break;
                }
            }

            if (clen > 0) {
                snprintf(s_sub_layout_lines[s_sub_layout_count],
                         sizeof(s_sub_layout_lines[s_sub_layout_count]), "%s", cur);
                float lw = ui_text_width_raw(scale, s_sub_layout_lines[s_sub_layout_count]);
                s_sub_layout_line_ws[s_sub_layout_count] = lw;
                if (lw > s_sub_layout_max_w) s_sub_layout_max_w = lw;
                s_sub_layout_count++;
            }
        }
    }

    if (s_sub_layout_count == 0) return;

    float pad_x = 16.0f;
    float pad_y = 8.0f;
    float line_h = 24.0f;
    float box_w = s_sub_layout_max_w + pad_x * 2.0f;
    if (box_w > 880.0f) box_w = 880.0f;
    float box_h = (float)s_sub_layout_count * line_h + pad_y * 2.0f - 4.0f;
    float bottom_y = show_osd ? 318.0f : 518.0f;
    float box_x = (960.0f - box_w) * 0.5f;
    float box_y = bottom_y - box_h;

    draw_rounded_rectangle(box_x, box_y, box_w, box_h, 8.0f, RGBA8(8, 8, 10, 205));
    for (int i = 0; i < s_sub_layout_count; i++) {
        float tx = 480.0f - s_sub_layout_line_ws[i] * 0.5f;
        float ty = box_y + pad_y + 16.0f + (float)i * line_h;
        draw_text(tx + 1.0f, ty + 1.0f, RGBA8(0, 0, 0, 220), scale, s_sub_layout_lines[i]);
        draw_text(tx, ty, RGBA8(255, 255, 255, 255), scale, s_sub_layout_lines[i]);
    }
}

static void draw_player_screen(void)
{
    /* 1. Dibujar el video en pantalla completa (960 x 544) */
    video_player_draw(0, 0, 960, 544);

    VideoPlayerStatus st = video_player_get_status();
    uint64_t cur_sec = video_player_get_current_time() / 1000;
    unsigned int cur_m = (unsigned int)(cur_sec / 60);
    unsigned int cur_s = (unsigned int)(cur_sec % 60);

    uint64_t dur_ms = video_player_get_duration();
    unsigned int total_sec = (player_video_duration > 0) ? player_video_duration : ((dur_ms > 0) ? (unsigned int)(dur_ms / 1000) : 0);
    unsigned int total_m = total_sec / 60;
    unsigned int total_s = total_sec % 60;

    float progress = (total_sec > 0) ? ((float)cur_sec / (float)total_sec) : 0.0f;
    if (progress > 1.0f) progress = 1.0f;

    /* Descontar temporizador de OSD durante reproduccion */
    if (st == VPLAYER_PLAYING && player_overlay_timer > 0) {
        player_overlay_timer--;
    }

    int has_error = (player_error_msg[0] != '\0' || st == VPLAYER_ERROR);
    int is_rebuffering = (!has_error && video_player_is_rebuffering());
    const char *notice_txt = video_player_get_notice();

    int show_osd = (player_overlay_timer > 0 || st == VPLAYER_PAUSED ||
                    player_state == 1 || st == VPLAYER_BUFFERING ||
                    has_error || player_show_desc || player_show_comments || player_show_settings);

    /* Animacion circular de carga o rebuffering centrada sobre el video */
    if (!has_error) {
        float spin_y = show_osd ? 185.0f : 262.0f;
        if (player_state == 1) {
            char q_msg[96];
            snprintf(q_msg, sizeof(q_msg), "%s %s...", i18n_str(STR_PLAYER_LOADING_STREAM), youtube_quality_label());
            draw_loading_spinner(480.0f, spin_y, 26.0f, 6.0f, q_msg);
        } else if (st == VPLAYER_BUFFERING) {
            char buf_info[96];
            snprintf(buf_info, sizeof(buf_info), "%s (%u KB)",
                     i18n_str(STR_PLAYER_LOADING_BUFFER),
                     video_player_get_buffered_bytes() / 1024);
            draw_loading_spinner(480.0f, spin_y, 26.0f, 6.0f, buf_info);
        } else if (st == VPLAYER_PLAYING && !video_player_has_frame()) {
            draw_loading_spinner(480.0f, spin_y, 26.0f, 6.0f, i18n_str(STR_PLAYER_STARTING));
        } else if (is_rebuffering) {
            draw_loading_spinner(480.0f, spin_y, 26.0f, 6.0f, i18n_str(STR_PLAYER_LOADING_BUFFER));
        }

        if (notice_txt && notice_txt[0]) {
            float nw = font ? pgf_text_width_cached(0.56f, notice_txt) + 36.0f : 320.0f;
            float nx = (960.0f - nw) * 0.5f;
            draw_rounded_rectangle(nx, 76.0f, nw, 34.0f, 17.0f, RGBA8(20, 20, 22, 230));
            draw_rounded_outline(nx, 76.0f, nw, 34.0f, 17.0f, 1.5f, RGBA8(90, 90, 100, 255));
            draw_text(nx + 18.0f, 99.0f, RGBA8(245, 245, 250, 255), 0.56f, notice_txt);
        }
    }

    if (!has_error && !player_show_channel_card && !player_show_desc && !player_show_comments) {
        draw_player_subtitles(show_osd);
    }

    if (player_show_channel_card && !has_error) {
        draw_channel_popup_card();
        return;
    }

    if (!show_osd) return;

    /* 2. Degradados / Scrims estilo YouTube TV (1 quad GXM por scrim en lugar de 55 rectangulos) */
    if (s_grad_atlas_tex) {
        vita2d_draw_texture_tint_part_scale(s_grad_atlas_tex, 0.0f, 0.0f,
                                            1.0f, 0.0f, 2.0f, 64.0f,
                                            960.0f / 2.0f, 90.0f / 64.0f,
                                            RGBA8(5, 5, 5, 190));
    } else {
        for (int y = 0; y < 90; y += 3) {
            float f = 1.0f - ((float)y / 90.0f);
            unsigned char alpha = (unsigned char)(190.0f * f * f);
            vita2d_draw_rectangle(0, y, 960, 3, RGBA8(5, 5, 5, alpha));
        }
    }

    if (!has_error) {
        /* Scrim inferior degradado suave */
        if (s_grad_atlas_tex) {
            vita2d_draw_texture_tint_part_scale(s_grad_atlas_tex, 0.0f, 230.0f,
                                                7.0f, 0.0f, 2.0f, 64.0f,
                                                960.0f / 2.0f, 100.0f / 64.0f,
                                                RGBA8(10, 10, 10, 210));
        } else {
            for (int y = 230; y < 330; y += 4) {
                float f = ((float)(y - 230) / 100.0f);
                unsigned char alpha = (unsigned char)(210.0f * f * f);
                vita2d_draw_rectangle(0, y, 960, 4, RGBA8(10, 10, 10, alpha));
            }
        }
        /* Fondo oscuro semi-solido detras de controles y carrusel */
        vita2d_draw_rectangle(0, 330, 960, 214, RGBA8(10, 10, 10, 240));
    }

    /* 3. Metadatos del Video (Esquina Superior Izquierda) */
    draw_title_with_emojis(34.0f, 38.0f, RGBA8(255, 255, 255, 255), 0.85f,
                           player_video_title[0] ? player_video_title : "Reproduciendo video");

    char views_str[32];
    format_views(player_video_views, views_str, sizeof(views_str));
    char meta_str[160];
    if (player_video_is_live) {
        snprintf(meta_str, sizeof(meta_str), "%s  *  %s espectadores  *  En vivo",
                 player_video_author[0] ? player_video_author : "VitaTube", views_str);
    } else if (player_video_published[0] != '\0') {
        snprintf(meta_str, sizeof(meta_str), "%s  *  %s vistas  *  %s",
                 player_video_author[0] ? player_video_author : "VitaTube",
                 views_str, player_video_published);
    } else {
        snprintf(meta_str, sizeof(meta_str), "%s  *  %s vistas",
                 player_video_author[0] ? player_video_author : "VitaTube", views_str);
    }
    draw_text(34.0f, 66.0f, RGBA8(170, 170, 170, 255), 0.54f, meta_str);

    if (has_error) {
        const char *err_desc = player_error_msg[0]
            ? player_error_msg
            : (video_player_get_error()[0] ? video_player_get_error() : "No se pudo cargar o reproducir el video");
        float ex = 150.0f, ey = 120.0f, ew = 660.0f, eh = 175.0f;
        draw_rounded_rectangle(ex, ey, ew, eh, 14.0f, RGBA8(20, 20, 24, 248));
        draw_rounded_outline(ex, ey, ew, eh, 14.0f, 2.0f, RGBA8(220, 45, 55, 255));

        vita2d_draw_fill_circle(ex + 44.0f, ey + 44.0f, 18.0f, RGBA8(220, 35, 45, 255));
        vita2d_draw_rectangle(ex + 42.0f, ey + 32.0f, 4.0f, 14.0f, RGBA8(255, 255, 255, 255));
        vita2d_draw_rectangle(ex + 42.0f, ey + 49.0f, 4.0f, 4.0f, RGBA8(255, 255, 255, 255));

        draw_text(ex + 76.0f, ey + 42.0f, RGBA8(255, 255, 255, 255), 0.80f,
                  player_video_is_live ? i18n_str(STR_PLAYER_ERR_LIVE) : i18n_str(STR_PLAYER_ERR_VIDEO));
        draw_text(ex + 76.0f, ey + 74.0f, RGBA8(205, 208, 218, 255), 0.54f, err_desc);

        char retry_btn[48], back_btn[48];
        snprintf(retry_btn, sizeof(retry_btn), "[X] %s", i18n_str(STR_PLAYER_RETRY));
        snprintf(back_btn, sizeof(back_btn), "[O] %s", i18n_str(STR_PLAYER_BACK));
        draw_rounded_rectangle(260.0f, 236.0f, 200.0f, 42.0f, 10.0f, RGBA8(245, 245, 245, 255));
        draw_text_with_buttons(292.0f, 263.0f, RGBA8(15, 15, 15, 255), 0.58f, retry_btn);

        draw_rounded_rectangle(500.0f, 236.0f, 200.0f, 42.0f, 10.0f, RGBA8(42, 42, 46, 255));
        draw_text_with_buttons(542.0f, 263.0f, RGBA8(240, 240, 245, 255), 0.58f, back_btn);
        return;
    }

    /* 4. Barra de Tiempo y Progreso */
    char cur_time_str[32], total_time_str[32];
    snprintf(cur_time_str, sizeof(cur_time_str), "%u:%02u", cur_m, cur_s);
    if (player_video_is_live) {
        snprintf(total_time_str, sizeof(total_time_str), "%s", i18n_str(STR_PLAYER_LIVE_BADGE));
    } else {
        snprintf(total_time_str, sizeof(total_time_str), "%u:%02u", total_m, total_s);
    }

    draw_text(34.0f, 338.0f, RGBA8(235, 235, 235, 255), 0.50f, cur_time_str);
    float total_w = pgf_text_width_cached(0.50f, total_time_str);
    draw_text(926.0f - total_w, 338.0f, RGBA8(235, 235, 235, 255), 0.50f, total_time_str);

    float bar_x = 34.0f;
    float bar_y = 346.0f;
    float bar_w = 892.0f;
    float bar_h = (player_focus_section == PLAYER_FOCUS_SEEKBAR) ? 4.0f : 2.5f;

    /* Pista base */
    draw_rounded_rectangle(bar_x, bar_y, bar_w, bar_h, bar_h * 0.5f, RGBA8(75, 75, 75, 200));

    /* Progreso actual y cabezal */
    if (progress > 0.0f) {
        float fill_w = bar_w * progress;
        draw_rounded_rectangle(bar_x, bar_y, fill_w, bar_h, bar_h * 0.5f, RGBA8(255, 255, 255, 255));
        float head_r = (player_focus_section == PLAYER_FOCUS_SEEKBAR) ? 6.5f : 4.5f;
        draw_aa_fill_circle(bar_x + fill_w, bar_y + bar_h * 0.5f, head_r, RGBA8(255, 255, 255, 255));
        if (player_focus_section == PLAYER_FOCUS_SEEKBAR) {
            draw_aa_fill_circle(bar_x + fill_w, bar_y + bar_h * 0.5f, 2.5f, RGBA8(220, 20, 30, 255));
        }
    }

    /* 5. Fila Horizontal de Iconos de Control */
    /* Avatar (btn 0) */
    float av_cx = 52.0f, av_cy = 392.0f, av_r = 16.0f;
    int av_foc = (player_focus_section == PLAYER_FOCUS_CONTROLS && player_focus_btn == PLAYER_BTN_AVATAR);
    if (player_author_avatar_tex) {
        float tw = (float)vita2d_texture_get_width(player_author_avatar_tex);
        float th = (float)vita2d_texture_get_height(player_author_avatar_tex);
        if (tw > 0.0f && th > 0.0f) {
            vita2d_draw_texture_scale(player_author_avatar_tex, av_cx - av_r, av_cy - av_r,
                                      (av_r * 2.0f) / tw, (av_r * 2.0f) / th);
            draw_rounded_corner_mask(av_cx - av_r, av_cy - av_r, av_r * 2.0f, av_r * 2.0f, av_r,
                                     RGBA8(10, 10, 10, 240));
        }
    } else {
        draw_aa_fill_circle(av_cx, av_cy, av_r, RGBA8(210, 85, 20, 255));
        char av_init[2] = { player_video_author[0] ? (char)toupper((unsigned char)player_video_author[0]) : 'Y', '\0' };
        draw_text(av_cx - 5.0f, av_cy + 6.0f, RGBA8(255, 255, 255, 255), 0.65f, av_init);
    }
    if (av_foc) {
        draw_rounded_outline(av_cx - 19.0f, av_cy - 19.0f, 38.0f, 38.0f, 19.0f, 2.5f, RGBA8(255, 255, 255, 255));
    }

    /* Descripcion (btn 1) */
    float d_x = 76.0f, d_y = 375.0f, d_w = 94.0f, d_h = 34.0f;
    int d_foc = (player_focus_section == PLAYER_FOCUS_CONTROLS && player_focus_btn == PLAYER_BTN_DESC);
    draw_rounded_rectangle(d_x, d_y, d_w, d_h, 17.0f, d_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 240));
    const char *desc_lbl = i18n_str(STR_PLAYER_DESC);
    float desc_tw = font ? pgf_text_width_cached(0.50f, desc_lbl) : 60.0f;
    float desc_tx = d_x + (d_w - desc_tw) * 0.5f;
    if (desc_tx < d_x + 6.0f) desc_tx = d_x + 6.0f;
    draw_text(desc_tx, d_y + 22.0f, d_foc ? RGBA8(15, 15, 15, 255) : RGBA8(235, 235, 235, 255), 0.50f, desc_lbl);

    /* Suscribirse (btn 2) */
    float s_x = 178.0f, s_y = 375.0f, s_w = 104.0f, s_h = 34.0f;
    int s_foc = (player_focus_section == PLAYER_FOCUS_CONTROLS && player_focus_btn == PLAYER_BTN_SUBS);
    draw_rounded_rectangle(s_x, s_y, s_w, s_h, 17.0f, s_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 240));
    const char *sub_label = player_is_subscribed ? i18n_str(STR_PLAYER_SUBSCRIBED) : i18n_str(STR_PLAYER_SUBSCRIBE);
    float sub_tw = font ? pgf_text_width_cached(0.50f, sub_label) : 64.0f;
    float sub_tx = s_x + (s_w - sub_tw) * 0.5f;
    if (sub_tx < s_x + 6.0f) sub_tx = s_x + 6.0f;
    draw_text(sub_tx, s_y + 22.0f, s_foc ? RGBA8(15, 15, 15, 255) : (player_is_subscribed ? RGBA8(160, 160, 160, 255) : RGBA8(235, 235, 235, 255)), 0.50f, sub_label);

    /* Anterior |< (btn 3) */
    float p_cx = 435.0f, p_cy = 392.0f, p_r = 16.0f;
    int p_foc = (player_focus_section == PLAYER_FOCUS_CONTROLS && player_focus_btn == PLAYER_BTN_PREV);
    draw_aa_fill_circle(p_cx, p_cy, p_r, p_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 240));
    unsigned int p_col = p_foc ? RGBA8(15, 15, 15, 255) : RGBA8(235, 235, 235, 255);
    draw_ui_icon(UI_ICON_ATRAS, p_cx, p_cy, 15.0f, p_col);

    /* Play/Pause (btn 4) - Circulo grande destacado */
    float pl_cx = 485.0f, pl_cy = 392.0f, pl_r = 24.0f;
    int pl_foc = (player_focus_section == PLAYER_FOCUS_CONTROLS && player_focus_btn == PLAYER_BTN_PLAY);
    draw_aa_fill_circle(pl_cx, pl_cy, pl_r, pl_foc ? RGBA8(255, 255, 255, 255) : RGBA8(45, 45, 45, 240));
    unsigned int pl_col = pl_foc ? RGBA8(15, 15, 15, 255) : RGBA8(255, 255, 255, 255);
    if (st == VPLAYER_PAUSED || !video_player_has_frame()) {
        draw_ui_icon(UI_ICON_PLAY, pl_cx + 1.5f, pl_cy, 20.0f, pl_col);
    } else {
        draw_ui_icon(UI_ICON_PAUSA, pl_cx, pl_cy, 19.0f, pl_col);
    }

    /* Siguiente >| (btn 5) */
    float nx_cx = 535.0f, nx_cy = 392.0f, nx_r = 16.0f;
    int nx_foc = (player_focus_section == PLAYER_FOCUS_CONTROLS && player_focus_btn == PLAYER_BTN_NEXT);
    draw_aa_fill_circle(nx_cx, nx_cy, nx_r, nx_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 240));
    unsigned int nx_col = nx_foc ? RGBA8(15, 15, 15, 255) : RGBA8(235, 235, 235, 255);
    draw_ui_icon(UI_ICON_SIGUIENTE, nx_cx, nx_cy, 15.0f, nx_col);

    /* Like (btn 6) */
    float lk_cx = 680.0f, lk_cy = 392.0f, lk_r = 16.0f;
    int lk_foc = (player_focus_section == PLAYER_FOCUS_CONTROLS && player_focus_btn == PLAYER_BTN_LIKE);
    draw_aa_fill_circle(lk_cx, lk_cy, lk_r, lk_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 240));
    unsigned int lk_col = (player_like_state == 1) ? RGBA8(255, 60, 80, 255) : (lk_foc ? RGBA8(15, 15, 15, 255) : RGBA8(235, 235, 235, 255));
    draw_ui_icon((player_like_state == 1) ? UI_ICON_ME_GUSTA : UI_ICON_ME_GUSTA_LINEAS, lk_cx, lk_cy, 17.0f, lk_col);

    /* Dislike (btn 7) */
    float dk_cx = 724.0f, dk_cy = 392.0f, dk_r = 16.0f;
    int dk_foc = (player_focus_section == PLAYER_FOCUS_CONTROLS && player_focus_btn == PLAYER_BTN_DISLIKE);
    draw_aa_fill_circle(dk_cx, dk_cy, dk_r, dk_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 240));
    unsigned int dk_col = (player_like_state == -1) ? RGBA8(255, 60, 80, 255) : (dk_foc ? RGBA8(15, 15, 15, 255) : RGBA8(235, 235, 235, 255));
    draw_ui_icon((player_like_state == -1) ? UI_ICON_NO_ME_GUSTA : UI_ICON_NO_ME_GUSTA_LINEAS, dk_cx, dk_cy, 17.0f, dk_col);

    /* Comentarios (btn 8) */
    float cm_cx = 768.0f, cm_cy = 392.0f, cm_r = 16.0f;
    int cm_foc = (player_focus_section == PLAYER_FOCUS_CONTROLS && player_focus_btn == PLAYER_BTN_COMMENTS);
    draw_aa_fill_circle(cm_cx, cm_cy, cm_r, cm_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 240));
    unsigned int cm_col = cm_foc ? RGBA8(15, 15, 15, 255) : RGBA8(235, 235, 235, 255);
    draw_ui_icon((player_show_comments || cm_foc) ? UI_ICON_COMENTARIO : UI_ICON_COMENTARIO_LINEAS, cm_cx, cm_cy, 17.0f, cm_col);

    /* Guardar / Bookmark (btn 9) */
    float sv_cx = 812.0f, sv_cy = 392.0f, sv_r = 16.0f;
    int sv_foc = (player_focus_section == PLAYER_FOCUS_CONTROLS && player_focus_btn == PLAYER_BTN_SAVE);
    draw_aa_fill_circle(sv_cx, sv_cy, sv_r, sv_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 240));
    unsigned int sv_col = sv_foc ? RGBA8(15, 15, 15, 255) : RGBA8(235, 235, 235, 255);
    draw_ui_icon(sv_foc ? UI_ICON_GUARDAR : UI_ICON_GUARDAR_LINEAS, sv_cx, sv_cy, 16.0f, sv_col);

    /* Corazon / Agradecer (btn 10) */
    float th_cx = 856.0f, th_cy = 392.0f, th_r = 16.0f;
    int th_foc = (player_focus_section == PLAYER_FOCUS_CONTROLS && player_focus_btn == PLAYER_BTN_THANKS);
    draw_aa_fill_circle(th_cx, th_cy, th_r, th_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 240));
    unsigned int th_col = (player_like_state == 1) ? RGBA8(255, 60, 80, 255) : (th_foc ? RGBA8(15, 15, 15, 255) : RGBA8(235, 235, 235, 255));
    draw_ui_icon((player_like_state == 1 || th_foc) ? UI_ICON_CORAZON : UI_ICON_CORAZON_LINEAS, th_cx, th_cy, 16.0f, th_col);

    /* Ajustes / Engranaje (btn 11) */
    float st_cx = 900.0f, st_cy = 392.0f, st_r = 16.0f;
    int st_foc = (player_focus_section == PLAYER_FOCUS_CONTROLS && player_focus_btn == PLAYER_BTN_SETTINGS);
    draw_aa_fill_circle(st_cx, st_cy, st_r, st_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 240));
    unsigned int st_col = st_foc ? RGBA8(15, 15, 15, 255) : RGBA8(235, 235, 235, 255);
    draw_ui_icon((player_show_settings || st_foc) ? UI_ICON_CONFIGURACIONES : UI_ICON_CONFIGURACIONES_LINEAS, st_cx, st_cy, 17.0f, st_col);

    /* 6. Fila Horizontal de Videos Relacionados */
    float rel_y = 438.0f;
    float rel_w = 156.0f;
    float rel_h = 88.0f;
    float rel_pitch = 170.0f;

    float target_scroll = 0.0f;
    if (player_carousel_idx >= 3) {
        target_scroll = (float)(player_carousel_idx - 2) * rel_pitch;
    }
    player_carousel_scroll += (target_scroll - player_carousel_scroll) * 0.35f;

    for (unsigned int c = 0; c < player_related_count; ++c) {
        float cx = 34.0f + (float)c * rel_pitch - player_carousel_scroll;
        if (cx + rel_w < 0.0f || cx > 960.0f) continue;

        int is_card_focused = (player_focus_section == PLAYER_FOCUS_CAROUSEL &&
                               player_carousel_idx == c);

        if (is_card_focused) {
            draw_rounded_outline(cx - 3.0f, rel_y - 3.0f, rel_w + 6.0f, rel_h + 6.0f, 10.0f, 2.5f,
                                 RGBA8(255, 255, 255, 255));
        }

        const YoutubeVideo *v = &player_related_videos[c];
        vita2d_texture *t = find_history_card_texture(ONLINE_VIDEO_CAPACITY, v);
        if (t) {
            float tw = (float)vita2d_texture_get_width(t);
            float th = (float)vita2d_texture_get_height(t);
            vita2d_draw_texture_scale(t, cx, rel_y,
                                      tw > 0.0f ? rel_w / tw : 1.0f,
                                      th > 0.0f ? rel_h / th : 1.0f);
        } else {
            draw_rounded_rectangle(cx, rel_y, rel_w, rel_h, 8.0f, RGBA8(32, 32, 32, 255));
            vita2d_draw_fill_circle(cx + rel_w * 0.5f, rel_y + rel_h * 0.5f, 14.0f, RGBA8(48, 48, 48, 255));
        }

        draw_rounded_corner_mask(cx, rel_y, rel_w, rel_h, 8.0f, RGBA8(10, 10, 10, 240));
        if (v->is_live) {
            float bw = 70.0f, b_h = 18.0f;
            float bx = cx + rel_w - bw - 4.0f, b_y = rel_y + rel_h - b_h - 4.0f;
            draw_rounded_rectangle(bx, b_y, bw, b_h, 3.5f, RGBA8(220, 10, 35, 255));
            draw_ui_icon(UI_ICON_DIRECTO, bx + 11.0f, b_y + 9.0f, 13.0f, RGBA8(255, 255, 255, 255));
            draw_text(bx + 20.0f, b_y + 13.0f, RGBA8(255, 255, 255, 255), 0.45f, "EN VIVO");
        } else if (v->duration > 0 && v->duration < 86400) {
            char dur[16] = {0};
            format_duration(v->duration, dur, sizeof(dur));
            float tw = pgf_text_width_cached(0.44f, dur);
            float bw = tw + 10.0f;
            float b_h = 16.0f;
            float bx = cx + rel_w - bw - 4.0f, b_y = rel_y + rel_h - b_h - 4.0f;
            draw_rounded_rectangle(bx, b_y, bw, b_h, 3.5f, RGBA8(0, 0, 0, 220));
            draw_text(bx + 5.0f, b_y + 12.0f, RGBA8(255, 255, 255, 255), 0.44f, dur);
        }
    }

    /* Modal emergente de descripcion */
    if (player_show_desc) {
        draw_rounded_rectangle(140.0f, 100.0f, 680.0f, 220.0f, 14.0f, RGBA8(18, 18, 18, 248));
        draw_rounded_outline(140.0f, 100.0f, 680.0f, 220.0f, 14.0f, 2.0f, RGBA8(60, 60, 60, 255));
        draw_text(165.0f, 135.0f, RGBA8(255, 255, 255, 255), 0.80f, i18n_str(STR_PLAYER_VIDEO_INFO));
        char sh_title[60];
        shorten_title(player_video_title, sh_title, sizeof(sh_title));
        draw_title_with_emojis(165.0f, 172.0f, RGBA8(240, 240, 240, 255), 0.68f, sh_title);
        if (player_author_avatar_tex) {
            float tw = (float)vita2d_texture_get_width(player_author_avatar_tex);
            float th = (float)vita2d_texture_get_height(player_author_avatar_tex);
            if (tw > 0.0f && th > 0.0f) {
                vita2d_draw_texture_scale(player_author_avatar_tex, 165.0f, 186.0f, 28.0f / tw, 28.0f / th);
                draw_rounded_corner_mask(165.0f, 186.0f, 28.0f, 28.0f, 14.0f, RGBA8(18, 18, 18, 248));
            }
            draw_text(201.0f, 206.0f, RGBA8(220, 220, 225, 255), 0.60f,
                      player_video_author[0] ? player_video_author : "Canal de YouTube");
        } else {
            draw_text(165.0f, 202.0f, RGBA8(180, 180, 180, 255), 0.58f, player_video_author);
        }
        draw_text(165.0f, 236.0f, RGBA8(140, 140, 140, 255), 0.54f, meta_str);
        draw_text_with_buttons(165.0f, 286.0f, RGBA8(200, 200, 200, 255), 0.50f, i18n_str(STR_PLAYER_CLOSE_HINT));
    }

    /* Modal emergente de Comentarios del video */
    if (player_show_comments) {
        float px = 140.0f, py = 46.0f, pw = 680.0f, ph = 310.0f;
        draw_rounded_rectangle(px, py, pw, ph, 14.0f, RGBA8(18, 18, 22, 250));
        draw_rounded_outline(px, py, pw, ph, 14.0f, 2.0f, RGBA8(65, 65, 75, 255));

        if (player_author_avatar_tex) {
            float tw = (float)vita2d_texture_get_width(player_author_avatar_tex);
            float th = (float)vita2d_texture_get_height(player_author_avatar_tex);
            if (tw > 0.0f && th > 0.0f) {
                vita2d_draw_texture_scale(player_author_avatar_tex, px + 18.0f, py + 12.0f, 26.0f / tw, 26.0f / th);
                draw_rounded_corner_mask(px + 18.0f, py + 12.0f, 26.0f, 26.0f, 13.0f, RGBA8(18, 18, 22, 250));
            }
        } else {
            vita2d_draw_fill_circle(px + 31.0f, py + 25.0f, 13.0f, RGBA8(210, 85, 20, 255));
        }
        char hdr_txt[128];
        snprintf(hdr_txt, sizeof(hdr_txt), "%s  *  %s",
                 i18n_str(STR_PLAYER_COMMENTS),
                 player_video_author[0] ? player_video_author : "YouTube");
        draw_text(px + 52.0f, py + 31.0f, RGBA8(255, 255, 255, 255), 0.68f, hdr_txt);
        draw_text_with_buttons(px + pw - 180.0f, py + 31.0f, RGBA8(175, 175, 185, 255), 0.48f,
                               "[D] Scroll   [O] Cerrar");
        vita2d_draw_rectangle(px + 16.0f, py + 44.0f, pw - 32.0f, 1.0f, RGBA8(55, 55, 65, 255));

        if (shorts_meta_state == 1 && shorts_comment_count == 0) {
            draw_text(px + 230.0f, py + 165.0f, RGBA8(210, 210, 220, 255), 0.62f, i18n_str(STR_PLAYER_COMMENTS_LOADING));
        } else if (shorts_comment_count == 0) {
            draw_text(px + 210.0f, py + 165.0f, RGBA8(190, 190, 200, 255), 0.58f, i18n_str(STR_PLAYER_COMMENTS_EMPTY));
        } else {
            unsigned int max_vis = 3;
            for (unsigned int i = 0; i < max_vis && (shorts_comment_scroll + i) < shorts_comment_count; i++) {
                const YoutubeComment *c = &shorts_comments[shorts_comment_scroll + i];
                float cy = py + 54.0f + (float)i * 82.0f;
                draw_rounded_rectangle(px + 16.0f, cy, pw - 32.0f, 74.0f, 10.0f, RGBA8(30, 30, 36, 255));
                vita2d_draw_fill_circle(px + 34.0f, cy + 20.0f, 10.0f, RGBA8(95, 70, 160, 255));
                char auth_line[64];
                snprintf(auth_line, sizeof(auth_line), "%s   (Likes: %s)",
                         c->author[0] ? c->author : "@usuario",
                         c->likes[0] ? c->likes : "0");
                draw_text(px + 50.0f, cy + 24.0f, RGBA8(195, 205, 230, 255), 0.50f, auth_line);

                char c_l1[76] = {0}, c_l2[76] = {0};
                size_t clen = strlen(c->text);
                if (clen <= 70) {
                    snprintf(c_l1, sizeof(c_l1), "%s", c->text);
                } else {
                    size_t sp = 70;
                    while (sp > 35 && c->text[sp] != ' ') sp--;
                    if (c->text[sp] != ' ') sp = 70;
                    memcpy(c_l1, c->text, sp);
                    c_l1[sp] = '\0';
                    const char *r = c->text + sp;
                    while (*r == ' ') r++;
                    shorten_title(r, c_l2, 70);
                }
                draw_title_with_emojis(px + 24.0f, cy + 46.0f, RGBA8(245, 245, 250, 255), 0.52f, c_l1);
                if (c_l2[0]) {
                    draw_title_with_emojis(px + 24.0f, cy + 64.0f, RGBA8(225, 225, 235, 255), 0.50f, c_l2);
                }
            }
        }
    }

    /* Panel lateral flotante de Configuracion (Estilo YouTube TV - Calidad y Tiempo) */
    if (player_show_settings && player_show_quality_list) {
        int vis_cnt = player_quality_opt_count > 7 ? 7 : player_quality_opt_count;
        if (vis_cnt < 1) vis_cnt = 1;
        float row_h = 42.0f;
        float row_gap = 6.0f;
        float pan_w = 340.0f;
        float pan_h = 84.0f + (float)vis_cnt * (row_h + row_gap);
        if (pan_h > 420.0f) pan_h = 420.0f;
        float pan_x = 960.0f - pan_w - 24.0f;
        float pan_y = 44.0f;

        draw_rounded_rectangle(pan_x, pan_y, pan_w, pan_h, 16.0f, RGBA8(18, 18, 20, 250));
        draw_rounded_outline(pan_x, pan_y, pan_w, pan_h, 16.0f, 2.0f, RGBA8(55, 55, 60, 255));
        draw_text(pan_x + 22.0f, pan_y + 34.0f, RGBA8(255, 255, 255, 255), 0.74f, i18n_str(STR_PSET_QUALITY_TITLE));

        unsigned int act_h = youtube_max_quality();
        unsigned int act_fps = youtube_preferred_fps();
        http_get_active_quality(&act_h, &act_fps);

        float rx = pan_x + 16.0f;
        float rw = pan_w - 32.0f;
        for (int i = 0; i < vis_cnt; i++) {
            float ry = pan_y + 48.0f + (float)i * (row_h + row_gap);
            int is_sel = (i == player_quality_cursor);
            int is_active = (player_quality_opts[i].height == act_h &&
                             ((act_fps >= 45 && player_quality_opts[i].fps >= 45) ||
                              (act_fps < 45 && player_quality_opts[i].fps < 45)));

            draw_rounded_rectangle(rx, ry, rw, row_h, 11.0f,
                                   is_sel ? RGBA8(245, 245, 245, 255) : RGBA8(32, 32, 36, 225));

            unsigned int txt_col = is_sel ? RGBA8(15, 15, 15, 255) : RGBA8(245, 245, 250, 255);
            unsigned int sub_col = is_sel ? RGBA8(75, 75, 85, 255) : RGBA8(150, 155, 165, 255);

            float text_x = rx + 16.0f;
            if (player_quality_opts[i].height >= 720) {
                draw_ui_icon(UI_ICON_HD, rx + 26.0f, ry + 21.0f, 22.0f,
                             is_sel ? RGBA8(20, 20, 24, 255) : RGBA8(220, 35, 45, 255));
                text_x = rx + 46.0f;
            }

            draw_text(text_x, ry + 27.0f, txt_col, 0.62f, player_quality_opts[i].label);

            if (is_active) {
                vita2d_draw_fill_circle(rx + rw - 64.0f, ry + row_h * 0.5f, 4.0f,
                                        is_sel ? RGBA8(220, 35, 45, 255) : RGBA8(90, 220, 130, 255));
                draw_text(rx + rw - 54.0f, ry + 25.5f, sub_col, 0.44f, i18n_str(STR_PSET_CURRENT));
            }
        }

        draw_text_with_buttons(pan_x + 20.0f, pan_y + pan_h - 12.0f, RGBA8(160, 160, 168, 255), 0.44f,
                               i18n_str(STR_PSET_SUBMENU_HINT));
    } else if (player_show_settings && player_show_audio_list) {
        int vis_cnt = player_audio_opt_count > 7 ? 7 : player_audio_opt_count;
        if (vis_cnt < 1) vis_cnt = 1;
        float row_h = 42.0f;
        float row_gap = 6.0f;
        float pan_w = 370.0f;
        float pan_h = 84.0f + (float)vis_cnt * (row_h + row_gap);
        if (pan_h > 420.0f) pan_h = 420.0f;
        float pan_x = 960.0f - pan_w - 24.0f;
        float pan_y = 44.0f;

        draw_rounded_rectangle(pan_x, pan_y, pan_w, pan_h, 16.0f, RGBA8(18, 18, 20, 250));
        draw_rounded_outline(pan_x, pan_y, pan_w, pan_h, 16.0f, 2.0f, RGBA8(55, 55, 60, 255));
        draw_text(pan_x + 22.0f, pan_y + 34.0f, RGBA8(255, 255, 255, 255), 0.74f, i18n_str(STR_PSET_AUDIO));

        char act_id[64] = {0};
        http_get_active_audio_track(act_id, sizeof(act_id), NULL, 0);

        float rx = pan_x + 16.0f;
        float rw = pan_w - 32.0f;
        if (player_audio_opt_count == 0) {
            draw_rounded_rectangle(rx, pan_y + 48.0f, rw, row_h, 11.0f, RGBA8(32, 32, 36, 225));
            draw_text(rx + 16.0f, pan_y + 75.0f, RGBA8(190, 195, 205, 255), 0.56f,
                      i18n_str(STR_PSET_AUDIO_ONLY_DEFAULT));
        } else {
            for (int i = 0; i < vis_cnt && (player_audio_scroll + i) < player_audio_opt_count; i++) {
                int idx = player_audio_scroll + i;
                float ry = pan_y + 48.0f + (float)i * (row_h + row_gap);
                int is_sel = (idx == player_audio_cursor);
                int is_active = (strcmp(player_audio_opts[idx].id, act_id) == 0);

                draw_rounded_rectangle(rx, ry, rw, row_h, 11.0f,
                                       is_sel ? RGBA8(245, 245, 245, 255) : RGBA8(32, 32, 36, 225));
                unsigned int txt_col = is_sel ? RGBA8(15, 15, 15, 255) : RGBA8(245, 245, 250, 255);
                unsigned int sub_col = is_sel ? RGBA8(75, 75, 85, 255) : RGBA8(150, 155, 165, 255);

                char lbl_short[32];
                shorten_title(player_audio_opts[idx].label, lbl_short, sizeof(lbl_short));
                draw_text(rx + 16.0f, ry + 27.0f, txt_col, 0.58f, lbl_short);

                if (is_active) {
                    vita2d_draw_fill_circle(rx + rw - 64.0f, ry + row_h * 0.5f, 4.0f,
                                            is_sel ? RGBA8(220, 35, 45, 255) : RGBA8(90, 220, 130, 255));
                    draw_text(rx + rw - 54.0f, ry + 25.5f, sub_col, 0.44f, i18n_str(STR_PSET_CURRENT));
                }
            }
        }

        draw_text_with_buttons(pan_x + 20.0f, pan_y + pan_h - 12.0f, RGBA8(160, 160, 168, 255), 0.44f,
                               i18n_str(STR_PSET_SUBMENU_HINT));
    } else if (player_show_settings && player_show_sub_list) {
        int total_items = player_sub_track_count + 1;
        int vis_cnt = total_items > 7 ? 7 : total_items;
        float row_h = 42.0f;
        float row_gap = 6.0f;
        float pan_w = 370.0f;
        float pan_h = 84.0f + (float)vis_cnt * (row_h + row_gap);
        if (pan_h > 420.0f) pan_h = 420.0f;
        float pan_x = 960.0f - pan_w - 24.0f;
        float pan_y = 44.0f;

        draw_rounded_rectangle(pan_x, pan_y, pan_w, pan_h, 16.0f, RGBA8(18, 18, 20, 250));
        draw_rounded_outline(pan_x, pan_y, pan_w, pan_h, 16.0f, 2.0f, RGBA8(55, 55, 60, 255));
        draw_text(pan_x + 22.0f, pan_y + 34.0f, RGBA8(255, 255, 255, 255), 0.74f, i18n_str(STR_PSET_SUBS));

        float rx = pan_x + 16.0f;
        float rw = pan_w - 32.0f;
        for (int i = 0; i < vis_cnt && (player_sub_scroll + i) < total_items; i++) {
            int idx = player_sub_scroll + i;
            float ry = pan_y + 48.0f + (float)i * (row_h + row_gap);
            int is_sel = (idx == player_sub_cursor);
            int is_active = ((idx == 0 && player_sub_active_idx < 0) ||
                             (idx > 0 && player_sub_active_idx == idx - 1));

            draw_rounded_rectangle(rx, ry, rw, row_h, 11.0f,
                                   is_sel ? RGBA8(245, 245, 245, 255) : RGBA8(32, 32, 36, 225));
            unsigned int txt_col = is_sel ? RGBA8(15, 15, 15, 255) : RGBA8(245, 245, 250, 255);
            unsigned int sub_col = is_sel ? RGBA8(75, 75, 85, 255) : RGBA8(150, 155, 165, 255);

            char lbl_short[34];
            if (idx == 0) {
                snprintf(lbl_short, sizeof(lbl_short), "%s", i18n_str(STR_PSET_SUBS_OFF));
            } else {
                shorten_title(player_sub_tracks[idx - 1].label, lbl_short, sizeof(lbl_short));
            }
            draw_text(rx + 16.0f, ry + 27.0f, txt_col, 0.58f, lbl_short);

            if (is_active) {
                vita2d_draw_fill_circle(rx + rw - 64.0f, ry + row_h * 0.5f, 4.0f,
                                        is_sel ? RGBA8(220, 35, 45, 255) : RGBA8(90, 220, 130, 255));
                draw_text(rx + rw - 54.0f, ry + 25.5f, sub_col, 0.44f, i18n_str(STR_PSET_CURRENT));
            }
        }

        draw_text_with_buttons(pan_x + 20.0f, pan_y + pan_h - 12.0f, RGBA8(160, 160, 168, 255), 0.44f,
                               player_sub_track_count > 0
                                   ? i18n_str(STR_PSET_SUBMENU_HINT)
                                   : i18n_str(STR_PSET_SUBS_NONE_HINT));
    } else if (player_show_settings) {
        float pan_w = 376.0f;
        float pan_h = 342.0f;
        float pan_x = 960.0f - pan_w - 24.0f;
        float pan_y = 22.0f;

        /* Sombra y fondo oscuro semi-opaco */
        draw_rounded_rectangle(pan_x, pan_y, pan_w, pan_h, 16.0f, RGBA8(18, 18, 18, 250));
        draw_rounded_outline(pan_x, pan_y, pan_w, pan_h, 16.0f, 2.0f, RGBA8(55, 55, 55, 255));

        /* Titulo del panel */
        draw_text(pan_x + 22.0f, pan_y + 32.0f, RGBA8(255, 255, 255, 255), 0.74f, i18n_str(STR_SET_TITLE));

        float rw = pan_w - 36.0f;
        float rh = 56.0f;
        float rpitch = 64.0f;
        float rx = pan_x + 18.0f;

        /* Fila 0: Calidad */
        float r0_y = pan_y + 48.0f;
        int sel0 = (player_settings_selected == 0);
        draw_rounded_rectangle(rx, r0_y, rw, rh, 12.0f,
                               sel0 ? RGBA8(245, 245, 245, 255) : RGBA8(32, 32, 32, 220));
        unsigned int col0 = sel0 ? RGBA8(15, 15, 15, 255) : RGBA8(250, 250, 250, 255);
        unsigned int sub0 = sel0 ? RGBA8(80, 80, 80, 255) : RGBA8(160, 160, 160, 255);
        draw_ui_icon(UI_ICON_HD, rx + 26.0f, r0_y + 28.0f, 22.0f, col0);
        draw_text(rx + 50.0f, r0_y + 25.0f, col0, 0.60f, i18n_str(STR_PSET_QUALITY));
        unsigned int cur_h = 0, cur_fps = 30;
        char q_cur_lbl[32];
        if (http_get_active_quality(&cur_h, &cur_fps) && cur_h > 0) {
            if (cur_fps >= 45) snprintf(q_cur_lbl, sizeof(q_cur_lbl), "%up 60fps", cur_h);
            else snprintf(q_cur_lbl, sizeof(q_cur_lbl), "%up", cur_h);
        } else {
            snprintf(q_cur_lbl, sizeof(q_cur_lbl), "%s", youtube_quality_label());
        }
        char q_str[64];
        snprintf(q_str, sizeof(q_str), "%s   %s", q_cur_lbl, i18n_str(STR_PSET_LIST_HINT));
        draw_text_with_buttons(rx + 50.0f, r0_y + 45.0f, sub0, 0.45f, q_str);
        vita2d_draw_line(rx + rw - 20.0f, r0_y + 22.0f, rx + rw - 13.0f, r0_y + 28.0f, col0);
        vita2d_draw_line(rx + rw - 13.0f, r0_y + 28.0f, rx + rw - 20.0f, r0_y + 34.0f, col0);

        /* Fila 1: Pista de audio */
        float r1_y = r0_y + rpitch;
        int sel1 = (player_settings_selected == 1);
        draw_rounded_rectangle(rx, r1_y, rw, rh, 12.0f,
                               sel1 ? RGBA8(245, 245, 245, 255) : RGBA8(32, 32, 32, 220));
        unsigned int col1 = sel1 ? RGBA8(15, 15, 15, 255) : RGBA8(250, 250, 250, 255);
        unsigned int sub1 = sel1 ? RGBA8(80, 80, 80, 255) : RGBA8(160, 160, 160, 255);
        draw_ui_icon(UI_ICON_VOLUMEN, rx + 26.0f, r1_y + 28.0f, 20.0f, col1);
        draw_text(rx + 50.0f, r1_y + 25.0f, col1, 0.60f, i18n_str(STR_PSET_AUDIO));
        char aud_lbl[64] = {0};
        char aud_info[80];
        int aud_cnt = http_get_available_audio_tracks(NULL, 0);
        if (http_get_active_audio_track(NULL, 0, aud_lbl, sizeof(aud_lbl)) && aud_lbl[0]) {
            char aud_sh[26];
            shorten_title(aud_lbl, aud_sh, sizeof(aud_sh));
            if (aud_cnt > 1) {
                snprintf(aud_info, sizeof(aud_info), "%s (%d %s)", aud_sh, aud_cnt, i18n_str(STR_PSET_AUDIO_LANGS_WORD));
            } else {
                snprintf(aud_info, sizeof(aud_info), "%s", aud_sh);
            }
        } else {
            snprintf(aud_info, sizeof(aud_info), "%s", i18n_str(STR_PSET_AUDIO_DEFAULT));
        }
        draw_text(rx + 50.0f, r1_y + 45.0f, sub1, 0.45f, aud_info);
        vita2d_draw_line(rx + rw - 20.0f, r1_y + 22.0f, rx + rw - 13.0f, r1_y + 28.0f, col1);
        vita2d_draw_line(rx + rw - 13.0f, r1_y + 28.0f, rx + rw - 20.0f, r1_y + 34.0f, col1);

        /* Fila 2: Subtitulos */
        float r2_y = r1_y + rpitch;
        int sel2 = (player_settings_selected == 2);
        draw_rounded_rectangle(rx, r2_y, rw, rh, 12.0f,
                               sel2 ? RGBA8(245, 245, 245, 255) : RGBA8(32, 32, 32, 220));
        unsigned int col2 = sel2 ? RGBA8(15, 15, 15, 255) : RGBA8(250, 250, 250, 255);
        unsigned int sub2 = sel2 ? RGBA8(80, 80, 80, 255) : RGBA8(160, 160, 160, 255);
        draw_rounded_outline(rx + 14.0f, r2_y + 18.0f, 24.0f, 20.0f, 4.0f, 1.5f, col2);
        draw_text(rx + 18.5f, r2_y + 33.0f, col2, 0.44f, "CC");
        draw_text(rx + 50.0f, r2_y + 25.0f, col2, 0.60f, i18n_str(STR_PSET_SUBS));
        char sub_info[80];
        int cap_cnt = youtube_get_caption_tracks(NULL, 0);
        if (sub_worker_state == 1) {
            snprintf(sub_info, sizeof(sub_info), "%s", i18n_str(STR_PSET_SUBS_LOADING));
        } else if (player_sub_active_idx >= 0) {
            char s_sh[28];
            shorten_title(player_sub_active_label, s_sh, sizeof(s_sh));
            snprintf(sub_info, sizeof(sub_info), "%s", s_sh);
        } else if (cap_cnt > 0) {
            snprintf(sub_info, sizeof(sub_info), "%s (%d %s)", i18n_str(STR_PSET_SUBS_OFF), cap_cnt, i18n_str(STR_PSET_SUBS_AVAIL_WORD));
        } else {
            snprintf(sub_info, sizeof(sub_info), "%s", i18n_str(STR_PSET_SUBS_OFF));
        }
        draw_text(rx + 50.0f, r2_y + 45.0f, sub2, 0.45f, sub_info);
        vita2d_draw_line(rx + rw - 20.0f, r2_y + 22.0f, rx + rw - 13.0f, r2_y + 28.0f, col2);
        vita2d_draw_line(rx + rw - 13.0f, r2_y + 28.0f, rx + rw - 20.0f, r2_y + 34.0f, col2);

        /* Fila 3: Tiempo de reproduccion */
        float r3_y = r2_y + rpitch;
        int sel3 = (player_settings_selected == 3);
        draw_rounded_rectangle(rx, r3_y, rw, rh, 12.0f,
                               sel3 ? RGBA8(245, 245, 245, 255) : RGBA8(32, 32, 32, 220));
        unsigned int col3 = sel3 ? RGBA8(15, 15, 15, 255) : RGBA8(250, 250, 250, 255);
        unsigned int sub3 = sel3 ? RGBA8(80, 80, 80, 255) : RGBA8(160, 160, 160, 255);
        draw_ui_icon(UI_ICON_RELOJ_REPRODUCCION, rx + 26.0f, r3_y + 28.0f, 20.0f, col3);
        draw_text(rx + 50.0f, r3_y + 25.0f, col3, 0.60f, i18n_str(STR_PSET_TIME));
        char time_info[80];
        snprintf(time_info, sizeof(time_info), "%s / %s   (<- -30s   +30s ->)", cur_time_str, total_time_str);
        draw_text(rx + 50.0f, r3_y + 45.0f, sub3, 0.42f, time_info);
        vita2d_draw_line(rx + rw - 20.0f, r3_y + 22.0f, rx + rw - 13.0f, r3_y + 28.0f, col3);
        vita2d_draw_line(rx + rw - 13.0f, r3_y + 28.0f, rx + rw - 20.0f, r3_y + 34.0f, col3);

        /* Pie informativo */
        draw_text_with_buttons(pan_x + 22.0f, pan_y + pan_h - 14.0f, RGBA8(160, 160, 160, 255), 0.43f,
                               i18n_str(STR_PSET_MAIN_HINT));
    }
}

/* =========================================================================
 * Renderizador de Interfaz de Telefono Vertical Rotada 90 grados (272x480 -> 544x960)
 * ========================================================================= */
#define PHONE_TEX_W 272
#define PHONE_TEX_H 480

static const unsigned char s_font5x7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00}, /* ' ' */
    {0x00,0x00,0x5F,0x00,0x00}, /* '!' */
    {0x00,0x07,0x00,0x07,0x00}, /* '"' */
    {0x14,0x7F,0x14,0x7F,0x14}, /* '#' */
    {0x24,0x2A,0x7F,0x2A,0x12}, /* '$' */
    {0x23,0x13,0x08,0x64,0x62}, /* '%' */
    {0x36,0x49,0x55,0x22,0x50}, /* '&' */
    {0x00,0x05,0x03,0x00,0x00}, /* '\'' */
    {0x00,0x1C,0x22,0x41,0x00}, /* '(' */
    {0x00,0x41,0x22,0x1C,0x00}, /* ')' */
    {0x14,0x08,0x3E,0x08,0x14}, /* '*' */
    {0x08,0x08,0x3E,0x08,0x08}, /* '+' */
    {0x00,0x50,0x30,0x00,0x00}, /* ',' */
    {0x08,0x08,0x08,0x08,0x08}, /* '-' */
    {0x00,0x60,0x60,0x00,0x00}, /* '.' */
    {0x20,0x10,0x08,0x04,0x02}, /* '/' */
    {0x3E,0x51,0x49,0x45,0x3E}, /* '0' */
    {0x00,0x42,0x7F,0x40,0x00}, /* '1' */
    {0x42,0x61,0x51,0x49,0x46}, /* '2' */
    {0x21,0x41,0x45,0x4B,0x31}, /* '3' */
    {0x18,0x14,0x12,0x7F,0x10}, /* '4' */
    {0x27,0x45,0x45,0x45,0x39}, /* '5' */
    {0x3C,0x4A,0x49,0x49,0x30}, /* '6' */
    {0x01,0x71,0x09,0x05,0x03}, /* '7' */
    {0x36,0x49,0x49,0x49,0x36}, /* '8' */
    {0x06,0x49,0x49,0x29,0x1E}, /* '9' */
    {0x00,0x36,0x36,0x00,0x00}, /* ':' */
    {0x00,0x56,0x36,0x00,0x00}, /* ';' */
    {0x08,0x14,0x22,0x41,0x00}, /* '<' */
    {0x14,0x14,0x14,0x14,0x14}, /* '=' */
    {0x00,0x41,0x22,0x14,0x08}, /* '>' */
    {0x02,0x01,0x51,0x09,0x06}, /* '?' */
    {0x32,0x49,0x79,0x41,0x3E}, /* '@' */
    {0x7E,0x11,0x11,0x11,0x7E}, /* 'A' */
    {0x7F,0x49,0x49,0x49,0x36}, /* 'B' */
    {0x3E,0x41,0x41,0x41,0x22}, /* 'C' */
    {0x7F,0x41,0x41,0x22,0x1C}, /* 'D' */
    {0x7F,0x49,0x49,0x49,0x41}, /* 'E' */
    {0x7F,0x09,0x09,0x09,0x01}, /* 'F' */
    {0x3E,0x41,0x49,0x49,0x7A}, /* 'G' */
    {0x7F,0x08,0x08,0x08,0x7F}, /* 'H' */
    {0x00,0x41,0x7F,0x41,0x00}, /* 'I' */
    {0x20,0x40,0x41,0x3F,0x01}, /* 'J' */
    {0x7F,0x08,0x14,0x22,0x41}, /* 'K' */
    {0x7F,0x40,0x40,0x40,0x40}, /* 'L' */
    {0x7F,0x02,0x0C,0x02,0x7F}, /* 'M' */
    {0x7F,0x04,0x08,0x10,0x7F}, /* 'N' */
    {0x3E,0x41,0x41,0x41,0x3E}, /* 'O' */
    {0x7F,0x09,0x09,0x09,0x06}, /* 'P' */
    {0x3E,0x41,0x51,0x21,0x5E}, /* 'Q' */
    {0x7F,0x09,0x19,0x29,0x46}, /* 'R' */
    {0x46,0x49,0x49,0x49,0x31}, /* 'S' */
    {0x01,0x01,0x7F,0x01,0x01}, /* 'T' */
    {0x3F,0x40,0x40,0x40,0x3F}, /* 'U' */
    {0x1F,0x20,0x40,0x20,0x1F}, /* 'V' */
    {0x3F,0x40,0x38,0x40,0x3F}, /* 'W' */
    {0x63,0x14,0x08,0x14,0x63}, /* 'X' */
    {0x07,0x08,0x70,0x08,0x07}, /* 'Y' */
    {0x61,0x51,0x49,0x45,0x43}, /* 'Z' */
    {0x00,0x7F,0x41,0x41,0x00}, /* '[' */
    {0x02,0x04,0x08,0x10,0x20}, /* '\\' */
    {0x00,0x41,0x41,0x7F,0x00}, /* ']' */
    {0x04,0x02,0x01,0x02,0x04}, /* '^' */
    {0x40,0x40,0x40,0x40,0x40}, /* '_' */
    {0x00,0x01,0x02,0x04,0x00}, /* '`' */
    {0x20,0x54,0x54,0x54,0x78}, /* 'a' */
    {0x7F,0x48,0x44,0x44,0x38}, /* 'b' */
    {0x38,0x44,0x44,0x44,0x20}, /* 'c' */
    {0x38,0x44,0x44,0x48,0x7F}, /* 'd' */
    {0x38,0x54,0x54,0x54,0x18}, /* 'e' */
    {0x08,0x7E,0x09,0x01,0x02}, /* 'f' */
    {0x0C,0x52,0x52,0x52,0x3E}, /* 'g' */
    {0x7F,0x08,0x04,0x04,0x78}, /* 'h' */
    {0x00,0x44,0x7D,0x40,0x00}, /* 'i' */
    {0x20,0x40,0x44,0x3D,0x00}, /* 'j' */
    {0x7F,0x10,0x28,0x44,0x00}, /* 'k' */
    {0x00,0x41,0x7F,0x40,0x00}, /* 'l' */
    {0x7C,0x04,0x18,0x04,0x78}, /* 'm' */
    {0x7C,0x08,0x04,0x04,0x78}, /* 'n' */
    {0x38,0x44,0x44,0x44,0x38}, /* 'o' */
    {0x7C,0x14,0x14,0x14,0x08}, /* 'p' */
    {0x08,0x14,0x14,0x18,0x7C}, /* 'q' */
    {0x7C,0x08,0x04,0x04,0x08}, /* 'r' */
    {0x48,0x54,0x54,0x54,0x20}, /* 's' */
    {0x04,0x3F,0x44,0x40,0x20}, /* 't' */
    {0x3C,0x40,0x40,0x20,0x7C}, /* 'u' */
    {0x1C,0x20,0x40,0x20,0x1C}, /* 'v' */
    {0x3C,0x40,0x30,0x40,0x3C}, /* 'w' */
    {0x44,0x28,0x10,0x28,0x44}, /* 'x' */
    {0x0C,0x50,0x50,0x50,0x3C}, /* 'y' */
    {0x44,0x64,0x54,0x4C,0x44}, /* 'z' */
    {0x00,0x08,0x36,0x41,0x00}, /* '{' */
    {0x00,0x00,0x7F,0x00,0x00}, /* '|' */
    {0x00,0x41,0x36,0x08,0x00}, /* '}' */
    {0x10,0x08,0x08,0x10,0x08}  /* '~' */
};

static inline void ptex_put(uint32_t *buf, int stride, int x, int y, uint32_t col)
{
    if ((unsigned int)x < PHONE_TEX_W && (unsigned int)y < PHONE_TEX_H) {
        buf[y * stride + x] = col;
    }
}

static void ptex_rect(uint32_t *buf, int stride, int x, int y, int w, int h, uint32_t col)
{
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = (x + w > PHONE_TEX_W) ? PHONE_TEX_W : (x + w);
    int y1 = (y + h > PHONE_TEX_H) ? PHONE_TEX_H : (y + h);
    for (int py = y0; py < y1; py++) {
        uint32_t *row = buf + py * stride;
        for (int px = x0; px < x1; px++) {
            row[px] = col;
        }
    }
}

static void ptex_rounded_rect(uint32_t *buf, int stride, int x, int y, int w, int h, int r, uint32_t col)
{
    if (r <= 0) {
        ptex_rect(buf, stride, x, y, w, h, col);
        return;
    }
    int r2 = r * r;
    for (int dy = 0; dy < h; dy++) {
        int py = y + dy;
        if ((unsigned int)py >= PHONE_TEX_H) continue;
        int cy_dist = 0;
        if (dy < r) cy_dist = r - 1 - dy;
        else if (dy >= h - r) cy_dist = dy - (h - r);
        for (int dx = 0; dx < w; dx++) {
            int px = x + dx;
            if ((unsigned int)px >= PHONE_TEX_W) continue;
            if (cy_dist > 0) {
                int cx_dist = 0;
                if (dx < r) cx_dist = r - 1 - dx;
                else if (dx >= w - r) cx_dist = dx - (w - r);
                if (cx_dist > 0 && (cx_dist * cx_dist + cy_dist * cy_dist > r2)) {
                    continue;
                }
            }
            buf[py * stride + px] = col;
        }
    }
}

static void ptex_circle(uint32_t *buf, int stride, int cx, int cy, int r, uint32_t col)
{
    int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            if (dx * dx + dy * dy <= r2) {
                ptex_put(buf, stride, cx + dx, cy + dy, col);
            }
        }
    }
}

static void ptex_ring(uint32_t *buf, int stride, int cx, int cy, int r_out, int r_in, uint32_t col)
{
    int ro2 = r_out * r_out;
    int ri2 = r_in * r_in;
    for (int dy = -r_out; dy <= r_out; dy++) {
        for (int dx = -r_out; dx <= r_out; dx++) {
            int d2 = dx * dx + dy * dy;
            if (d2 <= ro2 && d2 >= ri2) {
                ptex_put(buf, stride, cx + dx, cy + dy, col);
            }
        }
    }
}

static char ptex_ascii_char(const unsigned char **pp)
{
    const unsigned char *p = *pp;
    if (*p < 0x80) {
        (*pp)++;
        return (char)*p;
    }
    if (*p == 0xC3 && p[1]) {
        unsigned char c2 = p[1];
        *pp += 2;
        if (c2 == 0xA1 || c2 == 0x81) return 'a';
        if (c2 == 0xA9 || c2 == 0x89) return 'e';
        if (c2 == 0xAD || c2 == 0x8D) return 'i';
        if (c2 == 0xB3 || c2 == 0x93) return 'o';
        if (c2 == 0xBA || c2 == 0x9A || c2 == 0xBC) return 'u';
        if (c2 == 0xB1) return 'n';
        if (c2 == 0x91) return 'N';
        return ' ';
    }
    if (*p == 0xC2 && p[1]) {
        unsigned char c2 = p[1];
        *pp += 2;
        if (c2 == 0xA1) return '!';
        if (c2 == 0xBF) return '?';
        return ' ';
    }
    /* Saltar secuencias UTF-8 multibyte (emojis, simbolos) sin generar guiones bajos ni espacios extra */
    if ((*p & 0xE0) == 0xC0 && p[1]) *pp += 2;
    else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) *pp += 3;
    else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) *pp += 4;
    else (*pp)++;
    return 0;
}

static void ptex_text(uint32_t *buf, int stride, int x, int y, int scale, uint32_t col, const char *str)
{
    if (!str) return;
    int cur_x = x;
    const unsigned char *p = (const unsigned char *)str;
    uint32_t shadow = RGBA8(0, 0, 0, 170);
    while (*p) {
        char ch = ptex_ascii_char(&p);
        if (ch == 0) continue;
        if (ch < 32 || ch > 126) ch = ' ';
        const unsigned char *glyph = s_font5x7[(int)ch - 32];
        for (int gx = 0; gx < 5; gx++) {
            unsigned char col_bits = glyph[gx];
            for (int gy = 0; gy < 7; gy++) {
                if (col_bits & (1 << gy)) {
                    for (int sy = 0; sy < scale; sy++) {
                        for (int sx = 0; sx < scale; sx++) {
                            ptex_put(buf, stride, cur_x + gx * scale + sx + 1, y + gy * scale + sy + 1, shadow);
                            ptex_put(buf, stride, cur_x + gx * scale + sx, y + gy * scale + sy, col);
                        }
                    }
                }
            }
        }
        cur_x += 6 * scale;
    }
}

static int ptex_blit_ui_icon(uint32_t *buf, int stride, UiIconId id,
                             int cx, int cy, int max_size, uint32_t tint_col)
{
    if (id < 0 || id >= UI_ICON_COUNT || !s_ui_icons[id]) return 0;
    const uint32_t *src = (const uint32_t *)vita2d_texture_get_datap(s_ui_icons[id]);
    if (!src) return 0;
    int sstride = (int)(vita2d_texture_get_stride(s_ui_icons[id]) / 4);
    int crop_x = (int)s_ui_icon_meta[id].crop_x;
    int crop_y = (int)s_ui_icon_meta[id].crop_y;
    int cw = (int)s_ui_icon_meta[id].crop_w;
    int ch = (int)s_ui_icon_meta[id].crop_h;
    int max_dim = (cw > ch) ? cw : ch;
    if (max_dim <= 0) return 0;

    int dw = (cw * max_size + max_dim / 2) / max_dim;
    int dh = (ch * max_size + max_dim / 2) / max_dim;
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    int x0 = cx - dw / 2;
    int y0 = cy - dh / 2;

    unsigned int tr = tint_col & 0xFF;
    unsigned int tg = (tint_col >> 8) & 0xFF;
    unsigned int tb = (tint_col >> 16) & 0xFF;
    unsigned int ta = (tint_col >> 24) & 0xFF;

    for (int dy = 0; dy < dh; dy++) {
        int py = y0 + dy;
        if ((unsigned int)py >= PHONE_TEX_H) continue;
        int sy = crop_y + (dy * ch) / dh;
        for (int dx = 0; dx < dw; dx++) {
            int px = x0 + dx;
            if ((unsigned int)px >= PHONE_TEX_W) continue;
            int sx = crop_x + (dx * cw) / dw;
            uint32_t sp = src[sy * sstride + sx];
            unsigned int sa = ((sp >> 24) & 0xFF) * ta / 255;
            if (sa < 24) continue;
            if (sa >= 235) {
                buf[py * stride + px] = RGBA8(tr, tg, tb, 255);
            } else {
                uint32_t dp = buf[py * stride + px];
                unsigned int dr = dp & 0xFF;
                unsigned int dg = (dp >> 8) & 0xFF;
                unsigned int db = (dp >> 16) & 0xFF;
                unsigned int da = (dp >> 24) & 0xFF;
                unsigned int inv = 255 - sa;
                unsigned int out_a = sa + (da * inv) / 255;
                unsigned int out_r = (tr * sa + dr * inv) / 255;
                unsigned int out_g = (tg * sa + dg * inv) / 255;
                unsigned int out_b = (tb * sa + db * inv) / 255;
                buf[py * stride + px] = RGBA8(out_r, out_g, out_b, out_a > 255 ? 255 : out_a);
            }
        }
    }
    return 1;
}

static void rebuild_phone_ui_texture(const YoutubeVideo *v)
{
    if (!s_phone_ui_tex) {
        vita2d_wait_rendering_done();
        s_phone_ui_tex = vita2d_create_empty_texture(PHONE_TEX_W, PHONE_TEX_H);
        vita2d_wait_rendering_done();
        if (!s_phone_ui_tex) return;
    }

    uint32_t *buf = (uint32_t *)vita2d_texture_get_datap(s_phone_ui_tex);
    int stride = (int)(vita2d_texture_get_stride(s_phone_ui_tex) / 4);
    memset(buf, 0, (size_t)stride * PHONE_TEX_H * sizeof(uint32_t));

    /* 1. Degradado superior oscuro + Cabecera "Shorts" (sin barra de estado de telefono) */
    for (int y = 0; y < 56; y++) {
        unsigned int a = (unsigned int)((56 - y) * 3);
        if (a > 175) a = 175;
        ptex_rect(buf, stride, 0, y, PHONE_TEX_W, 1, RGBA8(8, 8, 10, a));
    }

    /* Titulo "Shorts" arriba a la izquierda + Iconos de altavoz, lupa y menu a la derecha */
    ptex_text(buf, stride, 12, 16, 2, RGBA8(255, 255, 255, 255), "Shorts");

    /* Altavoz (x=182, y=22) */
    ptex_blit_ui_icon(buf, stride, shorts_muted ? UI_ICON_VOLUMEN_MUTE : UI_ICON_VOLUMEN,
                      182, 22, 13, shorts_muted ? RGBA8(255, 75, 75, 255) : RGBA8(255, 255, 255, 255));

    /* Lupa Buscar (x=216, y=22) */
    ptex_blit_ui_icon(buf, stride, UI_ICON_BUSCAR, 216, 22, 12, RGBA8(255, 255, 255, 255));

    /* 3 puntos (x=248, y=22) */
    ptex_blit_ui_icon(buf, stride, UI_ICON_TRES_PUNTOS, 248, 22, 12, RGBA8(255, 255, 255, 255));

    /* 2. Pildoras superiores: "Suscripciones" y "Transmisiones en vivo" */
    ptex_rounded_rect(buf, stride, 12, 48, 114, 20, 10, RGBA8(22, 22, 24, 165));
    ptex_blit_ui_icon(buf, stride, UI_ICON_SUSCRIPCIONES, 25, 58, 10, RGBA8(255, 255, 255, 245));
    ptex_text(buf, stride, 34, 55, 1, RGBA8(255, 255, 255, 255), "Suscripciones");

    ptex_rounded_rect(buf, stride, 134, 48, 128, 20, 10, RGBA8(22, 22, 24, 165));
    ptex_blit_ui_icon(buf, stride, UI_ICON_DIRECTO, 145, 58, 11, RGBA8(255, 255, 255, 245));
    ptex_text(buf, stride, 154, 55, 1, RGBA8(255, 255, 255, 255), "Transmisiones");

    /* 3. Degradado inferior para legibilidad del canal y titulo */
    for (int y = 375; y < 452; y++) {
        unsigned int a = (unsigned int)((y - 375) * 2 + 30);
        if (a > 195) a = 195;
        ptex_rect(buf, stride, 0, y, PHONE_TEX_W, 1, RGBA8(8, 8, 10, a));
    }

    /* 4. Columna derecha de iconos estilo Smartphone (Corazon, Comentarios, Avatar) */
    int rx = 246;

    /* 4.1 Corazon / Like (y=304) */
    uint32_t lk_col = (player_like_state == 1) ? RGBA8(255, 40, 65, 255) : RGBA8(255, 255, 255, 255);
    if (shorts_focus_btn == SHORTS_BTN_LIKE) {
        ptex_ring(buf, stride, rx, 304, 13, 11, RGBA8(255, 255, 255, 220));
    }
    ptex_blit_ui_icon(buf, stride, (player_like_state == 1) ? UI_ICON_CORAZON : UI_ICON_CORAZON_LINEAS,
                      rx, 304, 15, lk_col);
    char lk_str[24];
    if (player_channel_brief.like_count_text[0] != '\0') {
        snprintf(lk_str, sizeof(lk_str), "%s", player_channel_brief.like_count_text);
    } else {
        unsigned long like_cnt = (v && v->views > 0 ? (v->views / 12 + 120) : 0) + (player_like_state == 1 ? 1 : 0);
        if (like_cnt > 0) format_views(like_cnt, lk_str, sizeof(lk_str));
        else snprintf(lk_str, sizeof(lk_str), "Like");
    }
    ptex_text(buf, stride, rx - (int)strlen(lk_str) * 3, 316, 1, RGBA8(255, 255, 255, 255), lk_str);

    /* 4.2 Comentarios (y=362) */
    if (shorts_focus_btn == SHORTS_BTN_COMMENTS) {
        ptex_ring(buf, stride, rx, 362, 13, 11, RGBA8(255, 255, 255, 220));
    }
    ptex_blit_ui_icon(buf, stride, shorts_show_comments ? UI_ICON_COMENTARIO : UI_ICON_COMENTARIO_LINEAS,
                      rx, 362, 15, RGBA8(255, 255, 255, 255));
    char cm_str[24];
    if (player_channel_brief.comment_count_text[0] != '\0') {
        snprintf(cm_str, sizeof(cm_str), "%s", player_channel_brief.comment_count_text);
    } else if (shorts_comment_count > 0) {
        snprintf(cm_str, sizeof(cm_str), "%u", shorts_comment_count);
    } else {
        snprintf(cm_str, sizeof(cm_str), "%s", (shorts_meta_state == 1) ? "..." : "0");
    }
    ptex_text(buf, stride, rx - (int)strlen(cm_str) * 3, 374, 1, RGBA8(255, 255, 255, 255), cm_str);

    /* 4.3 Insignia cuadrada del canal abajo a la derecha (x=235, y=420, 22x22) */
    const char *raw_ch = (player_video_author[0]) ? player_video_author : (v && v->channel[0] ? v->channel : "YouTube");
    char ch_init[2] = { (char)toupper((unsigned char)(raw_ch[0] == '@' && raw_ch[1] ? raw_ch[1] : raw_ch[0])), '\0' };
    ptex_rounded_rect(buf, stride, rx - 11, 422, 22, 22, 4, RGBA8(245, 245, 245, 255));
    if (player_author_avatar_tex) {
        int aw = (int)vita2d_texture_get_width(player_author_avatar_tex);
        int ah = (int)vita2d_texture_get_height(player_author_avatar_tex);
        int astride = (int)(vita2d_texture_get_stride(player_author_avatar_tex) / 4);
        const uint32_t *abuf = (const uint32_t *)vita2d_texture_get_datap(player_author_avatar_tex);
        if (abuf && aw > 0 && ah > 0) {
            for (int dy = 0; dy < 18; dy++) {
                int sy = (dy * ah) / 18;
                for (int dx = 0; dx < 18; dx++) {
                    int sx = (dx * aw) / 18;
                    ptex_put(buf, stride, rx - 9 + dx, 424 + dy, abuf[sy * astride + sx] | 0xFF000000u);
                }
            }
        }
    } else {
        ptex_rounded_rect(buf, stride, rx - 9, 424, 18, 18, 3, RGBA8(45, 95, 175, 255));
        ptex_text(buf, stride, rx - 4, 427, 1, RGBA8(255, 255, 255, 255), ch_init);
    }

    /* 5. Bloque Inferior Izquierdo: Avatar + @canal + Pildora Blanca "Suscribirse" + Titulo */
    char handle_str[24];
    if (raw_ch[0] == '@') {
        shorten_title(raw_ch, handle_str, 15);
    } else {
        char tmp_h[20];
        shorten_title(raw_ch, tmp_h, 13);
        for (int i = 0; tmp_h[i]; i++) {
            if (tmp_h[i] == ' ') tmp_h[i] = '_';
            else tmp_h[i] = (char)tolower((unsigned char)tmp_h[i]);
        }
        snprintf(handle_str, sizeof(handle_str), "@%s", tmp_h);
    }

    if (player_author_avatar_tex) {
        int aw = (int)vita2d_texture_get_width(player_author_avatar_tex);
        int ah = (int)vita2d_texture_get_height(player_author_avatar_tex);
        int astride = (int)(vita2d_texture_get_stride(player_author_avatar_tex) / 4);
        const uint32_t *abuf = (const uint32_t *)vita2d_texture_get_datap(player_author_avatar_tex);
        if (abuf && aw > 0 && ah > 0) {
            for (int dy = -9; dy <= 9; dy++) {
                for (int dx = -9; dx <= 9; dx++) {
                    if (dx * dx + dy * dy <= 81) {
                        int sx = ((dx + 9) * aw) / 19;
                        int sy = ((dy + 9) * ah) / 19;
                        ptex_put(buf, stride, 22 + dx, 408 + dy, abuf[sy * astride + sx] | 0xFF000000u);
                    }
                }
            }
        }
    } else {
        ptex_circle(buf, stride, 22, 408, 9, RGBA8(65, 115, 195, 255));
        ptex_text(buf, stride, 19, 405, 1, RGBA8(255, 255, 255, 255), ch_init);
    }
    ptex_text(buf, stride, 36, 405, 1, RGBA8(255, 255, 255, 255), handle_str);

    int sub_x = 36 + (int)strlen(handle_str) * 6 + 6;
    if (sub_x > 132) sub_x = 132;
    uint32_t sub_bg = player_is_subscribed ? RGBA8(48, 48, 54, 245) : RGBA8(250, 250, 250, 255);
    uint32_t sub_fg = player_is_subscribed ? RGBA8(240, 240, 245, 255) : RGBA8(15, 15, 15, 255);
    if (shorts_focus_btn == SHORTS_BTN_SUBSCRIBE) {
        ptex_rounded_rect(buf, stride, sub_x - 2, 397, 78, 22, 11, RGBA8(255, 35, 55, 255));
    }
    ptex_rounded_rect(buf, stride, sub_x, 399, 74, 18, 9, sub_bg);
    ptex_text(buf, stride, sub_x + (player_is_subscribed ? 13 : 4), 405, 1, sub_fg,
              player_is_subscribed ? "Suscrito" : "Suscribirse");

    const char *full_title = (v && v->title[0] && strcmp(v->title, "YouTube Short") != 0)
        ? v->title
        : (player_video_title[0] ? player_video_title : "YouTube Short");
    char t_l1[36] = {0};
    char t_l2[36] = {0};
    size_t tlen = strlen(full_title);
    if (tlen <= 34) {
        snprintf(t_l1, sizeof(t_l1), "%s", full_title);
    } else {
        size_t sp = 34;
        while (sp > 16 && full_title[sp] != ' ') sp--;
        if (full_title[sp] != ' ') sp = 34;
        memcpy(t_l1, full_title, sp);
        t_l1[sp] = '\0';
        const char *rem = full_title + sp;
        while (*rem == ' ') rem++;
        shorten_title(rem, t_l2, 34);
    }
    ptex_text(buf, stride, 12, 426, 1, RGBA8(255, 255, 255, 255), t_l1);
    if (t_l2[0]) {
        ptex_text(buf, stride, 12, 437, 1, RGBA8(255, 255, 255, 255), t_l2);
    }

    /* 6. Barra de navegacion inferior del telefono (Home, Shorts, +, Perfil — sin barra blanca central) */
    ptex_rect(buf, stride, 0, 452, PHONE_TEX_W, 28, RGBA8(10, 10, 12, 252));
    /* Icono Home (x=38, y=466) */
    ptex_blit_ui_icon(buf, stride, UI_ICON_CASA_LINEAS, 38, 466, 13, RGBA8(200, 200, 205, 255));
    /* Icono Shorts activo (x=102, y=466) */
    ptex_blit_ui_icon(buf, stride, UI_ICON_SHORTS, 102, 466, 14, RGBA8(255, 255, 255, 255));
    /* Icono (+) Crear (x=168, y=466) */
    ptex_ring(buf, stride, 168, 466, 7, 5, RGBA8(235, 235, 240, 255));
    ptex_rect(buf, stride, 165, 466, 7, 1, RGBA8(235, 235, 240, 255));
    ptex_rect(buf, stride, 168, 463, 1, 7, RGBA8(235, 235, 240, 255));
    /* Icono Perfil (x=234, y=466): foto real de la cuenta si esta cargada */
    if (user_avatar_tex) {
        int uw = (int)vita2d_texture_get_width(user_avatar_tex);
        int uh = (int)vita2d_texture_get_height(user_avatar_tex);
        int ustride = (int)(vita2d_texture_get_stride(user_avatar_tex) / 4);
        const uint32_t *ubuf = (const uint32_t *)vita2d_texture_get_datap(user_avatar_tex);
        if (ubuf && uw > 0 && uh > 0) {
            for (int dy = -7; dy <= 7; dy++) {
                for (int dx = -7; dx <= 7; dx++) {
                    if (dx * dx + dy * dy <= 49) {
                        int sx = ((dx + 7) * uw) / 15;
                        int sy = ((dy + 7) * uh) / 15;
                        ptex_put(buf, stride, 234 + dx, 466 + dy, ubuf[sy * ustride + sx] | 0xFF000000u);
                    }
                }
            }
        }
    } else {
        ptex_circle(buf, stride, 234, 466, 7, RGBA8(220, 85, 20, 255));
        char u_init[2] = { user_account_name[0] ? (char)toupper((unsigned char)user_account_name[0])
                                                : (youtube_is_logged_in() ? 'U' : 'A'), '\0' };
        ptex_text(buf, stride, 231, 463, 1, RGBA8(255, 255, 255, 255), u_init);
    }

    /* 7. Hoja de comentarios superpuesta si esta abierta */
    if (shorts_show_comments) {
        ptex_rounded_rect(buf, stride, 6, 150, PHONE_TEX_W - 12, 296, 8, RGBA8(20, 20, 24, 248));
        ptex_text(buf, stride, 16, 160, 1, RGBA8(255, 255, 255, 255), "Comentarios ([O] Cerrar)");
        ptex_rect(buf, stride, 14, 172, PHONE_TEX_W - 28, 1, RGBA8(60, 60, 70, 255));
        for (unsigned int i = 0; i < 4 && (shorts_comment_scroll + i) < shorts_comment_count; i++) {
            const YoutubeComment *c = &shorts_comments[shorts_comment_scroll + i];
            int cy = 180 + (int)i * 64;
            ptex_rounded_rect(buf, stride, 12, cy, PHONE_TEX_W - 24, 56, 5, RGBA8(32, 32, 38, 255));
            char a_line[36];
            shorten_title(c->author[0] ? c->author : "@usuario", a_line, sizeof(a_line));
            ptex_text(buf, stride, 18, cy + 6, 1, RGBA8(180, 195, 235, 255), a_line);
            char c_l1[38] = {0}, c_l2[38] = {0};
            shorten_title(c->text, c_l1, 36);
            if (strlen(c->text) > 34) {
                shorten_title(c->text + 34, c_l2, 36);
            }
            ptex_text(buf, stride, 18, cy + 20, 1, RGBA8(245, 245, 250, 255), c_l1);
            if (c_l2[0]) {
                ptex_text(buf, stride, 18, cy + 32, 1, RGBA8(225, 225, 235, 255), c_l2);
            }
        }
    }

    s_phone_ui_dirty = 0;
}

static void draw_shorts_phone_view(const YoutubeVideo *v, float prog)
{
    /* 1. Dibujar el video rotado 90 grados ocupando toda la pantalla 960x544 (544x960 en vertical) */
    video_player_draw_rotated(shorts_phone_clockwise);

    /* 2. Actualizar textura de la interfaz de telefono solo cuando cambia el estado */
    if (s_phone_ui_dirty || !s_phone_ui_tex) {
        rebuild_phone_ui_texture(v);
    }

    /* 3. Dibujar la capa de interfaz de telefono rotada 90 grados en 1 solo quad de GPU */
    if (s_phone_ui_tex) {
        float angle = shorts_phone_clockwise ? 1.5707963f : -1.5707963f;
        vita2d_draw_texture_scale_rotate_hotspot(
            s_phone_ui_tex,
            480.0f, 272.0f,
            2.0f, 2.0f,
            angle,
            136.0f, 240.0f
        );
    }

    /* 4. Dibujar la barra de progreso roja en tiempo real sobre el borde de la barra inferior (py=902) */
    float fill_len = 544.0f * prog;
    if (!shorts_phone_clockwise) {
        /* angle = -90: py=902 -> vx=902, px in [0..544] -> vy in [544..0] */
        vita2d_draw_rectangle(901.0f, 0.0f, 3.0f, 544.0f, RGBA8(80, 80, 85, 190));
        if (fill_len > 0.0f) {
            vita2d_draw_rectangle(901.0f, 544.0f - fill_len, 3.0f, fill_len, RGBA8(255, 15, 35, 255));
            vita2d_draw_fill_circle(902.5f, 544.0f - fill_len, 5.5f, RGBA8(255, 20, 40, 255));
        }
    } else {
        /* angle = +90: py=902 -> vx=960-902=58, px in [0..544] -> vy in [0..544] */
        vita2d_draw_rectangle(56.0f, 0.0f, 3.0f, 544.0f, RGBA8(80, 80, 85, 190));
        if (fill_len > 0.0f) {
            vita2d_draw_rectangle(56.0f, 0.0f, 3.0f, fill_len, RGBA8(255, 15, 35, 255));
            vita2d_draw_fill_circle(57.5f, fill_len, 5.5f, RGBA8(255, 20, 40, 255));
        }
    }

    /* 5. Indicador circular giratorio si esta cargando o esperando buffer */
    VideoPlayerStatus pst = video_player_get_status();
    if (player_error_msg[0] == '\0' && pst != VPLAYER_ERROR &&
        (player_state == 1 || pst == VPLAYER_BUFFERING || video_player_is_rebuffering())) {
        draw_loading_spinner(480.0f, 272.0f, 24.0f, 5.5f, NULL);
    }
}

/* Calcula el progreso suave [0..1] del Short usando la duracion real fija (sin saltos por buffering MPEG-TS) */
static float compute_short_progress(const YoutubeVideo *v)
{
    uint64_t cur_ms = video_player_get_current_time();
    uint64_t total_ms = 0;

    if (s_watch_session.length_sec > 0) {
        total_ms = (uint64_t)s_watch_session.length_sec * 1000ULL;
    } else if (player_video_duration > 0) {
        total_ms = (uint64_t)player_video_duration * 1000ULL;
    } else if (v && v->duration > 0 && v->duration != 45) {
        total_ms = (uint64_t)v->duration * 1000ULL;
    } else {
        uint64_t mpv_dur = video_player_get_duration();
        if (mpv_dur > 0) {
            total_ms = mpv_dur;
        } else {
            total_ms = 45000ULL;
        }
    }

    if (total_ms == 0) return 0.0f;
    float prog = (float)cur_ms / (float)total_ms;
    if (prog < 0.0f) prog = 0.0f;
    if (prog > 1.0f) prog = 1.0f;
    return prog;
}

static void draw_shorts_view(void)
{
    unsigned int total_sh = active_shorts_count();
    YoutubeVideo *list_sh = active_shorts_list();
    vita2d_texture **thumbs_sh = active_shorts_thumbs();

    if (shorts_phone_mode && total_sh > 0) {
        unsigned int idx_p = shorts_index < total_sh ? shorts_index : 0;
        const YoutubeVideo *vp = &list_sh[idx_p];
        draw_shorts_phone_view(vp, compute_short_progress(vp));
        return;
    }

    /* 1. Barra lateral a la izquierda para poder cambiar de seccion en cualquier momento */
    draw_user_avatar_circle(28.0f, 26.0f, 13.0f, RGBA8(15, 15, 15, 255));

    for (unsigned int i = 0; i < SIDEBAR_ITEMS; ++i) {
        float y = (i == 5) ? 485.0f : (85.0f + (float)i * 62.0f);
        unsigned int is_item_active = ((sidebar_active && i == selected_sidebar) ||
                                       (!sidebar_active && (channel_shorts_active ? (i == 1) : (i == active_view))));
        if (sidebar_active && i == selected_sidebar) {
            draw_rounded_rectangle(6.0f, y - 16.0f, 44.0f, 32.0f, 16.0f, RGBA8(255, 255, 255, 45));
        }
        unsigned int icon_color = is_item_active ? RGBA8(255, 255, 255, 255) : RGBA8(140, 140, 140, 180);
        draw_sidebar_icon(i, y, icon_color, (int)is_item_active);
    }

    if (total_sh == 0) {
        draw_text(380.0f, 265.0f, RGBA8(235, 238, 245, 255), 0.85f,
                  startup_worker_state == 1 ? "Cargando Shorts..." : "No se pudieron cargar los Shorts");
        return;
    }

    unsigned int idx = shorts_index < total_sh ? shorts_index : 0;
    const YoutubeVideo *v = &list_sh[idx];
    vita2d_texture *thumb = thumbs_sh ? thumbs_sh[idx] : NULL;

    /* 2. Marco Vertical Central 9:16 del Short (x=340, y=10, w=290, h=518) */
    const float vx = 340.0f;
    const float vy = 10.0f;
    const float vw = 290.0f;
    const float vh = 518.0f;

    draw_rounded_rectangle(vx, vy, vw, vh, 14.0f, RGBA8(24, 24, 24, 255));

    VideoPlayerStatus st = video_player_get_status();
    if (video_player_has_frame() && st != VPLAYER_ERROR) {
        video_player_draw((int)vx, (int)vy, (int)vw, (int)vh);
    } else if (thumb) {
        float tw = (float)vita2d_texture_get_width(thumb);
        float th = (float)vita2d_texture_get_height(thumb);
        if (tw > 0.0f && th > 0.0f) {
            float target_aspect = vw / vh;
            float crop_w = th * target_aspect;
            if (crop_w > tw) crop_w = tw;
            float crop_x = (tw - crop_w) * 0.5f;
            vita2d_draw_texture_part_scale(thumb, vx, vy, crop_x, 0.0f, crop_w, th,
                                           vw / crop_w, vh / th);
        }
    }

    if (channel_shorts_active && channel_page.name[0]) {
        char ch_pill[64];
        snprintf(ch_pill, sizeof(ch_pill), "Shorts de %s (%u/%u)",
                 channel_page.name, idx + 1, total_sh);
        char sh_pill[38];
        shorten_title(ch_pill, sh_pill, sizeof(sh_pill));
        draw_rounded_rectangle(68.0f, 16.0f, 252.0f, 28.0f, 14.0f, RGBA8(28, 28, 34, 235));
        draw_title_with_emojis(80.0f, 35.0f, RGBA8(225, 228, 238, 255), 0.48f, sh_pill);
        draw_text_with_buttons(68.0f, 60.0f, RGBA8(150, 152, 162, 255), 0.44f, "[O] Volver al canal");
    }

    /* Redondear las 4 esquinas del marco vertical 9:16 con el color de fondo (#0f0f0f) */
    draw_rounded_corner_mask(vx, vy, vw, vh, 14.0f, RGBA8(15, 15, 15, 255));

    if (!sidebar_active && !shorts_show_comments && shorts_focus_btn == SHORTS_BTN_PLAY) {
        draw_rounded_outline(vx - 2.0f, vy - 2.0f, vw + 4.0f, vh + 4.0f, 15.0f, 2.0f,
                             RGBA8(255, 255, 255, 220));
    }

    /* 3. Controles superiores dentro del marco vertical (Play/Pausa, Volumen, Menu, Expandir) */
    float top_cy = vy + 26.0f;
    /* Play / Pausa (arriba-izquierda) */
    float play_cx = vx + 26.0f;
    draw_aa_fill_circle(play_cx, top_cy, 15.0f, RGBA8(20, 20, 20, 165));
    if (st == VPLAYER_PAUSED) {
        draw_ui_icon(UI_ICON_PLAY, play_cx + 1.0f, top_cy, 14.0f, RGBA8(255, 255, 255, 255));
    } else {
        draw_ui_icon(UI_ICON_PAUSA, play_cx, top_cy, 14.0f, RGBA8(255, 255, 255, 255));
    }

    /* Volumen / Mute (arriba-izquierda 2) */
    float vol_cx = vx + 62.0f;
    draw_aa_fill_circle(vol_cx, top_cy, 15.0f, RGBA8(20, 20, 20, 165));
    draw_ui_icon(shorts_muted ? UI_ICON_VOLUMEN_MUTE : UI_ICON_VOLUMEN,
                 vol_cx, top_cy, 16.0f,
                 shorts_muted ? RGBA8(255, 70, 70, 255) : RGBA8(255, 255, 255, 255));

    /* Menu 3 puntos (arriba-derecha 1) */
    float more_cx = vx + vw - 62.0f;
    draw_aa_fill_circle(more_cx, top_cy, 15.0f, RGBA8(20, 20, 20, 165));
    draw_ui_icon(UI_ICON_TRES_PUNTOS, more_cx, top_cy, 15.0f, RGBA8(255, 255, 255, 255));

    /* Expandir (arriba-derecha 2) */
    float exp_cx = vx + vw - 26.0f;
    draw_aa_fill_circle(exp_cx, top_cy, 15.0f, RGBA8(20, 20, 20, 165));
    vita2d_draw_line(exp_cx - 4.5f, top_cy + 4.5f, exp_cx + 4.5f, top_cy - 4.5f, RGBA8(255, 255, 255, 255));
    vita2d_draw_line(exp_cx + 1.0f, top_cy - 4.5f, exp_cx + 4.5f, top_cy - 4.5f, RGBA8(255, 255, 255, 255));
    vita2d_draw_line(exp_cx + 4.5f, top_cy - 4.5f, exp_cx + 4.5f, top_cy - 1.0f, RGBA8(255, 255, 255, 255));
    vita2d_draw_line(exp_cx - 4.5f, top_cy + 1.0f, exp_cx - 4.5f, top_cy + 4.5f, RGBA8(255, 255, 255, 255));
    vita2d_draw_line(exp_cx - 4.5f, top_cy + 4.5f, exp_cx - 1.0f, top_cy + 4.5f, RGBA8(255, 255, 255, 255));

    /* Indicador de estado de carga o error sobre el Short */
    if (player_error_msg[0] != '\0' || st == VPLAYER_ERROR) {
        draw_rounded_rectangle(vx + 16.0f, vy + 210.0f, vw - 32.0f, 92.0f, 10.0f, RGBA8(18, 18, 22, 240));
        draw_rounded_outline(vx + 16.0f, vy + 210.0f, vw - 32.0f, 92.0f, 10.0f, 1.5f, RGBA8(220, 45, 55, 255));
        draw_text(vx + 32.0f, vy + 242.0f, RGBA8(255, 255, 255, 255), 0.60f, "Error al cargar el Short");
        draw_text_with_buttons(vx + 32.0f, vy + 278.0f, RGBA8(200, 205, 215, 255), 0.50f, "[X] Reintentar   [D] Siguiente");
    } else if (player_state == 1 || st == VPLAYER_BUFFERING || video_player_is_rebuffering()) {
        const char *sp_lbl = (player_state == 1 || st == VPLAYER_BUFFERING || !video_player_has_frame())
            ? "Cargando Short..." : "Cargando buffer...";
        draw_loading_spinner(vx + vw * 0.5f, vy + vh * 0.5f - 10.0f, 22.0f, 5.5f, sp_lbl);
    }

    /* Barra de progreso roja en el borde inferior del marco vertical (duracion real fija, sin saltos) */
    float prog = compute_short_progress(v);
    vita2d_draw_rectangle(vx + 8.0f, vy + vh - 4.0f, vw - 16.0f, 3.0f, RGBA8(90, 90, 90, 170));
    if (prog > 0.0f) {
        vita2d_draw_rectangle(vx + 8.0f, vy + vh - 4.0f, (vw - 16.0f) * prog, 3.0f, RGBA8(255, 15, 35, 255));
    }

    /* 4. Bloque Inferior Izquierdo: Avatar + @canal + Pildora Suscribirse + Titulo + Pildora Audio */
    const char *raw_ch = (player_video_author[0]) ? player_video_author : (v->channel[0] ? v->channel : "YouTube");
    char handle_str[32];
    if (raw_ch[0] == '@') {
        shorten_title(raw_ch, handle_str, 16);
    } else {
        char tmp_h[28];
        shorten_title(raw_ch, tmp_h, 14);
        /* Quitar espacios para estilo @handle */
        for (int i = 0; tmp_h[i]; i++) {
            if (tmp_h[i] == ' ') tmp_h[i] = '_';
            else tmp_h[i] = (char)tolower((unsigned char)tmp_h[i]);
        }
        snprintf(handle_str, sizeof(handle_str), "@%s", tmp_h);
    }

    float info_x = 62.0f;
    float av_cx = info_x + 14.0f;
    float av_cy = 418.0f;
    char ch_init[2] = { (char)toupper((unsigned char)(raw_ch[0] == '@' && raw_ch[1] ? raw_ch[1] : raw_ch[0])), '\0' };
    if (player_author_avatar_tex) {
        float tw = (float)vita2d_texture_get_width(player_author_avatar_tex);
        float th = (float)vita2d_texture_get_height(player_author_avatar_tex);
        if (tw > 0.0f && th > 0.0f) {
            vita2d_draw_texture_scale(player_author_avatar_tex, av_cx - 13.0f, av_cy - 13.0f,
                                      26.0f / tw, 26.0f / th);
            draw_rounded_corner_mask(av_cx - 13.0f, av_cy - 13.0f, 26.0f, 26.0f, 13.0f,
                                     RGBA8(15, 15, 15, 255));
        }
    } else {
        vita2d_draw_fill_circle(av_cx, av_cy, 13.0f, RGBA8(65, 115, 195, 255));
        draw_text(av_cx - 4.5f, av_cy + 5.0f, RGBA8(255, 255, 255, 255), 0.56f, ch_init);
    }

    draw_text(info_x + 32.0f, av_cy + 5.0f, RGBA8(255, 255, 255, 255), 0.54f, handle_str);

    /* Boton Pildora "Suscribirse" / "Suscrito" */
    float sub_x = 204.0f;
    float sub_y = 403.0f;
    float sub_w = 104.0f;
    float sub_h = 28.0f;
    int sub_focused = (!sidebar_active && !shorts_show_comments && shorts_focus_btn == SHORTS_BTN_SUBSCRIBE);
    unsigned int sub_bg = player_is_subscribed ? RGBA8(45, 45, 52, 255) : RGBA8(245, 245, 245, 255);
    unsigned int sub_fg = player_is_subscribed ? RGBA8(240, 240, 245, 255) : RGBA8(15, 15, 15, 255);
    draw_rounded_rectangle(sub_x, sub_y, sub_w, sub_h, 14.0f, sub_bg);
    if (sub_focused) {
        draw_rounded_outline(sub_x - 2.0f, sub_y - 2.0f, sub_w + 4.0f, sub_h + 4.0f, 16.0f, 2.5f,
                             RGBA8(255, 35, 55, 255));
    }
    draw_text(player_is_subscribed ? (sub_x + 24.0f) : (sub_x + 15.0f),
              sub_y + 19.0f, sub_fg, 0.52f,
              player_is_subscribed ? "Suscrito" : "Suscribirse");

    /* Titulo del Short en 2 lineas blancas en negrita */
    const char *full_title = (v->title[0] && strcmp(v->title, "YouTube Short") != 0)
        ? v->title
        : (player_video_title[0] ? player_video_title : "YouTube Short");
    char line1[38] = {0};
    char line2[38] = {0};
    size_t tlen = strlen(full_title);
    if (tlen <= 32) {
        snprintf(line1, sizeof(line1), "%s", full_title);
    } else {
        size_t split = 32;
        while (split > 16 && full_title[split] != ' ') split--;
        if (full_title[split] != ' ') split = 32;
        memcpy(line1, full_title, split);
        line1[split] = '\0';
        const char *rem = full_title + split;
        while (*rem == ' ') rem++;
        shorten_title(rem, line2, 34);
    }
    draw_title_with_emojis(info_x, 452.0f, RGBA8(255, 255, 255, 255), 0.58f, line1);
    if (line2[0]) {
        draw_title_with_emojis(info_x, 472.0f, RGBA8(255, 255, 255, 255), 0.58f, line2);
    }

    /* Pildora oscura inferior con icono Play y descripcion/hashtags */
    float pill_y = 486.0f;
    draw_rounded_rectangle(info_x, pill_y, 264.0f, 28.0f, 8.0f, RGBA8(32, 32, 32, 235));
    draw_ui_icon(UI_ICON_PLAY, info_x + 13.0f, pill_y + 14.0f, 11.0f, RGBA8(255, 255, 255, 255));
    char tag_line[42];
    snprintf(tag_line, sizeof(tag_line), "%s #shorts #viral", raw_ch);
    char short_tag[34];
    shorten_title(tag_line, short_tag, sizeof(short_tag));
    draw_text(info_x + 22.0f, pill_y + 19.0f, RGBA8(225, 225, 225, 255), 0.48f, short_tag);

    /* 5. Columna Vertical Derecha de Acciones (Like, Dislike, Comentarios, Avatar) */
    const float act_cx = 656.0f;
    const float act_r  = 21.0f;

    /* 5.1 Boton Like */
    float lk_cy = 248.0f;
    int lk_foc = (!sidebar_active && !shorts_show_comments && shorts_focus_btn == SHORTS_BTN_LIKE);
    draw_aa_fill_circle(act_cx, lk_cy, act_r,
                        lk_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 235));
    unsigned int lk_col = (player_like_state == 1)
        ? RGBA8(255, 35, 65, 255)
        : (lk_foc ? RGBA8(15, 15, 15, 255) : RGBA8(245, 245, 245, 255));
    draw_ui_icon((player_like_state == 1) ? UI_ICON_CORAZON : UI_ICON_CORAZON_LINEAS,
                 act_cx, lk_cy, 20.0f, lk_col);
    char like_str[24];
    if (player_channel_brief.like_count_text[0] != '\0') {
        snprintf(like_str, sizeof(like_str), "%s", player_channel_brief.like_count_text);
    } else {
        unsigned long like_cnt = (v->views > 0 ? (v->views / 12 + 120) : 0) + (player_like_state == 1 ? 1 : 0);
        if (like_cnt > 0) format_views(like_cnt, like_str, sizeof(like_str));
        else snprintf(like_str, sizeof(like_str), "Me gusta");
    }
    float lw = (ui_font || font) ? pgf_text_width_cached(0.48f, like_str) : 28.0f;
    draw_text(act_cx - lw * 0.5f, lk_cy + 35.0f, RGBA8(235, 235, 235, 255), 0.48f, like_str);

    /* 5.2 Boton Dislike */
    float dk_cy = 324.0f;
    int dk_foc = (!sidebar_active && !shorts_show_comments && shorts_focus_btn == SHORTS_BTN_DISLIKE);
    draw_aa_fill_circle(act_cx, dk_cy, act_r,
                        dk_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 235));
    unsigned int dk_col = (player_like_state == -1)
        ? RGBA8(255, 65, 85, 255)
        : (dk_foc ? RGBA8(15, 15, 15, 255) : RGBA8(245, 245, 245, 255));
    draw_ui_icon((player_like_state == -1) ? UI_ICON_NO_ME_GUSTA : UI_ICON_NO_ME_GUSTA_LINEAS,
                 act_cx, dk_cy, 20.0f, dk_col);
    float dkw = (ui_font || font) ? pgf_text_width_cached(0.44f, "No me gusta") : 52.0f;
    draw_text(act_cx - dkw * 0.5f, dk_cy + 35.0f, RGBA8(225, 225, 225, 255), 0.44f, "No me gusta");

    /* 5.3 Boton Comentarios */
    float cm_cy = 400.0f;
    int cm_foc = (!sidebar_active && !shorts_show_comments && shorts_focus_btn == SHORTS_BTN_COMMENTS);
    draw_aa_fill_circle(act_cx, cm_cy, act_r,
                        cm_foc ? RGBA8(255, 255, 255, 255) : RGBA8(38, 38, 38, 235));
    unsigned int cm_col = cm_foc ? RGBA8(15, 15, 15, 255) : RGBA8(245, 245, 245, 255);
    draw_ui_icon((shorts_show_comments || cm_foc) ? UI_ICON_COMENTARIO : UI_ICON_COMENTARIO_LINEAS,
                 act_cx, cm_cy, 20.0f, cm_col);
    char cm_cnt_str[24];
    if (player_channel_brief.comment_count_text[0] != '\0') {
        snprintf(cm_cnt_str, sizeof(cm_cnt_str), "%s", player_channel_brief.comment_count_text);
    } else if (shorts_comment_count > 0) {
        snprintf(cm_cnt_str, sizeof(cm_cnt_str), "%u", shorts_comment_count);
    } else {
        snprintf(cm_cnt_str, sizeof(cm_cnt_str), "%s", (shorts_meta_state == 1) ? "..." : "Comentarios");
    }
    float cw = (ui_font || font) ? pgf_text_width_cached(0.46f, cm_cnt_str) : 28.0f;
    draw_text(act_cx - cw * 0.5f, cm_cy + 35.0f, RGBA8(235, 235, 235, 255), 0.46f, cm_cnt_str);

    /* 5.4 Insignia cuadrada del canal abajo de la columna */
    if (player_author_avatar_tex) {
        float tw = (float)vita2d_texture_get_width(player_author_avatar_tex);
        float th = (float)vita2d_texture_get_height(player_author_avatar_tex);
        if (tw > 0.0f && th > 0.0f) {
            vita2d_draw_texture_scale(player_author_avatar_tex, act_cx - 17.0f, 470.0f, 34.0f / tw, 34.0f / th);
            draw_rounded_corner_mask(act_cx - 17.0f, 470.0f, 34.0f, 34.0f, 8.0f, RGBA8(15, 15, 15, 255));
        }
    } else {
        draw_rounded_rectangle(act_cx - 17.0f, 470.0f, 34.0f, 34.0f, 8.0f, RGBA8(45, 95, 175, 255));
        draw_text(act_cx - 5.0f, 493.0f, RGBA8(255, 255, 255, 255), 0.64f, ch_init);
    }
    draw_rounded_outline(act_cx - 17.0f, 470.0f, 34.0f, 34.0f, 8.0f, 1.5f, RGBA8(220, 220, 220, 200));

    /* 6. Boton Circular Derecho con Flecha Abajo (↓ Siguiente Short) o Panel de Comentarios */
    if (shorts_show_comments) {
        float px = 638.0f, py = 18.0f, pw = 308.0f, ph = 508.0f;
        draw_rounded_rectangle(px, py, pw, ph, 14.0f, RGBA8(22, 22, 26, 250));
        draw_rounded_outline(px, py, pw, ph, 14.0f, 1.5f, RGBA8(65, 65, 75, 255));

        draw_text(px + 18.0f, py + 32.0f, RGBA8(255, 255, 255, 255), 0.68f, "Comentarios");
        draw_text_with_buttons(px + pw - 86.0f, py + 32.0f, RGBA8(180, 180, 190, 255), 0.48f, "[O] Cerrar");
        vita2d_draw_rectangle(px + 14.0f, py + 44.0f, pw - 28.0f, 1.0f, RGBA8(55, 55, 65, 255));

        if (shorts_meta_state == 1 && shorts_comment_count == 0) {
            draw_text(px + 55.0f, py + 240.0f, RGBA8(200, 200, 210, 255), 0.58f, "Cargando comentarios...");
        } else {
            unsigned int max_vis = 4;
            for (unsigned int i = 0; i < max_vis && (shorts_comment_scroll + i) < shorts_comment_count; i++) {
                const YoutubeComment *c = &shorts_comments[shorts_comment_scroll + i];
                float cy = py + 60.0f + (float)i * 104.0f;

                draw_rounded_rectangle(px + 12.0f, cy, pw - 24.0f, 94.0f, 10.0f, RGBA8(32, 32, 38, 255));
                vita2d_draw_fill_circle(px + 28.0f, cy + 20.0f, 10.0f, RGBA8(120, 75, 165, 255));

                char auth_short[28];
                shorten_title(c->author[0] ? c->author : "@usuario", auth_short, sizeof(auth_short));
                draw_text(px + 44.0f, cy + 24.0f, RGBA8(200, 205, 220, 255), 0.50f, auth_short);

                char c_l1[38] = {0}, c_l2[38] = {0};
                size_t clen = strlen(c->text);
                if (clen <= 34) {
                    snprintf(c_l1, sizeof(c_l1), "%s", c->text);
                } else {
                    size_t sp = 34;
                    while (sp > 16 && c->text[sp] != ' ') sp--;
                    if (c->text[sp] != ' ') sp = 34;
                    memcpy(c_l1, c->text, sp);
                    c_l1[sp] = '\0';
                    const char *r = c->text + sp;
                    while (*r == ' ') r++;
                    shorten_title(r, c_l2, 34);
                }
                draw_title_with_emojis(px + 20.0f, cy + 48.0f, RGBA8(245, 245, 250, 255), 0.52f, c_l1);
                if (c_l2[0]) {
                    draw_title_with_emojis(px + 20.0f, cy + 68.0f, RGBA8(245, 245, 250, 255), 0.52f, c_l2);
                }

                char lk_badge[32];
                snprintf(lk_badge, sizeof(lk_badge), "Likes: %s", c->likes[0] ? c->likes : "12");
                draw_text(px + 20.0f, cy + 86.0f, RGBA8(150, 155, 165, 255), 0.44f, lk_badge);
            }
        }
        draw_text_with_buttons(px + 22.0f, py + ph - 12.0f, RGBA8(150, 150, 160, 255), 0.44f,
                               "[D] Mas comentarios   [O] / [X] Cerrar");
    } else {
        float nav_cx = 912.0f;
        float nav_cy = 278.0f;
        draw_aa_fill_circle(nav_cx, nav_cy, 22.0f, RGBA8(38, 38, 38, 235));
        /* Flecha hacia abajo (↓) */
        vita2d_draw_line(nav_cx, nav_cy - 8.0f, nav_cx, nav_cy + 8.0f, RGBA8(255, 255, 255, 255));
        vita2d_draw_line(nav_cx + 1.0f, nav_cy - 8.0f, nav_cx + 1.0f, nav_cy + 8.0f, RGBA8(255, 255, 255, 255));
        vita2d_draw_line(nav_cx - 6.0f, nav_cy + 2.0f, nav_cx, nav_cy + 8.0f, RGBA8(255, 255, 255, 255));
        vita2d_draw_line(nav_cx + 6.0f, nav_cy + 2.0f, nav_cx, nav_cy + 8.0f, RGBA8(255, 255, 255, 255));
    }

    if (player_show_channel_card) {
        draw_channel_popup_card();
    }
}

void home_draw(void)
{
    s_spinner_tick++;
    vita2d_draw_rectangle(0, 0, 960, 544, RGBA8(15, 15, 15, 255));

    if (startup_worker_state == 1 && online_video_count == 0 && loaded_feed_view < 0) {
        static const char *dots_suffix[3] = { ".", "..", "..." };
        unsigned int dot = (startup_frame / 8) % 3;
        char load_full[64];
        char load_cur[64];
        snprintf(load_full, sizeof(load_full), "%s...", i18n_str(STR_LOADING_WORD));
        snprintf(load_cur, sizeof(load_cur), "%s%s", i18n_str(STR_LOADING_WORD), dots_suffix[dot]);

        vita2d_draw_rectangle(0, 0, 960, 544, RGBA8(15, 15, 15, 255));

        /* Logo oficial VitaTube (icono YouTube rojo con triangulo blanco + texto VitaTube) */
        float icon_w = 70.0f;
        float icon_h = 48.0f;
        float gap = 16.0f;
        float text_scale = 1.35f;
        float text_w = (ui_font || font) ? pgf_text_width_cached(text_scale, "VitaTube") : 160.0f;
        float total_w = icon_w + gap + text_w;

        float start_x = (960.0f - total_w) * 0.5f;
        float icon_y = 220.0f;

        draw_youtube_logo_icon(start_x + icon_w * 0.5f, icon_y + icon_h * 0.5f, icon_w);

        /* Texto VitaTube alineado horizontal y verticalmente con la píldora */
        draw_text(start_x + icon_w + gap, icon_y + icon_h * 0.5f + 13.0f,
                  RGBA8(255, 255, 255, 255), text_scale, "VitaTube");

        /* Texto animado de carga centrado abajo en el idioma activo */
        float load_scale = 0.75f;
        float load_w = (ui_font || font) ? pgf_text_width_cached(load_scale, load_full) : 90.0f;
        float load_x = (960.0f - load_w) * 0.5f;
        draw_text(load_x, icon_y + icon_h + 55.0f, RGBA8(185, 188, 198, 255),
                  load_scale, load_cur);
        return;
    }

    if (account_view) {
        draw_account_view();
        if (keyboard_active) {
            draw_keyboard();
        }
        return;
    }

    if (keyboard_active && keyboard_target == 0) {
        draw_search_view();
        return;
    }

    if (player_active) {
        draw_player_screen();
        return;
    }

    if (channel_shorts_active) {
        draw_shorts_view();
        return;
    }

    if (channel_view_active) {
        draw_channel_view();
        return;
    }

    /* Vista exclusiva vertical para Shorts (active_view == 1) */
    if (active_view == 1 && !search_results_active) {
        draw_shorts_view();
        return;
    }

    /* 1. Header estilo YouTube TV: Avatar de cuenta + Pildora Buscar + Logo YouTube */
    draw_user_avatar_circle(28.0f, 26.0f, 13.0f, RGBA8(15, 15, 15, 255));

    unsigned int pill_bg = keyboard_active ? RGBA8(245, 245, 245, 255) : RGBA8(38, 38, 38, 255);
    unsigned int pill_fg = keyboard_active ? RGBA8(15, 15, 15, 255) : RGBA8(210, 210, 210, 255);
    draw_rounded_rectangle(52.0f, 10.0f, 210.0f, 32.0f, 16.0f, pill_bg);

    draw_ui_icon(UI_ICON_BUSCAR, 70.0f, 26.0f, 14.0f, pill_fg);
    draw_text(85.0f, 32.0f, pill_fg, 0.65f,
              search_label[0] != 0 ? search_label : i18n_str(STR_SEARCH_PLACEHOLDER));

    float yt_x = 810.0f;
    float yt_y = 16.0f;
    draw_youtube_logo_icon(yt_x + 13.0f, yt_y + 9.0f, 26.0f);
    draw_text(yt_x + 32.0f, yt_y + 14.0f, RGBA8(255, 255, 255, 255), 0.72f, "VitaTube");

    /* 2. Barra lateral (Sidebar): Iconos PNG limpios (solido activo, lineas inactivo) */
    for (unsigned int i = 0; i < SIDEBAR_ITEMS; ++i) {
        float y = (i == 5) ? 485.0f : (85.0f + (float)i * 62.0f);
        unsigned int is_item_active = ((sidebar_active && i == selected_sidebar) ||
                                       (!sidebar_active && i == active_view));

        if (sidebar_active && i == selected_sidebar) {
            draw_rounded_rectangle(6.0f, y - 16.0f, 44.0f, 32.0f, 16.0f, RGBA8(255, 255, 255, 35));
        }

        unsigned int icon_color = is_item_active ? RGBA8(255, 255, 255, 255) : RGBA8(160, 160, 160, 190);
        draw_sidebar_icon(i, y, icon_color, (int)is_item_active);
    }

    if (search_results_active) {
        draw_text(76.0f, 74.0f, RGBA8(255, 255, 255, 255), 0.85f,
                  i18n_str(STR_SEARCH_RESULTS));
        draw_text(320.0f, 74.0f, RGBA8(170, 170, 170, 255), 0.65f,
                  search_label);
    } else if (active_view == 5) {
        char lang_val[48];
        i18n_format_setting_value(lang_val, sizeof(lang_val));

        const char *set_labels[6] = {
            i18n_str(STR_SET_QUALITY),
            i18n_str(STR_SET_AUTOPLAY),
            i18n_str(STR_SET_LANGUAGE),
            i18n_str(STR_SET_SAVE_LOGS),
            i18n_str(STR_SET_THEME),
            i18n_str(STR_SET_ACCOUNT)
        };
        const char *set_values[6] = {
            youtube_quality_label(),
            youtube_autoplay() ? i18n_str(STR_YES) : i18n_str(STR_NO),
            lang_val,
            vt_log_is_file_enabled() ? i18n_str(STR_YES) : i18n_str(STR_NO),
            i18n_str(STR_SET_THEME_DARK),
            youtube_is_logged_in() ? i18n_str(STR_SET_ACCOUNT_CONNECTED) : i18n_str(STR_SET_ACCOUNT_SIGNIN)
        };

        draw_text(76.0f, 74.0f, RGBA8(255, 255, 255, 255), 0.85f,
                  i18n_str(STR_SET_TITLE));

        for (unsigned int si = 0; si < 6; si++) {
            float ry = 110.0f + (float)si * 52.0f;
            int is_sel = (selected_setting == si);
            draw_rounded_rectangle(76.0f, ry, 600.0f, 44.0f, 8.0f,
                                   is_sel ? RGBA8(45, 45, 45, 255) : RGBA8(28, 28, 28, 255));
            if (is_sel) {
                draw_rounded_outline(74.0f, ry - 2.0f, 604.0f, 48.0f, 10.0f, 2.0f, RGBA8(255, 255, 255, 255));
            }
            draw_text(96.0f, ry + 29.0f, RGBA8(255, 255, 255, 255), 0.74f, set_labels[si]);
            float vw = (ui_font || font) ? pgf_text_width_cached(0.72f, set_values[si]) : 80.0f;
            draw_text(656.0f - vw, ry + 29.0f,
                      is_sel ? RGBA8(255, 255, 255, 255) : RGBA8(185, 190, 200, 255),
                      0.72f, set_values[si]);
        }

        draw_text(76.0f, 442.0f, RGBA8(140, 140, 140, 255), 0.62f,
                  i18n_str(STR_SET_SAVED_AUTO));
    } else {
        const char *view_title = active_view == 1 ? i18n_str(STR_NAV_SHORTS)
            : active_view == 2 ? i18n_str(STR_NAV_TRENDING)
            : active_view == 3 ? i18n_str(STR_NAV_SUBSCRIPTIONS)
            : active_view == 4 ? i18n_str(STR_NAV_LIBRARY)
            : i18n_str(STR_NAV_HOME);
        draw_text(76.0f, 74.0f, RGBA8(255, 255, 255, 255), 0.85f, view_title);
        if (active_view == 0) {
            char region_text[40];
            snprintf(region_text, sizeof(region_text), i18n_str(STR_REGION_FMT),
                     youtube_region());
            draw_text(740.0f, 74.0f, RGBA8(160, 160, 160, 255), 0.60f,
                      region_text);
        }
    }

    if (active_view != 5) {
        unsigned int total_active = search_results_active ? search_video_count :
            (active_view == 3 ? subs_video_count :
            (active_view == 4 ? history_count() : online_video_count));

        if (active_view == 3 && !search_results_active && !youtube_has_subscriptions()) {
            draw_text(200, 250, RGBA8(235, 238, 245, 255), 0.88f,
                      i18n_str(STR_SUBS_EMPTY_TITLE));
            draw_text(200, 285, RGBA8(160, 163, 175, 255), 0.68f,
                      i18n_str(STR_SUBS_EMPTY_SUB));
        } else if (active_view == 3 && !search_results_active && subs_worker_state == 1) {
            draw_text(330, 260, RGBA8(235, 238, 245, 255), 0.90f,
                      i18n_str(STR_SUBS_LOADING));
        } else if (active_view == 3 && !search_results_active && subs_worker_state != 1 && subs_video_count == 0) {
            draw_text(220, 260, RGBA8(235, 238, 245, 255), 0.88f,
                      i18n_str(STR_SUBS_NO_VIDEOS_TITLE));
            draw_text(220, 295, RGBA8(160, 163, 175, 255), 0.68f,
                      i18n_str(STR_SUBS_NO_VIDEOS_SUB));
        } else if (active_view == 4 && !search_results_active && history_count() == 0) {
            draw_text(260, 260, RGBA8(235, 238, 245, 255), 0.90f,
                      i18n_str(STR_HIST_EMPTY_TITLE));
            draw_text(220, 295, RGBA8(160, 163, 175, 255), 0.70f,
                      i18n_str(STR_HIST_EMPTY_SUB));
        } else {
            if (has_home_shorts_shelf()) {
                for (unsigned int column = 0; column < CARD_COLUMNS; ++column) {
                    draw_card(0, column);
                }
                draw_home_shorts_shelf();
            } else {
                for (unsigned int row = 0; row < CARD_ROWS; ++row) {
                    for (unsigned int column = 0; column < CARD_COLUMNS; ++column) {
                        draw_card(row, column);
                    }
                }
            }

            /* Barra de desplazamiento vertical (Scrollbar) */
            if (total_active > CARD_ROWS * CARD_COLUMNS) {
                const float track_x = 948.0f;
                const float track_y = 88.0f;
                const float track_h = 410.0f;
                float visible_ratio = (float)(CARD_ROWS * CARD_COLUMNS) / (float)total_active;
                float thumb_h = visible_ratio * track_h;
                if (thumb_h < 30.0f) thumb_h = 30.0f;
                float max_offset = (float)(total_active - CARD_ROWS * CARD_COLUMNS);
                float scroll_progress = max_offset > 0.0f ? (float)content_offset / max_offset : 0.0f;
                if (scroll_progress > 1.0f) scroll_progress = 1.0f;
                float thumb_y = track_y + scroll_progress * (track_h - thumb_h);

                draw_rounded_rectangle(track_x, track_y, 4.0f, track_h, 2.0f, RGBA8(30, 30, 30, 200));
                draw_rounded_rectangle(track_x, thumb_y, 4.0f, thumb_h, 2.0f, RGBA8(150, 150, 150, 220));
            }
        }
    }

    if (active_view == 5) {
        draw_text_with_buttons(76, 530, RGBA8(130, 130, 130, 255), 0.52f,
                               i18n_str(STR_HINT_SETTINGS));
    } else if (active_view == 3 && !search_results_active && !youtube_has_subscriptions()) {
        draw_text_with_buttons(76, 530, RGBA8(130, 130, 130, 255), 0.52f,
                               i18n_str(STR_HINT_SUBS_LOGIN));
    } else if (active_view == 4 && !search_results_active) {
        draw_text_with_buttons(76, 530, RGBA8(130, 130, 130, 255), 0.52f,
                               i18n_str(STR_HINT_HISTORY));
    } else {
        draw_text_with_buttons(76, 530, RGBA8(130, 130, 130, 255), 0.52f,
                               i18n_str(STR_HINT_MAIN));
    }
    draw_text_with_buttons(680, 530, RGBA8(140, 140, 140, 255), 0.52f, status_message);

    if (search_results_active && !keyboard_active && !search_worker_cancel &&
        (search_worker_state == 1 || search_worker_state == 3 ||
         search_worker_state == 4 || search_worker_state == 5 ||
         search_worker_state == 6 || search_worker_state == 7 ||
         search_worker_state == 8)) {
        vita2d_draw_rectangle(335, 235, 290, 70,
                              RGBA8(35, 38, 48, 235));
        draw_text(365, 278, RGBA8(245, 245, 248, 255), 0.76f,
                  search_worker_state == 1
                      ? i18n_str(STR_SEARCH_SEARCHING) : i18n_str(STR_SEARCH_LOADING_THUMBS));
    }

    if (keyboard_active) {
        draw_keyboard();
    }
}

void home_shutdown(void)
{
    log_event("home_shutdown");
    flush_watch_progress();
    clear_player_subtitles();
    save_recent_searches();
    stop_oauth_worker();
    video_player_close();
    if (suggestions_thread >= 0) {
        suggestions_worker_state = -2;
        sceKernelWaitThreadEnd(suggestions_thread, NULL, NULL);
        sceKernelDeleteThread(suggestions_thread);
        suggestions_thread = -1;
    }
    if (startup_thread >= 0) {
        startup_worker_cancel = 1;
        startup_worker_state = -2;
        sceKernelWaitThreadEnd(startup_thread, NULL, NULL);
        sceKernelDeleteThread(startup_thread);
        startup_thread = -1;
    }
    if (search_thread >= 0) {
        search_worker_cancel = 1;
        search_worker_state = -2;
        sceKernelWaitThreadEnd(search_thread, NULL, NULL);
        sceKernelDeleteThread(search_thread);
        search_thread = -1;
    }
    if (subs_thread >= 0) {
        subs_worker_cancel = 1;
        subs_worker_state = -2;
        sceKernelWaitThreadEnd(subs_thread, NULL, NULL);
        sceKernelDeleteThread(subs_thread);
        subs_thread = -1;
    }
    if (history_thread >= 0) {
        history_worker_cancel = 1;
        history_worker_state = -2;
        sceKernelWaitThreadEnd(history_thread, NULL, NULL);
        sceKernelDeleteThread(history_thread);
        history_thread = -1;
    }
    if (shorts_meta_thread >= 0) {
        shorts_meta_state = -2;
        sceKernelWaitThreadEnd(shorts_meta_thread, NULL, NULL);
        sceKernelDeleteThread(shorts_meta_thread);
        shorts_meta_thread = -1;
    }
    if (shorts_prefetch_thread >= 0) {
        sceKernelWaitThreadEnd(shorts_prefetch_thread, NULL, NULL);
        sceKernelDeleteThread(shorts_prefetch_thread);
        shorts_prefetch_thread = -1;
    }
    if (home_more_thread >= 0) {
        sceKernelWaitThreadEnd(home_more_thread, NULL, NULL);
        sceKernelDeleteThread(home_more_thread);
        home_more_thread = -1;
    }
    if (s_ping_thread >= 0) {
        sceKernelWaitThreadEnd(s_ping_thread, NULL, NULL);
        sceKernelDeleteThread(s_ping_thread);
        s_ping_thread = -1;
    }
    if (player_thread >= 0) {
        sceKernelWaitThreadEnd(player_thread, NULL, NULL);
        sceKernelDeleteThread(player_thread);
        player_thread = -1;
    }
    if (user_avatar_thread >= 0) {
        sceKernelWaitThreadEnd(user_avatar_thread, NULL, NULL);
        sceKernelDeleteThread(user_avatar_thread);
        user_avatar_thread = -1;
    }
    stop_channel_worker();
    stage_free_decoded(&startup_decoded_stage);
    stage_free_decoded(&search_decoded_stage);
    stage_free_decoded(&subs_decoded_stage);
    stage_free_decoded(&history_decoded_stage);
    stage_free_decoded(&channel_decoded_stage);
    stage_free_decoded(&shorts_avatar_decoded_stage);
    stage_free_decoded(&user_avatar_decoded_stage);
    free_channel_textures();
    clear_thumbnails(online_thumbnails);
    clear_thumbnails(home_shorts_thumbnails);
    clear_thumbnails(search_thumbnails);
    clear_thumbnails(subs_thumbnails);
    clear_thumbnails(history_thumbnails);
    free_author_avatar_texture();
    free_user_avatar_texture();
    if (s_phone_ui_tex) {
        vita2d_free_texture(s_phone_ui_tex);
        s_phone_ui_tex = NULL;
    }
    free_gxm_helper_textures();
    free_button_icons();
    for (int i = 0; i < UI_FONT_BUCKET_COUNT; i++) {
        if (ui_fonts[i]) {
            vita2d_free_font(ui_fonts[i]);
            ui_fonts[i] = NULL;
        }
    }
    ui_font = 0;
    if (font) {
        vita2d_free_pgf(font);
        font = NULL;
    }
}
