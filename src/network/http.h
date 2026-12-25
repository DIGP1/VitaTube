#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>
#include <stdint.h>

#define HTTP_RESPONSE_MAX 65536
#define HTTP_MAX_QUALITIES 12
#define HTTP_MAX_AUDIO_TRACKS 48

typedef struct HttpQualityOption {
    unsigned int height; /* 144, 240, 360, 480, 720 */
    unsigned int fps;    /* 30 o 60 */
    char label[24];      /* "144p", "240p", "360p", "480p", "720p", "720p 60fps" */
} HttpQualityOption;

typedef struct HttpAudioTrackOption {
    char id[64];         /* clave unica: "lang|label" */
    char lang[24];       /* codigo ISO: "es-419", "en", "ja", ... */
    char label[64];      /* nombre visible: "Spanish (Latin America)", "English original" */
    int is_default;
    int is_original;
} HttpAudioTrackOption;

int http_init(void);
void http_shutdown(void);
int http_get(const char *url, char *response, unsigned int response_size);
int http_get_auth(const char *url, const char *token, char *response,
                  unsigned int response_size);
int http_post_json(const char *url, const char *body, const char *token,
                   char *response, unsigned int response_size);
int http_get_binary(const char *url, void *response, unsigned int response_size);
int http_get_binary_ex(const char *url, void *response, unsigned int response_size,
                       volatile int *cancel_flag);
void http_apply_curl_fast_opts(void *curl_handle);
void http_invalidate_hls_manifest_cache(void);
void http_set_preferred_quality(unsigned int max_quality);
void http_set_preferred_fps(unsigned int max_fps);
unsigned int http_get_preferred_fps(void);
int http_get_available_qualities(HttpQualityOption *out, int max_count);
void http_clear_available_qualities(void);
int http_get_active_quality(unsigned int *out_height, unsigned int *out_fps);
void http_set_preferred_audio_track(const char *track_id);
const char *http_get_preferred_audio_track(void);
int http_get_available_audio_tracks(HttpAudioTrackOption *out, int max_count);
void http_clear_available_audio_tracks(void);
int http_get_active_audio_track(char *out_id, unsigned int id_sz,
                                char *out_label, unsigned int label_sz);
const char *http_lang_code_to_spanish(const char *lang);
int http_is_high_bitrate_stream(void);
int http_is_live_stream(void);
typedef size_t (*HttpStreamWriteFn)(void *userp, const void *data, size_t len, int is_live);

void http_set_stream_read_pos(volatile uint64_t *read_pos_ptr, volatile int *urgent_ptr);
int http_download_stream(const char *url, HttpStreamWriteFn write_fn, void *write_userp,
                         volatile int *stop_flag, volatile unsigned int *bytes_downloaded);
int http_download_file(const char *url, const char *dest_path, volatile int *stop_flag, volatile unsigned int *bytes_downloaded);

#endif
