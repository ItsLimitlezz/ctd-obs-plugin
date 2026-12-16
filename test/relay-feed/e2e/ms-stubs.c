/*
 * supervised-e2e's stand-ins for what src/multistream.c calls outside the CTD Relay client: OBS's module and proc
 * handler (OBS isn't started), the plugin's settings folder (SV_E2E_DIR), and the parts that don't matter here (the
 * OBS uplink, the asset library mirror, obs-websocket's settings, feed timing).
 */

#include "obsws-config.h"
#include "sync/sync-plan.h"

#include <callback/proc.h>
#include <util/bmem.h>
#include <util/dstr.h>
#include <util/platform.h>

#include <stdlib.h>
#include <string.h>

const char *PLUGIN_VERSION = "e2e";

const char *obs_module_text(const char *key)
{
	return key; /* the locale keys show in the log, which is all the test reads */
}

proc_handler_t *obs_get_proc_handler(void)
{
	return NULL; /* OBS isn't started: proc_handler_add(NULL, ...) does nothing */
}

char *ctd_settings_path(const char *file)
{
	const char *dir = getenv("SV_E2E_DIR");
	struct dstr path = {0};
	dstr_printf(&path, "%s/%s", dir ? dir : ".", file);
	return path.array;
}

void library_mirror_init(void) {}
void library_mirror_shutdown(void) {}
void library_mirror_request(const char *api_base, const char *token, const char *profile_id)
{
	(void)api_base;
	(void)token;
	(void)profile_id;
}

void obs_uplink_start(void) {}
void obs_uplink_stop(void) {}
void obs_uplink_set(const char *api_base, const char *token, const char *app_id, unsigned access, bool enabled)
{
	(void)api_base;
	(void)token;
	(void)app_id;
	(void)access;
	(void)enabled;
}

bool ul_api_has_uplink(const char *api_revision)
{
	(void)api_revision;
	return false;
}

void obsws_config_read(struct obsws_config *out)
{
	memset(out, 0, sizeof(*out));
}

void obsws_config_free(struct obsws_config *config)
{
	bfree(config->password);
	config->password = NULL;
}

bool obsws_local_address(const char *host, char *out, size_t size)
{
	(void)host;
	if (size)
		out[0] = '\0';
	return false;
}

bool relay_timing_parse(const char *json, size_t len, struct relay_timing *out)
{
	(void)json;
	(void)len;
	(void)out;
	return false;
}
