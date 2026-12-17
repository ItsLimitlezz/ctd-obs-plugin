/*
 * Tests for the CTD Relay Feed source's rules (src/obs/relay-feed-core.c). C only: see CMakeLists.txt.
 */

#include "relay-feed-core.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                          \
	do {                                                                 \
		if (!(cond)) {                                               \
			fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                          \
		}                                                            \
	} while (0)

static void test_parse(void)
{
	struct rf_feed f;
	CHECK(rf_parse_feed("landscape", &f) && f.kind == RF_FEED_LANDSCAPE);
	CHECK(rf_parse_feed("vertical", &f) && f.kind == RF_FEED_VERTICAL);
	CHECK(rf_parse_feed("guest/q7m2x9k4tb", &f) && f.kind == RF_FEED_GUEST && strcmp(f.slot, "q7m2x9k4tb") == 0);
	CHECK(!rf_parse_feed("guest/", &f) && f.kind == RF_FEED_NONE);
	CHECK(!rf_parse_feed("guest/Q7M2", &f));         /* Relay's slots are lowercase */
	CHECK(!rf_parse_feed("guest/../../status", &f)); /* nothing that walks a path */
	CHECK(!rf_parse_feed("guest/abc?key=1", &f));
	CHECK(!rf_parse_feed("guest/0123456789abcdef", &f)); /* too long */
	CHECK(!rf_parse_feed("Landscape", &f));
	CHECK(!rf_parse_feed("", &f));
	CHECK(!rf_parse_feed(NULL, &f));

	char setting[32];
	rf_parse_feed("guest/c4n8w1p6zd", &f);
	rf_feed_setting(&f, setting, sizeof(setting));
	CHECK(strcmp(setting, "guest/c4n8w1p6zd") == 0);
	rf_parse_feed("vertical", &f);
	rf_feed_setting(&f, setting, sizeof(setting));
	CHECK(strcmp(setting, "vertical") == 0);
	f.kind = RF_FEED_NONE;
	rf_feed_setting(&f, setting, sizeof(setting));
	CHECK(setting[0] == '\0');
}

static void test_url(void)
{
	struct rf_feed f;
	char url[256];
	rf_parse_feed("landscape", &f);
	CHECK(rf_live_url("https://relay.example.com/api/v1", "default", &f, url, sizeof(url)));
	CHECK(strcmp(url, "https://relay.example.com/api/v1/profiles/default/feeds/landscape/live.m3u8") == 0);
	rf_parse_feed("guest/q7m2x9k4tb", &f);
	CHECK(rf_live_url("http://nas.local:30080/api/v1", "6f1d-a_b", &f, url, sizeof(url)));
	CHECK(strcmp(url, "http://nas.local:30080/api/v1/profiles/6f1d-a_b/guest-feeds/q7m2x9k4tb/live.m3u8") == 0);
	/* never a token or anything else in the URL; refuse what can't be put in a path */
	CHECK(!rf_live_url("https://relay.example.com/api/v1", "a/b", &f, url, sizeof(url)) && !url[0]);
	CHECK(!rf_live_url("https://relay.example.com/api/v1", "a?access_token=x", &f, url, sizeof(url)));
	CHECK(!rf_live_url("https://relay.example.com/api/v1", "", &f, url, sizeof(url)));
	CHECK(!rf_live_url("https://relay.example.com/api/v1/", "default", &f, url, sizeof(url)));
	CHECK(!rf_live_url("ftp://relay.example.com/api/v1", "default", &f, url, sizeof(url)));
	CHECK(!rf_live_url(NULL, "default", &f, url, sizeof(url)));
	struct rf_feed bad = {RF_FEED_GUEST, "../x"};
	CHECK(!rf_live_url("https://relay.example.com/api/v1", "default", &bad, url, sizeof(url)));
	char small[20];
	CHECK(!rf_live_url("https://relay.example.com/api/v1", "default", &f, small, sizeof(small)) && !small[0]);
}

static void test_classify(void)
{
	CHECK(rf_classify(200, NULL) == RF_STATE_CONNECTING);
	CHECK(rf_classify(0, NULL) == RF_STATE_UNREACHABLE);
	CHECK(rf_classify(401, "unauthenticated") == RF_STATE_TOKEN_REFUSED);
	CHECK(rf_classify(403, "missing_scope") == RF_STATE_NEED_VIDEO);
	CHECK(rf_classify(403, "") == RF_STATE_NEED_VIDEO);
	CHECK(rf_classify(403, "profile_forbidden") == RF_STATE_PROFILE_FORBIDDEN);
	CHECK(rf_classify(404, "feed_offline") == RF_STATE_OFFLINE);
	CHECK(rf_classify(404, "unknown_guest_feed") == RF_STATE_UNKNOWN_FEED);
	CHECK(rf_classify(404, "unknown_profile") == RF_STATE_UNKNOWN_FEED);
	CHECK(rf_classify(404, "not_found") == RF_STATE_UNSUPPORTED);
	CHECK(rf_classify(409, "feed_codec") == RF_STATE_CODEC);
	CHECK(rf_classify(410, "live_ended") == RF_STATE_RECONNECTING);
	CHECK(rf_classify(429, "viewer_cap") == RF_STATE_FULL);
	CHECK(rf_classify(429, "rate_limited") == RF_STATE_UNREACHABLE);
	CHECK(rf_classify(503, "live_off") == RF_STATE_WATCH_OFF);
	CHECK(rf_classify(503, "unavailable") == RF_STATE_UNREACHABLE);
	CHECK(rf_classify(502, NULL) == RF_STATE_UNREACHABLE);
}

static void test_wait(void)
{
	/* bounded everywhere, whatever the failures or Retry-After */
	for (int s = 0; s < RF_STATE_COUNT; s++)
		for (unsigned f = 0; f < 200; f++)
			for (int ra = 0; ra < 400; ra += 37) {
				const int ms = rf_wait_ms((enum rf_state)s, f, ra);
				CHECK(ms >= 500 && ms <= 60000);
			}
	/* grows with failures where it can't help to hurry, and stops growing */
	CHECK(rf_wait_ms(RF_STATE_UNREACHABLE, 1, 0) < rf_wait_ms(RF_STATE_UNREACHABLE, 4, 0));
	CHECK(rf_wait_ms(RF_STATE_UNREACHABLE, 50, 0) == 30000);
	CHECK(rf_wait_ms(RF_STATE_OFFLINE, 100, 0) == 10000);
	CHECK(rf_wait_ms(RF_STATE_RECONNECTING, 1, 0) == 500);
	/* Retry-After wins when it is longer, capped at a minute */
	CHECK(rf_wait_ms(RF_STATE_FULL, 1, 12) == 12000);
	CHECK(rf_wait_ms(RF_STATE_FULL, 1, 3600) == 60000);
	CHECK(rf_wait_ms(RF_STATE_NEED_VIDEO, 1, 0) == 30000);
	CHECK(rf_needs_person(RF_STATE_NEED_VIDEO) && !rf_needs_person(RF_STATE_OFFLINE));
}

static void test_titles(void)
{
	/* every state has a title the card's font can draw, a locale key and a log name */
	const char *font = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.,*-_:/!?()#+&\\=";
	for (int s = 0; s < RF_STATE_COUNT; s++) {
		const char *title = rf_card_title((enum rf_state)s);
		CHECK(title && *title);
		for (const char *c = title; *c; c++)
			CHECK(strchr(font, *c) != NULL);
		CHECK(strncmp(rf_state_text_key((enum rf_state)s), "RelayFeed.State.", 16) == 0);
		CHECK(*rf_state_name((enum rf_state)s) && strcmp(rf_state_name((enum rf_state)s), "?") != 0);
	}
}

static void test_feedback(void)
{
	struct rf_feed land, vert, guest;
	rf_parse_feed("landscape", &land);
	rf_parse_feed("vertical", &vert);
	rf_parse_feed("guest/q7m2x9k4tb", &guest);
	CHECK(rf_is_feedback("default", &land, "default", "landscape"));
	CHECK(rf_is_feedback("default", &vert, "default", "vertical"));
	CHECK(!rf_is_feedback("default", &land, "default", "vertical"));   /* another canvas */
	CHECK(!rf_is_feedback("default", &land, "club", "landscape"));     /* another profile's feed */
	CHECK(!rf_is_feedback("default", &guest, "default", "landscape")); /* extra feeds never loop */
	CHECK(!rf_is_feedback("default", &land, "", "landscape"));         /* this OBS sends nowhere */
}

static void test_rtsp(void)
{
	/* no rtspReadUrl: always HLS */
	CHECK(!rf_use_rtsp(false, 0) && !rf_use_rtsp(false, 7));
	/* RTSP first, three times; then HLS and RTSP take turns (HLS can say why a feed won't play) */
	CHECK(rf_use_rtsp(true, 0) && rf_use_rtsp(true, 1) && rf_use_rtsp(true, 2));
	CHECK(!rf_use_rtsp(true, 3) && rf_use_rtsp(true, 4) && !rf_use_rtsp(true, 5) && rf_use_rtsp(true, 6));

	char shown[256];
	CHECK(rf_rtsp_check("rtsp://ctdobs:s3cretPass@127.0.0.1:8554/live/show/guest/q7m2x9k4tb", shown,
			    sizeof(shown)));
	/* what may be logged: no user info */
	CHECK(strcmp(shown, "rtsp://127.0.0.1:8554/live/show/guest/q7m2x9k4tb") == 0);
	CHECK(rf_rtsp_check("rtsp://ctdobs:pw@[::1]:8554/x", shown, sizeof(shown)) &&
	      strcmp(shown, "rtsp://[::1]:8554/x") == 0);
	CHECK(rf_rtsp_check("rtsp://127.0.0.1/x", NULL, 0));
	/* only rtsp://, only 127.0.0.1 or ::1 */
	CHECK(!rf_rtsp_check("rtsps://ctdobs:pw@127.0.0.1:8554/x", shown, sizeof(shown)) && !shown[0]);
	CHECK(!rf_rtsp_check("rtmp://127.0.0.1/x", NULL, 0));
	CHECK(!rf_rtsp_check("srt://127.0.0.1:8890?streamid=read:x", NULL, 0));
	CHECK(!rf_rtsp_check("rtsp://ctdobs:pw@127.0.0.2:8554/x", NULL, 0));
	CHECK(!rf_rtsp_check("rtsp://ctdobs:pw@localhost:8554/x", NULL, 0));
	CHECK(!rf_rtsp_check("rtsp://ctdobs:pw@127.0.0.1.example.com:8554/x", NULL, 0));
	CHECK(!rf_rtsp_check("rtsp://ctdobs:pw@192.0.2.10:8554/x", NULL, 0));
	CHECK(!rf_rtsp_check("rtsp://a@b@127.0.0.1:8554/x", NULL, 0));
	CHECK(!rf_rtsp_check("rtsp://127.0.0.1:85x4/x", NULL, 0));
	CHECK(!rf_rtsp_check("rtsp://127.0.0.1:/x", NULL, 0));
	CHECK(!rf_rtsp_check("rtsp://127.0.0.1:8554", NULL, 0)); /* no path */
	CHECK(!rf_rtsp_check("rtsp://127.0.0.1:8554/x y", NULL, 0));
	CHECK(!rf_rtsp_check("rtsp://127.0.0.1:8554/x#f", NULL, 0));
	CHECK(!rf_rtsp_check("", NULL, 0) && !rf_rtsp_check(NULL, NULL, 0));
}

static void test_fit(void)
{
	CHECK(rf_scale_wanted(RF_SCALE_AUTO, true) && !rf_scale_wanted(RF_SCALE_AUTO, false));
	CHECK(rf_scale_wanted(RF_SCALE_ON, false) && rf_scale_wanted(RF_SCALE_ON, true));
	CHECK(!rf_scale_wanted(RF_SCALE_OFF, true) && !rf_scale_wanted(RF_SCALE_OFF, false));
	CHECK(rf_scale_wanted(7, true) && !rf_scale_wanted(-1, false)); /* anything else is Auto */

	int w = 0, h = 0;
	/* the server's case: a 1080p camera on a 1280x720 canvas, the vertical canvas off */
	CHECK(rf_fit_size(1920, 1080, 1280, 720, 0, 0, &w, &h) && w == 1280 && h == 720);
	/* 4K, and 1440p, the same */
	CHECK(rf_fit_size(3840, 2160, 1280, 720, 0, 0, &w, &h) && w == 1280 && h == 720);
	CHECK(rf_fit_size(2560, 1440, 1280, 720, 0, 0, &w, &h) && w == 1280 && h == 720);
	/* never up, nor to the same size */
	w = h = 0;
	CHECK(!rf_fit_size(1280, 720, 1280, 720, 0, 0, &w, &h) && w == 0 && h == 0);
	CHECK(!rf_fit_size(960, 540, 1280, 720, 0, 0, &w, &h));
	CHECK(!rf_fit_size(1920, 1080, 1920, 1080, 0, 0, &w, &h));
	CHECK(!rf_fit_size(1920, 1080, 3840, 2160, 0, 0, &w, &h));
	/* fitted inside: a 4:3 camera keeps the canvas's height, a portrait phone too */
	CHECK(rf_fit_size(1440, 1080, 1280, 720, 0, 0, &w, &h) && w == 960 && h == 720);
	CHECK(rf_fit_size(1080, 1920, 1280, 720, 0, 0, &w, &h) && w == 406 && h == 720);
	/* an ultrawide camera keeps the canvas's width */
	CHECK(rf_fit_size(2560, 1080, 1280, 720, 0, 0, &w, &h) && w == 1280 && h == 540);
	/* a 1080p canvas: 4K comes down to it, 1080p stays */
	CHECK(rf_fit_size(3840, 2160, 1920, 1080, 0, 0, &w, &h) && w == 1920 && h == 1080);
	/* even sizes for 4:2:0 */
	CHECK(rf_fit_size(1920, 1080, 853, 480, 0, 0, &w, &h) && w == 854 && h == 480);
	CHECK(rf_fit_size(1920, 1080, 1000, 1000, 0, 0, &w, &h) && w == 1000 && h == 562);

	/* the vertical canvas on (720x1280): a 9:16 crop of the picture needs 1280 lines, so 1080p stays as it is */
	CHECK(!rf_fit_size(1920, 1080, 1280, 720, 720, 1280, &w, &h));
	/* 4K comes down only as far as the vertical crop needs */
	CHECK(rf_fit_size(3840, 2160, 1280, 720, 720, 1280, &w, &h) && w == 2276 && h == 1280);
	/* a smaller vertical canvas (405x720) needs no more than the landscape one */
	CHECK(rf_fit_size(1920, 1080, 1280, 720, 406, 720, &w, &h) && w == 1280 && h == 720);
	/* 1080p landscape with a 1080x1920 vertical canvas: 4K down to 1920 lines */
	CHECK(rf_fit_size(3840, 2160, 1920, 1080, 1080, 1920, &w, &h) && w == 3414 && h == 1920);
	/* a portrait camera on the vertical canvas: covers 720 wide */
	CHECK(rf_fit_size(1080, 1920, 1280, 720, 720, 1280, &w, &h) && w == 720 && h == 1280);

	/* nothing to go by */
	CHECK(!rf_fit_size(0, 1080, 1280, 720, 0, 0, &w, &h));
	CHECK(!rf_fit_size(1920, 1080, 0, 0, 0, 0, &w, &h));
	CHECK(!rf_fit_size(1920, 1080, 1280, 720, 0, 0, NULL, &h));
	/* tiny canvases still give a picture */
	CHECK(rf_fit_size(1920, 1080, 1, 1, 0, 0, &w, &h) && w == 2 && h == 2);
}

int main(void)
{
	test_parse();
	test_url();
	test_classify();
	test_wait();
	test_titles();
	test_feedback();
	test_rtsp();
	test_fit();
	if (failures) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	printf("relay-feed: all checks passed\n");
	return 0;
}
