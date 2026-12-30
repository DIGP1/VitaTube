#ifndef VITATUBE_INNERTUBE_H
#define VITATUBE_INNERTUBE_H

#include <stddef.h>
#include "../auth/auth.h"
#include "../youtube/youtube.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Browse IDs estandar de InnerTube */
#define INNERTUBE_BROWSE_HOME          "FEwhat_to_watch"
#define INNERTUBE_BROWSE_TRENDING      "FEtrending"
#define INNERTUBE_BROWSE_SUBSCRIPTIONS "FEsubscriptions"
#define INNERTUBE_BROWSE_SHORTS        "FEshorts"

typedef enum {
    IT_CLIENT_TV = 0, /* Cliente TV ("TVHTML5") */
    IT_CLIENT_WEB     /* Cliente Escritorio ("WEB") */
} InnerTubeClientType;

typedef enum {
    IT_OK = 0,
    IT_ERR_NETWORK      = -1,
    IT_ERR_JSON         = -2,
    IT_ERR_UNAUTHORIZED = -3,
    IT_ERR_NO_MEM       = -4
} InnerTubeStatus;

/*
 * Funcion base para hacer peticiones POST a cualquier endpoint de InnerTube
 * (ej. "browse", "search", "next").
 * Inyecta automaticamente `Authorization: Bearer <access_token>` si el usuario inicio sesion,
 * arma el bloque "context" ("TV" o "WEB"), y libera el buffer crudo de red inmediatamente
 * despues de construir el arbol `json_t *` con jansson.
 * IMPORTANTE: El llamador debe liberar `*out_root` con `json_decref(*out_root)`.
 */
InnerTubeStatus innertube_post_endpoint(const char *endpoint,
                                        AuthSession *session,
                                        InnerTubeClientType client_type,
                                        const char *hl,
                                        const char *gl,
                                        const char *browse_id,
                                        const char *search_query,
                                        const char *params,
                                        void **out_json_root);

/*
 * Consulta https://www.youtube.com/youtubei/v1/browse (Home, Suscripciones, Tendencias o Shorts),
 * extrae los videos en `out_videos` y libera inmediatamente toda la memoria JSON de jansson.
 */
InnerTubeStatus innertube_browse(AuthSession *session,
                                 InnerTubeClientType client_type,
                                 const char *browse_id,
                                 const char *hl,
                                 const char *gl,
                                 YoutubeVideo *out_videos,
                                 unsigned int capacity,
                                 unsigned int *out_count);

/*
 * Consulta https://www.youtube.com/youtubei/v1/search para buscar videos o Shorts directamente
 * en InnerTube y libera inmediatamente los nodos JSON de jansson.
 */
InnerTubeStatus innertube_search(AuthSession *session,
                                 InnerTubeClientType client_type,
                                 const char *query,
                                 const char *hl,
                                 const char *gl,
                                 YoutubeVideo *out_videos,
                                 unsigned int capacity,
                                 unsigned int *out_count);

InnerTubeStatus innertube_search_shorts(AuthSession *session,
                                        const char *query,
                                        const char *hl,
                                        const char *gl,
                                        YoutubeVideo *out_videos,
                                        unsigned int capacity,
                                        unsigned int *out_count);

/*
 * Obtiene el siguiente lote fresco de Shorts (usando reel/reel_watch_sequence autenticado
 * con continuacion o busqueda TV personalizada) para scroll infinito sin duplicados.
 */
InnerTubeStatus innertube_fetch_more_shorts(AuthSession *session,
                                            const char *hl,
                                            const char *gl,
                                            YoutubeVideo *out_videos,
                                            unsigned int capacity,
                                            unsigned int *out_count);

/*
 * Obtiene el siguiente lote de videos (y Shorts en cache) para scroll infinito en Inicio,
 * usando el token de continuacion de `FEwhat_to_watch` (TV OAuth) o consultas regionales.
 */
InnerTubeStatus innertube_fetch_more_home(AuthSession *session,
                                          const char *hl,
                                          const char *gl,
                                          YoutubeVideo *out_videos,
                                          unsigned int capacity,
                                          unsigned int *out_count);

/* Reinicia el estado de continuacion y cache de Shorts (al iniciar/cerrar sesion). */
void innertube_reset_shorts_feed(void);
void innertube_shutdown(void);
void innertube_register_cancel_flag(volatile int *cancel_flag);
void innertube_unregister_cancel_flag(void);
void innertube_invalidate_stream_cache(void);
void innertube_prewarm_visitor_data(void);

/*
 * Consulta https://www.youtube.com/youtubei/v1/next para obtener el canal autor del video/Short,
 * su avatar (imagen de perfil) y la lista de comentarios reales desde InnerTube, liberando toda
 * la memoria JSON al instante.
 */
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
                                       unsigned int *out_count);

/* Devuelve la informacion breve del canal del ultimo /next (ID, nombre, @handle, suscriptores, avatar, contadores reales). */
void innertube_get_last_video_channel(YoutubeChannelBrief *out);

/* Devuelve los detalles (titulo, autor, duracion, vistas) capturados del ultimo /player directo */
int innertube_get_last_player_details(const char *video_id,
                                      char *out_title, size_t title_sz,
                                      char *out_author, size_t author_sz,
                                      unsigned int *out_duration,
                                      unsigned long *out_views);

/* Obtiene nombre y URL de foto de perfil de la cuenta Google/YouTube autenticada */
InnerTubeStatus innertube_get_account_profile(AuthSession *session,
                                              const char *hl,
                                              const char *gl,
                                              char *out_name,
                                              size_t name_sz,
                                              char *out_avatar_url,
                                              size_t avatar_sz);

/*
 * Carga la pagina completa de un canal de YouTube desde InnerTube:
 * cabecera (banner, avatar, nombre, @handle, suscriptores, descripcion),
 * directos activos, videos normales, publicaciones (comunidad) y Shorts.
 */
InnerTubeStatus innertube_fetch_channel(AuthSession *session,
                                        const char *channel_id,
                                        const char *channel_name,
                                        const char *hl,
                                        const char *gl,
                                        YoutubeChannelPage *out_page);

/*
 * Marca un video o Short como visto localmente (persistido en ux0:data/vitatube/watched_ids.txt)
 * para que no vuelva a aparecer repetido en el feed de Shorts ni en Inicio.
 */
void innertube_mark_video_watched(const char *video_id);
int innertube_is_video_watched(const char *video_id);
void innertube_flush_watched_ids(void);

/*
 * Sesion de seguimiento de historial en tiempo real (videostatsPlaybackUrl + videostatsWatchtimeUrl).
 * Permite reportar a Google el tiempo exacto visto y diferenciar Shorts (reel_item_watch / el=shortspage)
 * de videos normales (el=detailpage).
 */
typedef struct {
    char video_id[32];
    char cpn[20];
    char ei[128];
    char vm[512];
    char of[128];
    char title[128];
    char author[96];
    char ptracking_url[1536];
    char playback_url[1536];
    char watchtime_url[1536];
    unsigned int length_sec;
    unsigned long view_count;
    int is_short;
    int is_live;
    int auth_verified;
    int valid;
    int playback_sent;
    unsigned int last_reported_sec;
} InnerTubeWatchSession;

InnerTubeStatus innertube_watch_init(AuthSession *session,
                                     const char *video_id,
                                     int is_short,
                                     const char *hl,
                                     const char *gl,
                                     InnerTubeWatchSession *out_ws);

void innertube_watch_ping(AuthSession *session,
                          InnerTubeWatchSession *ws,
                          unsigned int start_sec,
                          unsigned int end_sec,
                          int is_final);

/*
 * Notifica a los servidores de Google/YouTube (InnerTube /player + videostatsPlaybackUrl)
 * con el token OAuth 2.0 del usuario que el video/Short fue reproducido, para que quede
 * registrado en el historial de reproduccion de su cuenta de Google.
 */
InnerTubeStatus innertube_report_watch(AuthSession *session,
                                       const char *video_id,
                                       const char *hl,
                                       const char *gl);

/*
 * Extraccion directa en consola desde /youtubei/v1/player (ANDROID / IOS / ANDROID_VR / VISIONOS):
 * - Para directos en vivo: devuelve hlsManifestUrl (.m3u8) en out_url y deja out_audio_url vacio.
 * - Para videos/Shorts: soporta tanto MP4 progresivo (out_audio_url vacio) como Adaptive DASH
 *   (video H.264 360p/480p/720p en out_url + pista de audio AAC original en out_audio_url).
 */
InnerTubeStatus innertube_extract_direct_stream(AuthSession *session,
                                                const char *video_id,
                                                unsigned int max_quality,
                                                const char *hl,
                                                const char *gl,
                                                char *out_url,
                                                size_t out_size,
                                                char *out_audio_url,
                                                size_t audio_size);

/* Subtitulos (captionTracks extraidos de /player + descarga/parseo WebVTT/XML) */
void innertube_clear_caption_tracks(void);
int innertube_get_caption_tracks(YoutubeCaptionTrack *out, int max_count);
int innertube_fetch_subtitles(const char *base_url,
                              YoutubeSubtitleCue *out_cues,
                              unsigned int max_cues);

#ifdef __cplusplus
}
#endif

#endif /* VITATUBE_INNERTUBE_H */
