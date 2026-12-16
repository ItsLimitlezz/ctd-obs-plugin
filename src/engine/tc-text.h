/*
 * A timecode written as text in an H.264 SEI "user data unregistered" message (payload type 5): a 16-byte UUID, then
 * ASCII "HH:MM:SS:FF" ("HH:MM:SS;FF" for drop frame; "." is read as ":"). The same form CTD Relay reads (its API
 * §19.4) and FFmpeg's h264_metadata=sei_user_data writes. Pure C, no FFmpeg (docs/timecode-sync.md).
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TC_TEXT_UUID_BYTES 16
#define TC_TEXT_SCAN_BYTES 256 /* only this much of the text after the UUID is looked at, as Relay does */

struct tc_text {
	int hours, minutes, seconds, frames;
	bool drop_frame;
};

/* Looks for the first valid timecode in text[0 .. size) (at most TC_TEXT_SCAN_BYTES of it). */
bool tc_text_find(const unsigned char *text, size_t size, struct tc_text *out);

/* A whole SEI user data unregistered payload: the UUID (any), then the text. */
bool tc_text_from_user_data(const unsigned char *payload, size_t size, struct tc_text *out);

/*
 * The frame rate a picture timecode counts in (SEI, both forms). The stream's own rate comes from a short probe and is
 * unreliable on a live feed (0, or double, when the reader joins just after a keyframe), so: once the frame numbers
 * have wrapped past a second, the base is the highest frame number seen plus one (as the LTC rate tracker does), made
 * 1000/1001 for drop frame or when the stream says so; until then the stream's rate when it is a standard one and
 * agrees with the measured rate, else the measured rate.
 */
struct tc_rate {
	int max_frame;
	int last_frame; /* -1 before the first */
	bool wrapped;
};

void tc_rate_reset(struct tc_rate *r);
/* frames: this picture's frame number; nominal, measured: the stream's and the measured rate (0 when unknown). Returns
 * the rate (0 when nothing is known yet). */
double tc_rate_update(struct tc_rate *r, int frames, bool drop_frame, double nominal, double measured);

#ifdef __cplusplus
}
#endif
