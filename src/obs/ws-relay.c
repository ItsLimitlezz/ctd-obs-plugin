/*
 * CTD Relay pairing over obs-websocket. See ws-relay.h and docs/api.md ("CTD Relay connection").
 */

#include "ws-relay.h"
#include "../multistream.h"
#include "../supervised-core.h"
#include "supervised.h"

#include <obs-module.h>

#include <string.h>

static const char *link_name(enum ms_link link)
{
	switch (link) {
	case MS_DISCONNECTED:
		return "disconnected";
	case MS_PAIRING:
		return "pairing";
	case MS_CONNECTED:
		return "connected";
	case MS_ERROR:
		return "error";
	}
	return "unknown";
}

/* only an http(s) link is passed on (the page opens it for the person approving) */
static const char *web_link(const char *url)
{
	if (url && (strncmp(url, "https://", 8) == 0 || strncmp(url, "http://", 7) == 0))
		return url;
	return "";
}

/* supervised mode: the connection is Relay Pro's; the requests that would change it answer this */
static bool refuse_managed(const char *type, obs_data_t *response)
{
	if (!ms_managed() || !sv_refused_when_managed(type))
		return false;
	obs_data_set_bool(response, "ok", false);
	obs_data_set_string(response, "error", SV_MANAGED_ERROR);
	return true;
}

static void get_relay_status(obs_data_t *request, obs_data_t *response, void *param)
{
	(void)request;
	(void)param;
	struct ms_snapshot s = {0};
	ms_snapshot_get(&s);
	obs_data_set_string(response, "link", link_name(s.link));
	obs_data_set_string(response, "message", s.message ? s.message : "");
	obs_data_set_string(response, "server", s.server ? s.server : "");
	const bool pairing = s.pairing_code && *s.pairing_code;
	obs_data_set_bool(response, "pairingPending", pairing);
	obs_data_set_string(response, "pairingCode", pairing ? s.pairing_code : "");
	obs_data_set_string(response, "approveUrl", pairing ? web_link(s.approve_url) : "");
	obs_data_set_string(response, "profileId", s.profile_id ? s.profile_id : "");
	obs_data_set_bool(response, "profileLocked", s.profile_locked);
	obs_data_set_bool(response, "managed", s.managed);
	obs_data_set_bool(response, "eventsLive", s.events_live);

	/* the profiles, with only what a picker needs */
	obs_data_array_t *profiles = obs_data_array_create();
	const size_t count = s.profiles ? obs_data_array_count(s.profiles) : 0;
	for (size_t i = 0; i < count; i++) {
		obs_data_t *p = obs_data_array_item(s.profiles, i);
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "id", obs_data_get_string(p, "id"));
		obs_data_set_string(item, "name", obs_data_get_string(p, "name"));
		obs_data_set_string(item, "status", obs_data_get_string(p, "status"));
		obs_data_set_int(item, "live", obs_data_get_int(p, "live"));
		obs_data_set_int(item, "destinations", obs_data_get_int(p, "destinations"));
		obs_data_array_push_back(profiles, item);
		obs_data_release(item);
		obs_data_release(p);
	}
	obs_data_set_array(response, "profiles", profiles);
	obs_data_array_release(profiles);
	ms_snapshot_free(&s);
}

static void set_relay_server(obs_data_t *request, obs_data_t *response, void *param)
{
	(void)param;
	if (refuse_managed("SetRelayServer", response))
		return;
	const char *server = obs_data_get_string(request, "server");
	if (!server || !*server || strlen(server) > 512) {
		obs_data_set_bool(response, "ok", false);
		obs_data_set_string(response, "error", "server is missing");
		return;
	}
	ms_set_server(server);
	obs_data_set_bool(response, "ok", true);
}

static void start_relay_pairing(obs_data_t *request, obs_data_t *response, void *param)
{
	(void)request;
	(void)param;
	if (refuse_managed("StartRelayPairing", response))
		return;
	struct ms_snapshot s = {0};
	ms_snapshot_get(&s);
	const bool has_server = s.server && *s.server;
	ms_snapshot_free(&s);
	if (!has_server) {
		/* there is no default server: pairing without one would wait forever (as in the dock) */
		obs_data_set_bool(response, "ok", false);
		obs_data_set_string(response, "error", "set CTD Relay's address first");
		return;
	}
	ms_start_pairing();
	obs_data_set_bool(response, "ok", true);
}

static void disconnect_relay(obs_data_t *request, obs_data_t *response, void *param)
{
	(void)request;
	(void)param;
	if (refuse_managed("DisconnectRelay", response))
		return;
	ms_disconnect();
	obs_data_set_bool(response, "ok", true);
}

static void set_relay_profile(obs_data_t *request, obs_data_t *response, void *param)
{
	(void)param;
	if (refuse_managed("SetRelayProfile", response))
		return;
	const char *id = obs_data_get_string(request, "profileId");
	struct ms_snapshot s = {0};
	ms_snapshot_get(&s);
	bool known = false;
	const size_t count = s.profiles ? obs_data_array_count(s.profiles) : 0;
	for (size_t i = 0; i < count && id && *id; i++) {
		obs_data_t *p = obs_data_array_item(s.profiles, i);
		known = strcmp(obs_data_get_string(p, "id"), id) == 0;
		obs_data_release(p);
		if (known)
			break;
	}
	const bool locked = s.profile_locked;
	const bool connected = s.link == MS_CONNECTED;
	ms_snapshot_free(&s);
	if (!connected || locked || !known) {
		obs_data_set_bool(response, "ok", false);
		obs_data_set_string(response, "error",
				    !connected ? "not connected to CTD Relay"
				    : locked   ? "this pairing is limited to one profile"
					       : "no such profile");
		return;
	}
	ms_set_profile(id);
	obs_data_set_bool(response, "ok", true);
}

bool ws_relay_register(bool (*reg)(const char *type, ws_relay_request_fn fn))
{
	return reg("GetRelayStatus", get_relay_status) && reg("SetRelayServer", set_relay_server) &&
	       reg("StartRelayPairing", start_relay_pairing) && reg("DisconnectRelay", disconnect_relay) &&
	       reg("SetRelayProfile", set_relay_profile) && reg("SendStreamToRelay", supervised_ws_send_stream) &&
	       reg("GetSupervisedState", supervised_ws_state);
}
