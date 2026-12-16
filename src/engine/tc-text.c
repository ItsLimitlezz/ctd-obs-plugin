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
