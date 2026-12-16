/* Profiles and scene collections over obs-websocket: see ws-profiles.h, and docs/api.md. */

#include "ws-profiles.h"
#include "props-json.h"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/config-file.h>
#include <util/dstr.h>
#include <util/platform.h>

#include <string.h>

#define NAME_MAX_LEN 256
#define FILE_MAX_BYTES (4 * 1024 * 1024)
#define COLLECTION_MAX_BYTES (64 * 1024 * 1024)

/* What a profile export holds, and the only files an import writes */
static const char *const profile_files[] = {"basic.ini", "service.json", "streamEncoder.json", "recordEncoder.json"};
#define PROFILE_FILE_COUNT (sizeof(profile_files) / sizeof(profile_files[0]))

static void fail(obs_data_t *response, const char *error)
{
	obs_data_set_bool(response, "ok", false);
	obs_data_set_string(response, "error", error);
}

/* A profile or collection name: not empty or blank, not too long, no control characters */
static const char *valid_name(obs_data_t *request, const char *field)
{
	const char *name = obs_data_get_string(request, field);
	const size_t n = strlen(name);
	if (!n || n >= NAME_MAX_LEN)
		return NULL;
	bool blank = true;
	for (const unsigned char *c = (const unsigned char *)name; *c; c++) {
		if (*c < 0x20 || *c == 0x7f)
			return NULL;
		blank = blank && *c == ' ';
	}
	return blank ? NULL : name;
}

static bool in_list(char **list, const char *name)
{
	for (char **p = list; p && *p; p++)
		if (strcmp(*p, name) == 0)
			return true;
	return false;
}

static bool profile_exists(const char *name)
{
	char **list = obs_frontend_get_profiles();
	const bool found = in_list(list, name);
	bfree(list);
	return found;
}

static bool collection_exists(const char *name)
{
	char **list = obs_frontend_get_scene_collections();
	const bool found = in_list(list, name);
	bfree(list);
	return found;
}

static bool is_current_profile(const char *name)
{
	char *current = obs_frontend_get_current_profile();
	const bool same = current && strcmp(current, name) == 0;
	bfree(current);
	return same;
}

static bool is_current_collection(const char *name)
{
	char *current = obs_frontend_get_current_scene_collection();
	const bool same = current && strcmp(current, name) == 0;
	bfree(current);
	return same;
}

static bool outputs_busy(void)
{
	return obs_frontend_streaming_active() || obs_frontend_recording_active() ||
	       obs_frontend_replay_buffer_active() || obs_frontend_virtualcam_active();
}

#define BUSY_MESSAGE "stop streaming, recording, the replay buffer and the virtual camera first"

/* ------------------------------------------------------------ folders -- */

/* The folder holding the profiles (the current one's parent), with no trailing '/' */
static bool profiles_dir(struct dstr *out)
{
	char *current = obs_frontend_get_current_profile_path();
	if (!current)
		return false;
	dstr_copy(out, current);
	bfree(current);
	dstr_replace(out, "\\", "/");
	while (out->len && out->array[out->len - 1] == '/')
		dstr_resize(out, out->len - 1);
	const char *slash = strrchr(out->array, '/');
	if (!slash)
		return false;
	dstr_resize(out, (size_t)(slash - out->array));
	return true;
}

/* A profile's folder, found by the Name in each profile's basic.ini */
static bool profile_path(const char *name, struct dstr *out)
{
	struct dstr root = {0}, ini = {0};
	bool found = false;
	if (!profiles_dir(&root)) {
		dstr_free(&root);
		return false;
	}
	os_dir_t *dir = os_opendir(root.array);
	for (struct os_dirent *ent; dir && !found && (ent = os_readdir(dir));) {
		if (!ent->directory || ent->d_name[0] == '.')
			continue;
		dstr_printf(&ini, "%s/%s/basic.ini", root.array, ent->d_name);
		config_t *cfg = NULL;
		if (config_open(&cfg, ini.array, CONFIG_OPEN_EXISTING) != CONFIG_SUCCESS)
			continue;
		const char *profile_name = config_get_string(cfg, "General", "Name");
		if (profile_name && strcmp(profile_name, name) == 0) {
			dstr_printf(out, "%s/%s", root.array, ent->d_name);
			found = true;
		}
		config_close(cfg);
	}
	if (dir)
		os_closedir(dir);
	dstr_free(&ini);
	dstr_free(&root);
	return found;
}

/* A scene collection's file in basic/scenes (next to basic/profiles), found by the "name" inside it */
static bool collection_file(const char *name, struct dstr *out)
{
	struct dstr root = {0}, file = {0};
	bool found = false;
	if (!profiles_dir(&root)) {
		dstr_free(&root);
		return false;
	}
	const char *slash = strrchr(root.array, '/'); /* .../basic/profiles -> .../basic */
	if (slash)
		dstr_resize(&root, (size_t)(slash - root.array));
	dstr_cat(&root, "/scenes");
	os_dir_t *dir = os_opendir(root.array);
	for (struct os_dirent *ent; dir && !found && (ent = os_readdir(dir));) {
		const size_t n = strlen(ent->d_name);
		if (ent->directory || n < 6 || strcmp(ent->d_name + n - 5, ".json") != 0)
			continue;
		dstr_printf(&file, "%s/%s", root.array, ent->d_name);
		obs_data_t *data = obs_data_create_from_json_file(file.array);
		if (data && strcmp(obs_data_get_string(data, "name"), name) == 0) {
			dstr_copy_dstr(out, &file);
			found = true;
		}
		obs_data_release(data);
	}
	if (dir)
		os_closedir(dir);
	dstr_free(&file);
	dstr_free(&root);
	return found;
}

/* ------------------------------------------------------------ UI tasks -- */

/* Every request below does its work in one task on OBS's UI thread: OBS's frontend switches profiles and collections
 * through its menus, which only that thread may touch, and runs its create/duplicate/delete slots there directly. */
struct ui_call {
	void (*fn)(obs_data_t *request, obs_data_t *response);
	obs_data_t *request, *response;
};

static void ui_task(void *param)
{
	struct ui_call *call = param;
	call->fn(call->request, call->response);
}

static void on_ui(void (*fn)(obs_data_t *, obs_data_t *), obs_data_t *request, obs_data_t *response)
{
	struct ui_call call = {fn, request, response};
	obs_queue_task(OBS_TASK_UI, ui_task, &call, true);
}

/* ------------------------------------------------------------ profiles -- */

static void rename_profile_ui(obs_data_t *request, obs_data_t *response)
{
	const char *from = valid_name(request, "profileName");
	const char *to = valid_name(request, "newProfileName");
	if (!from || !to) {
		fail(response, "profileName and newProfileName are required (no control characters, under 256 bytes)");
		return;
	}
	if (!profile_exists(from)) {
		fail(response, "no such profile");
		return;
	}
	if (profile_exists(to)) {
		fail(response, "a profile with that name already exists");
		return;
	}
	char *was = obs_frontend_get_current_profile();
	const bool renaming_current = was && strcmp(was, from) == 0;
	if (!renaming_current && outputs_busy()) {
		bfree(was);
		fail(response, BUSY_MESSAGE);
		return;
	}
	/* OBS renames the current profile by copying it under the new name and removing the old one: the same here */
	if (!renaming_current)
		obs_frontend_set_current_profile(from);
	bool ok = is_current_profile(from);
	if (ok) {
		obs_frontend_duplicate_profile(to);
		ok = is_current_profile(to);
	}
	if (ok)
		obs_frontend_delete_profile(from);
	if (!renaming_current && was)
		obs_frontend_set_current_profile(was);
	bfree(was);
	if (!ok || profile_exists(from)) {
		fail(response, ok ? "the copy was made but the old profile couldn't be removed" : "couldn't rename");
		return;
	}
	obs_data_set_bool(response, "ok", true);
	obs_data_set_string(response, "profileName", to);
}

static void duplicate_profile_ui(obs_data_t *request, obs_data_t *response)
{
	char *was = obs_frontend_get_current_profile();
	const char *from = obs_data_has_user_value(request, "profileName") ? valid_name(request, "profileName") : was;
	const char *to = valid_name(request, "newProfileName");
	const bool switch_to = obs_data_get_bool(request, "switchTo");
	if (!was) {
		fail(response, "no current profile");
	} else if (!from || !to) {
		fail(response, "newProfileName is required, and profileName if given must be valid");
	} else if (!profile_exists(from)) {
		fail(response, "no such profile");
	} else if (profile_exists(to)) {
		fail(response, "a profile with that name already exists");
	} else if ((strcmp(from, was) != 0 || !switch_to) && outputs_busy()) {
		fail(response, BUSY_MESSAGE);
	} else {
		if (strcmp(from, was) != 0)
			obs_frontend_set_current_profile(from);
		bool ok = is_current_profile(from);
		if (ok) {
			obs_frontend_duplicate_profile(to); /* OBS switches to the copy */
			ok = is_current_profile(to);
		}
		if (!switch_to || !ok)
			obs_frontend_set_current_profile(was);
		if (ok) {
			obs_data_set_bool(response, "ok", true);
			obs_data_set_string(response, "profileName", to);
		} else {
			fail(response, "couldn't duplicate");
		}
	}
	bfree(was);
}

static void delete_profile_ui(obs_data_t *request, obs_data_t *response)
{
	const char *name = valid_name(request, "profileName");
	if (!name) {
		fail(response, "profileName is required");
	} else if (!profile_exists(name)) {
		fail(response, "no such profile");
	} else if (is_current_profile(name)) {
		fail(response, "that is the current profile: switch to another one first");
	} else {
		obs_frontend_delete_profile(name);
		if (profile_exists(name))
			fail(response, "couldn't delete");
		else
			obs_data_set_bool(response, "ok", true);
	}
}

/* service.json without its stream key (the key reads as PJ_MASK) */
static char *mask_service_json(const char *text)
{
	obs_data_t *service = obs_data_create_from_json(text);
	if (!service)
		return NULL;
	obs_data_t *settings = obs_data_get_obj(service, "settings");
	for (obs_data_item_t *item = obs_data_first(settings); item; obs_data_item_next(&item)) {
		const char *value = obs_data_item_gettype(item) == OBS_DATA_STRING ? obs_data_item_get_string(item)
										   : NULL;
		if (value && *value && pj_is_secret_name(obs_data_item_get_name(item)))
			obs_data_item_set_string(&item, PJ_MASK);
	}
	obs_data_release(settings);
	char *masked = bstrdup(obs_data_get_json_pretty(service));
	obs_data_release(service);
	return masked;
}

static void export_profile_ui(obs_data_t *request, obs_data_t *response)
{
	const char *name = valid_name(request, "profileName");
	struct dstr dir = {0}, file = {0};
	if (!name || !profile_exists(name) || !profile_path(name, &dir)) {
		fail(response, name ? "no such profile" : "profileName is required");
		dstr_free(&dir);
		return;
	}
	if (is_current_profile(name)) {
		/* what OBS holds in memory, on disk first */
		config_save_safe(obs_frontend_get_profile_config(), "tmp", NULL);
		obs_frontend_save_streaming_service();
	}
	const bool with_key = obs_data_get_bool(request, "includeStreamKey");
	obs_data_t *files = obs_data_create();
	for (size_t i = 0; i < PROFILE_FILE_COUNT; i++) {
		dstr_printf(&file, "%s/%s", dir.array, profile_files[i]);
		char *text = os_quick_read_utf8_file(file.array);
		if (!text)
			continue;
		if (strcmp(profile_files[i], "service.json") == 0 && !with_key) {
			char *masked = mask_service_json(text);
			bfree(text);
			text = masked;
		}
		if (text)
			obs_data_set_string(files, profile_files[i], text);
		bfree(text);
	}
	if (with_key)
		blog(LOG_INFO, "[CTD] obs-websocket: profile '%s' was exported with its stream key", name);
	obs_data_set_bool(response, "ok", true);
	obs_data_set_string(response, "profileName", name);
	obs_data_set_obj(response, "files", files);
	obs_data_release(files);
	dstr_free(&file);
	dstr_free(&dir);
}

/* The files of an import: only the profile files, strings, not too big; basic.ini is required. NULL if fine. */
static const char *check_profile_files(obs_data_t *files)
{
	if (!files)
		return "files must be an object of file name to text";
	bool has_ini = false;
	for (obs_data_item_t *item = obs_data_first(files); item; obs_data_item_next(&item)) {
		const char *file = obs_data_item_get_name(item);
		bool known = false;
		for (size_t i = 0; i < PROFILE_FILE_COUNT; i++)
			known = known || strcmp(file, profile_files[i]) == 0;
		if (!known || obs_data_item_gettype(item) != OBS_DATA_STRING) {
			obs_data_item_release(&item);
			return "files may hold basic.ini, service.json, streamEncoder.json and recordEncoder.json, as text";
		}
		const char *text = obs_data_item_get_string(item);
		if (strlen(text) > FILE_MAX_BYTES) {
			obs_data_item_release(&item);
			return "a file is too big";
		}
		if (strcmp(file, "basic.ini") == 0) {
			config_t *cfg = NULL;
			has_ini = config_open_string(&cfg, text) == CONFIG_SUCCESS;
			config_close(cfg);
		} else {
			obs_data_t *json = obs_data_create_from_json(text);
			const bool parsed = json != NULL;
			obs_data_release(json);
			if (!parsed) {
				obs_data_item_release(&item);
				return "a .json file isn't valid JSON";
			}
		}
	}
	return has_ini ? NULL : "basic.ini is required";
}

static void import_profile_ui(obs_data_t *request, obs_data_t *response)
{
	const char *name = valid_name(request, "profileName");
	obs_data_t *files = obs_data_get_obj(request, "files");
	const char *problem = name ? check_profile_files(files) : "profileName is required";
	if (problem) {
		fail(response, problem);
		obs_data_release(files);
		return;
	}
	if (profile_exists(name)) {
		fail(response, "a profile with that name already exists");
		obs_data_release(files);
		return;
	}
	if (outputs_busy()) {
		fail(response, BUSY_MESSAGE);
		obs_data_release(files);
		return;
	}
	/* OBS makes the profile (and its folder) and switches to it; switch back, then write its files while it rests,
	 * so leaving it doesn't save its blank settings over them */
	char *was = obs_frontend_get_current_profile();
	obs_frontend_create_profile(name);
	char *path = is_current_profile(name) ? obs_frontend_get_current_profile_path() : NULL;
	obs_frontend_set_current_profile(was);
	bfree(was);
	if (!path) {
		fail(response, "couldn't create the profile");
		obs_data_release(files);
		return;
	}
	struct dstr file = {0};
	bool ok = true;
	for (size_t i = 0; i < PROFILE_FILE_COUNT; i++) {
		if (!obs_data_has_user_value(files, profile_files[i]))
			continue;
		const char *text = obs_data_get_string(files, profile_files[i]);
		char *owned = NULL;
		if (strcmp(profile_files[i], "service.json") == 0) {
			/* a masked key came from an export without it: leave the key empty */
			obs_data_t *service = obs_data_create_from_json(text);
			obs_data_t *settings = obs_data_get_obj(service, "settings");
			struct pj_names masked = {0};
			for (obs_data_item_t *item = obs_data_first(settings); item; obs_data_item_next(&item))
				if (obs_data_item_gettype(item) == OBS_DATA_STRING &&
				    strcmp(obs_data_item_get_string(item), PJ_MASK) == 0)
					pj_names_add(&masked, obs_data_item_get_name(item));
			for (size_t m = 0; m < masked.count; m++)
				obs_data_erase(settings, masked.names[m]);
			owned = bstrdup(obs_data_get_json_pretty(service));
			obs_data_release(settings);
			obs_data_release(service);
			text = owned;
		}
		dstr_printf(&file, "%s/%s", path, profile_files[i]);
		ok = os_quick_write_utf8_file_safe(file.array, text, strlen(text), false, "tmp", NULL) && ok;
		bfree(owned);
		if (strcmp(profile_files[i], "basic.ini") == 0) {
			config_t *cfg = NULL;
			if (config_open(&cfg, file.array, CONFIG_OPEN_EXISTING) == CONFIG_SUCCESS) {
				config_set_string(cfg, "General", "Name", name); /* the name it was imported as */
				ok = config_save_safe(cfg, "tmp", NULL) == CONFIG_SUCCESS && ok;
				config_close(cfg);
			} else {
				ok = false;
			}
		}
	}
	dstr_free(&file);
	bfree(path);
	obs_data_release(files);
	if (!ok) {
		fail(response, "the profile was made but some of its files couldn't be written");
		return;
	}
	blog(LOG_INFO, "[CTD] obs-websocket: imported profile '%s'", name);
	obs_data_set_bool(response, "ok", true);
	obs_data_set_string(response, "profileName", name);
}

/* --------------------------------------------------- scene collections -- */

/* Writes json as a new collection called name. OBS makes the collection (and its file) and switches to it; switch
 * back, then fill its file while it rests. The caller checked the name and that nothing is live. */
static bool add_collection_from_json(const char *name, const char *json, obs_data_t *response)
{
	obs_data_t *data = obs_data_create_from_json(json);
	if (!data) {
		fail(response, "json isn't a scene collection");
		return false;
	}
	char *was = obs_frontend_get_current_scene_collection();
	bool ok = obs_frontend_add_scene_collection(name) && is_current_collection(name);
	if (was)
		obs_frontend_set_current_scene_collection(was);
	bfree(was);
	struct dstr file = {0};
	if (ok)
		ok = collection_file(name, &file);
	if (ok) {
		obs_data_set_string(data, "name", name);
		ok = obs_data_save_json_safe(data, file.array, "tmp", NULL);
	}
	dstr_free(&file);
	obs_data_release(data);
	if (!ok)
		fail(response, "couldn't create the scene collection");
	return ok;
}

static char *read_collection(const char *name)
{
	if (is_current_collection(name))
		obs_frontend_save(); /* what OBS holds in memory, on disk first */
	struct dstr file = {0};
	char *text = collection_file(name, &file) ? os_quick_read_utf8_file(file.array) : NULL;
	dstr_free(&file);
	return text;
}

static void export_collection_ui(obs_data_t *request, obs_data_t *response)
{
	const char *name = valid_name(request, "sceneCollectionName");
	char *text = name && collection_exists(name) ? read_collection(name) : NULL;
	if (!text) {
		fail(response, name ? "no such scene collection" : "sceneCollectionName is required");
		return;
	}
	obs_data_set_bool(response, "ok", true);
	obs_data_set_string(response, "sceneCollectionName", name);
	obs_data_set_string(response, "json", text);
	bfree(text);
}

static void import_collection_ui(obs_data_t *request, obs_data_t *response)
{
	const char *name = valid_name(request, "sceneCollectionName");
	const char *json = obs_data_get_string(request, "json");
	if (!name || !*json) {
		fail(response, "sceneCollectionName and json are required");
	} else if (strlen(json) > COLLECTION_MAX_BYTES) {
		fail(response, "json is too big");
	} else if (collection_exists(name)) {
		fail(response, "a scene collection with that name already exists");
	} else if (outputs_busy()) {
		fail(response, BUSY_MESSAGE);
	} else if (add_collection_from_json(name, json, response)) {
		blog(LOG_INFO, "[CTD] obs-websocket: imported scene collection '%s'", name);
		obs_data_set_bool(response, "ok", true);
		obs_data_set_string(response, "sceneCollectionName", name);
	}
}

static void duplicate_collection_ui(obs_data_t *request, obs_data_t *response)
{
	const char *from = valid_name(request, "sceneCollectionName");
	const char *to = valid_name(request, "newSceneCollectionName");
	if (!from || !to) {
		fail(response, "sceneCollectionName and newSceneCollectionName are required");
		return;
	}
	if (!collection_exists(from)) {
		fail(response, "no such scene collection");
		return;
	}
	if (collection_exists(to)) {
		fail(response, "a scene collection with that name already exists");
		return;
	}
	if (outputs_busy()) {
		fail(response, BUSY_MESSAGE);
		return;
	}
	char *text = read_collection(from);
	if (!text) {
		fail(response, "couldn't read the scene collection");
		return;
	}
	if (add_collection_from_json(to, text, response)) {
		obs_data_set_bool(response, "ok", true);
		obs_data_set_string(response, "sceneCollectionName", to);
	}
	bfree(text);
}

/* CTD OBS's frontend hook proc_name(in string name, in string new_name, out bool success, out string error) */
static void collection_hook(const char *proc_name, const char *name, const char *new_name, obs_data_t *response)
{
	calldata_t cd = {0};
	calldata_set_string(&cd, "name", name);
	if (new_name)
		calldata_set_string(&cd, "new_name", new_name);
	if (!proc_handler_call(obs_get_proc_handler(), proc_name, &cd)) {
		fail(response, "this CTD OBS can't do that yet (it needs CTD OBS's scene collection hooks)");
	} else if (!calldata_bool(&cd, "success")) {
		const char *error = calldata_string(&cd, "error");
		fail(response, error && *error ? error : "CTD OBS refused");
	} else {
		obs_data_set_bool(response, "ok", true);
		obs_data_set_string(response, "sceneCollectionName", new_name ? new_name : name);
	}
	calldata_free(&cd);
}

static void rename_collection_ui(obs_data_t *request, obs_data_t *response)
{
	const char *from = valid_name(request, "sceneCollectionName");
	const char *to = valid_name(request, "newSceneCollectionName");
	if (!from || !to)
		fail(response, "sceneCollectionName and newSceneCollectionName are required");
	else if (!collection_exists(from))
		fail(response, "no such scene collection");
	else if (collection_exists(to))
		fail(response, "a scene collection with that name already exists");
	else
		collection_hook("ctd_scene_collection_rename", from, to, response);
}

static void delete_collection_ui(obs_data_t *request, obs_data_t *response)
{
	const char *name = valid_name(request, "sceneCollectionName");
	if (!name)
		fail(response, "sceneCollectionName is required");
	else if (!collection_exists(name))
		fail(response, "no such scene collection");
	else if (is_current_collection(name))
		fail(response, "that is the current scene collection: switch to another one first");
	else
		collection_hook("ctd_scene_collection_remove", name, NULL, response);
}

/* ------------------------------------------------------------ requests -- */

#define UI_REQUEST(request_fn, ui_fn)                                                      \
	static void request_fn(obs_data_t *request, obs_data_t *response, void *param)    \
	{                                                                                  \
		UNUSED_PARAMETER(param);                                                   \
		on_ui(ui_fn, request, response);                                           \
	}

UI_REQUEST(rename_profile, rename_profile_ui)
UI_REQUEST(duplicate_profile, duplicate_profile_ui)
UI_REQUEST(delete_profile, delete_profile_ui)
UI_REQUEST(export_profile, export_profile_ui)
UI_REQUEST(import_profile, import_profile_ui)
UI_REQUEST(rename_collection, rename_collection_ui)
UI_REQUEST(duplicate_collection, duplicate_collection_ui)
UI_REQUEST(delete_collection, delete_collection_ui)
UI_REQUEST(export_collection, export_collection_ui)
UI_REQUEST(import_collection, import_collection_ui)

bool ws_profiles_register(bool (*reg)(const char *type, ws_profiles_request_fn fn))
{
	return reg("RenameProfile", rename_profile) && reg("DuplicateProfile", duplicate_profile) &&
	       reg("DeleteProfile", delete_profile) && reg("ExportProfile", export_profile) &&
	       reg("ImportProfile", import_profile) && reg("RenameSceneCollection", rename_collection) &&
	       reg("DuplicateSceneCollection", duplicate_collection) &&
	       reg("DeleteSceneCollection", delete_collection) && reg("ExportSceneCollection", export_collection) &&
	       reg("ImportSceneCollection", import_collection);
}
