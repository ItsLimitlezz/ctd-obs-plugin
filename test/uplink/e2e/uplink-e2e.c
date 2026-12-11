/*
 * Drives the OBS uplink engine (src/uplink/uplink-engine.c) for uplink_e2e.py: connects to the stand-in CTD Relay it
 * names, answers OBS sessions with the stand-in OBS, prints every status change, and exits when the uplink stops
 * (exit code: the stop reason) or after a time limit (exit 100).
 *
 *   ctd-uplink-e2e <api base> <token> <app id> <obs port file> <obs password> <seconds> [time scale]
 *
 * The OBS port is read from the file on every session, so the test can point it at a closed port.
 */

#include "uplink-engine.h"

#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *port_file;
static const char *obs_password;

static bool obs_settings(void *opaque, int *port, char *password, size_t size)
{
	(void)opaque;
	FILE *f = fopen(port_file, "r");
	int p = 0;
	if (f) {
		if (fscanf(f, "%d", &p) != 1)
			p = 0;
		fclose(f);
	}
	if (p <= 0)
		return false; /* "OBS's WebSocket server is off" */
	*port = p;
	snprintf(password, size, "%s", obs_password);
	return true;
}

static void log_cb(void *opaque, int level, const char *message)
{
	(void)opaque;
	printf("log %s %s\n", level ? "warn" : "info", message);
	fflush(stdout);
}

static const char *state_name(enum ul_state s)
{
	switch (s) {
	case UL_STATE_OFF:
		return "off";
	case UL_STATE_CONNECTING:
		return "connecting";
	case UL_STATE_CONNECTED:
		return "connected";
	case UL_STATE_WAITING:
		return "waiting";
	case UL_STATE_STOPPED:
		return "stopped";
	}
	return "?";
}

static const char *stop_name(enum ul_stop s)
{
	switch (s) {
	case UL_STOP_NONE:
		return "none";
	case UL_STOP_REVOKED:
		return "revoked";
	case UL_STOP_NO_SCOPE:
		return "no_scope";
	case UL_STOP_APP_OWNED:
		return "app_owned";
	case UL_STOP_DUPLICATE:
		return "duplicate";
	}
	return "?";
}

static volatile int final_stop = -1;

static void changed(void *opaque, const struct ul_status *s)
{
	(void)opaque;
	printf("state %s stop=%s sessions=%d register=%d detail=%s\n", state_name(s->state), stop_name(s->stop),
	       s->sessions, s->register_app ? 1 : 0, s->detail);
	fflush(stdout);
	if (s->state == UL_STATE_STOPPED)
		final_stop = (int)s->stop;
}

static void *run(void *engine)
{
	ul_engine_run(engine);
	return NULL;
}

int main(int argc, char **argv)
{
	if (argc < 7) {
		fprintf(stderr, "usage: %s <base> <token> <app> <port file> <password> <seconds> [scale]\n", argv[0]);
		return 2;
	}
	port_file = argv[4];
	obs_password = argv[5];
	const int seconds = atoi(argv[6]);
	const double scale = argc > 7 ? atof(argv[7]) : 1.0;
	curl_global_init(CURL_GLOBAL_DEFAULT);
	struct ul_callbacks cb = {NULL, obs_settings, log_cb, changed};
	struct ul_engine *e = ul_engine_create(&cb, "0.10.0-test", "32.2.2");
	ul_engine_set_time_scale(e, scale);
	ul_engine_set(e, argv[1], argv[2], argv[3], 0, true);
	pthread_t t;
	pthread_create(&t, NULL, run, e);
	const time_t until = time(NULL) + seconds;
	while (final_stop < 0 && time(NULL) < until)
		usleep(20000);
	ul_engine_stop(e);
	pthread_join(t, NULL);
	ul_engine_destroy(e);
	curl_global_cleanup();
	printf("exit %s\n", final_stop < 0 ? "timeout" : stop_name((enum ul_stop)final_stop));
	return final_stop < 0 ? 100 : final_stop;
}
