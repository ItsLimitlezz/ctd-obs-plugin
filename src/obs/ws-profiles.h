/*
 * Profiles and scene collections over obs-websocket (vendor "ctd"), for CTD OBS Web's Profile and Scene Collection
 * menus (CTD OBS F7). obs-websocket 5 can list, create, switch and remove profiles, and list, create and switch scene
 * collections. These requests fill in the rest of OBS's menus; docs/api.md, "Profiles and scene collections":
 *
 *   RenameProfile, DuplicateProfile, DeleteProfile, ExportProfile, ImportProfile,
 *   RenameSceneCollection, DuplicateSceneCollection, DeleteSceneCollection, ExportSceneCollection,
 *   ImportSceneCollection
 *
 * Each one runs on OBS's UI thread, where OBS's frontend does the same work, and is refused while OBS is streaming,
 * recording, running the replay buffer or the virtual camera if it would switch profile or collection, even for a
 * moment. Renaming and deleting a scene collection needs CTD OBS's frontend hooks (proc "ctd_scene_collection_rename"
 * and "ctd_scene_collection_remove"): OBS's frontend API has no call for them.
 */

#pragma once

#include <obs-data.h>

#include <stdbool.h>

typedef void (*ws_profiles_request_fn)(obs_data_t *request, obs_data_t *response, void *param);

bool ws_profiles_register(bool (*reg)(const char *type, ws_profiles_request_fn fn));
