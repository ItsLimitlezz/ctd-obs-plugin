/*
 * CTD OBS F6 timecode sync: the pure-C decisions (src/sync/sync-plan.c) and the plain-text SEI timecode
 * (src/engine/tc-text.c). docs/timecode-sync.md.
 */

#include "sync-plan.h"
#include "tc-text.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int checks, failures;

#define CHECK(cond)                                                                   \
	do {                                                                          \
		checks++;                                                             \
		if (!(cond)) {                                                        \
			failures++;                                                   \
			fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #cond); \
		}                                                                     \
	} while (0)

/* ------------------------------------------------------------------------------------------- text timecode --- */

static void user_data(unsigned char *out, size_t *size, const char *text)
{
	for (int i = 0; i < 16; i++)
		out[i] = (unsigned char)(0xA0 + i); /* any UUID */
	const size_t n = strlen(text);
	memcpy(out + 16, text, n);
	*size = 16 + n;
}

static void test_tc_text(void)
{
	unsigned char buf[600];
	size_t n;
	struct tc_text tc;

	user_data(buf, &n, "18:33:19:21");
	CHECK(tc_text_from_user_data(buf, n, &tc));
	CHECK(tc.hours == 18 && tc.minutes == 33 && tc.seconds == 19 && tc.frames == 21 && !tc.drop_frame);

	user_data(buf, &n, "TC=01:02:03;04 extra");
	CHECK(tc_text_from_user_data(buf, n, &tc));
	CHECK(tc.hours == 1 && tc.minutes == 2 && tc.seconds == 3 && tc.frames == 4 && tc.drop_frame);

	user_data(buf, &n, "23.59.59.29");
	CHECK(tc_text_from_user_data(buf, n, &tc));
	CHECK(tc.hours == 23 && tc.minutes == 59 && tc.seconds == 59 && tc.frames == 29);

	/* out of range, malformed, part of a longer number */
	user_data(buf, &n, "24:00:00:00");
	CHECK(!tc_text_from_user_data(buf, n, &tc));
	user_data(buf, &n, "12:60:00:00");
	CHECK(!tc_text_from_user_data(buf, n, &tc));
	user_data(buf, &n, "12:00:00");
	CHECK(!tc_text_from_user_data(buf, n, &tc));
	user_data(buf, &n, "112:00:00:00");
	CHECK(!tc_text_from_user_data(buf, n, &tc));
	user_data(buf, &n, "12:00:00:001");
	CHECK(!tc_text_from_user_data(buf, n, &tc));
	user_data(buf, &n, "x264 - core 164 r3108");
	CHECK(!tc_text_from_user_data(buf, n, &tc));

	/* the UUID's bytes are never read as text */
	memcpy(buf, "10:00:00:00abcde", 16);
	n = 16;
	CHECK(!tc_text_from_user_data(buf, n, &tc));
	CHECK(!tc_text_from_user_data(buf, 10, &tc));
	CHECK(!tc_text_from_user_data(NULL, 40, &tc));

	/* only the first 256 bytes of text are looked at */
	memset(buf + 16, ' ', 300);
	memcpy(buf + 16 + 240, "01:02:03:04", 11);
	CHECK(tc_text_from_user_data(buf, 16 + 300, &tc));
	memset(buf + 16, ' ', 300);
	memcpy(buf + 16 + 250, "01:02:03:04", 11);
	CHECK(!tc_text_from_user_data(buf, 16 + 300, &tc));

	/* the first valid one wins */
	user_data(buf, &n, "99:99:99:99 05:06:07:08 09:10:11:12");
	CHECK(tc_text_from_user_data(buf, n, &tc));
	CHECK(tc.hours == 5 && tc.frames == 8);
}

static void test_tc_rate(void)
{
	struct tc_rate r;
	/* before the frame numbers wrap: the stream's rate, unless the measured rate says it's wrong */
	tc_rate_reset(&r);
	CHECK(fabs(tc_rate_update(&r, 3, false, 25, 0) - 25) < 1e-9);
	tc_rate_reset(&r);
	CHECK(fabs(tc_rate_update(&r, 3, false, 50, 25.1) - 25) < 1e-9); /* the probe said double */
	tc_rate_reset(&r);
	CHECK(fabs(tc_rate_update(&r, 3, false, 0, 24.9) - 25) < 1e-9); /* the probe said nothing */
	tc_rate_reset(&r);
	CHECK(tc_rate_update(&r, 3, false, 0, 0) == 0);
	CHECK(fabs(tc_rate_update(&r, 4, false, 29.97, 29.9) - 29.97) < 1e-9);
	/* once wrapped: the frame numbers decide, whatever the probe said */
	tc_rate_reset(&r);
	double fps = 0;
	for (int f = 10; f < 25; f++)
		fps = tc_rate_update(&r, f, false, 0, 0);
	fps = tc_rate_update(&r, 0, false, 50, 0);
	CHECK(fabs(fps - 25) < 1e-9);
	tc_rate_reset(&r);
	for (int f = 0; f < 30; f++)
		tc_rate_update(&r, f, true, 0, 0);
	CHECK(fabs(tc_rate_update(&r, 2, true, 0, 0) - 29.97) < 0.001); /* drop frame starts at :02 */
	tc_rate_reset(&r);
	for (int f = 0; f < 30; f++)
		tc_rate_update(&r, f, false, 30, 0);
	CHECK(fabs(tc_rate_update(&r, 0, false, 30, 0) - 30) < 1e-9);
	tc_rate_reset(&r);
	for (int f = 0; f < 30; f++)
		tc_rate_update(&r, f, false, 29.97, 0);
	CHECK(fabs(tc_rate_update(&r, 0, false, 29.97, 0) - 29.97) < 0.001); /* non-drop 29.97 */
	tc_rate_reset(&r);
	for (int f = 0; f < 60; f++)
		tc_rate_update(&r, f, false, 0, 0);
	CHECK(fabs(tc_rate_update(&r, 0, false, 0, 0) - 60) < 1e-9);
	tc_rate_reset(&r);
	for (int f = 0; f < 24; f++)
		tc_rate_update(&r, f, false, 23.976, 0);
	CHECK(fabs(tc_rate_update(&r, 0, false, 23.976, 0) - 23.976) < 0.001);
	tc_rate_reset(&r);
	for (int f = 0; f < 50; f++)
		tc_rate_update(&r, f, false, 25, 0);
	CHECK(fabs(tc_rate_update(&r, 0, false, 25, 0) - 50) < 1e-9);
}

/* ------------------------------------------------------------------------------------------- hold while live --- */

static void test_hold(void)
{
	struct sync_hold h = {0};
	struct sync_hold_step s;

	/* off-air: applied, the first lock's jump stands */
	s = sync_hold_update(&h, 180, true, false, false, false, false);
	CHECK(s.apply && s.delay_ms == 180 && s.jump && !h.pending);
	/* the same again: nothing to do */
	s = sync_hold_update(&h, 180, false, false, false, false, false);
	CHECK(!s.apply && !h.pending);

	/* live, Auto-sync off: held */
	s = sync_hold_update(&h, 240, false, true, false, false, false);
	CHECK(!s.apply && h.pending && h.pending_ms == 240 && h.applied_ms == 180);
	/* a newer wish replaces the pending one */
	s = sync_hold_update(&h, 260, false, true, false, false, false);
	CHECK(!s.apply && h.pending && h.pending_ms == 260);
	/* the controller changes its mind back: nothing pending */
	s = sync_hold_update(&h, 180, false, true, false, false, false);
	CHECK(!s.apply && !h.pending);
	/* Sync all: applied, ramped even if the controller would jump */
	s = sync_hold_update(&h, 300, true, true, false, false, false);
	CHECK(!s.apply && h.pending);
	s = sync_hold_update(&h, 300, true, true, false, true, false);
	CHECK(s.apply && s.delay_ms == 300 && !s.jump && !h.pending && h.applied_ms == 300);

	/* live, Auto-sync on: applied; a first lock may jump */
	struct sync_hold a = {0};
	s = sync_hold_update(&a, 420, true, true, true, false, false);
	CHECK(s.apply && s.delay_ms == 420 && s.jump);
	s = sync_hold_update(&a, 400, false, true, true, false, false);
	CHECK(s.apply && s.delay_ms == 400 && !s.jump);

	/* live, asked (a nudge): applied at once */
	struct sync_hold n = {0};
	sync_hold_update(&n, 100, false, false, false, false, false);
	s = sync_hold_update(&n, 140, false, true, false, false, true);
	CHECK(s.apply && s.delay_ms == 140 && !h.pending);

	/* a member that joins while live waits for Sync all */
	struct sync_hold j = {0};
	s = sync_hold_update(&j, 80, true, true, false, false, false);
	CHECK(!s.apply && j.pending && j.pending_ms == 80 && !j.applied_once);
	s = sync_hold_update(&j, 80, true, true, false, true, false);
	CHECK(s.apply && s.delay_ms == 80 && !s.jump);
	/* a joining member wanting 0 while live is still a change to apply once (nothing applied yet) */
	struct sync_hold z = {0};
	s = sync_hold_update(&z, 0, false, true, false, false, false);
	CHECK(!s.apply && z.pending && z.pending_ms == 0);
	/* going off-air applies what waits */
	s = sync_hold_update(&z, 0, false, false, false, false, false);
	CHECK(s.apply && s.delay_ms == 0 && !z.pending);
}

/* ------------------------------------------------------------------------------------------- local members --- */

static void test_time_of_day(void)
{
	double behind;
	CHECK(sync_is_time_of_day(36000.0, 36000.4, &behind) && fabs(behind - 400) < 1e-6);
	CHECK(sync_is_time_of_day(36000.0, 35999.0, &behind) && fabs(behind + 1000) < 1e-6);
	CHECK(!sync_is_time_of_day(36000.0, 36011.0, &behind));
	CHECK(!sync_is_time_of_day(3600.0, 36000.0, NULL));
	/* across midnight: the timecode just before, the clock just after */
	CHECK(sync_is_time_of_day(86399.5, 0.3, &behind) && fabs(behind - 800) < 1e-6);
	CHECK(sync_is_time_of_day(0.2, 86399.9, &behind) && fabs(behind + 300) < 1e-6);
}

static void test_local_delay(void)
{
	enum sync_line line;
	/* fixed latency: N + nudge */
	CHECK(sync_local_delay(SYNC_FIXED_LATENCY, 800, false, 0, 0, 1000, &line) == 800 && line == SYNC_LINE_FIXED);
	CHECK(sync_local_delay(SYNC_FIXED_LATENCY, 800, false, 0, -40, 1000, &line) == 760);
	/* align, time of day known: how far behind + nudge */
	CHECK(sync_local_delay(SYNC_ALIGN_TO_SLOWEST, 0, true, 612.4, 0, 1000, &line) == 612 &&
	      line == SYNC_LINE_REFERENCE);
	CHECK(sync_local_delay(SYNC_ALIGN_TO_SLOWEST, 0, true, 612.6, 33, 1000, &line) == 646);
	/* not known: the nudge only */
	CHECK(sync_local_delay(SYNC_ALIGN_TO_SLOWEST, 0, false, 612, 120, 1000, &line) == 120 &&
	      line == SYNC_LINE_BY_HAND);
	/* held between 0 and the max; the nudge held to ±5000 */
	CHECK(sync_local_delay(SYNC_ALIGN_TO_SLOWEST, 0, false, 0, -50, 1000, NULL) == 0);
	CHECK(sync_local_delay(SYNC_FIXED_LATENCY, 4000, false, 0, 2000, 5000, NULL) == 5000);
	CHECK(sync_local_delay(SYNC_FIXED_LATENCY, 3000, false, 0, 0, 0, NULL) == 1000); /* unset max: 1000 */
	CHECK(sync_clamp_nudge(9000) == 5000 && sync_clamp_nudge(-9000) == -5000 && sync_clamp_nudge(12) == 12);
	/* a clock ahead of the timecode (negative behind) gives no delay */
	CHECK(sync_local_delay(SYNC_ALIGN_TO_SLOWEST, 0, true, -300, 0, 1000, NULL) == 0);

	CHECK(sync_nudge_step(true, 30) == 33);
	CHECK(sync_nudge_step(true, 59.94) == 17);
	CHECK(sync_nudge_step(true, 25) == 40);
	CHECK(sync_nudge_step(false, 30) == 10);
	CHECK(sync_nudge_step(true, 0) == 10);
}

static void test_filters(void)
{
	bool limited;
	CHECK(sync_filter_for(false, false) == SYNC_FILTER_NONE);
	CHECK(sync_filter_for(true, true) == SYNC_FILTER_ASYNC);
	CHECK(sync_filter_for(true, false) == SYNC_FILTER_RENDER);
	CHECK(strcmp(sync_filter_id(SYNC_FILTER_ASYNC), "async_delay_filter") == 0);
	CHECK(strcmp(sync_filter_id(SYNC_FILTER_RENDER), "gpu_delay") == 0);
	CHECK(sync_filter_id(SYNC_FILTER_NONE) == NULL);
	CHECK(sync_filter_clamp(SYNC_FILTER_RENDER, 450, &limited) == 450 && !limited);
	CHECK(sync_filter_clamp(SYNC_FILTER_RENDER, 600, &limited) == 500 && limited);
	CHECK(sync_filter_clamp(SYNC_FILTER_ASYNC, 4800, &limited) == 4800 && !limited);
	CHECK(sync_filter_clamp(SYNC_FILTER_ASYNC, 25000, &limited) == 20000 && limited);
	CHECK(sync_filter_clamp(SYNC_FILTER_ASYNC, -5, &limited) == 0 && !limited);
}

/* ------------------------------------------------------------------------------------- CTD Relay feed timing --- */

static const char *TIMING =
	"{ \"profileId\": \"default\", \"enabled\": true, \"maxFeeds\": 8, \"measuredFeeds\": 3, \"windowMs\": 30000,"
	"  \"idleStopMs\": 30000, \"serverTime\": 1795000000600,"
	"  \"feeds\": ["
	"    { \"id\": \"landscape\", \"feed\": \"landscape\", \"slot\": null, \"name\": null, \"online\": true,"
	"      \"measuring\": true, \"streamTimeMs\": 3605233, \"receivedAt\": 1795000000512, \"sourceTimecode\": null,"
	"      \"sourceTimecodeStreamTimeMs\": null, \"transitMs\": 14, \"arrivalOffsetMs\": 1791394767265,"
	"      \"jitterMs\": 2.3, \"fps\": 60 },"
	"    { \"id\": \"vertical\", \"feed\": \"vertical\", \"slot\": null, \"name\": null, \"online\": false,"
	"      \"measuring\": false, \"streamTimeMs\": null, \"receivedAt\": null, \"sourceTimecode\": null,"
	"      \"sourceTimecodeStreamTimeMs\": null, \"transitMs\": null, \"arrivalOffsetMs\": null, \"jitterMs\": null,"
	"      \"fps\": null },"
	"    { \"id\": \"guest/q7m2x9k4tb\", \"feed\": \"guest\", \"slot\": \"q7m2x9k4tb\", \"name\": \"Remote cam 1\","
	"      \"online\": true, \"measuring\": true, \"streamTimeMs\": 912400, \"receivedAt\": 1795000000498,"
	"      \"sourceTimecode\": \"18:33:19:21\", \"sourceTimecodeStreamTimeMs\": 911400, \"transitMs\": 180,"
	"      \"arrivalOffsetMs\": 1794999087918, \"jitterMs\": 11.6, \"fps\": 29.97 }"
	"  ] }";

static void test_relay_timing(void)
{
	static struct relay_timing t;
	CHECK(relay_timing_parse(TIMING, strlen(TIMING), &t));
	CHECK(t.enabled && t.max_feeds == 8 && t.measured_feeds == 3 && t.server_time == 1795000000600ll);
	CHECK(t.count == 3);
	const struct relay_feed_timing *l = relay_timing_find(&t, "landscape");
	CHECK(l && l->online && l->measuring && l->has_numbers && l->transit_ms == 14 && l->fps == 60);
	CHECK(l && fabs(l->jitter_ms - 2.3) < 1e-9 && l->arrival_offset_ms == 1791394767265ll && !l->timecode[0]);
	CHECK(l && l->stream_time_ms == 3605233 && l->received_at == 1795000000512ll && !l->name[0]);
	const struct relay_feed_timing *v = relay_timing_find(&t, "vertical");
	CHECK(v && !v->online && !v->measuring && !v->has_numbers && v->transit_ms == 0 && v->fps == 0);
	const struct relay_feed_timing *g = relay_timing_find(&t, "guest/q7m2x9k4tb");
	CHECK(g && strcmp(g->feed, "guest") == 0 && strcmp(g->name, "Remote cam 1") == 0);
	CHECK(g && strcmp(g->timecode, "18:33:19:21") == 0 && g->transit_ms == 180 && fabs(g->fps - 29.97) < 1e-9);
	CHECK(relay_timing_find(&t, "guest/nope") == NULL && relay_timing_find(&t, "") == NULL);

	/* matching a CTD Live source's MediaMTX path */
	CHECK(relay_timing_find_for_path(&t, "guest/q7m2x9k4tb") == g);
	CHECK(relay_timing_find_for_path(&t, "relay/guest/q7m2x9k4tb") == g);
	CHECK(relay_timing_find_for_path(&t, "guest/q7m2x9k4tbX") == NULL);
	CHECK(relay_timing_find_for_path(&t, "xguest/q7m2x9k4tb") == NULL);
	CHECK(relay_timing_find_for_path(&t, "live/dprtmnt/landscape") == l);
	CHECK(relay_timing_find_for_path(&t, "landscape") == l);
	CHECK(relay_timing_find_for_path(&t, "live/vertical?key=abc") == v);
	CHECK(relay_timing_find_for_path(&t, "live/cam1") == NULL);
	CHECK(relay_timing_find_for_path(&t, "") == NULL && relay_timing_find_for_path(NULL, "landscape") == NULL);
	/* numbers that don't fit an int64 (or aren't finite) count as missing, never an undefined cast */
	static const char *HUGE_NUMBERS =
		"{\"feeds\": [{\"id\": \"landscape\", \"streamTimeMs\": 1e300, \"receivedAt\": 5,"
		" \"arrivalOffsetMs\": -1e19, \"transitMs\": 1e999},"
		" {\"id\": \"vertical\", \"streamTimeMs\": 9.0e18, \"receivedAt\": -9.0e18, \"arrivalOffsetMs\": 12}]}";
	static struct relay_timing h;
	CHECK(relay_timing_parse(HUGE_NUMBERS, strlen(HUGE_NUMBERS), &h) && h.count == 2);
	CHECK(!h.feeds[0].has_numbers && h.feeds[0].stream_time_ms == 0 && h.feeds[0].received_at == 0);
	CHECK(h.feeds[0].arrival_offset_ms == 0 && isfinite(h.feeds[0].transit_ms));
	CHECK(h.feeds[1].has_numbers && h.feeds[1].stream_time_ms == 9000000000000000000ll);
	CHECK(h.feeds[1].received_at == -9000000000000000000ll && h.feeds[1].arrival_offset_ms == 12);

	/* what a refusal means (docs/timecode-sync.md) */
	CHECK(relay_timing_refusal(404, "unknown_profile") == RELAY_TIMING_REFUSAL_FAILED);
	CHECK(relay_timing_refusal(404, "not_found") == RELAY_TIMING_REFUSAL_OLD_RELAY);
	CHECK(relay_timing_refusal(404, "") == RELAY_TIMING_REFUSAL_OLD_RELAY);
	CHECK(relay_timing_refusal(404, NULL) == RELAY_TIMING_REFUSAL_OLD_RELAY);
	CHECK(relay_timing_refusal(403, "missing_scope") == RELAY_TIMING_REFUSAL_NO_SCOPE);
	CHECK(relay_timing_refusal(403, "forbidden") == RELAY_TIMING_REFUSAL_FAILED);
	CHECK(relay_timing_refusal(403, NULL) == RELAY_TIMING_REFUSAL_FAILED);
	CHECK(relay_timing_refusal(200, "") == RELAY_TIMING_REFUSAL_FAILED);
	CHECK(relay_timing_refusal(0, NULL) == RELAY_TIMING_REFUSAL_FAILED);
	CHECK(relay_timing_refusal(500, "missing_scope") == RELAY_TIMING_REFUSAL_FAILED);

	/* an approveUrl the dock may open */
	CHECK(relay_url_is_web("https://relay.example/settings/api?pairing=abc"));
	CHECK(relay_url_is_web("http://192.0.2.10:8080/approve"));
	CHECK(relay_url_is_web("HTTPS://relay.example/"));
	CHECK(!relay_url_is_web("file:///etc/passwd"));
	CHECK(!relay_url_is_web("javascript:alert(1)"));
	CHECK(!relay_url_is_web("smb://host/share"));
	CHECK(!relay_url_is_web("https://"));
	CHECK(!relay_url_is_web("https:///path"));
	CHECK(!relay_url_is_web("https://relay.example/a b"));
	CHECK(!relay_url_is_web("https://relay.example/\n"));
	CHECK(!relay_url_is_web("/relative/path"));
	CHECK(!relay_url_is_web(""));
	CHECK(!relay_url_is_web(NULL));

	/* worth asking Relay about, before any timing has been read */
	CHECK(relay_path_looks_like_feed("guest/q7m2x9k4tb"));
	CHECK(relay_path_looks_like_feed("relay/guest/abc"));
	CHECK(relay_path_looks_like_feed("live/dprtmnt/landscape"));
	CHECK(relay_path_looks_like_feed("vertical?key=1"));
	CHECK(!relay_path_looks_like_feed("guest/"));
	CHECK(!relay_path_looks_like_feed("myguest/abc"));
	CHECK(!relay_path_looks_like_feed("live/cam1"));
	CHECK(!relay_path_looks_like_feed("live/landscapes"));
	CHECK(!relay_path_looks_like_feed(""));
	CHECK(!relay_path_looks_like_feed(NULL));

	/* timing off on the server; not timing at all; feeds without an id are skipped */
	const char *off = "{\"enabled\":false,\"maxFeeds\":0,\"measuredFeeds\":0,\"feeds\":[{\"id\":\"landscape\","
			  "\"online\":true,\"measuring\":false},{\"online\":true}]}";
	CHECK(relay_timing_parse(off, strlen(off), &t) && !t.enabled && t.count == 1 && !t.feeds[0].has_numbers);
	CHECK(!relay_timing_parse("{\"error\":\"missing_scope\"}", 25, &t));
	CHECK(!relay_timing_parse("[]", 2, &t));
	CHECK(!relay_timing_parse("not json", 8, &t));
	CHECK(!relay_timing_parse(NULL, 0, &t));
}

/* ------------------------------------------------------------------------------------------------- reasons --- */

static void test_reasons(void)
{
	struct relay_feed_timing with_tc = {.online = true, .has_numbers = true};
	snprintf(with_tc.timecode, sizeof(with_tc.timecode), "10:00:00:00");
	struct relay_feed_timing without_tc = {.online = true, .has_numbers = true};
	struct relay_feed_timing offline = {.online = false};

	CHECK(sync_member_reason(SYNC_KIND_LOCAL, false, false, false, NULL, SYNC_LINE_FIXED) ==
	      SYNC_REASON_LOCAL_LINE);
	CHECK(sync_member_reason(SYNC_KIND_LOCAL, false, false, false, NULL, SYNC_LINE_BY_HAND) ==
	      SYNC_REASON_LOCAL_BY_HAND);
	CHECK(sync_member_reason(SYNC_KIND_TIMECODE, true, true, true, &without_tc, SYNC_LINE_BY_HAND) ==
	      SYNC_REASON_NONE);
	CHECK(sync_member_reason(SYNC_KIND_TIMECODE, false, false, false, &with_tc, SYNC_LINE_BY_HAND) ==
	      SYNC_REASON_RELAY_SEES_SEI);
	CHECK(sync_member_reason(SYNC_KIND_TIMECODE, true, false, false, &with_tc, SYNC_LINE_BY_HAND) ==
	      SYNC_REASON_RELAY_SEES_SEI); /* LTC set, but the timecode is in the SEI */
	CHECK(sync_member_reason(SYNC_KIND_TIMECODE, false, false, false, NULL, SYNC_LINE_BY_HAND) ==
	      SYNC_REASON_TIMECODE_OFF);
	CHECK(sync_member_reason(SYNC_KIND_TIMECODE, true, true, false, &without_tc, SYNC_LINE_BY_HAND) ==
	      SYNC_REASON_RELAY_SEES_NONE);
	CHECK(sync_member_reason(SYNC_KIND_TIMECODE, true, true, false, NULL, SYNC_LINE_BY_HAND) ==
	      SYNC_REASON_NO_TIMECODE);
	CHECK(sync_member_reason(SYNC_KIND_TIMECODE, true, true, false, &offline, SYNC_LINE_BY_HAND) ==
	      SYNC_REASON_FEED_OFFLINE);
	CHECK(strcmp(sync_reason_name(SYNC_REASON_RELAY_SEES_SEI), "relay-sees-sei") == 0);
	CHECK(strcmp(sync_reason_name(SYNC_REASON_NONE), "") == 0);
}

static void test_line_steady(void)
{
	struct sync_line_track t;
	sync_line_reset(&t);
	const uint64_t s = 1000000000ull;
	/* the first value is taken at once */
	CHECK(fabs(sync_line_steady(&t, 612.0, 16.7, 10 * s) - 612.0) < 1e-9);
	/* wobbles of a few ms, ten times a second for 10 s, never move it */
	bool moved = false;
	for (int i = 1; i <= 100; i++) {
		const double raw = 612.0 + ((i % 5) - 2) * 1.5 + i * 0.05; /* ±3 ms plus a 5 ms drift */
		moved |= sync_line_steady(&t, raw, 16.7, 10 * s + (uint64_t)i * s / 10) != 612.0;
	}
	CHECK(!moved);
	/* a real change (the reference got 200 ms slower): not before 2 s off, then it moves to the median */
	uint64_t now = 20 * s;
	double v = 0;
	bool early = false;
	for (int i = 0; i < 70; i++) {
		v = sync_line_steady(&t, 812.0, 16.7, now);
		if (i < 15 && v != 612.0)
			early = true;
		now += s / 10;
	}
	CHECK(!early);
	CHECK(fabs(v - 812.0) < 1.0);
	/* a short spike (under 2 s) is ignored */
	for (int i = 0; i < 10; i++)
		v = sync_line_steady(&t, 1500.0, 16.7, now += s / 10);
	for (int i = 0; i < 60; i++)
		v = sync_line_steady(&t, 812.0, 16.7, now += s / 10);
	CHECK(fabs(v - 812.0) < 1.0);
	sync_line_reset(&t);
	CHECK(!t.has_value);
}

/* the controller's "now" helper, across midnight */
static void test_input_now(void)
{
	struct sync_input in = {.timecode = true, .pinned = true, .tc_seconds = 86399.8, .pin_ns = 1000000000ull};
	CHECK(fabs(sync_input_now(&in, 1500000000ull) - 0.3) < 1e-6);
	in.tc_seconds = 100.0;
	CHECK(fabs(sync_input_now(&in, 3000000000ull) - 102.0) < 1e-6);
}

int main(void)
{
	test_tc_text();
	test_tc_rate();
	test_hold();
	test_time_of_day();
	test_local_delay();
	test_filters();
	test_relay_timing();
	test_reasons();
	test_input_now();
	test_line_steady();
	printf("%d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
