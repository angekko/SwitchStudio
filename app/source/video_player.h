#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <SDL.h>

#include "ui_gfx.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VP_MAX_HIGHLIGHTS 64

typedef struct {
    int64_t      duration_ms;
    int          width;
    int          height;
    int          audio_tracks;
    int          fps;        // 30, 60 or 0 (unknown)
    SDL_Texture *thumb;      // 320x180 RGBA thumbnail (NULL if unavailable)
} VideoProbeInfo;

// Fast probe + decode first keyframe into a 320x180 GPU texture thumbnail.
// Safe on corrupt/empty/unfinalized MKV files (bounded packet read).
bool video_probe_thumbnail(SDL_Renderer *ren, const char *path, uint64_t file_size_bytes, VideoProbeInfo *out);

typedef struct VideoPlayer VideoPlayer;

VideoPlayer *video_player_open(SDL_Renderer *ren, const char *path, const char *display_title, uint64_t file_size_bytes, int fps); // fps from the probe, 0 = unknown
void         video_player_close(VideoPlayer *vp);

// Advances demux, H.264 decode, audio streaming, and A/V sync. Call once per frame!
void         video_player_update(VideoPlayer *vp);

// Renders fullscreen 16:9 video + sleek auto-hiding Cinema OSD
void         video_player_render(VideoPlayer *vp, UiGfx *g);

// Playback controls
void         video_player_toggle_pause(VideoPlayer *vp);
void         video_player_seek_ms(VideoPlayer *vp, int64_t target_ms);
void         video_player_seek_rel(VideoPlayer *vp, int64_t delta_ms);
void         video_player_toggle_audio_track(VideoPlayer *vp);
void         video_player_jump_highlight(VideoPlayer *vp, int dir); // -1 prev, +1 next
void         video_player_poke_osd(VideoPlayer *vp);

// Handle touchscreen tap/drag inside fullscreen player; returns true if user tapped Back button
bool         video_player_handle_touch(VideoPlayer *vp, int tx, int ty, bool just_down);

bool         video_player_is_paused(const VideoPlayer *vp);
int64_t      video_player_pos_ms(const VideoPlayer *vp);
int64_t      video_player_duration_ms(const VideoPlayer *vp);

#ifdef __cplusplus
}
#endif
