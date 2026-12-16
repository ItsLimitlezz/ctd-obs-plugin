/*
 * The plain-text SEI timecode. See tc-text.h.
 */

#include "tc-text.h"

static bool digit(unsigned char c)
{
	return c >= '0' && c <= '9';
}

static int two(const unsigned char *p)
{
	return (p[0] - '0') * 10 + (p[1] - '0');
}

/* "HH:MM:SS:FF" at p (11 bytes), with ':' or '.' between the fields and ':', '.' or ';' before the frames */
static bool parse_at(const unsigned char *p, struct tc_text *out)
{
	if (!digit(p[0]) || !digit(p[1]) || !digit(p[3]) || !digit(p[4]) || !digit(p[6]) || !digit(p[7]) ||
	    !digit(p[9]) || !digit(p[10]))
		return false;
	if ((p[2] != ':' && p[2] != '.') || (p[5] != ':' && p[5] != '.'))
		return false;
	if (p[8] != ':' && p[8] != '.' && p[8] != ';')
		return false;
	const int h = two(p), m = two(p + 3), s = two(p + 6), f = two(p + 9);
	if (h > 23 || m > 59 || s > 59 || f > 59)
		return false;
	out->hours = h;
	out->minutes = m;
	out->seconds = s;
	out->frames = f;
	out->drop_frame = p[8] == ';';
	return true;
}

bool tc_text_find(const unsigned char *text, size_t size, struct tc_text *out)
{
	if (!text || !out)
		return false;
	if (size > TC_TEXT_SCAN_BYTES)
		size = TC_TEXT_SCAN_BYTES;
	for (size_t i = 0; i + 11 <= size; i++) {
		/* not the tail of a longer number ("123:45:…") */
		if (i > 0 && digit(text[i - 1]))
			continue;
		/* nor followed by another digit ("12:34:56:789") */
		if (i + 11 < size && digit(text[i + 11]))
			continue;
		if (parse_at(text + i, out))
			return true;
	}
	return false;
}

bool tc_text_from_user_data(const unsigned char *payload, size_t size, struct tc_text *out)
{
	if (!payload || size <= TC_TEXT_UUID_BYTES)
		return false;
	return tc_text_find(payload + TC_TEXT_UUID_BYTES, size - TC_TEXT_UUID_BYTES, out);
}

/* ------------------------------------------------------------------------------------------- frame rate --- */

static const double standard_rates[] = {23.976, 24, 25, 29.97, 30, 47.952, 48, 50, 59.94, 60};

static double absd(double x)
{
	return x < 0 ? -x : x;
}

/* the nearest standard rate, when it is within 1% of fps; else 0 */
static double snap_rate(double fps)
{
	if (!(fps > 1))
		return 0;
	double best = 0;
	for (size_t i = 0; i < sizeof(standard_rates) / sizeof(standard_rates[0]); i++)
		if (absd(fps - standard_rates[i]) <= standard_rates[i] * 0.01 &&
		    (!best || absd(fps - standard_rates[i]) < absd(fps - best)))
			best = standard_rates[i];
	return best;
}

void tc_rate_reset(struct tc_rate *r)
{
	r->max_frame = 0;
	r->last_frame = -1;
	r->wrapped = false;
}

double tc_rate_update(struct tc_rate *r, int frames, bool drop_frame, double nominal, double measured)
{
	if (frames >= 0 && frames < 60) {
		if (r->last_frame >= 0 && frames < r->last_frame)
			r->wrapped = true; /* a new second began */
		if (frames > r->max_frame)
			r->max_frame = frames;
		r->last_frame = frames;
	}
	const double from_stream = snap_rate(nominal);
	if (r->wrapped) {
		static const int bases[] = {24, 25, 30, 48, 50, 60};
		const int seen = r->max_frame + 1;
		int base = 60;
		for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
			if (seen <= bases[i]) {
				base = bases[i];
				break;
			}
		}
		const double fractional = base * 1000.0 / 1001.0;
		const bool stream_fractional = from_stream && absd(from_stream - fractional) < 0.01;
		if ((base == 30 || base == 60) && (drop_frame || stream_fractional))
			return fractional; /* 29.97, 59.94 */
		if ((base == 24 || base == 48) && stream_fractional)
			return fractional; /* 23.976, 47.952 (no drop frame at these rates) */
		return base;
	}
	const double from_measure = snap_rate(measured);
	if (from_stream && from_measure && absd(from_stream - from_measure) > from_measure * 0.05)
		return from_measure; /* the probe got it wrong (often double) */
	return from_stream ? from_stream : from_measure;
}
