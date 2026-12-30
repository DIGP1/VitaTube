#ifndef YOUTUBE_H
#define YOUTUBE_H

#include "http.h"
#include "stream_api.h"
#include "../auth/auth.h"

typedef struct YoutubeVideo {
    char id[32];
    char title[128];
    char thumbnail[512];
    char channel[96];
    char published[48];
    unsigned int duration;
    unsigned long views;
    unsigned short is_live;
    unsigned short is_channel;
} YoutubeVideo;

typedef struct YoutubeComment {
    char author[64];
    char text[256];
    char likes[24];
} YoutubeComment;

#define YOUTUBE_MAX_CAPTION_TRACKS 48
#define YOUTUBE_MAX_SUBTITLE_CUES  1500

typedef struct YoutubeCaptionTrack {
    char lang[24];
    char label[64];
    char base_url[1536];
    int is_auto;
    int is_translatable;
} YoutubeCaptionTrack;

typedef struct YoutubeSubtitleCue {
    unsigned int start_ms;
    unsigned int end_ms;
    char text[192];
} YoutubeSubtitleCue;

typedef struct YoutubeChannelBrief {
    char channel_id[48];
    char name[96];
    char handle[64];
    char subscribers[64];
    char avatar_url[512];
    char comment_count_text[24];
    char like_count_text[24];
} YoutubeChannelBrief;

typedef struct YoutubeChannelPost {
    char id[48];
    char text[384];
    char published[48];
    char likes[24];
    char comments[24];
    char image_url[512];
    int image_count;
} YoutubeChannelPost;

#define CHANNEL_MAX_LIVE   4
#define CHANNEL_MAX_VIDEOS 30
#define CHANNEL_MAX_POSTS  12
#define CHANNEL_MAX_SHORTS 15

typedef struct YoutubeChannelPage {
    char channel_id[48];
    char name[96];
    char handle[64];
    char subscribers[64];
    char description[512];
    char avatar_url[512];
    char banner_url[512];

    YoutubeVideo live_videos[CHANNEL_MAX_LIVE];
    unsigned int live_count;

    YoutubeVideo videos[CHANNEL_MAX_VIDEOS];
    unsigned int video_count;

    YoutubeChannelPost posts[CHANNEL_MAX_POSTS];
    unsigned int post_count;

    YoutubeVideo shorts[CHANNEL_MAX_SHORTS];
    unsigned int shorts_count;
} YoutubeChannelPage;

int youtube_init(void);
void youtube_shutdown(void);

/* OAuth 2.0 Device Flow (Google / YouTube TV) */
AuthSession *youtube_auth_session(void);
int youtube_oauth_start(AuthDeviceCode *out_code);
int youtube_oauth_poll(const AuthDeviceCode *code, volatile int *cancel_flag);

int youtube_login(const char *username, const char *password);
int youtube_register(const char *username, const char *password);
int youtube_is_logged_in(void);
void youtube_logout(void);

/* Consultas a InnerTube (Home, Shorts, Tendencias, Suscripciones, Busqueda) */
int youtube_home(YoutubeVideo *videos, unsigned int capacity);
int youtube_more_home(YoutubeVideo *videos, unsigned int capacity);
int youtube_shorts(YoutubeVideo *videos, unsigned int capacity);
int youtube_more_shorts(YoutubeVideo *videos, unsigned int capacity);
int youtube_trending(YoutubeVideo *videos, unsigned int capacity);
int youtube_subscriptions(YoutubeVideo *videos, unsigned int capacity);
int youtube_search_videos(const char *query, YoutubeVideo *videos, unsigned int capacity);
int youtube_search_shorts(const char *query, YoutubeVideo *videos, unsigned int capacity);

/* Interacciones de canal, likes y comentarios (InnerTube + persistencia local) */
int youtube_is_channel_subscribed(const char *channel);
int youtube_toggle_channel_subscription(const char *channel);
int youtube_has_subscriptions(void);
int youtube_get_video_rating(const char *video_id);
void youtube_set_video_rating(const char *video_id, int rating);
int youtube_get_comments(const char *video_id,
                         char *out_channel, unsigned int channel_sz,
                         char *out_avatar_url, unsigned int avatar_sz,
                         YoutubeComment *out_comments, unsigned int max_comments);
void youtube_get_last_video_channel(YoutubeChannelBrief *out);
int youtube_get_last_player_details(const char *video_id,
                                    char *out_title, unsigned int title_sz,
                                    char *out_author, unsigned int author_sz,
                                    unsigned int *out_duration,
                                    unsigned long *out_views);
int youtube_fetch_account_profile(char *out_name, unsigned int name_sz,
                                  char *out_avatar_url, unsigned int avatar_sz);
int youtube_get_channel_page(const char *channel_id, const char *channel_name,
                             YoutubeChannelPage *out_page);
void youtube_mark_video_watched(const char *video_id);
int youtube_is_video_watched(const char *video_id);
void youtube_flush_persistence(void);
void youtube_report_watch(const char *video_id);

void youtube_clear_caption_tracks(void);
int youtube_get_caption_tracks(YoutubeCaptionTrack *out, int max_count);
int youtube_fetch_subtitles(const char *base_url,
                            YoutubeSubtitleCue *out_cues,
                            unsigned int max_cues);

int youtube_search(const char *query, char *response, unsigned int size);
int youtube_suggestions(const char *query, char suggestions[][64], unsigned int max_count);
int youtube_streams(const char *video_id, char *response, unsigned int size);
int youtube_select_stream(const char *json, char *url, unsigned int size,
                          unsigned int *quality);
int youtube_get_stream_url(const char *video_id, char *url, unsigned int size);
int youtube_get_stream_urls(const char *video_id,
                            char *video_url, unsigned int video_size,
                            char *audio_url, unsigned int audio_size);
int youtube_get_direct_stream_url(const char *video_id, char *url, unsigned int size);
int youtube_get_vps_stream_url(const char *video_id, char *url, unsigned int size);
int youtube_parse_videos(const char *json, YoutubeVideo *videos,
                         unsigned int capacity);
int youtube_download_thumbnail(const YoutubeVideo *video, void *buffer,
                               unsigned int size);
int youtube_download_thumbnail_ex(const YoutubeVideo *video, void *buffer,
                                  unsigned int size, volatile int *cancel_flag);
void youtube_ensure_region_detected(void);
const char *youtube_region(void);
const char *youtube_username(void);
unsigned int youtube_max_quality(void);
void youtube_set_max_quality(unsigned int quality);
unsigned int youtube_preferred_fps(void);
void youtube_set_preferred_fps(unsigned int fps);
const char *youtube_quality_label(void);
void youtube_cycle_quality(void);
int youtube_autoplay(void);
void youtube_toggle_autoplay(void);
void youtube_save_config(void);

#endif
