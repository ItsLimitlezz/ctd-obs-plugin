/*
 * The rest of OBS that obs-websocket 5 can't reach, over the vendor "ctd", for CTD OBS Web (CTD OBS F7). docs/api.md,
 * "More of OBS (CTD OBS Web)":
 *
 *   GetCapabilities                       which "ctd" requests and CTD OBS frontend hooks this OBS has
 *   GetInputMono, SetInputMono            OBS's force-mono flag (event InputMonoChanged)
 *   GetSourceCaps                         a source's kind, display name and what it outputs
 *   GetSceneItemOptions, SetSceneItemOptions   show/hide transitions, scale filtering, blending method, colour tag
 *   GetSourceDeinterlace, SetSourceDeinterlace
 *   CreateGroup, UngroupSceneItem
 *   GetMissingFiles
 *   GetCurrentLog                         the newest log, secrets taken out
 *   GetGlobalConfig, SetGlobalConfig      an allowlist of OBS's user.ini (Settings ▸ General)
 *   ResetOutputs, SetSceneIndex, AddTransition, RemoveTransition, RenameTransition
 *                                         through CTD OBS frontend hooks: OBS's frontend API has no call for them
 */

#pragma once

#include <obs-data.h>

#include <stdbool.h>

typedef void (*ws_parity_request_fn)(obs_data_t *request, obs_data_t *response, void *param);

bool ws_parity_register(bool (*reg)(const char *type, ws_parity_request_fn fn));
