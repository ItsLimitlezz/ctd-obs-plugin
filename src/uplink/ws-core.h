/*
 * WebSocket (RFC 6455) client pieces for the OBS uplink (docs/obs-uplink.md). Pure C, no libobs, no I/O, so they are
 * unit-tested on their own (test/uplink). The bytes travel over a libcurl CONNECT_ONLY connection (uplink-engine.c):
 * libcurl's own WebSocket support can't be counted on in every OBS build.
 *
 * Only what a client needs: the upgrade request and its answer, masked frames out, unmasked frames in (fragmented
 * messages reassembled, control frames between fragments handled), a cap on message size. No extensions (no
 * permessage-deflate is offered, so none can be agreed).
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ bytes */

struct ws_buf {
	uint8_t *data;
	size_t len;
	size_t cap;
};

/* false when memory runs out (the buffer is left as it was) */
bool ws_buf_append(struct ws_buf *b, const void *data, size_t len);
/* drops the first n bytes */
void ws_buf_consume(struct ws_buf *b, size_t n);
/* zeroes the bytes it held (they may hold a password on their way to OBS), then frees them */
void ws_buf_free(struct ws_buf *b);

void ws_sha1(const void *data, size_t len, uint8_t out[20]);
/* standard base64 with padding; out must hold 4 * ((len + 2) / 3) + 1 bytes. Returns the length written. */
size_t ws_base64(const void *data, size_t len, char *out);

/* ------------------------------------------------------------ handshake */

/* Sec-WebSocket-Key from 16 random bytes (24 characters + NUL) */
void ws_make_key(const uint8_t random16[16], char key[25]);
/* The Sec-WebSocket-Accept the server must answer for key (28 characters + NUL) */
void ws_accept_for(const char *key, char accept[29]);

/*
 * The upgrade request: "GET <path> HTTP/1.1" with Host, Upgrade, Connection, Sec-WebSocket-Key, Sec-WebSocket-Version
 * 13, and, when given, Sec-WebSocket-Protocol and "Authorization: Bearer <bearer>". host is what goes in the Host
 * header ("relay.example.com" or "127.0.0.1:4455"). Returns false if a value holds a CR or LF, or out runs out.
 */
bool ws_build_request(char *out, size_t size, const char *host, const char *path, const char *key, const char *protocol,
		      const char *bearer);

/* Where the answer's head ends: the index just past "\r\n\r\n", or 0 while it hasn't arrived. */
size_t ws_head_end(const uint8_t *data, size_t len);

enum ws_answer {
	WS_ANSWER_OK,         /* 101 with the right Accept, Upgrade, Connection and protocol */
	WS_ANSWER_REFUSED,    /* an HTTP status other than 101 (status and problem code filled in) */
	WS_ANSWER_BAD_ACCEPT, /* 101 without the right Sec-WebSocket-Accept */
	WS_ANSWER_BAD_PROTOCOL /* 101 without the protocol asked for, or with an extension */,
	WS_ANSWER_GARBLED, /* not HTTP */
};

struct ws_answer_info {
	int status;          /* HTTP status, 0 if garbled */
	int retry_after_s;   /* Retry-After, 0 if none */
	long content_length; /* -1 if none */
};

/* Checks the answer's head (head_len from ws_head_end). protocol may be NULL (none asked for). */
enum ws_answer ws_check_answer(const uint8_t *head, size_t head_len, const char *key, const char *protocol,
			       struct ws_answer_info *info);

/* The "code" of a problem+json body (RFC 9457, as CTD Relay sends), e.g. "app_owned"; empty if none. */
void ws_problem_code(const uint8_t *body, size_t len, char *out, size_t size);

/* --------------------------------------------------------------- frames */

enum ws_opcode {
	WS_OP_CONT = 0x0,
	WS_OP_TEXT = 0x1,
	WS_OP_BINARY = 0x2,
	WS_OP_CLOSE = 0x8,
	WS_OP_PING = 0x9,
	WS_OP_PONG = 0xA,
};

/* Appends one complete, masked, final frame (a client always masks). prefix (may be NULL, prefix_len 0) is sent
 * before payload in the same frame, so "<channel> " needn't be copied in front of a large message first. */
bool ws_encode(struct ws_buf *out, enum ws_opcode op, const uint8_t mask[4], const void *prefix, size_t prefix_len,
	       const void *payload, size_t len);
/* A close frame with code (and reason, cut to fit 123 bytes on a UTF-8 boundary). code 0 sends an empty close. */
bool ws_encode_close(struct ws_buf *out, const uint8_t mask[4], int code, const char *reason);

enum ws_event {
	WS_EV_NONE,   /* needs more bytes */
	WS_EV_TEXT,   /* a whole text message: data, len */
	WS_EV_BINARY, /* a whole binary message */
	WS_EV_PING,   /* data, len: answer with a pong carrying the same bytes */
	WS_EV_PONG,
	WS_EV_CLOSE,   /* close_code (1005 if none) and data/len the reason */
	WS_EV_TOO_BIG, /* a message past the limit: close with 1009 */
	WS_EV_ERROR, /* a protocol error (masked server frame, reserved bits, bad opcode, bad control frame): close 1002 */
};

struct ws_decoder {
	size_t max_message; /* a message (all its fragments) larger than this is WS_EV_TOO_BIG */
	struct ws_buf in;   /* bytes received, not yet decoded */
	struct ws_buf msg;  /* fragments of the message being reassembled */
	int msg_op;         /* WS_OP_TEXT or WS_OP_BINARY while reassembling, else 0 */
	struct ws_buf ctl;  /* the payload of the last control frame */
	size_t consumed;    /* bytes of `in` decoded by the previous event, dropped on the next call */
	bool failed;
};

void ws_decoder_init(struct ws_decoder *d, size_t max_message);
void ws_decoder_free(struct ws_decoder *d);
/* Adds received bytes. false when memory runs out. */
bool ws_decoder_feed(struct ws_decoder *d, const void *data, size_t len);
/*
 * The next event, or WS_EV_NONE when more bytes are needed. Call it until NONE after each feed. The data pointer stays
 * valid until the next call. After TOO_BIG or ERROR the decoder only answers ERROR: close the connection.
 */
enum ws_event ws_decoder_next(struct ws_decoder *d, const uint8_t **data, size_t *len, int *close_code);

#ifdef __cplusplus
}
#endif
