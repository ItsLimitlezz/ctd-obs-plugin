/*
 * WebSocket client pieces for the OBS uplink: see ws-core.h.
 */

#include "ws-core.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ bytes */

bool ws_buf_append(struct ws_buf *b, const void *data, size_t len)
{
	if (!len)
		return true;
	if (b->len + len < b->len)
		return false;
	if (b->len + len > b->cap) {
		size_t cap = b->cap ? b->cap : 256;
		while (cap < b->len + len) {
			if (cap > SIZE_MAX / 2)
				return false;
			cap *= 2;
		}
		uint8_t *grown = malloc(cap);
		if (!grown)
			return false;
		if (b->len)
			memcpy(grown, b->data, b->len);
		if (b->data) {
			memset(b->data, 0, b->cap); /* the old block may have held a password */
			free(b->data);
		}
		b->data = grown;
		b->cap = cap;
	}
	memcpy(b->data + b->len, data, len);
	b->len += len;
	return true;
}

void ws_buf_consume(struct ws_buf *b, size_t n)
{
	if (n >= b->len) {
		if (b->data)
			memset(b->data, 0, b->len);
		b->len = 0;
		return;
	}
	memmove(b->data, b->data + n, b->len - n);
	memset(b->data + b->len - n, 0, n);
	b->len -= n;
}

void ws_buf_free(struct ws_buf *b)
{
	if (b->data) {
		memset(b->data, 0, b->cap);
		free(b->data);
	}
	b->data = NULL;
	b->len = b->cap = 0;
}

/* SHA-1 (FIPS 180-4): only for Sec-WebSocket-Accept */
static uint32_t rol(uint32_t v, int n)
{
	return (v << n) | (v >> (32 - n));
}

static void sha1_block(uint32_t h[5], const uint8_t *p)
{
	uint32_t w[80];
	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 |
		       (uint32_t)p[i * 4 + 3];
	for (int i = 16; i < 80; i++)
		w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
	for (int i = 0; i < 80; i++) {
		uint32_t f, k;
		if (i < 20) {
			f = (b & c) | (~b & d);
			k = 0x5A827999;
		} else if (i < 40) {
			f = b ^ c ^ d;
			k = 0x6ED9EBA1;
		} else if (i < 60) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8F1BBCDC;
		} else {
			f = b ^ c ^ d;
			k = 0xCA62C1D6;
		}
		const uint32_t t = rol(a, 5) + f + e + k + w[i];
		e = d;
		d = c;
		c = rol(b, 30);
		b = a;
		a = t;
	}
	h[0] += a;
	h[1] += b;
	h[2] += c;
	h[3] += d;
	h[4] += e;
}

void ws_sha1(const void *data, size_t len, uint8_t out[20])
{
	uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
	const uint8_t *p = data;
	size_t left = len;
	while (left >= 64) {
		sha1_block(h, p);
		p += 64;
		left -= 64;
	}
	uint8_t tail[128] = {0};
	memcpy(tail, p, left);
	tail[left] = 0x80;
	const size_t tail_len = left + 1 + 8 <= 64 ? 64 : 128;
	const uint64_t bits = (uint64_t)len * 8;
	for (int i = 0; i < 8; i++)
		tail[tail_len - 1 - i] = (uint8_t)(bits >> (8 * i));
	sha1_block(h, tail);
	if (tail_len == 128)
		sha1_block(h, tail + 64);
	for (int i = 0; i < 5; i++) {
		out[i * 4] = (uint8_t)(h[i] >> 24);
		out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
		out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
		out[i * 4 + 3] = (uint8_t)h[i];
	}
}

size_t ws_base64(const void *data, size_t len, char *out)
{
	static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	const uint8_t *p = data;
	size_t o = 0;
	for (size_t i = 0; i < len; i += 3) {
		const uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < len ? (uint32_t)p[i + 1] << 8 : 0) |
				   (i + 2 < len ? (uint32_t)p[i + 2] : 0);
		out[o++] = abc[(v >> 18) & 63];
		out[o++] = abc[(v >> 12) & 63];
		out[o++] = i + 1 < len ? abc[(v >> 6) & 63] : '=';
		out[o++] = i + 2 < len ? abc[v & 63] : '=';
	}
	out[o] = '\0';
	return o;
}

/* ------------------------------------------------------------ handshake */

void ws_make_key(const uint8_t random16[16], char key[25])
{
	ws_base64(random16, 16, key);
}

void ws_accept_for(const char *key, char accept[29])
{
	static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
	char joined[128];
	snprintf(joined, sizeof(joined), "%s%s", key, guid);
	uint8_t digest[20];
	ws_sha1(joined, strlen(joined), digest);
	ws_base64(digest, sizeof(digest), accept);
}

static bool header_safe(const char *s)
{
	return !s || (!strchr(s, '\r') && !strchr(s, '\n'));
}

bool ws_build_request(char *out, size_t size, const char *host, const char *path, const char *key, const char *protocol,
		      const char *bearer)
{
	if (!host || !*host || !path || *path != '/' || !key || !header_safe(host) || !header_safe(path) ||
	    !header_safe(key) || !header_safe(protocol) || !header_safe(bearer))
		return false;
	int n = snprintf(out, size,
			 "GET %s HTTP/1.1\r\n"
			 "Host: %s\r\n"
			 "Upgrade: websocket\r\n"
			 "Connection: Upgrade\r\n"
			 "Sec-WebSocket-Key: %s\r\n"
			 "Sec-WebSocket-Version: 13\r\n"
			 "%s%s%s"
			 "%s%s%s"
			 "User-Agent: CTD OBS\r\n"
			 "\r\n",
			 path, host, key, protocol ? "Sec-WebSocket-Protocol: " : "", protocol ? protocol : "",
			 protocol ? "\r\n" : "", bearer ? "Authorization: Bearer " : "", bearer ? bearer : "",
			 bearer ? "\r\n" : "");
	return n > 0 && (size_t)n < size;
}

size_t ws_head_end(const uint8_t *data, size_t len)
{
	for (size_t i = 3; i < len; i++) {
		if (data[i - 3] == '\r' && data[i - 2] == '\n' && data[i - 1] == '\r' && data[i] == '\n')
			return i + 1;
	}
	return 0;
}

/* the value of header name in head (case-insensitive name, trimmed value), or false */
static bool header_value(const uint8_t *head, size_t len, const char *name, char *out, size_t size)
{
	const size_t name_len = strlen(name);
	size_t i = 0;
	/* skip the status line */
	while (i + 1 < len && !(head[i] == '\r' && head[i + 1] == '\n'))
		i++;
	i += 2;
	while (i < len) {
		size_t end = i;
		while (end + 1 < len && !(head[end] == '\r' && head[end + 1] == '\n'))
			end++;
		if (end == i)
			break; /* the blank line */
		if (end - i > name_len && head[i + name_len] == ':') {
			bool match = true;
			for (size_t k = 0; k < name_len && match; k++)
				match = tolower(head[i + k]) == tolower((unsigned char)name[k]);
			if (match) {
				size_t v = i + name_len + 1;
				while (v < end && (head[v] == ' ' || head[v] == '\t'))
					v++;
				size_t ve = end;
				while (ve > v && (head[ve - 1] == ' ' || head[ve - 1] == '\t'))
					ve--;
				const size_t n = ve - v < size - 1 ? ve - v : size - 1;
				memcpy(out, head + v, n);
				out[n] = '\0';
				return true;
			}
		}
		i = end + 2;
	}
	return false;
}

/* comma-separated tokens: does value hold token (case-insensitive)? */
static bool has_token(const char *value, const char *token)
{
	const size_t tl = strlen(token);
	const char *p = value;
	while (*p) {
		while (*p == ' ' || *p == ',')
			p++;
		const char *e = p;
		while (*e && *e != ',')
			e++;
		const char *te = e;
		while (te > p && te[-1] == ' ')
			te--;
		if ((size_t)(te - p) == tl) {
			bool match = true;
			for (size_t k = 0; k < tl && match; k++)
				match = tolower((unsigned char)p[k]) == tolower((unsigned char)token[k]);
			if (match)
				return true;
		}
		p = e;
	}
	return false;
}

enum ws_answer ws_check_answer(const uint8_t *head, size_t head_len, const char *key, const char *protocol,
			       struct ws_answer_info *info)
{
	struct ws_answer_info local = {0, 0, -1};
	if (!info)
		info = &local;
	*info = local;
	if (head_len < 12 || memcmp(head, "HTTP/1.", 7) != 0 || head[8] != ' ' || !isdigit(head[9]) ||
	    !isdigit(head[10]) || !isdigit(head[11]))
		return WS_ANSWER_GARBLED;
	info->status = (head[9] - '0') * 100 + (head[10] - '0') * 10 + (head[11] - '0');
	char value[256];
	if (header_value(head, head_len, "Retry-After", value, sizeof(value))) {
		const long s = strtol(value, NULL, 10);
		info->retry_after_s = s > 0 && s < 3600 ? (int)s : 0;
	}
	if (header_value(head, head_len, "Content-Length", value, sizeof(value)))
		info->content_length = strtol(value, NULL, 10);
	if (info->status != 101)
		return WS_ANSWER_REFUSED;
	if (!header_value(head, head_len, "Upgrade", value, sizeof(value)) || !has_token(value, "websocket"))
		return WS_ANSWER_GARBLED;
	if (!header_value(head, head_len, "Connection", value, sizeof(value)) || !has_token(value, "upgrade"))
		return WS_ANSWER_GARBLED;
	char expected[29];
	ws_accept_for(key, expected);
	if (!header_value(head, head_len, "Sec-WebSocket-Accept", value, sizeof(value)) || strcmp(value, expected) != 0)
		return WS_ANSWER_BAD_ACCEPT;
	if (header_value(head, head_len, "Sec-WebSocket-Extensions", value, sizeof(value)) && *value)
		return WS_ANSWER_BAD_PROTOCOL; /* none was offered */
	const bool got = header_value(head, head_len, "Sec-WebSocket-Protocol", value, sizeof(value)) && *value;
	if (protocol ? !got || strcmp(value, protocol) != 0 : got)
		return WS_ANSWER_BAD_PROTOCOL;
	return WS_ANSWER_OK;
}

void ws_problem_code(const uint8_t *body, size_t len, char *out, size_t size)
{
	out[0] = '\0';
	static const char needle[] = "\"code\"";
	const size_t nl = sizeof(needle) - 1;
	for (size_t i = 0; i + nl <= len; i++) {
		if (memcmp(body + i, needle, nl) != 0)
			continue;
		size_t p = i + nl;
		while (p < len && (body[p] == ' ' || body[p] == '\t' || body[p] == '\n' || body[p] == '\r'))
			p++;
		if (p >= len || body[p] != ':')
			continue;
		p++;
		while (p < len && (body[p] == ' ' || body[p] == '\t' || body[p] == '\n' || body[p] == '\r'))
			p++;
		if (p >= len || body[p] != '"')
			continue;
		p++;
		size_t o = 0;
		while (p < len && body[p] != '"' && o + 1 < size) {
			const char c = (char)body[p++];
			if ((c >= 'a' && c <= 'z') || c == '_' || (c >= '0' && c <= '9'))
				out[o++] = c;
			else
				break;
		}
		out[o] = '\0';
		return;
	}
}

/* --------------------------------------------------------------- frames */

static bool encode_head(struct ws_buf *out, enum ws_opcode op, size_t len, const uint8_t mask[4])
{
	uint8_t head[14];
	size_t n = 0;
	head[n++] = (uint8_t)(0x80 | op);
	if (len < 126) {
		head[n++] = (uint8_t)(0x80 | len);
	} else if (len <= 0xFFFF) {
		head[n++] = 0x80 | 126;
		head[n++] = (uint8_t)(len >> 8);
		head[n++] = (uint8_t)len;
	} else {
		head[n++] = 0x80 | 127;
		const uint64_t l = (uint64_t)len;
		for (int i = 7; i >= 0; i--)
			head[n++] = (uint8_t)(l >> (8 * i));
	}
	memcpy(head + n, mask, 4);
	n += 4;
	return ws_buf_append(out, head, n);
}

bool ws_encode(struct ws_buf *out, enum ws_opcode op, const uint8_t mask[4], const void *prefix, size_t prefix_len,
	       const void *payload, size_t len)
{
	const size_t total = prefix_len + len;
	if (total < prefix_len)
		return false;
	const size_t start = out->len;
	if (!encode_head(out, op, total, mask))
		return false;
	if (!ws_buf_append(out, prefix, prefix_len) || !ws_buf_append(out, payload, len)) {
		out->len = start;
		return false;
	}
	uint8_t *p = out->data + out->len - total;
	for (size_t i = 0; i < total; i++)
		p[i] ^= mask[i & 3];
	return true;
}

bool ws_encode_close(struct ws_buf *out, const uint8_t mask[4], int code, const char *reason)
{
	if (code <= 0)
		return ws_encode(out, WS_OP_CLOSE, mask, NULL, 0, NULL, 0);
	uint8_t body[125];
	body[0] = (uint8_t)(code >> 8);
	body[1] = (uint8_t)code;
	size_t n = reason ? strlen(reason) : 0;
	if (n > 123) {
		n = 123;
		while (n > 0 && ((unsigned char)reason[n] & 0xC0) == 0x80)
			n--; /* never cut a UTF-8 character in two */
	}
	if (n)
		memcpy(body + 2, reason, n);
	return ws_encode(out, WS_OP_CLOSE, mask, NULL, 0, body, 2 + n);
}

void ws_decoder_init(struct ws_decoder *d, size_t max_message)
{
	memset(d, 0, sizeof(*d));
	d->max_message = max_message;
}

void ws_decoder_free(struct ws_decoder *d)
{
	ws_buf_free(&d->in);
	ws_buf_free(&d->msg);
	ws_buf_free(&d->ctl);
	d->msg_op = 0;
	d->consumed = 0;
}

bool ws_decoder_feed(struct ws_decoder *d, const void *data, size_t len)
{
	if (d->consumed) {
		ws_buf_consume(&d->in, d->consumed);
		d->consumed = 0;
	}
	return ws_buf_append(&d->in, data, len);
}

static enum ws_event fail(struct ws_decoder *d, enum ws_event ev)
{
	d->failed = true;
	return ev;
}

enum ws_event ws_decoder_next(struct ws_decoder *d, const uint8_t **data, size_t *len, int *close_code)
{
	*data = NULL;
	*len = 0;
	if (close_code)
		*close_code = 0;
	if (d->failed)
		return WS_EV_ERROR;
	if (d->consumed) {
		ws_buf_consume(&d->in, d->consumed);
		d->consumed = 0;
	}
	for (;;) {
		const uint8_t *p = d->in.data;
		const size_t have = d->in.len;
		if (have < 2)
			return WS_EV_NONE;
		const bool fin = p[0] & 0x80;
		const int op = p[0] & 0x0F;
		if (p[0] & 0x70)
			return fail(d, WS_EV_ERROR); /* no extension was agreed */
		if (p[1] & 0x80)
			return fail(d, WS_EV_ERROR); /* a server never masks */
		uint64_t plen = p[1] & 0x7F;
		size_t head = 2;
		if (plen == 126) {
			if (have < 4)
				return WS_EV_NONE;
			plen = (uint64_t)p[2] << 8 | p[3];
			head = 4;
		} else if (plen == 127) {
			if (have < 10)
				return WS_EV_NONE;
			plen = 0;
			for (int i = 0; i < 8; i++)
				plen = plen << 8 | p[2 + i];
			head = 10;
			if (plen >> 63)
				return fail(d, WS_EV_ERROR);
		}
		const bool control = op & 0x8;
		if (control) {
			if (!fin || plen > 125 || (op != WS_OP_CLOSE && op != WS_OP_PING && op != WS_OP_PONG))
				return fail(d, WS_EV_ERROR);
		} else if (op != WS_OP_CONT && op != WS_OP_TEXT && op != WS_OP_BINARY) {
			return fail(d, WS_EV_ERROR);
		} else if (op == WS_OP_CONT ? !d->msg_op : d->msg_op) {
			return fail(d, WS_EV_ERROR); /* a continuation of nothing, or a new message inside one */
		} else if (plen > d->max_message || d->msg.len + plen > d->max_message) {
			return fail(d, WS_EV_TOO_BIG); /* before waiting for (or holding) bytes past the cap */
		}
		if (have - head < plen)
			return WS_EV_NONE;
		const uint8_t *payload = p + head;
		d->consumed = head + (size_t)plen;
		if (control) {
			d->ctl.len = 0;
			if (!ws_buf_append(&d->ctl, payload, (size_t)plen))
				return fail(d, WS_EV_ERROR);
			if (op == WS_OP_CLOSE) {
				if (plen == 1)
					return fail(d, WS_EV_ERROR);
				if (close_code)
					*close_code = plen >= 2 ? (d->ctl.data[0] << 8 | d->ctl.data[1]) : 1005;
				*data = plen > 2 ? d->ctl.data + 2 : NULL;
				*len = plen > 2 ? (size_t)plen - 2 : 0;
				return WS_EV_CLOSE;
			}
			*data = d->ctl.data;
			*len = (size_t)plen;
			return op == WS_OP_PING ? WS_EV_PING : WS_EV_PONG;
		}
		if (fin && op != WS_OP_CONT) {
			/* a whole message in one frame: handed over in place */
			*data = payload;
			*len = (size_t)plen;
			return op == WS_OP_TEXT ? WS_EV_TEXT : WS_EV_BINARY;
		}
		if (op != WS_OP_CONT)
			d->msg_op = op;
		if (!ws_buf_append(&d->msg, payload, (size_t)plen))
			return fail(d, WS_EV_ERROR);
		if (!fin) {
			ws_buf_consume(&d->in, d->consumed);
			d->consumed = 0;
			continue;
		}
		/* the last fragment: the message is handed over from msg, which is emptied on the next call */
		ws_buf_consume(&d->in, d->consumed);
		d->consumed = 0;
		const int whole = d->msg_op;
		d->msg_op = 0;
		/* move msg into ctl's place would cost a copy; hand msg itself, reset its length lazily */
		*data = d->msg.data;
		*len = d->msg.len;
		d->msg.len = 0; /* the bytes stay put until the next append, which is after the next call */
		return whole == WS_OP_TEXT ? WS_EV_TEXT : WS_EV_BINARY;
	}
}
