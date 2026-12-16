/*
 * sei-tc (CTD OBS F6, T22 and T23): the harness's plain-text SEI timecode source. Reads an H.264 Annex-B elementary
 * stream on stdin and writes it to stdout with an SEI "user data unregistered" message (payload type 5) in front of
 * every picture: a 16-byte UUID, then ASCII "HH:MM:SS:FF", the timecode of that picture. This is the form CTD Relay
 * reads (its API §19.4) and the engine reads with the Timecode input set to SEI (src/engine/tc-text.h).
 *
 *   ffmpeg -re -f lavfi -i testsrc2=rate=25 -c:v libx264 -bf 0 -f h264 - | sei-tc --fps 25 --time-of-day |
 *     ffmpeg -f h264 -framerate 25 -i - -c copy -f mpegts srt://...
 *
 *   --fps F          23.976, 24, 25, 29.97 or 30 (default 30); the pictures are counted at this rate
 *   --drop           drop-frame numbering (29.97 only; written with ';' before the frames)
 *   --start H:M:S:F  the first picture's timecode (default 10:00:00:00)
 *   --time-of-day    the first picture gets the local time of day it arrives at (the sync group tests: every
 *                    generator agrees)
 *   --offset-ms N    the timecode runs N ms behind (a feed that arrives N ms late, T22)
 *   --mute-from S --mute-to S   no timecode between those seconds of pictures (a member losing its timecode)
 *   --self-test      runs a made-up stream through and reads the timecodes back; exit code 0 if it passes
 *
 * The pictures must come in display order, so the stream must have no B-frames (x264's -bf 0): each picture's
 * timecode is the first one plus a running count. The message goes in front of the first slice of each picture (a
 * slice NAL, type 1 or 5, whose first_mb_in_slice is 0), so after any access unit delimiter, SPS, PPS or other SEI.
 */

#include "ltc.h"
#include "tc-text.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#define read_input(buf, size) _read(0, buf, (unsigned)(size))
#else
#include <unistd.h>
#define read_input(buf, size) read(0, buf, size)
#endif

/* any 16 bytes do; these say what wrote it */
static const unsigned char sei_uuid[TC_TEXT_UUID_BYTES] = {'C', 'T', 'D', '-', 'S', 'E', 'I', '-',
							   'T', 'C', '-', 'T', 'E', 'X', 'T', '1'};

struct output {
	FILE *file; /* or, with none, into memory (the self-test) */
	unsigned char *mem;
	size_t len, cap;
	bool failed;
};

static void put(struct output *o, const unsigned char *data, size_t size)
{
	if (o->failed)
		return;
	if (o->file) {
		if (fwrite(data, 1, size, o->file) != size)
			o->failed = true;
		return;
	}
	if (o->len + size > o->cap) {
		size_t cap = o->cap ? o->cap * 2 : 4096;
		while (cap < o->len + size)
			cap *= 2;
		unsigned char *mem = realloc(o->mem, cap);
		if (!mem) {
			o->failed = true;
			return;
		}
		o->mem = mem;
		o->cap = cap;
	}
	memcpy(o->mem + o->len, data, size);
	o->len += size;
}

static void put_nal(struct output *o, const unsigned char *nal, size_t size)
{
	static const unsigned char start[4] = {0, 0, 0, 1};
	put(o, start, sizeof(start));
	put(o, nal, size);
}

/*
 * The SEI NAL for one timecode, with emulation prevention: within the NAL, two zero bytes followed by a byte of 3 or
 * less get a 3 put between them. Returns its size (out holds at least 64 bytes).
 */
static size_t build_sei(unsigned char *out, const unsigned char uuid[TC_TEXT_UUID_BYTES], const char *text)
{
	unsigned char rbsp[48];
	size_t n = 0;
	const size_t text_len = strlen(text);
	rbsp[n++] = 5;                                              /* payloadType: user data unregistered */
	rbsp[n++] = (unsigned char)(TC_TEXT_UUID_BYTES + text_len); /* payloadSize (under 255) */
	memcpy(rbsp + n, uuid, TC_TEXT_UUID_BYTES);
	n += TC_TEXT_UUID_BYTES;
	memcpy(rbsp + n, text, text_len);
	n += text_len;
	rbsp[n++] = 0x80; /* rbsp_trailing_bits */

	size_t size = 0;
	int zeros = 0;
	out[size++] = 6; /* forbidden_zero_bit 0, nal_ref_idc 0, nal_unit_type 6 (SEI) */
	for (size_t i = 0; i < n; i++) {
		if (zeros >= 2 && rbsp[i] <= 3) {
			out[size++] = 3;
			zeros = 0;
		}
		out[size++] = rbsp[i];
		zeros = rbsp[i] == 0 ? zeros + 1 : 0;
	}
	return size;
}

struct stamper {
	double fps;
	int base;
	bool drop;
	bool time_of_day;
	double offset_ms;
	int64_t start_index; /* the first picture's frame index (not time of day) */
	double mute_from, mute_to;
	long long pictures;
	int64_t first_index;
};

/* the local time of day, in seconds since midnight */
static double time_of_day_s(void)
{
	struct timespec ts;
	timespec_get(&ts, TIME_UTC);
	struct tm local;
#ifdef _WIN32
	localtime_s(&local, &ts.tv_sec);
#else
	localtime_r(&ts.tv_sec, &local);
#endif
	return local.tm_hour * 3600.0 + local.tm_min * 60.0 + local.tm_sec + ts.tv_nsec / 1e9;
}

/* one NAL unit (without its start code): a picture's first slice gets its timecode in front */
static void handle_nal(struct stamper *s, struct output *o, const unsigned char *nal, size_t size)
{
	if (!size)
		return;
	const int type = nal[0] & 0x1f;
	/* first_mb_in_slice is ue(v): 0 is a single 1 bit, so the first bit after the header says "a new picture" */
	if ((type == 1 || type == 5) && size > 1 && (nal[1] & 0x80)) {
		if (s->pictures == 0) {
			s->first_index = s->start_index;
			if (s->time_of_day) {
				/* the picture on its way out now, less the offset */
				double tod = time_of_day_s() - s->offset_ms / 1000.0;
				if (tod < 0)
					tod += 86400.0;
				s->first_index = llround(tod * s->fps);
			}
		}
		const double t = (double)s->pictures / s->fps;
		if (!(t >= s->mute_from && t < s->mute_to)) {
			int64_t index = s->first_index + s->pictures;
			int h, m, sec, f;
			ltc_from_index(index, s->base, s->drop, &h, &m, &sec, &f);
			char text[16];
			snprintf(text, sizeof(text), "%02d:%02d:%02d%c%02d", h, m, sec, s->drop ? ';' : ':', f);
			unsigned char sei[64];
			put_nal(o, sei, build_sei(sei, sei_uuid, text));
		}
		s->pictures++;
	}
	put_nal(o, nal, size);
}

/*
 * The Annex-B splitter: start codes are 00 00 01 (a fourth zero in front belongs to the start code too). A NAL unit
 * ends where the next start code begins, so each one goes out when the next arrives.
 */
struct splitter {
	unsigned char *buf;
	size_t len, cap;
	size_t scan;         /* searched up to here */
	long long nal_start; /* the current NAL unit's first byte, or -1 before the first start code */
};

/* feeds data in; whole NAL units go to handle_nal. With data NULL, the end: the last one goes too. */
static bool split(struct splitter *sp, struct stamper *s, struct output *o, const unsigned char *data, size_t size)
{
	if (data) {
		if (sp->len + size > sp->cap) {
			size_t cap = sp->cap ? sp->cap * 2 : 1 << 20;
			while (cap < sp->len + size)
				cap *= 2;
			unsigned char *buf = realloc(sp->buf, cap);
			if (!buf)
				return false;
			sp->buf = buf;
			sp->cap = cap;
		}
		memcpy(sp->buf + sp->len, data, size);
		sp->len += size;
	}
	const unsigned char *b = sp->buf;
	size_t i = sp->scan;
	while (i + 3 <= sp->len) {
		if (b[i + 2] > 1) {
			i += 3;
			continue;
		}
		if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) {
			if (sp->nal_start >= 0) {
				size_t end = i;
				while (end > (size_t)sp->nal_start && b[end - 1] == 0)
					end--; /* a 4-byte start code's zero, or trailing_zero_8bits */
				handle_nal(s, o, b + sp->nal_start, end - (size_t)sp->nal_start);
			}
			i += 3;
			sp->nal_start = (long long)i;
			continue;
		}
		i++;
	}
	sp->scan = i;
	if (!data && sp->nal_start >= 0 && (size_t)sp->nal_start < sp->len) {
		handle_nal(s, o, b + sp->nal_start, sp->len - (size_t)sp->nal_start);
		sp->nal_start = (long long)sp->len;
	}
	/* drop what has gone out */
	const size_t keep_from = sp->nal_start >= 0 ? (size_t)sp->nal_start : (sp->scan > 2 ? sp->scan - 2 : 0);
	if (keep_from > 0) {
		memmove(sp->buf, sp->buf + keep_from, sp->len - keep_from);
		sp->len -= keep_from;
		sp->scan -= keep_from;
		if (sp->nal_start >= 0)
			sp->nal_start -= (long long)keep_from;
	}
	return true;
}

/* ---------------------------------------------------------------------------------------------- self-test --- */

/* reads the SEI messages back out of an Annex-B stream: every picture's timecode in order; -1 for a picture with none */
static int read_back(const unsigned char *b, size_t len, int64_t *indexes, int max, int base, bool *order_ok)
{
	int pictures = 0;
	int64_t pending = -1;
	bool sei_waiting = false;
	*order_ok = true;
	size_t i = 0;
	while (i + 3 <= len) {
		if (!(b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)) {
			i++;
			continue;
		}
		const size_t start = i + 3;
		size_t end = start;
		while (end + 3 <= len && !(b[end] == 0 && b[end + 1] == 0 && b[end + 2] <= 1))
			end++;
		if (end + 3 > len)
			end = len;
		const unsigned char *nal = b + start;
		const size_t size = end - start;
		const int type = size ? nal[0] & 0x1f : 0;
		if (type == 6) {
			/* undo emulation prevention, then payload type, size, payload */
			unsigned char rbsp[256];
			size_t n = 0;
			int zeros = 0;
			for (size_t k = 1; k < size && n < sizeof(rbsp); k++) {
				if (zeros >= 2 && nal[k] == 3) {
					zeros = 0;
					continue;
				}
				rbsp[n++] = nal[k];
				zeros = nal[k] == 0 ? zeros + 1 : 0;
			}
			struct tc_text tc;
			if (n > 2 && rbsp[0] == 5 && (size_t)rbsp[1] + 2 <= n &&
			    tc_text_from_user_data(rbsp + 2, rbsp[1], &tc)) {
				pending = ltc_frame_index(tc.hours, tc.minutes, tc.seconds, tc.frames, base,
							  tc.drop_frame);
				sei_waiting = true;
			}
		} else if ((type == 1 || type == 5) && size > 1) {
			if (nal[1] & 0x80) {
				if (pictures < max)
					indexes[pictures] = sei_waiting ? pending : -1;
				pictures++;
				sei_waiting = false;
			} else if (sei_waiting) {
				*order_ok = false; /* an SEI between two slices of one picture */
			}
		}
		i = end;
	}
	return pictures;
}

static int self_test(void)
{
	int failed = 0;
	/* emulation prevention: a UUID full of zeros must come back the same */
	{
		static const unsigned char zero_uuid[TC_TEXT_UUID_BYTES] = {0};
		unsigned char sei[64];
		const size_t size = build_sei(sei, zero_uuid, "01:02:03:04");
		/* no start code (00 00 00, 00 00 01, 00 00 02) inside, and the same bytes after undoing it */
		bool ok = true;
		for (size_t k = 0; k + 2 < size; k++)
			if (sei[k] == 0 && sei[k + 1] == 0 && sei[k + 2] <= 2)
				ok = false;
		unsigned char back[64];
		size_t n = 0;
		int zeros = 0;
		for (size_t k = 1; k < size; k++) {
			if (zeros >= 2 && sei[k] == 3) {
				zeros = 0;
				continue;
			}
			back[n++] = sei[k];
			zeros = sei[k] == 0 ? zeros + 1 : 0;
		}
		ok = ok && n == 2 + TC_TEXT_UUID_BYTES + 11 + 1 && back[0] == 5 && back[1] == TC_TEXT_UUID_BYTES + 11 &&
		     memcmp(back + 2, zero_uuid, TC_TEXT_UUID_BYTES) == 0 &&
		     memcmp(back + 2 + TC_TEXT_UUID_BYTES, "01:02:03:04", 11) == 0 && back[n - 1] == 0x80;
		printf("emulation prevention: %zu bytes, %s\n", size, ok ? "ok" : "FAIL");
		failed += !ok;
	}
	/* a made-up stream: SPS, PPS, an IDR picture in two slices, then single-slice pictures, with 4- and 3-byte start
	 * codes and a slice whose data has zeros in it */
	static const struct {
		double fps;
		bool drop;
	} rates[] = {{25, false}, {29.97, true}, {30, false}, {24, false}};
	for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
		struct output in = {0};
		static const unsigned char sps[] = {0x67, 0x64, 0x00, 0x1f, 0xac};
		static const unsigned char pps[] = {0x68, 0xeb, 0xe3, 0xcb};
		static const unsigned char idr_a[] = {0x65, 0x88, 0x84, 0x00, 0x00, 0x03, 0x01, 0x22};
		static const unsigned char idr_b[] = {0x65, 0x01, 0x22, 0x33}; /* first_mb_in_slice != 0 */
		static const unsigned char p[] = {0x41, 0x9a, 0x00, 0x00, 0x03, 0x00, 0x10};
		const int pictures = 120;
		put_nal(&in, sps, sizeof(sps));
		put_nal(&in, pps, sizeof(pps));
		put_nal(&in, idr_a, sizeof(idr_a));
		put(&in, (const unsigned char[]){0, 0, 1}, 3);
		put(&in, idr_b, sizeof(idr_b));
		for (int k = 1; k < pictures; k++)
			put_nal(&in, p, sizeof(p));

		const int base = rates[r].fps > 29 ? 30 : rates[r].fps > 24.5 ? 25 : 24;
		struct stamper s = {
			.fps = rates[r].fps,
			.base = base,
			.drop = rates[r].drop,
			/* just before a minute, so drop frame skips numbers on the way */
			.start_index = ltc_frame_index(10, 0, 58, 0, base, rates[r].drop),
			.mute_from = 2,
			.mute_to = 3,
		};
		struct output out = {0};
		struct splitter sp = {.nal_start = -1};
		/* in small pieces, so start codes fall across reads */
		for (size_t at = 0; at < in.len; at += 5)
			split(&sp, &s, &out, in.mem + at, in.len - at < 5 ? in.len - at : 5);
		split(&sp, &s, &out, NULL, 0);
		int64_t indexes[200];
		bool order_ok;
		const int seen = read_back(out.mem, out.len, indexes, 200, base, &order_ok);
		long wrong = 0, muted = 0;
		for (int k = 0; k < seen && k < 200; k++) {
			const double t = k / rates[r].fps;
			const bool mute = t >= 2 && t < 3;
			if (mute) {
				muted += indexes[k] == -1;
				wrong += indexes[k] != -1;
			} else if (indexes[k] != s.start_index + k) {
				wrong++;
			}
		}
		const bool ok = seen == pictures && wrong == 0 && muted > 0 && order_ok;
		printf("%-6g %-8s pictures %d of %d, wrong %ld, muted %ld, order %s: %s\n", rates[r].fps,
		       rates[r].drop ? "drop" : "non-drop", seen, pictures, wrong, muted, order_ok ? "ok" : "wrong",
		       ok ? "ok" : "FAIL");
		failed += !ok;
		free(in.mem);
		free(out.mem);
		free(sp.buf);
	}
	return failed ? 2 : 0;
}

static bool parse_timecode(const char *text, int *h, int *m, int *s, int *f)
{
	int *const parts[4] = {h, m, s, f};
	for (int i = 0; i < 4; i++) {
		char *end;
		*parts[i] = (int)strtol(text, &end, 10);
		if (end == text || (i < 3 && *end != ':' && *end != ';') || (i == 3 && *end))
			return false;
		text = end + (i < 3);
	}
	return true;
}

int main(int argc, char **argv)
{
	double fps = 30;
	bool drop = false, time_of_day = false;
	int h = 10, m = 0, s = 0, f = 0;
	double offset_ms = 0, mute_from = -1, mute_to = -1;
	for (int i = 1; i < argc; i++) {
		const char *value = i + 1 < argc ? argv[i + 1] : NULL;
		if (strcmp(argv[i], "--self-test") == 0)
			return self_test();
		if (strcmp(argv[i], "--drop") == 0) {
			drop = true;
		} else if (strcmp(argv[i], "--fps") == 0 && value) {
			fps = atof(value);
			i++;
		} else if (strcmp(argv[i], "--start") == 0 && value && parse_timecode(value, &h, &m, &s, &f)) {
			i++;
		} else if (strcmp(argv[i], "--time-of-day") == 0) {
			time_of_day = true;
		} else if (strcmp(argv[i], "--offset-ms") == 0 && value) {
			offset_ms = atof(value);
			i++;
		} else if (strcmp(argv[i], "--mute-from") == 0 && value) {
			mute_from = atof(value);
			i++;
		} else if (strcmp(argv[i], "--mute-to") == 0 && value) {
			mute_to = atof(value);
			i++;
		} else {
			fprintf(stderr,
				"usage: sei-tc [--fps F] [--drop] [--start H:M:S:F] [--time-of-day] [--offset-ms N] "
				"[--mute-from S --mute-to S] < annex-b > annex-b | --self-test\n");
			return 1;
		}
	}
	if (fps < 1 || fps > 120) {
		fprintf(stderr, "sei-tc: --fps must be between 1 and 120\n");
		return 1;
	}
#ifdef _WIN32
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
#endif
	const int base = fps > 29 ? 30 : fps > 24.5 ? 25 : 24;
	drop = drop && base == 30;
	struct stamper st = {
		.fps = fps,
		.base = base,
		.drop = drop,
		.time_of_day = time_of_day,
		.offset_ms = offset_ms,
		.start_index = ltc_frame_index(h, m, s, f, base, drop),
		.mute_from = mute_from,
		.mute_to = mute_to,
	};
	struct output out = {.file = stdout};
	struct splitter sp = {.nal_start = -1};
	static unsigned char chunk[1 << 16];
	for (;;) {
		/* whatever is there, not a full chunk: each picture goes on as soon as the next one starts */
		const long got = (long)read_input(chunk, sizeof(chunk));
		if (got <= 0)
			break;
		if (!split(&sp, &st, &out, chunk, (size_t)got))
			return 1;
		fflush(stdout);
		if (out.failed)
			return 0; /* the reader went away */
	}
	split(&sp, &st, &out, NULL, 0);
	fflush(stdout);
	free(sp.buf);
	return 0;
}
