/*
 * The OBS uplink in CTD OBS: see uplink.h. The engine (uplink-engine.c) runs on its own thread; this file gives it OBS's
 * WebSocket settings, the log, and tells the CTD Relay client when its state changes.
 */

#include "uplink.h"
#include "../multistream.h"
#include "../obsws-config.h"

#include <obs-module.h>
#include <plugin-support.h>
#include <util/threading.h>

#include <string.h>

static struct ul_engine *engine;
static pthread_t thread;
static bool running;

static bool obs_settings(void *opaque, int *port, char *password, size_t size)
{
	UNUSED_PARAMETER(opaque);
	struct obsws_config ws;
	obsws_config_read(&ws);
	const bool on = ws.found && ws.enabled;
	if (on) {
		*port = ws.port > 0 ? ws.port : 4455;
		snprintf(password, size, "%s", ws.auth_required && ws.password ? ws.password : "");
	}
	obsws_config_free(&ws); /* wipes its copy */
	return on;
}

static void log_cb(void *opaque, int level, const char *message)
{
	UNUSED_PARAMETER(opaque);
	blog(level ? LOG_WARNING : LOG_INFO, "[CTD] %s", message);
}

static void changed(void *opaque, const struct ul_status *status)
{
	UNUSED_PARAMETER(opaque);
	ms_uplink_changed(status->register_app);
}

static void *run(void *unused)
{
	UNUSED_PARAMETER(unused);
	os_set_thread_name("ctd-obs-uplink");
	ul_engine_run(engine);
	return NULL;
}

void obs_uplink_start(void)
{
	if (running)
		return;
	const struct ul_callbacks cb = {NULL, obs_settings, log_cb, changed};
	engine = ul_engine_create(&cb, PLUGIN_VERSION, obs_get_version_string());
	if (!engine)
		return;
	running = pthread_create(&thread, NULL, run, NULL) == 0;
	if (!running) {
		ul_engine_destroy(engine);
		engine = NULL;
	}
}

void obs_uplink_stop(void)
{
	if (!running)
		return;
	ul_engine_stop(engine);
	pthread_join(thread, NULL);
	running = false;
	ul_engine_destroy(engine);
	engine = NULL;
}

void obs_uplink_set(const char *api_base, const char *token, const char *app_id, unsigned access, bool enabled)
{
	if (engine)
		ul_engine_set(engine, api_base, token, app_id, access, enabled);
}

void obs_uplink_status(struct ul_status *out)
{
	memset(out, 0, sizeof(*out));
	if (engine)
		ul_engine_status(engine, out);
}
