/*
 * CTD Relay pairing over obs-websocket (vendor "ctd"), for CTD OBS Web on a headless CTD OBS Server (CTD OBS F7,
 * ctd-obs docs/ctd/headless.md): the same steps as the CTD Relay dock. No token ever leaves the plugin.
 */

#pragma once

#include <obs-data.h>

#include <stdbool.h>

typedef void (*ws_relay_request_fn)(obs_data_t *request, obs_data_t *response, void *param);

/* Registers GetRelayStatus, SetRelayServer, StartRelayPairing, DisconnectRelay, SetRelayProfile, and supervised
 * mode's SendStreamToRelay and GetSupervisedState (supervised.h), with reg. */
bool ws_relay_register(bool (*reg)(const char *type, ws_relay_request_fn fn));
