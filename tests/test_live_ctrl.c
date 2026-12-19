#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "live_control.h"

int main(void) {
    RtmpEndpoint ep;

    // YouTube official preset
    assert(live_resolve_endpoint(L_PLAT_YOUTUBE, "", &ep));
    assert(ep.use_tls && ep.port == 443);
    assert(strcmp(ep.host, "a.rtmps.youtube.com") == 0);
    assert(strcmp(ep.app, "live2") == 0);

    // Twitch global ingest preset
    assert(live_resolve_endpoint(L_PLAT_TWITCH, "", &ep));
    assert(ep.use_tls && ep.port == 443);
    assert(strcmp(ep.host, "ingest.global-contribute.live-video.net") == 0);
    assert(strcmp(ep.app, "app") == 0);

    // Kick custom RTMPS (full URL and bare host/app)
    assert(live_resolve_endpoint(L_PLAT_KICK, "rtmps://fa723fc1b171.global-contribute.live-video.net/app/", &ep));
    assert(ep.use_tls && ep.port == 443);
    assert(strcmp(ep.host, "fa723fc1b171.global-contribute.live-video.net") == 0);
    assert(strcmp(ep.app, "app") == 0);

    assert(live_resolve_endpoint(L_PLAT_KICK, "fa723fc1b171.global-contribute.live-video.net/app", &ep));
    assert(ep.use_tls && ep.port == 443 && strcmp(ep.app, "app") == 0);

    // Custom plain RTMP (LAN OBS / NGINX)
    assert(live_resolve_endpoint(L_PLAT_CUSTOM, "rtmp://192.168.0.10:1935/live", &ep));
    assert(!ep.use_tls && ep.port == 1935);
    assert(strcmp(ep.host, "192.168.0.10") == 0);
    assert(strcmp(ep.app, "live") == 0);

    // Multi-segment app path + default RTMP port
    assert(live_resolve_endpoint(L_PLAT_CUSTOM, "rtmp://192.168.0.10/live/sub/", &ep));
    assert(!ep.use_tls && ep.port == 1935 && strcmp(ep.app, "live/sub") == 0);

    // Invalid URL rejection
    assert(!rtmp_url_parse("http://example.com/live", &ep));
    assert(!rtmp_url_parse("rtmp://bad host/live", &ep));
    assert(!rtmp_url_parse("", &ep));

    // Stream key validation across platforms
    assert(key_valid("abcd-1234-efgh-5678-ijkl"));
    assert(key_valid("live_123456789_AbCdEfGhIjKlMnOpQrStUvWxYz"));
    assert(key_valid("sk_us-west-2_abc123.def_456?token=xyz&a=1"));
    assert(!key_valid("abc"));
    assert(!key_valid("bad key with spaces"));

    printf("All SwitchStudio live_control tests passed! (LiveRequest=%zu B, LiveReply=%zu B)\n",
           sizeof(LiveRequest), sizeof(LiveReply));
    return 0;
}
