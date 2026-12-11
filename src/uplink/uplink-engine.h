/*
 * The OBS uplink's connection (CTD Relay API §12.3, docs/obs-uplink.md): keeps one WebSocket open from this computer
 * to CTD Relay, and for each obs-websocket session Relay opens on it, one WebSocket to OBS on 127.0.0.1. libcurl
 * (CONNECT_ONLY) for the bytes, ws-core.c for the framing, uplink-core.c for the rules. No libobs, so the end-to-end
 * test (test/uplink/e2e) runs it against a stand-in Relay and a stand-in OBS.
 *
 * One thread: ul_engine_run blocks until ul_engine_stop. ul_engine_set and ul_engine_status may be called from any
 * thread. Needs curl_global_init() once per process first.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum ul_state {
	UL_STATE_OFF,        /* not asked to run (sharing off, not paired, a CTD Relay without uplinks) */
	UL_STATE_CONNECTING, /* opening the WebSocket, or waiting for Relay's welcome */
	UL_STATE_CONNECTED,  /* welcome received: Relay reaches OBS through it */
	UL_STATE_WAITING,    /* lost or refused; reconnecting after a backoff */
	UL_STATE_STOPPED,    /* won't reconnect until the settings change: see stop */
};

enum ul_stop {
	UL_STOP_NONE,
	UL_STOP_REVOKED,   /* 401: pair again */
	UL_STOP_NO_SCOPE,  /* 403: the token lacks obs:write */
	UL_STOP_APP_OWNED, /* 409: another token owns the app id */
	UL_STOP_DUPLICATE, /* 4300: another connection for this app id took over (a second copy of the plugin) */
};

struct ul_status {
	enum ul_state state;
	enum ul_stop stop;
	int sessions;      /* obs-websocket sessions open through it now */
	bool register_app; /* Relay said the app isn't registered (404, 4301): PUT /apps/{appId} soon */
	char detail[160];  /* the last problem, for the log and the dock (never a secret) */
};

struct ul_callbacks {
	void *opaque;
	/* OBS's WebSocket server settings, read fresh for every session: false when it is off. password receives the
	 * password (empty when OBS asks for none); it is wiped after use. Any thread (the engine's). */
	bool (*obs_settings)(void *opaque, int *port, char *password, size_t password_size);
	/* level: 0 info, 1 warning. Never given a secret. */
	void (*log)(void *opaque, int level, const char *message);
	/* the status changed */
	void (*changed)(void *opaque, const struct ul_status *status);
};

struct ul_engine;

/* plugin_version and obs_version go into the hello */
struct ul_engine *ul_engine_create(const struct ul_callbacks *callbacks, const char *plugin_version,
				   const char *obs_version);
void ul_engine_destroy(struct ul_engine *engine);

/*
 * What to connect: api_base is the CTD Relay API base ("https://relay.example.com/api/v1"), token the plugin's bearer
 * token, app_id its registered app id, access a count the caller bumps when the token's scopes change (so a stop for a
 * missing scope is lifted once the scope is granted to the same token). enabled false (or any of them NULL/empty)
 * closes the uplink and keeps it closed. A change of any value reconnects (and lifts a stop). The values are copied.
 */
void ul_engine_set(struct ul_engine *engine, const char *api_base, const char *token, const char *app_id,
		   unsigned access, bool enabled);

/* Runs until ul_engine_stop; closes everything before it returns. */
void ul_engine_run(struct ul_engine *engine);
/* Asks ul_engine_run to return (within about a second). Any thread. */
void ul_engine_stop(struct ul_engine *engine);

void ul_engine_status(struct ul_engine *engine, struct ul_status *out);

/* for tests: shortens the timeouts and backoffs by this factor (1 = as specified) */
void ul_engine_set_time_scale(struct ul_engine *engine, double scale);

#ifdef __cplusplus
}
#endif
