/*
 * Properties dialogs and file pickers over obs-websocket (vendor "ctd"), for CTD OBS Web (CTD OBS F7, ctd-obs
 * docs/ctd/headless.md). obs-websocket 5 gives a source's settings but not the Properties UI that describes them. These
 * requests give the web page what OBS's own Properties windows use, for inputs, filters, transitions, outputs,
 * encoders and stream services. They are documented in docs/api.md, "Properties schema".
 *
 *   GetPropertiesSchema, SetPropertiesSettings, PressPropertiesButton, GetKinds, ListDirectory, RevealStreamKey
 *
 * Secrets never leave in settings: password properties and stream keys read as PJ_MASK (props-json.h). Paths stay
 * inside the server's volumes: CTD_ALLOWED_DIRS, or /config, /recordings and /media, whichever exist.
 */

#pragma once

#include <obs-data.h>

#include <stdbool.h>

typedef void (*ws_props_request_fn)(obs_data_t *request, obs_data_t *response, void *param);

/* Registers the requests above with reg (ws-vendor.c's register_request) */
bool ws_props_register(bool (*reg)(const char *type, ws_props_request_fn fn));

/* Frees the Properties dialogs' edit snapshots (obs_module_unload, via ws_vendor_shutdown) */
void ws_props_shutdown(void);
