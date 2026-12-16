/*
 * CTD OBS F8 (docs/macos-gpu.md): hardware decoding, and on a Mac reading VideoToolbox's pictures in place.
 *
 *   ctd-hw-decode-tests <clip> [<clip> ...] [--expect-gpu]
 *
 * Decodes each clip with src/engine/hw-decode.c the way the engine does and checks, for every picture:
 *   - on a Mac, hw_decode_map reads it in place (format, size, data) and gives exactly the bytes hw_decode_download
 *     copies out;
 *   - hw_decode_copy of a mapped picture is a picture of its own: still the same bytes after the mapping is given back
 *     (this is what the engine does with a picture that has to wait in a delay);
 *   - every mapping is given back: the whole clip decodes while the test holds on to nothing (VideoToolbox would run out
 *     of buffers otherwise), and the copies it keeps stay right;
 *   - off a Mac, hw_decode_map always says no (and never touches the picture), so the engine copies as before.
 * It also times the two hand-offs and prints them. --expect-gpu fails the run if no clip decoded on the GPU (on a Mac
 * VideoToolbox is always there; GitHub's runners have no GPU on Linux and Windows).
 */

#include "hw-decode.h"

#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>

#include <stdio.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond, ...)                                     \
	do {                                                 \
		checks++;                                    \
		if (!(cond)) {                               \
			failures++;                          \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
			fprintf(stderr, __VA_ARGS__);        \
			fputc('\n', stderr);                 \
		}                                            \
	} while (0)

/* whether the visible pictures of a and b are byte for byte the same (rows can be padded differently) */
static bool same_picture(const AVFrame *a, const AVFrame *b)
{
	if (a->format != b->format || a->width != b->width || a->height != b->height)
		return false;
	const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(a->format);
	if (!desc)
		return false;
	int linesizes[4];
	if (av_image_fill_linesizes(linesizes, a->format, a->width) < 0)
		return false;
	const int planes = av_pix_fmt_count_planes(a->format);
	for (int p = 0; p < planes; p++) {
		const int rows = (p == 1 || p == 2) ? AV_CEIL_RSHIFT(a->height, desc->log2_chroma_h) : a->height;
		for (int y = 0; y < rows; y++) {
			if (memcmp(a->data[p] + (ptrdiff_t)y * a->linesize[p],
				   b->data[p] + (ptrdiff_t)y * b->linesize[p], (size_t)linesizes[p]) != 0)
				return false;
		}
	}
	return true;
}

struct clip_result {
	bool on_gpu;
	int pictures;
	int mapped;
	double map_us;
	double download_us;
};

#define KEPT 8 /* copies held until the end, spread over the clip */

static void check_picture(struct clip_result *r, const struct hw_decode *hw, AVFrame *frame, AVFrame *mapped,
			  AVFrame *copied, AVFrame **kept, AVFrame **kept_ref)
{
	r->pictures++;
	if (!hw_decode_on_gpu(hw, frame)) {
		/* software: never mapped, and the picture is untouched */
		const int format = frame->format;
		CHECK(!hw_decode_map(mapped, frame), "a software picture was mapped");
		CHECK(frame->format == format && frame->data[0], "hw_decode_map changed a software picture");
		return;
	}
	r->on_gpu = true;

	int64_t t = av_gettime_relative();
	const bool ok_download = hw_decode_download(copied, frame);
	r->download_us += (double)(av_gettime_relative() - t);
	CHECK(ok_download, "hw_decode_download failed (picture %d)", r->pictures);

	t = av_gettime_relative();
	const bool ok_map = hw_decode_map(mapped, frame);
	r->map_us += (double)(av_gettime_relative() - t);
	if (!HW_DECODE_MAPS) {
		CHECK(!ok_map, "hw_decode_map said yes off a Mac");
		return;
	}
	CHECK(ok_map, "hw_decode_map failed on a Mac (picture %d)", r->pictures);
	if (!ok_map || !ok_download)
		return;
	r->mapped++;

	CHECK(mapped->format == copied->format, "mapped format %s, copied %s", av_get_pix_fmt_name(mapped->format),
	      av_get_pix_fmt_name(copied->format));
	CHECK(mapped->width == frame->width && mapped->height == frame->height, "mapped size %dx%d, picture %dx%d",
	      mapped->width, mapped->height, frame->width, frame->height);
	CHECK(mapped->pts == frame->pts, "mapped pts %lld, picture %lld", (long long)mapped->pts,
	      (long long)frame->pts);
	CHECK(mapped->color_range == frame->color_range && mapped->colorspace == frame->colorspace,
	      "colour information not carried over");
	CHECK(!mapped->hw_frames_ctx, "a mapped picture still says it's in video memory");
	CHECK(same_picture(mapped, copied), "mapped and copied pictures differ (picture %d)", r->pictures);

	/* a picture that waits: a copy of its own, right after the mapping is given back */
	AVFrame *own = hw_decode_copy(mapped);
	CHECK(own != NULL, "hw_decode_copy failed");
	av_frame_unref(mapped);
	if (own) {
		CHECK(same_picture(own, copied), "the copy of a mapped picture differs after the mapping went back");
		const int slot = (r->pictures / 37) % KEPT;
		if (!kept[slot] && (r->pictures % 37) == 0) {
			kept[slot] = own;
			kept_ref[slot] = av_frame_clone(copied);
			own = NULL;
		}
		av_frame_free(&own);
	}
}

static struct clip_result run_clip(const char *path)
{
	struct clip_result r = {0};
	AVFormatContext *fmt = NULL;
	AVCodecContext *dec = NULL;
	AVPacket *packet = av_packet_alloc();
	AVFrame *frame = av_frame_alloc(), *mapped = av_frame_alloc(), *copied = av_frame_alloc();
	AVFrame *kept[KEPT] = {0}, *kept_ref[KEPT] = {0};
	struct hw_decode hw = {0};
	hw.format = AV_PIX_FMT_NONE;

	if (avformat_open_input(&fmt, path, NULL, NULL) < 0 || avformat_find_stream_info(fmt, NULL) < 0) {
		CHECK(false, "can't open %s", path);
		goto done;
	}
	const AVCodec *codec = NULL;
	const int index = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
	if (index < 0 || !codec) {
		CHECK(false, "no video in %s", path);
		goto done;
	}
	dec = avcodec_alloc_context3(codec);
	avcodec_parameters_to_context(dec, fmt->streams[index]->codecpar);
	const enum hw_setup setup = hw_decode_setup(&hw, dec, codec, NULL);
	if (setup == HW_READY)
		dec->thread_count = 1;
	if (avcodec_open2(dec, codec, NULL) < 0) {
		CHECK(false, "can't open the %s decoder", codec->name);
		goto done;
	}
	printf("%s: %s %dx%d, %s\n", path, codec->name, dec->width, dec->height,
	       setup == HW_READY ? hw_decode_name(&hw)
	       : hw.why[0]       ? hw.why
				 : "software");

	while (av_read_frame(fmt, packet) >= 0) {
		if (packet->stream_index == index && avcodec_send_packet(dec, packet) >= 0) {
			while (avcodec_receive_frame(dec, frame) >= 0) {
				check_picture(&r, &hw, frame, mapped, copied, kept, kept_ref);
				av_frame_unref(frame);
				av_frame_unref(mapped);
				av_frame_unref(copied);
			}
		}
		av_packet_unref(packet);
	}
	avcodec_send_packet(dec, NULL);
	while (avcodec_receive_frame(dec, frame) >= 0) {
		check_picture(&r, &hw, frame, mapped, copied, kept, kept_ref);
		av_frame_unref(frame);
		av_frame_unref(mapped);
		av_frame_unref(copied);
	}

	/* the copies kept since early in the clip are still right */
	for (int i = 0; i < KEPT; i++) {
		if (kept[i])
			CHECK(same_picture(kept[i], kept_ref[i]), "a kept copy changed (slot %d)", i);
	}
	CHECK(r.pictures > 0, "no pictures decoded from %s", path);
	if (r.on_gpu && r.pictures)
		printf("  %d pictures on the GPU, %d read in place; per picture: copy out %.1f us, read in place %.1f us\n",
		       r.pictures, r.mapped, r.download_us / r.pictures, r.mapped ? r.map_us / r.mapped : 0.0);
	else
		printf("  %d pictures, decoded in software\n", r.pictures);

done:
	for (int i = 0; i < KEPT; i++) {
		av_frame_free(&kept[i]);
		av_frame_free(&kept_ref[i]);
	}
	av_frame_free(&frame);
	av_frame_free(&mapped);
	av_frame_free(&copied);
	av_packet_free(&packet);
	avcodec_free_context(&dec);
	avformat_close_input(&fmt);
	hw_decode_free(&hw);
	return r;
}

int main(int argc, char **argv)
{
	bool expect_gpu = false;
	bool any_gpu = false;
	int clips = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--expect-gpu") == 0) {
			expect_gpu = true;
			continue;
		}
		const struct clip_result r = run_clip(argv[i]);
		any_gpu = any_gpu || r.on_gpu;
		clips++;
	}
	CHECK(clips > 0, "no clips given");
	if (expect_gpu)
		CHECK(any_gpu, "no clip decoded on the GPU");
	printf("%d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
