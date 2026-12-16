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
	CHECK(sv_relay_url_ok("https://relay.example.com/api/v1"));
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
		 "srt://127.0.0.1:8890?streamid=publish:live/show/landscape:key=K1&latency=20000&passphrase=p4ssphr4se1"},
		{"vertical", "srt://127.0.0.1:8890?streamid=publish:live/show/vertical:key=K2&latency=20000"},
	};
	sv_stream_targets(both, 2, &t);
	CHECK(t.any && t.landscape.url == both[0].srt_url && t.vertical.url == both[1].srt_url);
	CHECK(!t.landscape.reason && !t.vertical.reason);

	/* one present, one null (an input not marked "fed by CTD OBS (server)"): that one stays unset, with why */
	const struct sv_ingest_feed landscape_only[] = {{"landscape", both[0].srt_url}, {"vertical", NULL}};
	sv_stream_targets(landscape_only, 2, &t);
	CHECK(t.any && t.landscape.url && !t.vertical.url && strstr(t.vertical.reason, "fed by CTD OBS (server)"));
	const struct sv_ingest_feed vertical_only[] = {{"landscape", ""}, {"vertical", both[1].srt_url}};
	sv_stream_targets(vertical_only, 2, &t);
	CHECK(t.any && !t.landscape.url && t.vertical.url == both[1].srt_url && strstr(t.landscape.reason, "srtUrl"));

	/* both null (SRT off): nothing to set, never RTMP instead */
	const struct sv_ingest_feed none[] = {{"landscape", NULL}, {"vertical", NULL}};
	sv_stream_targets(none, 2, &t);
	CHECK(!t.any && !t.landscape.url && !t.vertical.url && t.landscape.reason && t.vertical.reason);

	/* the public ingest address, a LAN one or RTMP: not loopback SRT */
	const struct sv_ingest_feed public_host[] = {{"landscape", "srt://relay.example.com:8890?streamid=x"},
						     {"vertical", "srt://192.0.2.10:8890?streamid=y"}};
	sv_stream_targets(public_host, 2, &t);
	CHECK(!t.any && strstr(t.landscape.reason, "loopback") && strstr(t.vertical.reason, "loopback"));
	const struct sv_ingest_feed rtmp[] = {{"landscape", "rtmp://127.0.0.1:1935/live"}};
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

int main(void)
{
	test_env();
	test_token();
	test_managed();
	test_stream();
	test_plan();
	test_grid();
	if (failures) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	printf("supervised: all checks passed\n");
	return 0;
}
