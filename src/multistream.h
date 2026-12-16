/*
 * CTD Relay client (SPEC section 5.5): the plugin's one connection for everything after OBS.
 *
 * Two threads, started with the module, do all the talking:
 * - the client thread: pairing (H18), the profile list (H19), the chosen profile's status, chat, ingest (H20) and
 *   overlays (H21), its registration on the hub with a heartbeat, messages to other apps such as CTD Overlay (H22), and
 *   the hub's shared timecode clock (API v1.3), and OBS's own events (feeds, outputs, scenes) sent to the hub for its
 *   other apps, such as CTD Live mobile (API v1.4);
 * - the events thread: one Server-Sent Events stream, GET /events?profile=<id>, resumed with Last-Event-ID, which keeps
 *   chat, feed bitrates, destinations and profiles current, and raises destination down/up alerts (H23, H24, H25).
 *
 * It never touches playback: the API being down, slow or refusing only changes what the dock shows (H26). The dock reads
 * a snapshot and asks for things with the ms_* calls; nothing here blocks the caller. Settings (server address, token,
 * chosen profile) live in the plugin's own config file, never in a scene collection, never logged.
 */

#pragma once

#include <obs-data.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* shown as a hint only: there is no default server, the user types CTD Relay's address */
#define MS_SERVER_EXAMPLE "nas.local:30080"

enum ms_link {
	MS_DISCONNECTED, /* no token */
	MS_PAIRING,      /* waiting for the user to approve the code in CTD Relay */
	MS_CONNECTED,    /* token accepted */
	MS_ERROR,        /* token refused, or the server can't be reached; see message */
};

/* Asking CTD Overlay for an overlay (H22) */
enum ms_overlay_request {
	MS_OVERLAY_IDLE,
	MS_OVERLAY_SENDING, /* finding CTD Overlay on the hub and sending overlay.create */
	MS_OVERLAY_WAITING, /* sent; waiting for its overlay.created reply */
	MS_OVERLAY_DONE,    /* replied with an overlay: see overlay_created */
	MS_OVERLAY_FAILED,  /* see overlay_message */
};

/* CTD Overlay's versions and template updates through CTD Relay (GET /profiles/{id}/overlay-summary) */
enum ms_summary {
	MS_SUMMARY_UNKNOWN,     /* not asked yet */
	MS_SUMMARY_OK,          /* overlay_summaries holds the answer (maybe no items: no CTD Overlay sent one) */
	MS_SUMMARY_UNSUPPORTED, /* this CTD Relay has no such route (older than the CTD Overlays dock) */
	MS_SUMMARY_NEED_SCOPE,  /* the token lacks apps:read: ask for it (ms_request_scopes) */
};

/* Sending OBS events to the hub (API v1.4) */
enum ms_events {
	MS_EVENTS_IDLE,        /* nothing sent yet */
	MS_EVENTS_OK,          /* the last batch was accepted */
	MS_EVENTS_NEED_SCOPE,  /* the token lacks obs:write: ask for it (ms_request_scopes) */
	MS_EVENTS_FAILING,     /* the last batch failed; it is retried */
	MS_EVENTS_UNSUPPORTED, /* this CTD Relay has no events endpoint (before API v1.4) */
};

/* Asking CTD Relay for more permissions on the token this OBS already holds (API v1.18, docs/API.md §9.3.1) */
enum ms_upgrade {
	MS_UPGRADE_IDLE,     /* nothing asked */
	MS_UPGRADE_ASKING,   /* sending the request */
	MS_UPGRADE_PENDING,  /* waiting for someone to approve it in CTD Relay (upgrade_approve_url) */
	MS_UPGRADE_APPROVED, /* the same token now has them */
	MS_UPGRADE_DENIED,   /* refused in CTD Relay: don't ask again by ourselves */
	MS_UPGRADE_EXPIRED,  /* not answered in 10 minutes, replaced, or CTD Relay restarted */
	MS_UPGRADE_FAILED,   /* couldn't ask (an older CTD Relay, or no answer); see upgrade_message */
};

struct ms_snapshot {
	enum ms_link link;
	char *message;       /* one line for the dock, e.g. "Connected" or "Can't reach nas.local:30080" */
	char *server;        /* the address as the user typed it */
	char *pairing_code;  /* while pairing */
	char *approve_url;   /* while pairing */
	char *profile_id;    /* the chosen profile, or empty */
	bool profile_locked; /* the token is limited to one profile: no choosing */
	/* Supervised mode (CTD_OBS_SUPERVISED=1, docs/supervised.md): Relay Pro gave the address and the token; nothing
	 * here can pair, disconnect, change the address or the profile */
	bool managed;
	bool events_live;           /* the event stream is connected */
	obs_data_array_t *profiles; /* GET /profiles items, kept current by profile.status / profiles.changed */
	obs_data_t *status;         /* GET /status for the chosen profile, kept current by the events */
	obs_data_array_t *overlays; /* GET /profiles/{id}/overlays items */
	/* GET /profiles/{id}/overlay-summary items: one per CTD Overlay server ({ appId, appName, appOnline, server,
	 * ui, templates, overlays }, docs/API.md §9.5), or NULL */
	obs_data_array_t *overlay_summaries;
	enum ms_summary overlay_summary_state;
	obs_data_t *ingest;       /* the last ingest asked for with ms_request_ingest, or NULL */
	uint64_t ingest_seq;      /* goes up each time a requested ingest arrives (or fails: ingest NULL) */
	obs_data_array_t *chat;   /* recent chat.message envelopes, oldest first, at most 500, moderation applied */
	uint64_t chat_seq;        /* goes up whenever chat changes */
	obs_data_array_t *alerts; /* recent alerts, newest last: {ts, level ("down", "up", "notice"), text} */
	uint64_t alerts_seq;
	/* The token may not read these (CTD Relay answered 403): whoever approved the pairing left the permission out, or
	 * the token is older than it. Pairing again (ms_start_pairing, the connection stays up meanwhile) asks for a
	 * token that has them. Chat needs chat:read (GET /chat and chat.* events; without it the event stream just
	 * carries no chat); status, viewers and profiles need status:read. */
	bool chat_need_scope;
	bool status_need_scope;
	enum ms_overlay_request overlay_request;
	char *overlay_message;       /* the outcome, for the dock */
	obs_data_t *overlay_created; /* the overlay CTD Overlay made (a resource: id, name, url, width, height, meta) */
	uint64_t overlay_seq;        /* goes up on every change of the request */
	enum ms_events events_state;
	long long events_sent;    /* events the hub accepted since OBS started */
	bool share_obs_websocket; /* API v1.6: OBS's WebSocket settings are shared with the hub (the user ticked it) */
	char *obs_websocket_message; /* the outcome of the last share, for the dock */
	/* API v1.21 (Relay Pro): this CTD Relay takes the OBS uplink (docs/obs-uplink.md): sharing then opens a connection
	 * out from this computer and never sends OBS's password. Its state: obs_uplink_status. */
	bool relay_has_uplink;
	/* the token's scopes as CTD Relay reports them (GET /api/v1/), comma-separated; empty while unknown (an older
	 * CTD Relay, or not asked yet): then only a 403 tells */
	char *scopes;
	enum ms_upgrade upgrade_state;
	char *upgrade_approve_url; /* while pending: where to approve (Settings → API in CTD Relay) */
	char *upgrade_adding;      /* while pending: the scopes being added, comma-separated */
	char *upgrade_message;     /* MS_UPGRADE_FAILED: why */
	/* Extra feeds ("guest feeds", docs/API.md §18) per profile, as GET /profiles/{id}/guest-feeds returns them:
	 * { "<profile id>": { maxSlots, maxViewers, guestFeeds: [ { slot, name, online, video, problem, … } ] } }.
	 * Every profile's list is refreshed every minute; the chosen profile's is kept current by its events. A profile
	 * missing here isn't known yet (or this CTD Relay has no extra feeds, before 0.2.90). NULL until the first. */
	obs_data_t *guest_feeds;
	/* Supervised mode: goes up when the outputs' and inputs' addresses should be asked for again (a new event stream,
	 * guest.feeds.changed, system.reset, a change of the chosen profile's status): Relay's events carry no address */
	uint64_t addresses_seq;
	uint64_t seq; /* goes up whenever anything changes */
};

/* The snapshot says the token holds scope. Unknown scopes (an older CTD Relay) count as held: the call will say. */
bool ms_snapshot_has_scope(const struct ms_snapshot *snapshot, const char *scope);

/* The hub's shared clock (GET /clock), synced NTP-style and run locally between samples. */
struct ms_clock {
	bool valid;             /* synced at least once; false while the server has no /clock */
	int64_t now_ms;         /* the hub's time now, Unix epoch ms */
	int64_t run_started_ms; /* when the profile's session went live (epoch ms), or 0 */
	double fps;             /* the timecode frame rate (the landscape feed's nominal fps) */
	int utc_offset_min;     /* the hub's local time zone */
	double delay_ms;        /* round trip of the sample in use: the sync is good to about half of it */
};

/* "HH:MM:SS:FF", non-drop-frame. wrap_day keeps hours below 24 (time of day); otherwise they keep counting (run time). */
void ms_timecode(int64_t ms, double fps, bool wrap_day, char *out, size_t size);

void ms_init(void);
void ms_shutdown(void);

/* A copy of the current state; free it with ms_snapshot_free. */
void ms_snapshot_get(struct ms_snapshot *out);
void ms_snapshot_free(struct ms_snapshot *snapshot);

/* Show Profiles sync (src/show/sync.c): copies of the API base URL (".../api/v1"), the token and the chosen profile
 * (NULL when none), all freed with bfree. False (all NULL) unless connected with a token CTD Relay accepted. The token
 * is never logged or shown. */
bool ms_show_access(char **api_base, char **token, char **profile_id);

/* The same for anything else that calls CTD Relay itself (the CTD Relay Feed source). */
bool ms_api_access(char **api_base, char **token, char **profile_id);
/* Goes up whenever the token or its scopes change (connected, paired again, an upgrade approved): a cheap check for
 * callers that keep their own connection, such as the CTD Relay Feed source's player. */
long ms_access_generation(void);

/* Supervised mode: the connection is Relay Pro's (docs/supervised.md). Fixed for OBS's whole run. */
bool ms_managed(void);

/* The feed's rtspReadUrl in Relay's listing, when Relay Pro's media lane offers one (docs/relay-feed.md): feed is
 * "landscape", "vertical" or "guest/<slot>". Extra feeds come from GET /profiles/{id}/guest-feeds (every profile), the
 * main feeds from GET /status (the chosen profile only). Only rtsp:// to 127.0.0.1 or [::1]. NULL when there is none
 * (bfree it otherwise). It holds a read password: never log it. */
char *ms_feed_rtsp_read_url(const char *profile_id, const char *feed);

/* API v1.18 (§9.3.1): asks CTD Relay to add scopes (comma-separated, e.g. "feeds:watch") to the token this OBS holds,
 * with reason shown to whoever approves (may be NULL). No new code, no new token: once approved, the same token works
 * with them, and the event stream reconnects to receive what they add. One request at a time: a new one replaces it.
 * The outcome is in the snapshot (upgrade_state). Without a connection it does nothing. */
void ms_request_scopes(const char *scopes, const char *reason);

/* "nas.local:30080", "http://192.0.2.10:30080" or a full ".../api/v1" URL. Changing it disconnects. */
void ms_set_server(const char *server);
/* Asks CTD Relay for a pairing code (H18). While a token is held it stays in use until the new pairing is approved
 * (a fresh pairing replaces the token; for more permissions on the same token use ms_request_scopes instead): the
 * snapshot's pairing_code and approve_url are set while one is pending, also
 * when link has gone back to MS_CONNECTED. */
void ms_start_pairing(void);
/* Forgets the token. */
void ms_disconnect(void);
/* "This OBS goes to profile X" (H19). */
void ms_set_profile(const char *profile_id);
/* Fetches the chosen profile's ingest (stream server and keys); it arrives in the snapshot (ingest_seq). */
void ms_request_ingest(void);
/* Asks the profile's CTD Overlay for a new overlay (overlay.create); the outcome arrives in the snapshot. */
void ms_request_overlay(const char *template_id, const char *canvas);
/* Refreshes everything now instead of at the next poll. */
/* The OBS uplink's state changed (any thread); register_app: CTD Relay doesn't know this app id, register it again. */
void ms_uplink_changed(bool register_app);
void ms_refresh(void);
/* The shared clock as of now. Cheap: meant for a readout that redraws every frame. */
void ms_clock_get(struct ms_clock *out);
/* API v1.6: shares OBS's WebSocket settings (password included) with CTD Relay, so CTD Live mobile can control OBS
 * through it; off revokes them. Saved with the connection. */
void ms_set_share_obs_websocket(bool on);
/* Any thread: queues one OBS event for the hub (obs.feed.state, obs.feed.stats, obs.output, obs.scene), stamped
 * with the hub's clock. data is copied. Dropped quietly while not connected or without the obs:write scope. */
void ms_post_event(const char *type, obs_data_t *data);

/* ---- CTD Relay feed timing (API §19, v1.18; F6 docs/timecode-sync.md): read-only ---- */

struct relay_timing; /* src/sync/sync-plan.h */

enum ms_timing_status {
	MS_TIMING_IDLE,          /* nobody asked, or not read yet */
	MS_TIMING_OK,            /* the last read worked */
	MS_TIMING_NOT_CONNECTED, /* not paired, or no profile chosen */
	MS_TIMING_OLD_RELAY,     /* 404: a CTD Relay before API 1.18 */
	MS_TIMING_NO_SCOPE,      /* 403 missing_scope (status:read) */
	MS_TIMING_FAILED,        /* no answer, or one that isn't feed timing */
};

/* who wants feed timing: the Feeds dock's sync panel, or the sync groups (a member plays a Relay feed). The profile is
 * read every 2 s while anyone wants it; asking is what makes Relay measure (§19.1), so nothing is asked otherwise. */
#define MS_TIMING_WANT_DOCK 1u
#define MS_TIMING_WANT_SYNC 2u
void ms_set_timing_interest(unsigned who, bool on);
/* The last read (out may be NULL), its status and the profile it is for (profile_id may be NULL). Returns a counter
 * that goes up with every read, so callers can skip copying when nothing changed. */
uint64_t ms_feed_timing(struct relay_timing *out, enum ms_timing_status *status, char *profile_id, size_t size);

#ifdef __cplusplus
}
#endif
