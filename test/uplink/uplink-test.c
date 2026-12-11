/*
 * Unit tests for the OBS uplink's pure-C pieces: src/uplink/ws-core.c (WebSocket framing) and
 * src/uplink/uplink-core.c (the uplink's rules). Expected values come from RFC 6455's example and from Python's hashlib.
 */

#include "ws-core.h"
#include "uplink-core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond)                                                                       \
	do {                                                                              \
		checks++;                                                                 \
		if (!(cond)) {                                                            \
			failures++;                                                       \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
		}                                                                         \
	} while (0)

#define CHECK_STR(a, b)                                                                                     \
	do {                                                                                                \
		checks++;                                                                                   \
		const char *a_ = (a), *b_ = (b);                                                            \
		if (!a_ || !b_ || strcmp(a_, b_) != 0) {                                                    \
			failures++;                                                                         \
			fprintf(stderr, "%s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, a_ ? a_ : "(null)", \
				b_ ? b_ : "(null)");                                                        \
		}                                                                                           \
	} while (0)

static const uint8_t mask[4] = {0x37, 0xfa, 0x21, 0x3d};

/* a server frame (unmasked) */
static size_t server_frame(uint8_t *out, int fin, int op, const void *payload, size_t len)
{
	size_t n = 0;
	out[n++] = (uint8_t)((fin ? 0x80 : 0) | op);
	if (len < 126) {
		out[n++] = (uint8_t)len;
	} else if (len <= 0xFFFF) {
		out[n++] = 126;
		out[n++] = (uint8_t)(len >> 8);
		out[n++] = (uint8_t)len;
	} else {
		out[n++] = 127;
		for (int i = 7; i >= 0; i--)
			out[n++] = (uint8_t)((uint64_t)len >> (8 * i));
	}
	memcpy(out + n, payload, len);
	return n + len;
}

/* unmasks a client frame produced by ws_encode: opcode, payload */
static int client_frame(const uint8_t *f, size_t flen, uint8_t *payload, size_t *plen)
{
	if (flen < 6 || !(f[1] & 0x80))
		return -1;
	size_t n = f[1] & 0x7F, head = 2;
	if (n == 126) {
		n = (size_t)f[2] << 8 | f[3];
		head = 4;
	} else if (n == 127) {
		n = 0;
		for (int i = 0; i < 8; i++)
			n = n << 8 | f[2 + i];
		head = 10;
	}
	const uint8_t *m = f + head;
	head += 4;
	if (head + n != flen)
		return -1;
	for (size_t i = 0; i < n; i++)
		payload[i] = f[head + i] ^ m[i & 3];
	*plen = n;
	return f[0] & 0x0F;
}

static void test_hashes(void)
{
	uint8_t d[20];
	char b64[64];
	ws_sha1("abc", 3, d);
	ws_base64(d, 20, b64);
	CHECK_STR(b64, "qZk+NkcGgWq6PiVxeFDCbJzQ2J0=");
	char big[1000];
	memset(big, 'a', sizeof(big));
	ws_sha1(big, sizeof(big), d);
	char hex[41];
	for (int i = 0; i < 20; i++)
		snprintf(hex + i * 2, 3, "%02x", d[i]);
	CHECK_STR(hex, "291e9a6c66994949b57ba5e650361e98fc36b1ba");
	ws_base64("f", 1, b64);
	CHECK_STR(b64, "Zg==");
	ws_base64("fo", 2, b64);
	CHECK_STR(b64, "Zm8=");
	ws_base64("foo", 3, b64);
	CHECK_STR(b64, "Zm9v");
	ws_base64("", 0, b64);
	CHECK_STR(b64, "");
}

static void test_handshake(void)
{
	/* RFC 6455 §1.3's example */
	char accept[29];
	ws_accept_for("dGhlIHNhbXBsZSBub25jZQ==", accept);
	CHECK_STR(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

	const uint8_t r[16] = {0x74, 0x68, 0x65, 0x20, 0x73, 0x61, 0x6d, 0x70,
			       0x6c, 0x65, 0x20, 0x6e, 0x6f, 0x6e, 0x63, 0x65};
	char key[25];
	ws_make_key(r, key);
	CHECK_STR(key, "dGhlIHNhbXBsZSBub25jZQ==");

	char req[1024];
	CHECK(ws_build_request(req, sizeof(req), "relay.example.com", "/api/v1/apps/x/obs/uplink", key,
			       "ctd-obs-uplink.1", "ctd_pat_abc"));
	CHECK(strstr(req, "GET /api/v1/apps/x/obs/uplink HTTP/1.1\r\n") == req);
	CHECK(strstr(req, "\r\nHost: relay.example.com\r\n"));
	CHECK(strstr(req, "\r\nSec-WebSocket-Protocol: ctd-obs-uplink.1\r\n"));
	CHECK(strstr(req, "\r\nAuthorization: Bearer ctd_pat_abc\r\n"));
	CHECK(strstr(req, "\r\nSec-WebSocket-Version: 13\r\n"));
	CHECK(strlen(req) > 4 && strcmp(req + strlen(req) - 4, "\r\n\r\n") == 0);
	CHECK(!ws_build_request(req, sizeof(req), "a\r\nX-Evil: 1", "/", key, NULL, NULL));
	CHECK(!ws_build_request(req, sizeof(req), "a", "/", key, NULL, "tok\nX: y"));
	CHECK(!ws_build_request(req, sizeof(req), "a", "no-slash", key, NULL, NULL));
	CHECK(!ws_build_request(req, 40, "a", "/", key, NULL, NULL));
	CHECK(ws_build_request(req, sizeof(req), "127.0.0.1:4455", "/", key, "obswebsocket.json", NULL));
	CHECK(!strstr(req, "Authorization"));

	char ok[512];
	snprintf(ok, sizeof(ok),
		 "HTTP/1.1 101 Switching Protocols\r\nupgrade: WebSocket\r\nConnection: keep-alive, Upgrade\r\n"
		 "Sec-WebSocket-Accept: %s\r\nSec-WebSocket-Protocol: ctd-obs-uplink.1\r\n\r\nXX",
		 accept);
	const size_t head = ws_head_end((const uint8_t *)ok, strlen(ok));
	CHECK(head == strlen(ok) - 2);
	CHECK(ws_head_end((const uint8_t *)ok, 10) == 0);
	struct ws_answer_info info;
	CHECK(ws_check_answer((const uint8_t *)ok, head, key, "ctd-obs-uplink.1", &info) == WS_ANSWER_OK);
	CHECK(info.status == 101);
	CHECK(ws_check_answer((const uint8_t *)ok, head, key, "other", &info) == WS_ANSWER_BAD_PROTOCOL);
	CHECK(ws_check_answer((const uint8_t *)ok, head, key, NULL, &info) == WS_ANSWER_BAD_PROTOCOL);
	CHECK(ws_check_answer((const uint8_t *)ok, head, "AAAAAAAAAAAAAAAAAAAAAA==", "ctd-obs-uplink.1", &info) ==
	      WS_ANSWER_BAD_ACCEPT);

	char ext[512];
	snprintf(ext, sizeof(ext),
		 "HTTP/1.1 101 OK\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n"
		 "Sec-WebSocket-Extensions: permessage-deflate\r\n\r\n",
		 accept);
	CHECK(ws_check_answer((const uint8_t *)ext, strlen(ext), key, NULL, &info) == WS_ANSWER_BAD_PROTOCOL);

	const char *refused = "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 30\r\nContent-Type: "
			      "application/problem+json\r\nContent-Length: 61\r\n\r\n";
	CHECK(ws_check_answer((const uint8_t *)refused, strlen(refused), key, "x", &info) == WS_ANSWER_REFUSED);
	CHECK(info.status == 429);
	CHECK(info.retry_after_s == 30);
	CHECK(info.content_length == 61);
	CHECK(ws_check_answer((const uint8_t *)"SSH-2.0-OpenSSH\r\n\r\n", 19, key, NULL, &info) == WS_ANSWER_GARBLED);

	char code[48];
	const char *body = "{\"type\":\"about:blank\",\"title\":\"Conflict\",\"status\":409, \"code\" : \"app_owned\"}";
	ws_problem_code((const uint8_t *)body, strlen(body), code, sizeof(code));
	CHECK_STR(code, "app_owned");
	ws_problem_code((const uint8_t *)"{}", 2, code, sizeof(code));
	CHECK_STR(code, "");
	ws_problem_code((const uint8_t *)"{\"code\":\"a\\\"b\"}", 15, code, sizeof(code));
	CHECK_STR(code, "a");
}

static void test_encode(void)
{
	struct ws_buf out = {0};
	uint8_t payload[70000];
	size_t plen;
	CHECK(ws_encode(&out, WS_OP_TEXT, mask, "3 ", 2, "{\"op\":0}", 8));
	CHECK(client_frame(out.data, out.len, payload, &plen) == WS_OP_TEXT);
	CHECK(plen == 10 && memcmp(payload, "3 {\"op\":0}", 10) == 0);
	CHECK(out.data[0] == 0x81);

	/* 16-bit and 64-bit lengths */
	char *big = malloc(70000);
	memset(big, 'x', 70000);
	out.len = 0;
	CHECK(ws_encode(&out, WS_OP_TEXT, mask, NULL, 0, big, 300));
	CHECK(out.data[1] == (0x80 | 126));
	CHECK(client_frame(out.data, out.len, payload, &plen) == WS_OP_TEXT && plen == 300);
	out.len = 0;
	CHECK(ws_encode(&out, WS_OP_TEXT, mask, "1 ", 2, big, 70000 - 2));
	CHECK(out.data[1] == (0x80 | 127));
	CHECK(client_frame(out.data, out.len, payload, &plen) == WS_OP_TEXT && plen == 70000);
	CHECK(memcmp(payload, "1 xx", 4) == 0);
	free(big);

	out.len = 0;
	CHECK(ws_encode_close(&out, mask, 1000, "bye"));
	CHECK(client_frame(out.data, out.len, payload, &plen) == WS_OP_CLOSE);
	CHECK(plen == 5 && payload[0] == 0x03 && payload[1] == 0xE8 && memcmp(payload + 2, "bye", 3) == 0);
	/* a long reason is cut to 123 bytes, never inside a UTF-8 character */
	char reason[200];
	memset(reason, 'a', 122);
	memcpy(reason + 122, "\xc3\xa9", 2); /* é across the 123rd byte */
	reason[124] = '\0';
	out.len = 0;
	CHECK(ws_encode_close(&out, mask, 4101, reason));
	CHECK(client_frame(out.data, out.len, payload, &plen) == WS_OP_CLOSE);
	CHECK(plen == 2 + 122);
	ws_buf_free(&out);
}

static void test_decode(void)
{
	struct ws_decoder d;
	ws_decoder_init(&d, 1000);
	uint8_t f[4096];
	const uint8_t *data;
	size_t len;
	int code;

	/* a text frame fed a byte at a time */
	size_t n = server_frame(f, 1, WS_OP_TEXT, "0 {\"op\":\"welcome\"}", 18);
	for (size_t i = 0; i + 1 < n; i++) {
		CHECK(ws_decoder_feed(&d, f + i, 1));
		CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_NONE);
	}
	CHECK(ws_decoder_feed(&d, f + n - 1, 1));
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_TEXT);
	CHECK(len == 18 && memcmp(data, "0 {\"op\":\"welcome\"}", 18) == 0);
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_NONE);

	/* two frames in one read, then a fragmented message with a ping between its fragments */
	n = server_frame(f, 1, WS_OP_TEXT, "a", 1);
	n += server_frame(f + n, 1, WS_OP_PING, "pp", 2);
	n += server_frame(f + n, 0, WS_OP_TEXT, "hel", 3);
	n += server_frame(f + n, 1, WS_OP_PING, "q", 1);
	n += server_frame(f + n, 0, WS_OP_CONT, "lo ", 3);
	n += server_frame(f + n, 1, WS_OP_CONT, "you", 3);
	CHECK(ws_decoder_feed(&d, f, n));
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_TEXT && len == 1 && data[0] == 'a');
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_PING && len == 2 && memcmp(data, "pp", 2) == 0);
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_PING && len == 1 && data[0] == 'q');
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_TEXT);
	CHECK(len == 9 && memcmp(data, "hello you", 9) == 0);
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_NONE);

	/* close with code and reason; close without a body */
	uint8_t body[] = {0x10, 0x04, 'g', 'o'}; /* 4100 */
	n = server_frame(f, 1, WS_OP_CLOSE, body, 4);
	CHECK(ws_decoder_feed(&d, f, n));
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_CLOSE && code == 4100 && len == 2);
	n = server_frame(f, 1, WS_OP_CLOSE, "", 0);
	CHECK(ws_decoder_feed(&d, f, n));
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_CLOSE && code == 1005 && len == 0);
	ws_decoder_free(&d);

	/* a 16-bit length, and the size cap */
	ws_decoder_init(&d, 1000);
	char text[1001];
	memset(text, 'z', sizeof(text));
	n = server_frame(f, 1, WS_OP_TEXT, text, 1000);
	CHECK(ws_decoder_feed(&d, f, n));
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_TEXT && len == 1000);
	n = server_frame(f, 1, WS_OP_TEXT, text, 1001);
	CHECK(ws_decoder_feed(&d, f, 4)); /* the head alone is enough to refuse it */
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_TOO_BIG);
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_ERROR);
	ws_decoder_free(&d);

	/* fragments past the cap together */
	ws_decoder_init(&d, 10);
	n = server_frame(f, 0, WS_OP_TEXT, "123456", 6);
	n += server_frame(f + n, 1, WS_OP_CONT, "789012", 6);
	CHECK(ws_decoder_feed(&d, f, n));
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_TOO_BIG);
	ws_decoder_free(&d);

	/* protocol errors: a masked server frame, reserved bits, a continuation of nothing, a new message inside one,
	 * a fragmented control frame, a long control frame, an unknown opcode */
	const uint8_t masked[] = {0x81, 0x81, 1, 2, 3, 4, 'a'};
	const uint8_t rsv[] = {0xC1, 0x01, 'a'};
	const uint8_t cont[] = {0x80, 0x01, 'a'};
	const uint8_t frag_ping[] = {0x09, 0x00};
	const uint8_t unknown[] = {0x83, 0x00};
	const uint8_t *bad[] = {masked, rsv, cont, frag_ping, unknown};
	const size_t bad_len[] = {sizeof(masked), sizeof(rsv), sizeof(cont), sizeof(frag_ping), sizeof(unknown)};
	for (size_t i = 0; i < 5; i++) {
		ws_decoder_init(&d, 1000);
		CHECK(ws_decoder_feed(&d, bad[i], bad_len[i]));
		CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_ERROR);
		ws_decoder_free(&d);
	}
	ws_decoder_init(&d, 1000);
	n = server_frame(f, 0, WS_OP_TEXT, "a", 1);
	n += server_frame(f + n, 1, WS_OP_TEXT, "b", 1);
	CHECK(ws_decoder_feed(&d, f, n));
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_ERROR);
	ws_decoder_free(&d);
	ws_decoder_init(&d, 1000);
	char longping[126];
	memset(longping, 'p', sizeof(longping));
	n = server_frame(f, 1, WS_OP_PING, longping, 126);
	CHECK(ws_decoder_feed(&d, f, n));
	CHECK(ws_decoder_next(&d, &data, &len, &code) == WS_EV_ERROR);
	ws_decoder_free(&d);
}

static void test_frames(void)
{
	uint32_t ch;
	const uint8_t *p;
	size_t n;
	CHECK(ul_split_frame((const uint8_t *)"0 {}", 4, &ch, &p, &n) && ch == 0 && n == 2 && p[0] == '{');
	CHECK(ul_split_frame((const uint8_t *)"12 x", 4, &ch, &p, &n) && ch == 12 && n == 1);
	CHECK(ul_split_frame((const uint8_t *)"999999999 ", 10, &ch, &p, &n) && ch == 999999999 && n == 0);
	CHECK(!ul_split_frame((const uint8_t *)"1000000000 x", 12, &ch, &p, &n)); /* 10 digits */
	CHECK(!ul_split_frame((const uint8_t *)"01 x", 4, &ch, &p, &n));
	CHECK(!ul_split_frame((const uint8_t *)"1x", 2, &ch, &p, &n));
	CHECK(!ul_split_frame((const uint8_t *)" 1 x", 4, &ch, &p, &n));
	CHECK(!ul_split_frame((const uint8_t *)"12", 2, &ch, &p, &n));
	CHECK(!ul_split_frame((const uint8_t *)"", 0, &ch, &p, &n));
	char prefix[12];
	CHECK(ul_frame_prefix(0, prefix) == 2);
	CHECK_STR(prefix, "0 ");
	CHECK(ul_frame_prefix(999999999, prefix) == 10);
}

static void test_control(void)
{
	struct ul_control c;
	const char *welcome =
		"{\"op\":\"welcome\",\"v\":1,\"pingIntervalMs\":10000,\"timeoutMs\":30000,\"maxChannels\":32}";
	ul_parse_control((const uint8_t *)welcome, strlen(welcome), &c);
	CHECK(c.op == UL_OP_WELCOME && c.ping_interval_ms == 10000 && c.timeout_ms == 30000 && c.max_channels == 32);
	ul_control_free(&c);
	ul_parse_control((const uint8_t *)"{\"op\":\"open\",\"ch\":7}", 20, &c);
	CHECK(c.op == UL_OP_OPEN && c.ch == 7);
	ul_control_free(&c);
	ul_parse_control((const uint8_t *)"{\"op\":\"open\",\"ch\":-3}", 21, &c);
	CHECK(c.op == UL_OP_OPEN && c.ch == 0);
	ul_control_free(&c);
	const char *close = "{\"op\":\"close\",\"ch\":2,\"code\":1000,\"reason\":\"\"}";
	ul_parse_control((const uint8_t *)close, strlen(close), &c);
	CHECK(c.op == UL_OP_CLOSE && c.ch == 2 && c.code == 1000);
	ul_control_free(&c);
	const char *ping = "{\"op\":\"ping\",\"t\":1796950000000}";
	ul_parse_control((const uint8_t *)ping, strlen(ping), &c);
	CHECK(c.op == UL_OP_PING);
	CHECK_STR(c.t, "1796950000000");
	char *pong = ul_make_pong(c.t);
	CHECK_STR(pong, "{\"op\":\"pong\",\"t\":1796950000000}");
	free(pong);
	ul_control_free(&c);
	const char *ping_obj = "{\"op\":\"ping\",\"t\":{\"a\":[1,\"x\"]}}";
	ul_parse_control((const uint8_t *)ping_obj, strlen(ping_obj), &c);
	pong = ul_make_pong(c.t);
	CHECK_STR(pong, "{\"op\":\"pong\",\"t\":{\"a\":[1,\"x\"]}}");
	free(pong);
	ul_control_free(&c);
	ul_parse_control((const uint8_t *)"{\"op\":\"ping\"}", 13, &c);
	CHECK(c.op == UL_OP_PING && !c.t);
	pong = ul_make_pong(c.t);
	CHECK_STR(pong, "{\"op\":\"pong\"}");
	free(pong);
	ul_control_free(&c);
	ul_parse_control((const uint8_t *)"{\"op\":\"newthing\"}", 17, &c);
	CHECK(c.op == UL_OP_UNKNOWN);
	ul_control_free(&c);
	ul_parse_control((const uint8_t *)"[1]", 3, &c);
	CHECK(c.op == UL_OP_INVALID);
	ul_parse_control((const uint8_t *)"nope", 4, &c);
	CHECK(c.op == UL_OP_INVALID);

	char *hello = ul_make_hello("0.10.0", "32.2.2");
	CHECK_STR(hello, "{\"op\":\"hello\",\"v\":1,\"plugin\":\"0.10.0\",\"obs\":\"32.2.2\"}");
	free(hello);
	char *cl = ul_make_close(3, 4101, "OBS isn't running");
	CHECK_STR(cl, "{\"op\":\"close\",\"ch\":3,\"code\":4101,\"reason\":\"OBS isn't running\"}");
	free(cl);
	char *pg = ul_make_ping(5);
	CHECK_STR(pg, "{\"op\":\"ping\",\"t\":5}");
	free(pg);
}

static void test_rewrite(void)
{
	char out[45];
	const char *salt = "lM1GncleQOaCu9lT1yeUZhFYnqhsLLP1G5lAGo3ixaI=";
	const char *challenge = "+IxH4CnCiqpX1rM9scsNynZzbOe4KhDeYcTNS3PDaeY=";
	ul_auth_string("supersecretpassword", salt, challenge, out);
	CHECK_STR(out, "1Ct943GAT+6YQUUX47Ia/ncufilbe6+oD6lY+5kaCu4=");
	ul_auth_string("", salt, challenge, out);
	CHECK_STR(out, "veXHKDbw5MimhUsmjIA5hzA9OTsXwns/OSeuVqRO1BI=");

	struct ul_auth auth;
	char hello[512];
	snprintf(hello, sizeof(hello),
		 "{\"op\":0,\"d\":{\"obsWebSocketVersion\":\"5.6.2\",\"rpcVersion\":1,\"authentication\":"
		 "{\"challenge\":\"%s\",\"salt\":\"%s\"}}}",
		 challenge, salt);
	char *rewritten = ul_rewrite_hello((const uint8_t *)hello, strlen(hello), &auth);
	CHECK_STR(rewritten, "{\"op\":0,\"d\":{\"obsWebSocketVersion\":\"5.6.2\",\"rpcVersion\":1}}");
	CHECK(auth.required);
	CHECK_STR(auth.challenge, challenge);
	CHECK_STR(auth.salt, salt);
	free(rewritten);

	const char *open_hello = "{\"op\":0,\"d\":{\"obsWebSocketVersion\":\"5.6.2\",\"rpcVersion\":1}}";
	rewritten = ul_rewrite_hello((const uint8_t *)open_hello, strlen(open_hello), &auth);
	CHECK_STR(rewritten, open_hello);
	CHECK(!auth.required);
	free(rewritten);
	CHECK(!ul_rewrite_hello((const uint8_t *)"{\"op\":5,\"d\":{}}", 15, &auth));
	CHECK(!ul_rewrite_hello((const uint8_t *)"garbage", 7, &auth));

	/* Identify: authentication added (and a client's own one replaced); numbers and order kept */
	rewritten = ul_rewrite_hello((const uint8_t *)hello, strlen(hello), &auth);
	free(rewritten);
	const char *identify =
		"{\"op\":1,\"d\":{\"rpcVersion\":1,\"eventSubscriptions\":33,\"authentication\":\"mine\"}}";
	char *id = ul_rewrite_identify((const uint8_t *)identify, strlen(identify), &auth, "supersecretpassword");
	CHECK_STR(id, "{\"op\":1,\"d\":{\"rpcVersion\":1,\"eventSubscriptions\":33,\"authentication\":"
		      "\"1Ct943GAT+6YQUUX47Ia/ncufilbe6+oD6lY+5kaCu4=\"}}");
	ul_free_secret(id);
	struct ul_auth none = {0};
	id = ul_rewrite_identify((const uint8_t *)identify, strlen(identify), &none, "x");
	CHECK_STR(id, "{\"op\":1,\"d\":{\"rpcVersion\":1,\"eventSubscriptions\":33}}");
	ul_free_secret(id);
	CHECK(!ul_rewrite_identify((const uint8_t *)"{\"op\":6,\"d\":{}}", 15, &auth, "x"));
}

static void test_reconnect(void)
{
	CHECK(ul_backoff_ms(0, 0.5) == 1000);
	CHECK(ul_backoff_ms(0, 0.0) == 800);
	CHECK(ul_backoff_ms(0, 0.99999) <= 1200 && ul_backoff_ms(0, 0.99999) >= 1199);
	CHECK(ul_backoff_ms(1, 0.5) == 2000);
	CHECK(ul_backoff_ms(4, 0.5) == 16000);
	CHECK(ul_backoff_ms(5, 0.5) == 30000);
	CHECK(ul_backoff_ms(50, 0.5) == 30000);
	CHECK(ul_backoff_ms(50, 1.5) <= 36000);

	CHECK(ul_after_refusal(401, "") == UL_STOP_UNPAIRED);
	CHECK(ul_after_refusal(403, "missing_scope") == UL_STOP_SCOPE);
	CHECK(ul_after_refusal(404, "not_found") == UL_REGISTER_RETRY);
	CHECK(ul_after_refusal(409, "app_owned") == UL_STOP_OWNED);
	CHECK(ul_after_refusal(429, "rate_limited") == UL_RETRY_AFTER);
	CHECK(ul_after_refusal(400, "invalid") == UL_RETRY);
	CHECK(ul_after_refusal(502, "") == UL_RETRY);
	CHECK(ul_after_close(4300, false) == UL_STOP_REPLACED);
	CHECK(ul_after_close(4301, false) == UL_REGISTER_RETRY);
	CHECK(ul_after_close(4302, false) == UL_RETRY);
	CHECK(ul_after_close(4303, false) == UL_RETRY);
	CHECK(ul_after_close(4304, false) == UL_RETRY_AFTER);
	CHECK(ul_after_close(1009, false) == UL_RETRY);
	CHECK(ul_after_close(1006, false) == UL_RETRY);

	CHECK(!ul_api_has_uplink(NULL));
	CHECK(!ul_api_has_uplink(""));
	CHECK(!ul_api_has_uplink("1.20"));
	CHECK(!ul_api_has_uplink("1.9"));
	CHECK(ul_api_has_uplink("1.21"));
	CHECK(ul_api_has_uplink("1.22"));
	CHECK(ul_api_has_uplink("2.0"));
	CHECK(!ul_api_has_uplink("abc"));
	CHECK(!ul_api_has_uplink("1"));
}

int main(void)
{
	test_hashes();
	test_handshake();
	test_encode();
	test_decode();
	test_frames();
	test_control();
	test_rewrite();
	test_reconnect();
	printf("%d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
