/*
 * The "CTD Relay Feed" source's rules, without libobs or FFmpeg, so they can be tested on their own
 * (test/relay-feed): which feed a source plays, the URL it asks CTD Relay for, what CTD Relay's answer means for the
 * person looking at the source, and how long to wait before asking again.
 *
 * A source plays one feed of one CTD Relay profile, as Low-Latency HLS (docs/API.md §10 and §18 in ctd-relay):
 * the profile's own Landscape or Vertical feed (what an OBS sends to that profile), or one of its extra feeds
 * ("guest feeds": a remote camera or a guest's laptop sending to Relay). Its settings name the feed as
 * "landscape", "vertical" or "guest/<slot>". The token never appears in a setting or a URL: it goes in the
 * Authorization header only.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum rf_feed_kind {
	RF_FEED_NONE,
	RF_FEED_LANDSCAPE,
	RF_FEED_VERTICAL,
	RF_FEED_GUEST, /* an extra feed: slot set */
};

struct rf_feed {
	enum rf_feed_kind kind;
	char slot[16]; /* RF_FEED_GUEST: the slot id, [a-z0-9]{1,15} (Relay's are 10 characters) */
};

/* "landscape", "vertical" or "guest/<slot>"; false (kind RF_FEED_NONE) for anything else */
bool rf_parse_feed(const char *setting, struct rf_feed *out);
/* the setting for a feed, the reverse of rf_parse_feed; empty for RF_FEED_NONE */
void rf_feed_setting(const struct rf_feed *feed, char *out, size_t size);
/* a profile id that may go into a URL path: [A-Za-z0-9_-], 1 to 64 characters */
bool rf_safe_profile_id(const char *id);

/* "<api_base>/profiles/<id>/feeds/<landscape|vertical>/live.m3u8" or ".../guest-feeds/<slot>/live.m3u8".
 * api_base is CTD Relay's ".../api/v1", without a trailing slash. False if anything is missing or unsafe. */
bool rf_live_url(const char *api_base, const char *profile_id, const struct rf_feed *feed, char *out, size_t size);

/*
 * SRT read path (optional, docs/relay-feed.md "SRT when Relay offers it"): when Relay's feed listing gives the feed an
 * `srtReadUrl` ("srt://host:port?streamid=read:...[&passphrase=...]"), the source plays it through the engine's SRT
 * mode, about a second sooner than HLS. HLS stays the fallback.
 */

/* Which transport this attempt uses: SRT for the first RF_SRT_TRIES attempts in a row; after that HLS and SRT take
 * turns (an HLS attempt is the one that can say why a feed doesn't play: offline, no permission, ...). A session that
 * played resets failures to 0, so the next one tries SRT first again. */
#define RF_SRT_TRIES 3
bool rf_use_srt(bool has_srt, unsigned failures);

/* Splits an srtReadUrl for the engine: url gets "srt://host:port" plus the query's harmless parameters (latency,
 * transtype, ...), never streamid or passphrase; options gets them as "streamid: <value>\r\n" and
 * "passphrase: <value>\r\n" lines (percent-decoded), which the engine hands to FFmpeg's srt protocol as options and
 * never logs. False (both empty) when it isn't an srt:// URL with a host and a streamid, or doesn't fit. */
bool rf_srt_split(const char *srt_read_url, char *url, size_t url_size, char *options, size_t options_size);

/* What the source shows. The order matters to nobody; the names are logged. */
enum rf_state {
	RF_STATE_IDLE,              /* no profile or feed chosen */
	RF_STATE_NOT_CONNECTED,     /* CTD OBS isn't connected to CTD Relay (or is pairing) */
	RF_STATE_CONNECTING,        /* asking, or the player is starting */
	RF_STATE_LIVE,              /* pictures and sound arriving */
	RF_STATE_RECONNECTING,      /* it was live, the stream ended; asking again */
	RF_STATE_NEED_VIDEO,        /* 403 missing_scope: the connection may not watch feeds (feeds:watch) */
	RF_STATE_OFFLINE,           /* 404 feed_offline: nothing is being sent on this feed right now */
	RF_STATE_CODEC,             /* 409 feed_codec: HEVC or AV1, which Relay can't pass on as HLS */
	RF_STATE_FULL,              /* 429 viewer_cap: the feed has as many players as Relay allows */
	RF_STATE_WATCH_OFF,         /* 503 live_off: watching feeds is turned off on this Relay */
	RF_STATE_UNKNOWN_FEED,      /* 404 unknown_guest_feed / unknown_profile: removed, or a typo */
	RF_STATE_PROFILE_FORBIDDEN, /* 403 profile_forbidden: the connection is limited to another profile */
	RF_STATE_TOKEN_REFUSED,     /* 401: Relay doesn't know this OBS's token any more */
	RF_STATE_UNSUPPORTED,       /* 404 not_found: a Relay older than the route (before 0.2.80 / 0.2.90) */
	RF_STATE_UNREACHABLE,       /* no answer, 5xx, TLS refused, rate limited */
	RF_STATE_COUNT,
};

/* What an answer to "GET live.m3u8" means. http_code 0: nothing answered. code: the problem document's code, or
 * NULL/empty. 2xx is RF_STATE_CONNECTING (go ahead and play). */
enum rf_state rf_classify(long http_code, const char *code);

/* How long to wait before asking again, in ms: bounded (never under 500 ms, never over 60 s), growing with the
 * failures in a row where retrying sooner can't help, and at least Retry-After when Relay sent one. */
int rf_wait_ms(enum rf_state state, unsigned failures, int retry_after_s);

/* The state can only change by someone doing something (approve a permission, change the feed, update Relay):
 * the source asks rarely and says what to do. */
bool rf_needs_person(enum rf_state state);

/* The card's title: capitals, digits and the loss card font's punctuation only ('*' is a middle dot). */
const char *rf_card_title(enum rf_state state);
/* The locale key of the one-line explanation (data/locale/en-US.ini, "RelayFeed.State.*") */
const char *rf_state_text_key(enum rf_state state);
/* For the log: "live", "need-video", ... */
const char *rf_state_name(enum rf_state state);

/*
 * The feedback loop: a profile's own Landscape (or Vertical) feed is what this OBS sends to that profile, so playing
 * it inside the canvas that feeds it puts the program inside itself, a second or two late, over and over.
 * sends_profile_id is the profile this OBS sends to (empty: none chosen). canvas is "landscape" or "vertical": the
 * canvas the scene belongs to. Extra feeds never loop.
 */
bool rf_is_feedback(const char *feed_profile_id, const struct rf_feed *feed, const char *sends_profile_id,
		    const char *canvas);

#ifdef __cplusplus
}
#endif
