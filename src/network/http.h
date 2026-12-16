#ifndef HTTP_H
#define HTTP_H

#include <stdint.h>

#define HTTP_RESPONSE_MAX 65536
#define HTTP_MAX_QUALITIES 12

typedef struct HttpQualityOption {
    unsigned int height; /* 144, 240, 360, 480, 720 */
    unsigned int fps;    /* 30 o 60 */
    char label[24];      /* "144p", "240p", "360p", "480p", "720p", "720p 60fps" */
} HttpQualityOption;

int http_init(void);
void http_shutdown(void);
int http_get(const char *url, char *response, unsigned int response_size);
int http_get_auth(const char *url, const char *token, char *response,
                  unsigned int response_size);
int http_post_json(const char *url, const char *body, const char *token,
                   char *response, unsigned int response_size);
int http_get_binary(const char *url, void *response, unsigned int response_size);
void http_set_preferred_quality(unsigned int max_quality);
void http_set_preferred_fps(unsigned int max_fps);
unsigned int http_get_preferred_fps(void);
int http_get_available_qualities(HttpQualityOption *out, int max_count);
void http_clear_available_qualities(void);
int http_get_active_quality(unsigned int *out_height, unsigned int *out_fps);
int http_is_high_bitrate_stream(void);
void http_set_stream_read_pos(volatile uint64_t *read_pos_ptr, volatile int *urgent_ptr);
int http_download_file(const char *url, const char *dest_path, volatile int *stop_flag, volatile unsigned int *bytes_downloaded);

#endif
