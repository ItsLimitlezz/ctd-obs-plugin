/*
 * Tests for supervised mode's rules (src/supervised-core.c): the environment Relay Pro sets, the token file, the
 * managed-mode decisions, Send stream's targets and the default scene collection's plan. C only: see CMakeLists.txt.
 */

#include "supervised-core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#endif

static int failures;

#define CHECK(cond)                                                                        \
	do {                                                                               \
		if (!(cond)) {                                                             \
			fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                                        \
		}                                                                          \
	} while (0)

/* ---- a fake environment ---- */

static const char *env_names[8], *env_values[8];
static size_t env_count;

static void env_clear(void)
{
	env_count = 0;
}

static void env_set(const char *name, const char *value)
{
	env_names[env_count] = name;
	env_values[env_count++] = value;
}

static const char *fake_getenv(const char *name)
{
	for (size_t i = 0; i < env_count; i++)
		if (strcmp(env_names[i], name) == 0)
			return env_values[i];
	return NULL;
}

static void test_env(void)
{
	struct sv_env env;

	env_clear();
	sv_env_parse(fake_getenv, &env);
	CHECK(!env.supervised && !env.link); /* a desktop CTD OBS: nothing changes */

	env_set(SV_ENV_SUPERVISED, "0");
	env_set(SV_ENV_RELAY_URL, "http://127.0.0.1:41234/api/v1");
	env_set(SV_ENV_TOKEN_FILE, "/data/obs/relay.token");
	sv_env_parse(fake_getenv, &env);
	CHECK(!env.supervised && !env.link); /* only exactly "1" */

	env_clear();
	env_set(SV_ENV_SUPERVISED, "1");
	env_set(SV_ENV_RELAY_URL, "http://127.0.0.1:41234/api/v1/");
	env_set(SV_ENV_TOKEN_FILE, "/data/obs/relay.token");
	sv_env_parse(fake_getenv, &env);
	CHECK(env.supervised && env.link);
	CHECK(strcmp(env.url, "http://127.0.0.1:41234/api/v1") == 0); /* the trailing slash goes */
	CHECK(strcmp(env.token_file, "/data/obs/relay.token") == 0);
	CHECK(env.profile[0] == '\0' && env.error[0] == '\0');

	env_set(SV_ENV_PROFILE, "01JABCDEF-show_2");
	sv_env_parse(fake_getenv, &env);
	CHECK(env.link && strcmp(env.profile, "01JABCDEF-show_2") == 0);

	/* a profile id that can't go in a URL is ignored, and said */
	env_clear();
	env_set(SV_ENV_SUPERVISED, "1");
	env_set(SV_ENV_RELAY_URL, "http://localhost:41234/api/v1");
	env_set(SV_ENV_TOKEN_FILE, "/data/obs/relay.token");
	env_set(SV_ENV_PROFILE, "../status");
	sv_env_parse(fake_getenv, &env);
	CHECK(env.link && env.profile[0] == '\0' && strstr(env.error, SV_ENV_PROFILE));

	/* supervised without the link: managed, but nothing to connect to */
	env_clear();
	env_set(SV_ENV_SUPERVISED, "1");
	sv_env_parse(fake_getenv, &env);
	CHECK(env.supervised && !env.link && env.error[0]);

	/* Relay Pro with no connection to give: URL and token file are empty strings, not unset; the profile is still
	 * there. Empty counts as not set. */
	env_clear();
	env_set(SV_ENV_SUPERVISED, "1");
	env_set(SV_ENV_RELAY_URL, "");
	env_set(SV_ENV_TOKEN_FILE, "");
	env_set(SV_ENV_PROFILE, "default");
	sv_env_parse(fake_getenv, &env);
	CHECK(env.supervised && !env.link && strstr(env.error, "not set") && strcmp(env.profile, "default") == 0);
	env_clear();
	env_set(SV_ENV_SUPERVISED, "1");
	env_set(SV_ENV_RELAY_URL, "http://127.0.0.1:41234/api/v1");
	env_set(SV_ENV_TOKEN_FILE, "");
	sv_env_parse(fake_getenv, &env);
	CHECK(!env.link && env.url[0] == '\0');

	/* the port is whatever this start says: nothing is kept from an earlier one */
	env_clear();
	env_set(SV_ENV_SUPERVISED, "1");
	env_set(SV_ENV_RELAY_URL, "http://127.0.0.1:52011/api/v1");
	env_set(SV_ENV_TOKEN_FILE, "/data/obs-config/relay-internal.token");
	sv_env_parse(fake_getenv, &env);
	CHECK(env.link && strcmp(env.url, "http://127.0.0.1:52011/api/v1") == 0);

	/* plain HTTP off this machine would put the token on the network */
	env_clear();
	env_set(SV_ENV_SUPERVISED, "1");
	env_set(SV_ENV_RELAY_URL, "http://192.0.2.10:30080/api/v1");
	env_set(SV_ENV_TOKEN_FILE, "/data/obs/relay.token");
	sv_env_parse(fake_getenv, &env);
	CHECK(env.supervised && !env.link && strstr(env.error, SV_ENV_RELAY_URL));

	/* a relative token path */
	env_clear();
	env_set(SV_ENV_SUPERVISED, "1");
	env_set(SV_ENV_RELAY_URL, "http://[::1]:41234/api/v1");
	env_set(SV_ENV_TOKEN_FILE, "relay.token");
	sv_env_parse(fake_getenv, &env);
	CHECK(!env.link && strstr(env.error, SV_ENV_TOKEN_FILE));

	CHECK(sv_relay_url_ok("http://127.0.0.1:41234/api/v1"));
	CHECK(sv_relay_url_ok("http://127.10.0.3/api/v1"));
	CHECK(sv_relay_url_ok("http://localhost:1/api/v1"));
	CHECK(sv_relay_url_ok("http://[::1]:41234/api/v1"));
	/* only Relay's internal link: the built-in token answers 403 internal_only anywhere else */
	CHECK(!sv_relay_url_ok("https://relay.example.com/api/v1"));
	CHECK(!sv_relay_url_ok("https://127.0.0.1:41234/api/v1"));
	CHECK(!sv_relay_url_ok("http://relay.example.com/api/v1"));
	CHECK(!sv_relay_url_ok("http://127.0.0.1.example.com/api/v1"));
	CHECK(!sv_relay_url_ok("http://user:pass@127.0.0.1/api/v1"));
	CHECK(!sv_relay_url_ok("http://127.0.0.1/api/v1?token=x"));
	CHECK(!sv_relay_url_ok("ftp://127.0.0.1/api/v1"));
	CHECK(!sv_relay_url_ok(""));
	CHECK(!sv_relay_url_ok(NULL));
}

static void test_token(void)
{
	char out[64];
	CHECK(sv_token_parse("  ctd_pat_abc123\n", 16, out, sizeof(out)) && strcmp(out, "ctd_pat_abc123") == 0);
	CHECK(!sv_token_parse("\n\n", 2, out, sizeof(out)) && out[0] == '\0');
	CHECK(!sv_token_parse("two words", 9, out, sizeof(out)));
	CHECK(!sv_token_parse("abc", 3, out, 3)); /* doesn't fit */

	const char *path = "sv-test.token";
	FILE *f = fopen(path, "wb");
	CHECK(f != NULL);
	if (f) {
		fputs("ctd_pat_FIRSTtokenONLYforTESTS\n", f);
		fclose(f);
	}
#ifndef _WIN32
	chmod(path, 0600);
#endif
	bool loose = true;
	CHECK(sv_token_read_file(path, out, sizeof(out), &loose) == SV_TOKEN_OK);
	CHECK(strcmp(out, "ctd_pat_FIRSTtokenONLYforTESTS") == 0);
#ifndef _WIN32
	CHECK(!loose);
	chmod(path, 0644);
	CHECK(sv_token_read_file(path, out, sizeof(out), &loose) == SV_TOKEN_OK && loose);
#endif
	/* Relay Pro writes a new one: the next read takes it */
	f = fopen(path, "wb");
	if (f) {
		fputs("ctd_pat_SECONDtoken", f);
		fclose(f);
	}
	CHECK(sv_token_read_file(path, out, sizeof(out), NULL) == SV_TOKEN_OK &&
	      strcmp(out, "ctd_pat_SECONDtoken") == 0);
	f = fopen(path, "wb");
	if (f)
		fclose(f);
	CHECK(sv_token_read_file(path, out, sizeof(out), NULL) == SV_TOKEN_INVALID && out[0] == '\0');
	remove(path);
	CHECK(sv_token_read_file(path, out, sizeof(out), NULL) == SV_TOKEN_MISSING);
	CHECK(sv_token_read_file(NULL, out, sizeof(out), NULL) == SV_TOKEN_MISSING);

	CHECK(sv_token_retry_ms(0) == 1000);
	CHECK(sv_token_retry_ms(1) == 2000);
	CHECK(sv_token_retry_ms(4) == 16000);
	CHECK(sv_token_retry_ms(5) == 30000);
	CHECK(sv_token_retry_ms(1000) == 30000);
}

static void test_managed(void)
{
	CHECK(sv_refused_when_managed("SetRelayServer"));
	CHECK(sv_refused_when_managed("StartRelayPairing"));
	CHECK(sv_refused_when_managed("CancelRelayPairing"));
	CHECK(sv_refused_when_managed("DisconnectRelay"));
	CHECK(sv_refused_when_managed("SetRelayProfile"));
	CHECK(!sv_refused_when_managed("GetRelayStatus"));
	CHECK(!sv_refused_when_managed("SendStreamToRelay"));
	CHECK(!sv_refused_when_managed(NULL));
	CHECK(strcmp(SV_MANAGED_ERROR, "managed by Relay Pro") == 0);
	CHECK(strcmp(SV_APP_ID, "ctd-obs-server") == 0); /* the only id the built-in token may register */

	/* events carry no address: these make both GETs go again */
	CHECK(sv_event_reasks_addresses("guest.feeds.changed"));
	CHECK(sv_event_reasks_addresses("system.reset"));
	CHECK(!sv_event_reasks_addresses("guest.feed.status"));
	CHECK(!sv_event_reasks_addresses("chat.message"));
	CHECK(!sv_event_reasks_addresses(NULL));

	const char *ids[] = {"show-a", "default", "show-b"};
	bool found = false;
	CHECK(strcmp(sv_pick_profile("show-b", ids, 3, &found), "show-b") == 0 && found);
	/* named but not on the token: still that one (a typo must not stream into another profile) */
	CHECK(strcmp(sv_pick_profile("nope", ids, 3, &found), "nope") == 0 && !found);
	/* unset: the only one, else the first listed (not "default") */
	CHECK(strcmp(sv_pick_profile(NULL, ids + 1, 1, &found), "default") == 0 && found);
	CHECK(strcmp(sv_pick_profile("", ids, 3, &found), "show-a") == 0);
	CHECK(sv_pick_profile(NULL, NULL, 0, &found) == NULL && !found);
	const char *bad[] = {"a/b", "ok"};
	CHECK(strcmp(sv_pick_profile(NULL, bad, 2, NULL), "ok") == 0);
}

static void test_stream(void)
{
	struct sv_stream_targets t;
	/* Relay's shape: the server OBS's own key in the stream id, 20 ms latency */
	const struct sv_ingest_feed both[] = {
		{"landscape",
		 "srt://127.0.0.1:8890?streamid=publish:live/show/landscape:key=K1&latency=20000&passphrase=p4ssphr4se1",
		 NULL},
		{"vertical", "srt://127.0.0.1:8890?streamid=publish:live/show/vertical:key=K2&latency=20000", NULL},
	};
	sv_stream_targets(both, 2, &t);
	CHECK(t.any && t.landscape.url == both[0].srt_url && t.vertical.url == both[1].srt_url);
	CHECK(!t.landscape.reason && !t.vertical.reason);

	/* one present, one null (an input not marked "fed by CTD OBS (server)"): that one stays unset, with why */
	const struct sv_ingest_feed landscape_only[] = {{"landscape", both[0].srt_url, NULL}, {"vertical", NULL, NULL}};
	sv_stream_targets(landscape_only, 2, &t);
	CHECK(t.any && t.landscape.url && !t.vertical.url && strstr(t.vertical.reason, "fed by CTD OBS (server)"));
	const struct sv_ingest_feed vertical_only[] = {{"landscape", "", ""}, {"vertical", both[1].srt_url, NULL}};
	sv_stream_targets(vertical_only, 2, &t);
	CHECK(t.any && !t.landscape.url && t.vertical.url == both[1].srt_url && strstr(t.landscape.reason, "srtUrl"));

	/* as built: a null srtUrl comes with srtUrlReason, Relay's sentence, which is what is shown */
	static const char live_reason[] = "The profile is live: CTD OBS can feed it once the show has ended.";
	const struct sv_ingest_feed with_reason[] = {{"landscape", NULL, live_reason},
						     {"vertical", both[1].srt_url, NULL}};
	sv_stream_targets(with_reason, 2, &t);
	CHECK(t.any && !t.landscape.url && t.landscape.reason == live_reason && t.vertical.url && !t.vertical.reason);
	/* a reason next to an address changes nothing */
	const struct sv_ingest_feed address_and_reason[] = {{"landscape", both[0].srt_url, live_reason}};
	sv_stream_targets(address_and_reason, 1, &t);
	CHECK(t.landscape.url == both[0].srt_url && !t.landscape.reason);

	/* both null (SRT off): nothing to set, never RTMP instead */
	const struct sv_ingest_feed none[] = {{"landscape", NULL, NULL}, {"vertical", NULL, NULL}};
	sv_stream_targets(none, 2, &t);
	CHECK(!t.any && !t.landscape.url && !t.vertical.url && t.landscape.reason && t.vertical.reason);

	/* the public ingest address, a LAN one or RTMP: not loopback SRT */
	const struct sv_ingest_feed public_host[] = {{"landscape", "srt://relay.example.com:8890?streamid=x", NULL},
						     {"vertical", "srt://192.0.2.10:8890?streamid=y", NULL}};
	sv_stream_targets(public_host, 2, &t);
	CHECK(!t.any && strstr(t.landscape.reason, "loopback") && strstr(t.vertical.reason, "loopback"));
	const struct sv_ingest_feed rtmp[] = {{"landscape", "rtmp://127.0.0.1:1935/live", NULL}};
	sv_stream_targets(rtmp, 1, &t);
	CHECK(!t.any && strstr(t.vertical.reason, "no such feed"));
	sv_stream_targets(NULL, 0, &t);
	CHECK(!t.any && t.landscape.reason && t.vertical.reason);

	CHECK(sv_srt_loopback("srt://localhost:8890?streamid=a"));
	CHECK(sv_srt_loopback("srt://[::1]:8890"));
	CHECK(!sv_srt_loopback("srt://user@127.0.0.1:8890"));

	char shown[64];
	sv_srt_shown(both[0].srt_url, shown, sizeof(shown));
	CHECK(strcmp(shown, "srt://127.0.0.1:8890") == 0); /* never the key or the passphrase */
	sv_srt_shown("srt://[::1]:9000?passphrase=x", shown, sizeof(shown));
	CHECK(strcmp(shown, "srt://[::1]:9000") == 0);
	sv_srt_shown("rtmp://x/y", shown, sizeof(shown));
	CHECK(shown[0] == '\0');
}

static bool plan_has_feed(const struct sv_plan *plan, const char *word)
{
	for (size_t i = 0; i < plan->count; i++)
		if (strstr(plan->cameras[i].feed, word))
			return true;
	return false;
}

static void test_plan(void)
{
	struct sv_plan plan;

	/* no extra feeds yet: one placeholder camera with the waiting text */
	sv_plan_collection(NULL, 0, &plan);
	CHECK(plan.count == 1 && !plan.wide);
	CHECK(strcmp(plan.cameras[0].scene, "Camera 1") == 0 && plan.cameras[0].feed[0] == '\0');
	CHECK(plan.cameras[0].waiting_text && strcmp(plan.cameras[0].source, "Camera 1 (Relay)") == 0);

	/* one feed: Camera 1 on it, no Wide */
	const struct sv_feed_in one[] = {{"q7m2x9k4tb", "Remote cam 1"}};
	sv_plan_collection(one, 1, &plan);
	CHECK(plan.count == 1 && !plan.wide && !plan.cameras[0].waiting_text);
	CHECK(strcmp(plan.cameras[0].feed, "guest/q7m2x9k4tb") == 0);
	CHECK(strcmp(plan.cameras[0].label, "Remote cam 1") == 0);
	CHECK(strcmp(plan.cameras[0].source, "Remote cam 1 (Relay)") == 0);

	/* several: in Relay's order, bad slots and repeats skipped, unnamed ones named after the scene, Wide */
	const struct sv_feed_in many[] = {
		{"aaaaaaaaaa", "Stage left"}, {"BAD/../x", "evil"},         {"bbbbbbbbbb", NULL},
		{"aaaaaaaaaa", "again"},      {"cccccccccc", "Stage left"}, {"landscape", "own program"},
	};
	sv_plan_collection(many, 6, &plan);
	CHECK(plan.count == 4 && plan.wide);
	CHECK(strcmp(plan.cameras[0].scene, "Camera 1") == 0 && strcmp(plan.cameras[0].feed, "guest/aaaaaaaaaa") == 0);
	CHECK(strcmp(plan.cameras[1].scene, "Camera 2") == 0 && strcmp(plan.cameras[1].feed, "guest/bbbbbbbbbb") == 0);
	CHECK(strcmp(plan.cameras[1].label, "Camera 2") == 0);
	CHECK(strcmp(plan.cameras[2].feed, "guest/cccccccccc") == 0);
	/* two feeds called the same get different source names */
	CHECK(strcmp(plan.cameras[0].source, plan.cameras[2].source) != 0);
	/* "landscape" here is a slot id (Relay's are random), and still only ever an extra feed */
	CHECK(strcmp(plan.cameras[3].feed, "guest/landscape") == 0);

	/* never the profile's own program feeds: a feedback loop */
	for (size_t i = 0; i < plan.count; i++)
		CHECK(strncmp(plan.cameras[i].feed, "guest/", 6) == 0);
	CHECK(!plan_has_feed(&plan, "vertical"));

	/* at most SV_MAX_CAMERAS */
	struct sv_feed_in lots[12];
	char slots[12][8];
	for (int i = 0; i < 12; i++) {
		snprintf(slots[i], sizeof(slots[i]), "s%02d", i);
		lots[i].slot = slots[i];
		lots[i].name = "";
	}
	sv_plan_collection(lots, 12, &plan);
	CHECK(plan.count == SV_MAX_CAMERAS && strcmp(plan.cameras[7].scene, "Camera 8") == 0);

	/* control characters out of names, long names cut on a character boundary */
	const struct sv_feed_in odd[] = {
		{"dddddddddd", "  tab\there  "},
		{"eeeeeeeeee",
		 "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9"
		 "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9"
		 "\xc3\xa9\xc3\xa9\xc3\xa9"},
	};
	sv_plan_collection(odd, 2, &plan);
	CHECK(strcmp(plan.cameras[0].label, "tab here") == 0);
	CHECK(strlen(plan.cameras[1].label) == 48 && ((unsigned char)plan.cameras[1].label[47] & 0xC0) == 0x80);

	/* fresh: OBS's one empty "Scene" and nothing else */
	CHECK(sv_collection_is_fresh(1, 0, 0));
	CHECK(!sv_collection_is_fresh(1, 1, 0));
	CHECK(!sv_collection_is_fresh(2, 0, 0));
	CHECK(!sv_collection_is_fresh(1, 0, 1)); /* a source someone added, even off-scene */
	CHECK(!sv_collection_is_fresh(0, 0, 0));
	CHECK(sv_vertical_is_fresh(0, 0) && sv_vertical_is_fresh(1, 0));
	CHECK(!sv_vertical_is_fresh(1, 2) && !sv_vertical_is_fresh(2, 0));
}

static void test_grid(void)
{
	struct sv_rect r;
	sv_grid_cell(1920, 1080, 0, 1, &r);
	CHECK(r.x == 0 && r.y == 0 && r.w == 1920 && r.h == 1080);
	/* two on landscape: side by side */
	sv_grid_cell(1920, 1080, 1, 2, &r);
	CHECK(r.x == 960 && r.w == 960 && r.h == 1080);
	/* four: 2x2 */
	sv_grid_cell(1920, 1080, 3, 4, &r);
	CHECK(r.x == 960 && r.y == 540 && r.w == 960 && r.h == 540);
	/* three: 2 on top, the last one centred below */
	sv_grid_cell(1920, 1080, 2, 3, &r);
	CHECK(r.w == 960 && r.h == 540 && r.x == 480 && r.y == 540);
	/* on the 9:16 canvas, 16:9 pictures stack in one column */
	sv_grid_cell(1080, 1920, 1, 2, &r);
	CHECK(r.x == 0 && r.w == 1080 && r.h == 960 && r.y == 960);
	sv_grid_cell(1080, 1920, 0, 3, &r);
	CHECK(r.w == 1080 && r.h == 640);
	/* nonsense in, an empty rectangle out */
	sv_grid_cell(1920, 1080, 4, 4, &r);
	CHECK(r.w == 0 && r.h == 0);
	sv_grid_cell(0, 1080, 0, 1, &r);
	CHECK(r.w == 0);
}

static void test_outputs(void)
{
	CHECK(strcmp(sv_out_state_name(SV_OUT_LIVE), "live") == 0);
	CHECK(strcmp(sv_out_state_name(SV_OUT_RECONNECTING), "reconnecting") == 0);
	CHECK(strcmp(sv_out_state_name(SV_OUT_STARTING), "starting") == 0);
	CHECK(strcmp(sv_out_state_name(SV_OUT_STOPPED), "stopped") == 0);
	CHECK(strcmp(sv_out_state_name(SV_OUT_UNSET), "unset") == 0);
	CHECK(strcmp(sv_out_state_name(SV_OUT_ERROR), "error") == 0);
	CHECK(strcmp(sv_out_state_name(SV_OUT_OFF), "off") == 0);

	/* 1 s doubling to 15 s */
	CHECK(sv_restart_ms(0) == 0 && sv_restart_ms(1) == 1000 && sv_restart_ms(2) == 2000 &&
	      sv_restart_ms(3) == 4000);
	CHECK(sv_restart_ms(4) == 8000 && sv_restart_ms(5) == 15000 && sv_restart_ms(40) == 15000);

	struct sv_output o;
	memset(&o, 0, sizeof(o));
	CHECK(sv_output_state(&o) == SV_OUT_ERROR); /* nothing set yet */
	CHECK(sv_output_tick(&o, false, 1000) == SV_ACT_NONE);

	/* Send stream set it: started at once */
	sv_output_set(&o, true, false);
	CHECK(sv_output_state(&o) == SV_OUT_STARTING);
	CHECK(sv_output_tick(&o, false, 1000) == SV_ACT_START);
	CHECK(sv_output_tick(&o, false, 1500) == SV_ACT_NONE); /* connecting */
	CHECK(sv_output_tick(&o, true, 1800) == SV_ACT_NONE);
	CHECK(sv_output_state(&o) == SV_OUT_LIVE);
	o.reconnecting = true; /* OBS's own retries */
	CHECK(sv_output_state(&o) == SV_OUT_RECONNECTING);
	o.reconnecting = false;

	/* steady, then dropped: asked again and started 1 s later */
	CHECK(sv_output_tick(&o, true, 20000) == SV_ACT_NONE && o.failures == 0);
	CHECK(sv_output_tick(&o, false, 21000) == SV_ACT_NONE);
	CHECK(sv_output_state(&o) == SV_OUT_RECONNECTING);
	CHECK(sv_output_tick(&o, false, 21500) == SV_ACT_NONE);
	CHECK(sv_output_tick(&o, false, 22000) == SV_ACT_REASK_AND_START);
	/* it doesn't come up: the next tries never sooner than the connect window (4 s), then 8, 15, 15 s */
	CHECK(sv_output_tick(&o, false, 22000 + SV_CONNECT_WAIT_MS - 1) == SV_ACT_NONE);
	CHECK(sv_output_tick(&o, false, 22000 + SV_CONNECT_WAIT_MS) == SV_ACT_REASK_AND_START);
	unsigned long long t = 22000 + SV_CONNECT_WAIT_MS;
	unsigned long long waits[] = {4000, 4000, 8000, 15000, 15000};
	for (size_t i = 0; i < 5; i++) {
		CHECK(sv_output_tick(&o, false, t + waits[i] - 1) == SV_ACT_NONE);
		CHECK(sv_output_tick(&o, false, t + waits[i]) == SV_ACT_REASK_AND_START);
		t += waits[i];
	}
	CHECK(sv_output_state(&o) == SV_OUT_RECONNECTING);
	/* back: live, the backoff from 1 s again once steady */
	CHECK(sv_output_tick(&o, true, t + 500) == SV_ACT_NONE && sv_output_state(&o) == SV_OUT_LIVE);
	CHECK(sv_output_tick(&o, true, t + 500 + SV_LIVE_STEADY_MS) == SV_ACT_NONE && o.failures == 0);

	/* a person stops it: never started again, across ticks; a person's start (running while paused) clears it */
	sv_output_person(&o, false);
	CHECK(sv_output_tick(&o, true, t + 19000) == SV_ACT_NONE && o.paused); /* still stopping: no start by anyone */
	CHECK(sv_output_tick(&o, false, t + 20000) == SV_ACT_NONE);
	CHECK(sv_output_tick(&o, false, t + 90000) == SV_ACT_NONE);
	CHECK(sv_output_state(&o) == SV_OUT_STOPPED);
	CHECK(sv_output_tick(&o, true, t + 91000) == SV_ACT_NONE && !o.paused && sv_output_state(&o) == SV_OUT_LIVE);
	/* or explicitly (SendStreamToRelay with start) */
	sv_output_person(&o, false);
	sv_output_tick(&o, false, t + 92000);
	sv_output_person(&o, true);
	CHECK(sv_output_tick(&o, false, t + 92100) != SV_ACT_NONE);

	/* Relay gives no srtUrl (unmarked; switched on mid-show): unset, never started, Relay asked again every
	 * SV_UNSET_ASK_MS (an input linked again in Relay sends no event) */
	sv_output_set(&o, false, false);
	CHECK(sv_output_state(&o) == SV_OUT_UNSET);
	t += 200000;
	CHECK(sv_output_tick(&o, false, t) == SV_ACT_NONE); /* planned */
	CHECK(sv_output_tick(&o, false, t + SV_UNSET_ASK_MS - 1) == SV_ACT_NONE);
	CHECK(sv_output_tick(&o, false, t + SV_UNSET_ASK_MS) == SV_ACT_REASK);
	CHECK(sv_output_tick(&o, false, t + SV_UNSET_ASK_MS + 1) == SV_ACT_NONE);
	sv_output_set(&o, false, false); /* asked: still unset */
	CHECK(sv_output_tick(&o, false, t + SV_UNSET_ASK_MS + 100) == SV_ACT_NONE);
	CHECK(sv_output_tick(&o, false, t + 2 * SV_UNSET_ASK_MS + 100) == SV_ACT_REASK);
	CHECK(sv_output_state(&o) == SV_OUT_UNSET);
	sv_output_set(&o, true, false); /* linked again (or guest.feeds.changed, an ingest change, the next start) */
	CHECK(sv_output_tick(&o, false, t + 2 * SV_UNSET_ASK_MS + 200) == SV_ACT_START);
	/* stopped by a person while unset: not asked */
	struct sv_output q = {0};
	sv_output_set(&q, false, false);
	sv_output_person(&q, false);
	CHECK(sv_output_tick(&q, false, 1000) == SV_ACT_NONE && sv_output_tick(&q, false, 100000) == SV_ACT_NONE);
	/* setting it failed (or Relay couldn't be asked): error, asked again the same way, never started */
	sv_output_set(&o, false, true);
	t += 999999;
	CHECK(sv_output_state(&o) == SV_OUT_ERROR && sv_output_tick(&o, false, t) == SV_ACT_NONE);
	CHECK(sv_output_tick(&o, false, t + SV_UNSET_ASK_MS) == SV_ACT_REASK);

	/* the vertical canvas switched off: "off", nothing set, started or asked, its stop no one's; on again: set by the
	 * next Send stream, then a first start */
	struct sv_output vo = {0};
	sv_output_set(&vo, true, false);
	CHECK(sv_output_tick(&vo, false, 1000) == SV_ACT_START);
	CHECK(sv_output_tick(&vo, true, 2000) == SV_ACT_NONE && sv_output_state(&vo) == SV_OUT_LIVE);
	sv_output_set_off(&vo, true);
	CHECK(sv_output_state(&vo) == SV_OUT_OFF && !vo.address);
	CHECK(sv_output_tick(&vo, true, 2500) == SV_ACT_NONE);  /* still stopping */
	CHECK(sv_output_tick(&vo, false, 3000) == SV_ACT_NONE); /* stopped by its canvas: no drop, no retry */
	CHECK(!vo.dropped && !vo.paused);
	sv_output_set(&vo, false, false); /* a Send stream meanwhile (the glue skips it while off; even so) */
	CHECK(sv_output_tick(&vo, false, 60000) == SV_ACT_NONE && sv_output_state(&vo) == SV_OUT_OFF);
	sv_output_set_off(&vo, true); /* idempotent */
	sv_output_set_off(&vo, false);
	CHECK(sv_output_state(&vo) == SV_OUT_ERROR); /* on, nothing set yet (the glue shows "starting") */
	CHECK(sv_output_tick(&vo, false, 61000) == SV_ACT_NONE);
	sv_output_set(&vo, true, false);
	CHECK(sv_output_tick(&vo, false, 61100) == SV_ACT_START);

	/* the persisted stop */
	char path[512];
	env_clear();
	CHECK(!sv_state_path(fake_getenv, path, sizeof(path)));
	env_set(SV_ENV_DATA_DIR, "/data/obs/");
	CHECK(sv_state_path(fake_getenv, path, sizeof(path)) &&
	      strcmp(path, "/data/obs/ctd-obs/supervised-state.json") == 0);
	const char *file = "supervised-state-test.json";
	bool l = true, v = true;
	remove(file);
	CHECK(!sv_state_read(file, &l, &v) && !l && !v); /* missing: neither */
	CHECK(sv_state_write(file, true, false));
	CHECK(sv_state_read(file, &l, &v) && l && !v);
	CHECK(sv_state_write(file, false, true));
	CHECK(sv_state_read(file, &l, &v) && !l && v);
	remove(file);
}

static void test_profile(void)
{
	CHECK(sv_profile_is_fresh(true, true, "Simple", true, false));
	CHECK(sv_profile_is_fresh(true, true, NULL, true, false));
	CHECK(!sv_profile_is_fresh(false, true, "Simple", true, false)); /* not the first supervised run */
	CHECK(!sv_profile_is_fresh(true, false, "Simple", true, false)); /* a collection someone made */
	CHECK(!sv_profile_is_fresh(true, true, "Advanced", true, false));
	CHECK(!sv_profile_is_fresh(true, true, "Simple", false, false)); /* a bitrate someone chose */
	CHECK(!sv_profile_is_fresh(true, true, "Simple", true, true));   /* already sent to a CTD Relay */
	CHECK(sv_simple_encoder_is_hardware("nvenc") && sv_simple_encoder_is_hardware("apple_h264"));
	CHECK(!sv_simple_encoder_is_hardware("x264") && !sv_simple_encoder_is_hardware(NULL));

	/* software rendering (a server without a GPU) */
	CHECK(sv_renderer_is_software("llvmpipe (LLVM 19.1.7, 256 bits)"));
	CHECK(sv_renderer_is_software("Mesa softpipe") && sv_renderer_is_software("Software Rasterizer"));
	CHECK(sv_renderer_is_software("Microsoft Basic Render Driver"));
	CHECK(!sv_renderer_is_software("NVIDIA GeForce RTX 4070/PCIe/SSE2"));
	CHECK(!sv_renderer_is_software("AMD Radeon Graphics (radeonsi, renoir, LLVM 17.0.6, DRM 3.54)"));
	CHECK(!sv_renderer_is_software("Mesa Intel(R) UHD Graphics 630 (CFL GT2)"));
	CHECK(!sv_renderer_is_software(NULL) && !sv_renderer_is_software(""));
	char rn[256];
	sv_renderer_name("llvmpipe\n(LLVM)", rn, sizeof(rn));
	CHECK(strcmp(rn, "llvmpipe (LLVM)") == 0);
	char longname[300];
	memset(longname, 'a', sizeof(longname) - 1);
	longname[sizeof(longname) - 1] = '\0';
	sv_renderer_name(longname, rn, sizeof(rn));
	CHECK(strlen(rn) == SV_RENDERER_NAME_MAX);
	sv_renderer_name(NULL, rn, sizeof(rn));
	CHECK(rn[0] == '\0');
	CHECK(SV_LANDSCAPE_WIDTH == 1280 && SV_LANDSCAPE_HEIGHT == 720 && SV_VERTICAL_WIDTH == 720 &&
	      SV_VERTICAL_HEIGHT == 1280 && SV_FPS == 30 && SV_LANDSCAPE_KBPS == 4500 && SV_VERTICAL_KBPS == 3500);
}

static void test_fresh_video(void)
{
	struct sv_fresh_video v;
	env_clear();
	sv_fresh_video_get(fake_getenv, &v);
	CHECK(!v.from_env && v.landscape_width == 1280 && v.landscape_height == 720 && v.vertical_width == 720 &&
	      v.vertical_height == 1280 && v.fps == 30 && v.landscape_kbps == 4500 && v.vertical_kbps == 3500 &&
	      strcmp(v.x264_preset, "veryfast") == 0);
	env_set("CTD_OBS_FRESH_LANDSCAPE", "960x540");
	env_set("CTD_OBS_FRESH_VERTICAL", "540x960");
	env_set("CTD_OBS_FRESH_FPS", "25");
	env_set("CTD_OBS_FRESH_LANDSCAPE_KBPS", "2500");
	env_set("CTD_OBS_FRESH_VERTICAL_KBPS", "2000");
	env_set("CTD_OBS_FRESH_X264_PRESET", "superfast");
	sv_fresh_video_get(fake_getenv, &v);
	CHECK(v.from_env && v.landscape_width == 960 && v.landscape_height == 540 && v.vertical_width == 540 &&
	      v.vertical_height == 960 && v.fps == 25 && v.landscape_kbps == 2500 && v.vertical_kbps == 2000 &&
	      strcmp(v.x264_preset, "superfast") == 0);
	/* invalid values keep the defaults */
	env_clear();
	env_set("CTD_OBS_FRESH_LANDSCAPE", "1280x");
	env_set("CTD_OBS_FRESH_VERTICAL", "10x10");
	env_set("CTD_OBS_FRESH_FPS", "240");
	env_set("CTD_OBS_FRESH_LANDSCAPE_KBPS", "9x");
	env_set("CTD_OBS_FRESH_X264_PRESET", "placebo");
	sv_fresh_video_get(fake_getenv, &v);
	CHECK(!v.from_env && v.landscape_width == 1280 && v.vertical_height == 1280 && v.fps == 30 &&
	      v.landscape_kbps == 4500 && strcmp(v.x264_preset, "veryfast") == 0);
	env_clear();
	sv_fresh_video_get(NULL, &v);
	CHECK(v.landscape_width == 1280 && !v.from_env);
	/* the vertical canvas on a fresh profile: auto (off on software rendering), or as the environment says */
	env_clear();
	struct sv_fresh_video fa;
	sv_fresh_video_get(fake_getenv, &fa);
	CHECK(fa.vertical_canvas == SV_VCANVAS_AUTO && !fa.from_env);
	CHECK(sv_fresh_vertical_on(&fa, false) && !sv_fresh_vertical_on(&fa, true));
	env_set("CTD_OBS_FRESH_VERTICAL_CANVAS", "on");
	sv_fresh_video_get(fake_getenv, &fa);
	CHECK(fa.from_env && sv_fresh_vertical_on(&fa, true));
	env_clear();
	env_set("CTD_OBS_FRESH_VERTICAL_CANVAS", "off");
	sv_fresh_video_get(fake_getenv, &fa);
	CHECK(!sv_fresh_vertical_on(&fa, false));
	env_clear();
	env_set("CTD_OBS_FRESH_VERTICAL_CANVAS", "maybe");
	sv_fresh_video_get(fake_getenv, &fa);
	CHECK(fa.vertical_canvas == SV_VCANVAS_AUTO && !fa.from_env);
	env_clear();
}

int main(void)
{
	test_env();
	test_token();
	test_managed();
	test_stream();
	test_outputs();
	test_profile();
	test_fresh_video();
	test_plan();
	test_grid();
	if (failures) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	printf("supervised: all checks passed\n");
	return 0;
}
