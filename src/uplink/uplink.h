/*
 * The OBS uplink in CTD OBS (CTD Relay API §12.3, docs/obs-uplink.md): the plugin connects out to CTD Relay, and CTD
 * Live Mobile's OBS sessions come to OBS through that connection. Nothing is opened or forwarded on this computer, and
 * OBS's WebSocket password never leaves it. The CTD Relay client (multistream.c) says when it should run.
 */

#pragma once

#include "uplink-engine.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* obs_module_load (after curl_global_init) and obs_module_unload */
void obs_uplink_start(void);
void obs_uplink_stop(void);

/* What to connect, from the CTD Relay client's thread. access: bumped when the token's scopes change. enabled false
 * closes it. Values are copied; a call with the same values does nothing. */
void obs_uplink_set(const char *api_base, const char *token, const char *app_id, unsigned access, bool enabled);

/* Any thread. OFF when not started. */
void obs_uplink_status(struct ul_status *out);

#ifdef __cplusplus
}
#endif
