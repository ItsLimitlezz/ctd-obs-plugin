/*
 * The obs-websocket vendor "ctd" (SPEC I1 to I3).
 *
 * Requests (CallVendorRequest, vendorName "ctd"): GetServers, GetStreams {serverId?}, GetFeeds, GetFeed {sourceName},
 * ReconnectFeed {sourceName}, GetIssues, KeepScenesLive {clientId, scenes, leaseSeconds?}, ReleaseScenesLive {clientId},
 * GetKeepScenesLive (src/obs/keep-live.h). Events (VendorEvent): FeedStateChanged {sourceName, path, state, previous},
 * IssueRaised and IssueCleared {id, rule, severity, source, serverId, path, title, cause, firstSeen}, ProgramSceneChanged and
 * OutputStateChanged (src/obs/obs-watch.c). docs/api.md has them all.
 */

#pragma once

#include <obs-data.h>

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* After every module has loaded (obs_module_post_load), so obs-websocket is there to register with. */
void ws_vendor_register(void);
/* obs_module_unload. Events stop going to obs-websocket at OBS's exit already (it unloads before this module). */
void ws_vendor_shutdown(void);
/* Any thread. Does nothing without obs-websocket, or once OBS has started closing. */
void ws_vendor_emit(const char *event_type, obs_data_t *data);
/* The idx-th request registered under "ctd", or NULL past the last (for GetCapabilities) */
const char *ws_vendor_request_name(size_t idx);

#ifdef __cplusplus
}
#endif
