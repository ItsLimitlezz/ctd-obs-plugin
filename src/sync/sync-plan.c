/*
 * CTD OBS F6, timecode sync: the decisions around the sync group controller. See sync-plan.h.
 */

#include "sync-plan.h"

#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------------------------- hold while live --- */

struct sync_hold_step sync_hold_update(struct sync_hold *h, int wanted_ms, bool jump, bool live, bool auto_sync,
				       bool sync_now, bool asked)
{
	struct sync_hold_step step = {false, h->applied_ms, false};
	if (h->applied_once && wanted_ms == h->applied_ms) {
		h->pending = false; /* back where it is (the controller changed its mind): nothing waits */
		return step;
	}
	if (!live || auto_sync || sync_now || asked) {
		h->applied_once = true;
		h->applied_ms = wanted_ms;
		h->pending = false;
		step.apply = true;
		step.delay_ms = wanted_ms;
		/* off-air the controller's jump stands; on air only Auto-sync may jump (Sync all ramps) */
		step.jump = jump && (!live || auto_sync);
		return step;
	}
	h->pending = true;
	h->pending_ms = wanted_ms;
	return step;
}

/* ------------------------------------------------------------------------------------------- local members --- */

#define DAY_S 86400.0

bool sync_is_time_of_day(double tc_seconds, double tod_seconds, double *behind_ms)
{
	double d = tod_seconds - tc_seconds;
	while (d > DAY_S / 2)
		d -= DAY_S;
	while (d < -DAY_S / 2)
		d += DAY_S;
	if (behind_ms)
		*behind_ms = d * 1000.0;
	return fabs(d) <= SYNC_TIME_OF_DAY_WINDOW_S;
}

int sync_clamp_nudge(int nudge_ms)
{
	return nudge_ms < -SYNC_NUDGE_LIMIT_MS  ? -SYNC_NUDGE_LIMIT_MS
	       : nudge_ms > SYNC_NUDGE_LIMIT_MS ? SYNC_NUDGE_LIMIT_MS
						: nudge_ms;
}

int sync_local_delay(enum sync_mode mode, int fixed_latency_ms, bool reference_known, double reference_behind_ms,
		     int nudge_ms, int max_delay_ms, enum sync_line *line)
{
	double base = 0;
	enum sync_line how = SYNC_LINE_BY_HAND;
	if (mode == SYNC_FIXED_LATENCY) {
		base = fixed_latency_ms;
		how = SYNC_LINE_FIXED;
	} else if (reference_known) {
		base = reference_behind_ms;
		how = SYNC_LINE_REFERENCE;
	}
	if (line)
		*line = how;
	const int max = max_delay_ms > 0 ? max_delay_ms : 1000;
	long long ms = llround(base) + sync_clamp_nudge(nudge_ms);
	if (ms < 0)
		ms = 0;
	if (ms > max)
		ms = max;
	return (int)ms;
}

#define LINE_WINDOW_NS 5000000000ull
#define LINE_OFF_HOLD_NS 2000000000ull

static int compare_doubles(const void *a, const void *b)
{
	const double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

void sync_line_reset(struct sync_line_track *t)
{
	memset(t, 0, sizeof(*t));
}

double sync_line_steady(struct sync_line_track *t, double raw_ms, double half_frame_ms, uint64_t now_ns)
{
	t->samples[t->next] = raw_ms;
	t->sample_ns[t->next] = now_ns ? now_ns : 1;
	t->next = (t->next + 1) % SYNC_LINE_SAMPLES;
	double recent[SYNC_LINE_SAMPLES];
	int n = 0;
	for (int i = 0; i < SYNC_LINE_SAMPLES; i++)
		if (t->sample_ns[i] && now_ns - t->sample_ns[i] <= LINE_WINDOW_NS)
			recent[n++] = t->samples[i];
	qsort(recent, (size_t)n, sizeof(double), compare_doubles);
	const double median = n % 2 ? recent[n / 2] : (recent[n / 2 - 1] + recent[n / 2]) / 2.0;
	if (!t->has_value) {
		t->has_value = true;
		t->value = median;
		t->off_since_ns = 0;
		return t->value;
	}
	if (fabs(median - t->value) > half_frame_ms) {
		if (!t->off_since_ns)
			t->off_since_ns = now_ns;
		else if (now_ns - t->off_since_ns >= LINE_OFF_HOLD_NS) {
			t->value = median;
			t->off_since_ns = 0;
		}
	} else {
		t->off_since_ns = 0;
	}
	return t->value;
}

int sync_nudge_step(bool has_video, double fps)
{
	if (!has_video || !(fps > 1))
		return 10;
	const long step = lround(1000.0 / fps);
	return step < 1 ? 1 : (int)step;
}

enum sync_filter sync_filter_for(bool has_video, bool async_video)
{
	if (!has_video)
		return SYNC_FILTER_NONE;
	return async_video ? SYNC_FILTER_ASYNC : SYNC_FILTER_RENDER;
}

const char *sync_filter_id(enum sync_filter filter)
{
	switch (filter) {
	case SYNC_FILTER_ASYNC:
		return "async_delay_filter";
	case SYNC_FILTER_RENDER:
		return "gpu_delay";
	case SYNC_FILTER_NONE:
		break;
	}
	return NULL;
}

int sync_filter_clamp(enum sync_filter filter, int delay_ms, bool *at_limit)
{
	const int max = filter == SYNC_FILTER_ASYNC    ? SYNC_FILTER_ASYNC_MAX_MS
			: filter == SYNC_FILTER_RENDER ? SYNC_FILTER_RENDER_MAX_MS
						       : 0;
	bool limited = false;
	if (delay_ms < 0)
		delay_ms = 0;
	if (filter != SYNC_FILTER_NONE && delay_ms > max) {
		delay_ms = max;
		limited = true;
	}
	if (at_limit)
		*at_limit = limited;
	return delay_ms;
}

/* ------------------------------------------------------------------------------------------------- reasons --- */

enum sync_reason sync_member_reason(enum sync_member_kind kind, bool timecode_input, bool timecode_input_sei,
				    bool locked, const struct relay_feed_timing *relay, enum sync_line line)
{
	if (kind == SYNC_KIND_LOCAL)
		return line == SYNC_LINE_BY_HAND ? SYNC_REASON_LOCAL_BY_HAND : SYNC_REASON_LOCAL_LINE;
	if (locked)
		return SYNC_REASON_NONE;
	if (relay && !relay->online)
		return SYNC_REASON_FEED_OFFLINE;
	if (relay && relay->has_numbers && relay->timecode[0] && !timecode_input_sei)
		return SYNC_REASON_RELAY_SEES_SEI;
	if (!timecode_input)
		return SYNC_REASON_TIMECODE_OFF;
	if (relay && relay->has_numbers && !relay->timecode[0])
		return SYNC_REASON_RELAY_SEES_NONE;
	return SYNC_REASON_NO_TIMECODE;
}

const char *sync_reason_name(enum sync_reason reason)
{
	switch (reason) {
	case SYNC_REASON_LOCAL_LINE:
		return "local";
	case SYNC_REASON_LOCAL_BY_HAND:
		return "by-hand";
	case SYNC_REASON_TIMECODE_OFF:
		return "timecode-off";
	case SYNC_REASON_NO_TIMECODE:
		return "no-timecode";
	case SYNC_REASON_RELAY_SEES_NONE:
		return "relay-sees-none";
	case SYNC_REASON_RELAY_SEES_SEI:
		return "relay-sees-sei";
	case SYNC_REASON_FEED_OFFLINE:
		return "feed-offline";
	case SYNC_REASON_NONE:
		break;
	}
	return "";
}

bool relay_path_looks_like_feed(const char *path)
{
	if (!path || !*path)
		return false;
	const char *guest = strstr(path, "guest/");
	if (guest && (guest == path || guest[-1] == '/') && guest[6] && guest[6] != '/' && guest[6] != '?')
		return true;
	const char *last = strrchr(path, '/');
	last = last ? last + 1 : path;
	const size_t len = strcspn(last, "?");
	return (len == 9 && strncmp(last, "landscape", 9) == 0) || (len == 8 && strncmp(last, "vertical", 8) == 0);
}
