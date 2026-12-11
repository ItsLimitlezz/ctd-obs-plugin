/*
 * The OBS uplink's connection: see uplink-engine.h and docs/obs-uplink.md.
 *
 * One thread does everything: it waits on every socket at once (select, at most 100 ms, so a stop or a settings change
 * is seen quickly), reads whatever arrived (libcurl may hold decrypted TLS bytes the socket no longer shows, so every
 * connection is read each round, not only the ready ones), and writes what is queued as far as each socket takes it.
 */

#include "uplink-engine.h"
#include "uplink-core.h"
#include "ws-core.h"

#include <curl/curl.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#define poll WSAPoll /* the same struct pollfd and POLLIN / POLLOUT */
typedef ULONG nfds_t;
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#endif

#define READ_CHUNK 65536
#define UPLINK_OUT_LIMIT (96u * 1024 * 1024) /* queued for Relay past this: Relay can't keep up, reconnect */
#define UPLINK_OUT_PAUSE (8u * 1024 * 1024)  /* stop reading from OBS while this much waits for Relay */
#define HANDSHAKE_TIMEOUT_MS 10000
#define WELCOME_TIMEOUT_MS 10000
#define MAX_HEAD 16384
#define MAX_PROBLEM 65536

/* ------------------------------------------------------------- platform */

#ifdef _WIN32
typedef SRWLOCK ul_lock;
#define LOCK_INIT(l) InitializeSRWLock(l)
#define LOCK(l) AcquireSRWLockExclusive(l)
#define UNLOCK(l) ReleaseSRWLockExclusive(l)
#define LOCK_FREE(l) ((void)(l))
static uint64_t now_ms(void)
{
	return GetTickCount64();
}
static void sleep_ms(int ms)
{
	Sleep((DWORD)ms);
}
static void random_bytes(void *out, size_t n)
{
	if (BCryptGenRandom(NULL, out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
		static unsigned seed;
		seed ^= (unsigned)GetTickCount64() * 2654435761u;
		for (size_t i = 0; i < n; i++) {
			seed = seed * 1103515245u + 12345u;
			((uint8_t *)out)[i] = (uint8_t)(seed >> 16);
		}
	}
}
#else
typedef pthread_mutex_t ul_lock;
#define LOCK_INIT(l) pthread_mutex_init(l, NULL)
#define LOCK(l) pthread_mutex_lock(l)
#define UNLOCK(l) pthread_mutex_unlock(l)
#define LOCK_FREE(l) pthread_mutex_destroy(l)
static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
static void sleep_ms(int ms)
{
	struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}
static void random_bytes(void *out, size_t n)
{
	size_t got = 0;
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd >= 0) {
		ssize_t r = read(fd, out, n);
		got = r > 0 ? (size_t)r : 0;
		close(fd);
	}
	if (got < n) {
		static unsigned seed;
		seed ^= (unsigned)now_ms() * 2654435761u;
		for (size_t i = got; i < n; i++) {
			seed = seed * 1103515245u + 12345u;
			((uint8_t *)out)[i] = (uint8_t)(seed >> 16);
		}
	}
}
#endif

/* masks: a fast generator seeded from the system's, reseeded per connection */
static uint64_t rng_state;
static void new_mask(uint8_t mask[4])
{
	if (!rng_state)
		random_bytes(&rng_state, sizeof(rng_state));
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 7;
	rng_state ^= rng_state << 17;
	memcpy(mask, &rng_state, 4);
}

/* ---------------------------------------------------------- connections */

enum conn_phase {
	PH_HANDSHAKE, /* request sent (or queued), waiting for the answer's head */
	PH_PROBLEM,   /* refused: reading the problem body */
	PH_OPEN,
	PH_CLOSED,
};

struct conn {
	CURL *curl;
	curl_socket_t sock;
	enum conn_phase phase;
	char key[25];
	const char *protocol;
	struct ws_buf head; /* the answer while it is a handshake */
	struct ws_buf out;  /* queued for the socket */
	/* what is being written: a fixed block, so a write TLS asks to retry is retried from the same memory even when
	 * `out` grows (OpenSSL refuses a moved buffer: SSL_R_BAD_WRITE_RETRY) */
	uint8_t stage[16384];
	size_t stage_len, stage_off;
	struct ws_decoder dec;
	struct ws_answer_info answer;
	uint64_t started;
	bool eof;
	bool close_sent;
};

struct channel {
	uint32_t id;
	struct conn c;
	bool hello_seen;    /* OBS's Hello has gone to Relay */
	bool identify_seen; /* Relay's first message (the Identify) has gone to OBS */
	struct ul_auth auth;
	struct channel *next;
};

struct ul_engine {
	struct ul_callbacks cb;
	char plugin_version[64];
	char obs_version[64];

	ul_lock lock;
	char *api_base, *token, *app_id;
	bool enabled;
	unsigned generation; /* bumped by every ul_engine_set that changes something */
	unsigned access;     /* the caller's count of the token's scope changes */
	volatile long stop_requested;
	struct ul_status status;
	double scale;

	/* the engine thread's own */
	unsigned seen_generation;
	struct conn up;
	bool up_open; /* the uplink's WebSocket is open */
	bool welcomed;
	uint64_t welcomed_at;
	uint64_t hello_sent_at;
	uint64_t last_rx;
	int timeout_ms;
	int max_channels;
	struct channel *channels;
	int channel_count;
	unsigned attempt;
};

static int scaled(const struct ul_engine *e, int ms)
{
	const double v = ms * e->scale;
	return v < 1 ? 1 : (int)v;
}

static void logf_(struct ul_engine *e, int level, const char *fmt, ...)
{
	if (!e->cb.log)
		return;
	char text[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);
	e->cb.log(e->cb.opaque, level, text);
}

static void publish(struct ul_engine *e, enum ul_state state, enum ul_stop stop, const char *detail)
{
	struct ul_status s;
	LOCK(&e->lock);
	e->status.state = state;
	e->status.stop = stop;
	e->status.sessions = e->channel_count;
	if (detail)
		snprintf(e->status.detail, sizeof(e->status.detail), "%s", detail);
	s = e->status;
	UNLOCK(&e->lock);
	if (e->cb.changed)
		e->cb.changed(e->cb.opaque, &s);
}

/* the open-session count changed: the dock's "(N open)" follows */
static void publish_sessions(struct ul_engine *e)
{
	struct ul_status s;
	LOCK(&e->lock);
	e->status.sessions = e->channel_count;
	s = e->status;
	UNLOCK(&e->lock);
	if (e->cb.changed)
		e->cb.changed(e->cb.opaque, &s);
}

static void conn_free(struct conn *c)
{
	if (c->curl)
		curl_easy_cleanup(c->curl);
	c->curl = NULL;
	c->sock = CURL_SOCKET_BAD;
	ws_buf_free(&c->head);
	ws_buf_free(&c->out);
	memset(c->stage, 0, sizeof(c->stage)); /* it may hold an Identify */
	c->stage_len = c->stage_off = 0;
	ws_decoder_free(&c->dec);
	c->phase = PH_CLOSED;
}

/* the API base split for a raw connection: "https://host:port" to connect to, the Host header, and the base path */
static bool split_base(const char *base, char *origin, size_t osize, char *host, size_t hsize, char *path, size_t psize)
{
	const char *sep = strstr(base, "://");
	if (!sep)
		return false;
	const size_t scheme_len = (size_t)(sep - base);
	const bool https = scheme_len == 5 && strncmp(base, "https", 5) == 0;
	const bool http = scheme_len == 4 && strncmp(base, "http", 4) == 0;
	if (!https && !http)
		return false;
	const char *auth = sep + 3;
	const char *slash = strchr(auth, '/');
	const size_t auth_len = slash ? (size_t)(slash - auth) : strlen(auth);
	if (!auth_len || auth_len >= hsize || memchr(auth, '@', auth_len))
		return false;
	memcpy(host, auth, auth_len);
	host[auth_len] = '\0';
	snprintf(origin, osize, "%s://%s/", https ? "https" : "http", host);
	snprintf(path, psize, "%s", slash ? slash : "");
	/* no trailing slash on the base path */
	size_t pl = strlen(path);
	while (pl && path[pl - 1] == '/')
		path[--pl] = '\0';
	return true;
}

/* opens the TCP (and TLS) connection; false with detail on failure */
/* libcurl asks this while it connects: a stop asked meanwhile ends the connect, so OBS's exit never waits for it */
static int connect_progress(void *stop, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
	(void)dltotal;
	(void)dlnow;
	(void)ultotal;
	(void)ulnow;
	return *(volatile long *)stop ? 1 : 0;
}

static bool conn_open(struct conn *c, const char *origin, bool loopback, int timeout_ms, volatile long *stop,
		      char *detail, size_t dsize)
{
	memset(c, 0, sizeof(*c));
	c->sock = CURL_SOCKET_BAD;
	c->phase = PH_CLOSED;
	c->curl = curl_easy_init();
	if (!c->curl) {
		snprintf(detail, dsize, "out of memory");
		return false;
	}
	curl_easy_setopt(c->curl, CURLOPT_URL, origin);
	curl_easy_setopt(c->curl, CURLOPT_CONNECT_ONLY, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
	curl_easy_setopt(c->curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
	curl_easy_setopt(c->curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
	curl_easy_setopt(c->curl, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1); /* ALPN: never h2 */
	curl_easy_setopt(c->curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(c->curl, CURLOPT_CONNECTTIMEOUT_MS, (long)timeout_ms);
	curl_easy_setopt(c->curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(c->curl, CURLOPT_XFERINFOFUNCTION, connect_progress);
	curl_easy_setopt(c->curl, CURLOPT_XFERINFODATA, (void *)stop);
	curl_easy_setopt(c->curl, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(c->curl, CURLOPT_SSL_VERIFYHOST, 2L);
	if (loopback)
		curl_easy_setopt(c->curl, CURLOPT_NOPROXY, "*");
	else
		curl_easy_setopt(c->curl, CURLOPT_HTTPPROXYTUNNEL, 1L); /* through a proxy, our bytes need a tunnel */
	const CURLcode rc = curl_easy_perform(c->curl);
	if (rc != CURLE_OK) {
		snprintf(detail, dsize, "%s", curl_easy_strerror(rc));
		conn_free(c);
		return false;
	}
	curl_socket_t s = CURL_SOCKET_BAD;
	if (curl_easy_getinfo(c->curl, CURLINFO_ACTIVESOCKET, &s) != CURLE_OK || s == CURL_SOCKET_BAD) {
		snprintf(detail, dsize, "no socket");
		conn_free(c);
		return false;
	}
	c->sock = s;
	ws_decoder_init(&c->dec, loopback ? UL_MAX_FROM_OBS : UL_MAX_FROM_RELAY);
	c->phase = PH_HANDSHAKE;
	c->started = now_ms();
	return true;
}

static bool conn_queue_request(struct conn *c, const char *host, const char *path, const char *protocol,
			       const char *bearer)
{
	uint8_t r[16];
	random_bytes(r, sizeof(r));
	ws_make_key(r, c->key);
	c->protocol = protocol;
	char req[2048 + 512];
	if (!ws_build_request(req, sizeof(req), host, path, c->key, protocol, bearer))
		return false;
	const bool ok = ws_buf_append(&c->out, req, strlen(req));
	memset(req, 0, sizeof(req)); /* it held the token */
	return ok;
}

static bool conn_send_text(struct conn *c, const void *prefix, size_t prefix_len, const void *data, size_t len)
{
	uint8_t mask[4];
	new_mask(mask);
	return ws_encode(&c->out, WS_OP_TEXT, mask, prefix, prefix_len, data, len);
}

static void conn_send_close(struct conn *c, int code, const char *reason)
{
	if (c->close_sent || c->phase != PH_OPEN)
		return;
	uint8_t mask[4];
	new_mask(mask);
	ws_encode_close(&c->out, mask, code, reason);
	c->close_sent = true;
}

/* more than `ms` since `since`? False when `since` is later than `now` (stamped after `now` was read this round):
 * an unsigned `now - since` would wrap and read as a timeout */
static bool elapsed(uint64_t now, uint64_t since, uint64_t ms)
{
	return now > since && now - since > ms;
}

/* bytes not yet written */
static size_t conn_pending(const struct conn *c)
{
	return c->out.len + (c->stage_len - c->stage_off);
}

/* writes what's queued, as far as the socket takes it; false when the connection broke */
static bool conn_flush(struct conn *c)
{
	while (conn_pending(c)) {
		if (c->stage_off == c->stage_len) {
			const size_t n = c->out.len < sizeof(c->stage) ? c->out.len : sizeof(c->stage);
			memcpy(c->stage, c->out.data, n);
			ws_buf_consume(&c->out, n);
			c->stage_len = n;
			c->stage_off = 0;
		}
		size_t sent = 0;
		const CURLcode rc =
			curl_easy_send(c->curl, c->stage + c->stage_off, c->stage_len - c->stage_off, &sent);
		if (rc == CURLE_AGAIN)
			return true; /* retried later with the same pointer and length */
		if (rc != CURLE_OK)
			return false;
		c->stage_off += sent;
	}
	return true;
}

/* one read; returns bytes read, 0 when nothing is waiting, -1 when the connection ended */
static long conn_read(struct conn *c, uint8_t *buf, size_t size)
{
	size_t n = 0;
	const CURLcode rc = curl_easy_recv(c->curl, buf, size, &n);
	if (rc == CURLE_AGAIN)
		return 0;
	if (rc != CURLE_OK || n == 0) {
		c->eof = true;
		return -1;
	}
	return (long)n;
}

/* ------------------------------------------------------------- channels */

static struct channel *find_channel(struct ul_engine *e, uint32_t id)
{
	for (struct channel *ch = e->channels; ch; ch = ch->next)
		if (ch->id == id)
			return ch;
	return NULL;
}

static void send_control(struct ul_engine *e, char *json)
{
	if (json && e->up_open)
		conn_send_text(&e->up, "0 ", 2, json, strlen(json));
	free(json);
}

/* forgets a channel; tell_relay: send close {ch, code, reason} first */
static void drop_channel(struct ul_engine *e, struct channel *ch, bool tell_relay, int code, const char *reason)
{
	if (tell_relay)
		send_control(e, ul_make_close(ch->id, code, reason));
	if (ch->c.phase == PH_OPEN && !ch->c.eof) {
		conn_send_close(&ch->c, 1000, "");
		conn_flush(&ch->c); /* best effort: the socket is closed right after */
	}
	conn_free(&ch->c);
	memset(&ch->auth, 0, sizeof(ch->auth));
	struct channel **pp = &e->channels;
	while (*pp && *pp != ch)
		pp = &(*pp)->next;
	if (*pp)
		*pp = ch->next;
	free(ch);
	e->channel_count--;
	publish_sessions(e);
}

static void drop_all_channels(struct ul_engine *e, bool tell_relay, int code, const char *reason)
{
	while (e->channels)
		drop_channel(e, e->channels, tell_relay, code, reason);
}

static void open_channel(struct ul_engine *e, uint32_t id)
{
	if (!id || find_channel(e, id))
		return; /* Relay never reuses a number; a repeated open is ignored */
	if (e->channel_count >= e->max_channels) {
		send_control(e, ul_make_close(id, 4101, "The CTD OBS plugin has too many OBS sessions open."));
		return;
	}
	int port = 4455;
	char password[512] = "";
	const bool on = e->cb.obs_settings && e->cb.obs_settings(e->cb.opaque, &port, password, sizeof(password));
	memset(password, 0, sizeof(password)); /* read again when the Identify comes */
	if (!on) {
		send_control(e, ul_make_close(id, 4101,
					      "OBS's WebSocket server is off (Tools ▸ WebSocket Server Settings)."));
		return;
	}
	struct channel *ch = calloc(1, sizeof(*ch));
	if (!ch) {
		send_control(e, ul_make_close(id, 4101, "The CTD OBS plugin ran out of memory."));
		return;
	}
	ch->id = id;
	char origin[64], host[32], detail[160];
	snprintf(origin, sizeof(origin), "http://127.0.0.1:%d/", port);
	snprintf(host, sizeof(host), "127.0.0.1:%d", port);
	if (!conn_open(&ch->c, origin, true, 2000, &e->stop_requested, detail, sizeof(detail)) ||
	    !conn_queue_request(&ch->c, host, "/", "obswebsocket.json", NULL)) {
		logf_(e, 1, "obs uplink: session %u: can't reach OBS's WebSocket server on port %d: %s", id, port,
		      detail);
		conn_free(&ch->c);
		free(ch);
		send_control(e, ul_make_close(id, 4101, "The CTD OBS plugin can't reach OBS's WebSocket server."));
		return;
	}
	ch->next = e->channels;
	e->channels = ch;
	e->channel_count++;
	publish_sessions(e);
	logf_(e, 0, "obs uplink: session %u opened (%d open)", id, e->channel_count);
}

/* a message from Relay for channel ch */
static void relay_to_obs(struct ul_engine *e, struct channel *ch, const uint8_t *msg, size_t len)
{
	if (ch->c.phase != PH_OPEN || !ch->hello_seen) {
		/* before OBS's Hello nothing should come: obs-websocket would close; so do we */
		drop_channel(e, ch, true, 4007, "Identify before Hello.");
		return;
	}
	if (!ch->identify_seen) {
		ch->identify_seen = true;
		int port = 0;
		char password[512] = "";
		if (ch->auth.required && e->cb.obs_settings)
			e->cb.obs_settings(e->cb.opaque, &port, password, sizeof(password));
		char *identify = ul_rewrite_identify(msg, len, &ch->auth, password);
		memset(password, 0, sizeof(password));
		memset(&ch->auth, 0, sizeof(ch->auth));
		if (!identify) {
			drop_channel(e, ch, true, 4007, "The first message must be an Identify.");
			return;
		}
		conn_send_text(&ch->c, NULL, 0, identify, strlen(identify));
		ul_free_secret(identify);
		return;
	}
	conn_send_text(&ch->c, NULL, 0, msg, len);
}

/* everything waiting on one OBS connection */
static void pump_channel(struct ul_engine *e, struct channel *ch, uint8_t *buf)
{
	const uint64_t now = now_ms();
	if (ch->c.phase == PH_HANDSHAKE) {
		if (elapsed(now, ch->c.started, (uint64_t)scaled(e, UL_OBS_HELLO_TIMEOUT_MS))) {
			drop_channel(e, ch, true, 4101, "OBS didn't answer in time.");
			return;
		}
	} else if (ch->c.phase == PH_OPEN && !ch->hello_seen &&
		   elapsed(now, ch->c.started, (uint64_t)scaled(e, UL_OBS_HELLO_TIMEOUT_MS))) {
		drop_channel(e, ch, true, 4101, "OBS didn't send its Hello in time.");
		return;
	}
	if (!conn_flush(&ch->c)) {
		drop_channel(e, ch, true, ch->hello_seen ? 1006 : 4101, "");
		return;
	}
	/* don't pile up more for Relay than it takes */
	if (e->up.out.len > UPLINK_OUT_PAUSE)
		return;
	for (int rounds = 0; rounds < 64; rounds++) {
		const long n = conn_read(&ch->c, buf, READ_CHUNK);
		if (n == 0)
			break;
		if (n < 0) {
			drop_channel(e, ch, true, ch->hello_seen ? 1006 : 4101,
				     ch->hello_seen ? "" : "OBS closed the connection.");
			return;
		}
		if (ch->c.phase == PH_HANDSHAKE) {
			if (!ws_buf_append(&ch->c.head, buf, (size_t)n) || ch->c.head.len > MAX_HEAD) {
				drop_channel(e, ch, true, 4101, "OBS's answer was too long.");
				return;
			}
			const size_t end = ws_head_end(ch->c.head.data, ch->c.head.len);
			if (!end)
				continue;
			if (ws_check_answer(ch->c.head.data, end, ch->c.key, ch->c.protocol, &ch->c.answer) !=
			    WS_ANSWER_OK) {
				drop_channel(e, ch, true, 4101, "OBS's WebSocket server refused the connection.");
				return;
			}
			ch->c.phase = PH_OPEN;
			ch->c.started = now; /* the Hello is timed from here */
			if (ch->c.head.len > end)
				ws_decoder_feed(&ch->c.dec, ch->c.head.data + end, ch->c.head.len - end);
			ws_buf_free(&ch->c.head);
		} else if (!ws_decoder_feed(&ch->c.dec, buf, (size_t)n)) {
			drop_channel(e, ch, true, 1011, "Out of memory.");
			return;
		}
		for (;;) {
			const uint8_t *data;
			size_t len;
			int code;
			const enum ws_event ev = ws_decoder_next(&ch->c.dec, &data, &len, &code);
			if (ev == WS_EV_NONE)
				break;
			if (ev == WS_EV_TEXT) {
				char prefix[12];
				const size_t pl = ul_frame_prefix(ch->id, prefix);
				if (!ch->hello_seen) {
					char *hello = ul_rewrite_hello(data, len, &ch->auth);
					if (!hello) {
						drop_channel(e, ch, true, 4101, "OBS didn't start with its Hello.");
						return;
					}
					ch->hello_seen = true;
					if (e->up_open)
						conn_send_text(&e->up, prefix, pl, hello, strlen(hello));
					free(hello);
				} else if (e->up_open) {
					conn_send_text(&e->up, prefix, pl, data, len);
				}
			} else if (ev == WS_EV_PING) {
				uint8_t mask[4];
				new_mask(mask);
				ws_encode(&ch->c.out, WS_OP_PONG, mask, NULL, 0, data, len);
			} else if (ev == WS_EV_CLOSE) {
				char reason[124];
				const size_t rl = len < sizeof(reason) - 1 ? len : sizeof(reason) - 1;
				memcpy(reason, data, rl);
				reason[rl] = '\0';
				if (code == 1005 || code < 1000 || code > 4999)
					code = 1000;
				drop_channel(e, ch, true, code, reason);
				return;
			} else if (ev == WS_EV_TOO_BIG) {
				logf_(e, 1, "obs uplink: session %u: an OBS message over 64 MB, closing it", ch->id);
				drop_channel(e, ch, true, 1009, "An OBS message was too large.");
				return;
			} else if (ev == WS_EV_ERROR) {
				drop_channel(e, ch, true, 1002, "OBS broke the WebSocket protocol.");
				return;
			}
			/* binary (never with obswebsocket.json) and pongs: nothing to do */
		}
	}
}

/* --------------------------------------------------------------- uplink */

static void uplink_close(struct ul_engine *e, int code, const char *reason)
{
	drop_all_channels(e, false, 0, NULL); /* Relay ends the sessions itself when the uplink goes */
	if (e->up_open && !e->up.eof) {
		conn_send_close(&e->up, code, reason);
		const uint64_t until = now_ms() + 1000;
		while (conn_pending(&e->up) && now_ms() < until) {
			if (!conn_flush(&e->up))
				break;
			if (conn_pending(&e->up))
				sleep_ms(10);
		}
	}
	conn_free(&e->up);
	e->up_open = false;
	e->welcomed = false;
}

/* a control message from Relay; false when the uplink must be dropped */
static bool on_control(struct ul_engine *e, const uint8_t *payload, size_t len)
{
	struct ul_control c;
	ul_parse_control(payload, len, &c);
	bool ok = true;
	switch (c.op) {
	case UL_OP_WELCOME:
		if (!e->welcomed) {
			e->welcomed = true;
			e->welcomed_at = now_ms();
			e->timeout_ms = c.timeout_ms ? c.timeout_ms : UL_DEAD_AFTER_MS;
			e->max_channels = c.max_channels < UL_MAX_CHANNELS ? c.max_channels : UL_MAX_CHANNELS;
			logf_(e, 0, "obs uplink: connected to CTD Relay (OBS reachable with no port opened)");
			publish(e, UL_STATE_CONNECTED, UL_STOP_NONE, "");
		}
		break;
	case UL_OP_OPEN:
		if (e->welcomed && c.ch > 0)
			open_channel(e, (uint32_t)c.ch);
		break;
	case UL_OP_CLOSE: {
		struct channel *ch = c.ch > 0 ? find_channel(e, (uint32_t)c.ch) : NULL;
		if (ch) {
			logf_(e, 0, "obs uplink: session %u closed by CTD Relay", ch->id);
			drop_channel(e, ch, false, 0, NULL);
		}
		break;
	}
	case UL_OP_PING:
		send_control(e, ul_make_pong(c.t));
		break;
	case UL_OP_INVALID:
		logf_(e, 1, "obs uplink: CTD Relay sent a control message that isn't a JSON object");
		ok = false;
		break;
	default:
		break; /* pong, and anything newer */
	}
	ul_control_free(&c);
	return ok;
}

enum outcome {
	OUT_STOPPED,  /* asked to stop or the settings changed: no backoff */
	OUT_RETRY,    /* reconnect after a backoff */
	OUT_RETRY_AT, /* reconnect after retry_ms (at least) */
	OUT_REGISTER, /* tell the plugin to register, then back off */
	OUT_STOP,     /* stop until the settings change */
};

struct result {
	enum outcome outcome;
	enum ul_stop stop;
	int retry_ms;
	bool was_stable; /* it had a welcome and stayed up long enough to reset the backoff */
	char detail[160];
};

static bool settings_changed(struct ul_engine *e)
{
	LOCK(&e->lock);
	const bool changed = e->generation != e->seen_generation;
	UNLOCK(&e->lock);
	return changed;
}

static void result_for_action(struct result *r, enum ul_action action, int retry_after_s)
{
	switch (action) {
	case UL_STOP_UNPAIRED:
		r->outcome = OUT_STOP;
		r->stop = UL_STOP_REVOKED;
		break;
	case UL_STOP_SCOPE:
		r->outcome = OUT_STOP;
		r->stop = UL_STOP_NO_SCOPE;
		break;
	case UL_STOP_OWNED:
		r->outcome = OUT_STOP;
		r->stop = UL_STOP_APP_OWNED;
		break;
	case UL_STOP_REPLACED:
		r->outcome = OUT_STOP;
		r->stop = UL_STOP_DUPLICATE;
		break;
	case UL_REGISTER_RETRY:
		r->outcome = OUT_REGISTER;
		break;
	case UL_RETRY_AFTER:
		r->outcome = OUT_RETRY_AT;
		r->retry_ms = retry_after_s > 0 ? retry_after_s * 1000 : 0;
		break;
	default:
		r->outcome = OUT_RETRY;
		break;
	}
}

/* one uplink, from connecting to its end */
static void run_uplink(struct ul_engine *e, const char *base, const char *token, const char *app_id, struct result *r)
{
	memset(r, 0, sizeof(*r));
	char origin[512], host[256], path[512], detail[120] = "";
	if (!split_base(base, origin, sizeof(origin), host, sizeof(host), path, sizeof(path))) {
		r->outcome = OUT_STOP;
		snprintf(r->detail, sizeof(r->detail), "The CTD Relay address isn't http(s).");
		return;
	}
	char full_path[1024];
	snprintf(full_path, sizeof(full_path), "%s/apps/%s/obs/uplink", path, app_id);
	publish(e, UL_STATE_CONNECTING, UL_STOP_NONE, NULL);
	if (!conn_open(&e->up, origin, false, scaled(e, HANDSHAKE_TIMEOUT_MS), &e->stop_requested, detail,
		       sizeof(detail)) ||
	    !conn_queue_request(&e->up, host, full_path, UL_SUBPROTOCOL, token)) {
		conn_free(&e->up);
		r->outcome = OUT_RETRY;
		snprintf(r->detail, sizeof(r->detail), "Can't reach CTD Relay: %s", detail);
		return;
	}
	e->max_channels = UL_MAX_CHANNELS;
	e->timeout_ms = UL_DEAD_AFTER_MS;
	e->last_rx = now_ms();
	uint8_t *buf = malloc(READ_CHUNK);
	struct ws_buf problem = {0};
	if (!buf) {
		conn_free(&e->up);
		r->outcome = OUT_RETRY;
		return;
	}
	bool done = false;
	while (!done) {
		if (e->stop_requested || settings_changed(e)) {
			uplink_close(e, 1000, "");
			r->outcome = OUT_STOPPED;
			break;
		}
		/* wait for any socket (at most 100 ms); poll, not select: a descriptor past FD_SETSIZE is fine */
		struct pollfd fds[1 + UL_MAX_CHANNELS + 1];
		nfds_t nfds = 0;
		fds[nfds].fd = e->up.sock;
		fds[nfds].events = (short)(POLLIN | (conn_pending(&e->up) ? POLLOUT : 0));
		fds[nfds++].revents = 0;
		for (struct channel *ch = e->channels; ch && nfds < sizeof(fds) / sizeof(fds[0]); ch = ch->next) {
			if (ch->c.sock == CURL_SOCKET_BAD)
				continue;
			fds[nfds].fd = ch->c.sock;
			fds[nfds].events = (short)(POLLIN | (conn_pending(&ch->c) ? POLLOUT : 0));
			fds[nfds++].revents = 0;
		}
		if (poll(fds, nfds, 100) < 0)
			sleep_ms(100); /* never a busy loop */

		const uint64_t now = now_ms();
		/* the uplink: write, then read */
		if (!conn_flush(&e->up)) {
			r->outcome = OUT_RETRY;
			snprintf(r->detail, sizeof(r->detail), "The connection to CTD Relay dropped.");
			break;
		}
		if (e->up.out.len > UPLINK_OUT_LIMIT) {
			uplink_close(e, 1001, "");
			r->outcome = OUT_RETRY;
			snprintf(r->detail, sizeof(r->detail), "CTD Relay couldn't keep up with OBS's messages.");
			break;
		}
		for (int rounds = 0; rounds < 64 && !done; rounds++) {
			const long n = conn_read(&e->up, buf, READ_CHUNK);
			if (n == 0)
				break;
			if (n < 0) {
				if (e->up.phase == PH_PROBLEM)
					break; /* the body ends with the connection */
				r->outcome = OUT_RETRY;
				snprintf(r->detail, sizeof(r->detail), "The connection to CTD Relay dropped.");
				done = true;
				break;
			}
			e->last_rx = now_ms();
			if (e->up.phase == PH_HANDSHAKE) {
				if (!ws_buf_append(&e->up.head, buf, (size_t)n) || e->up.head.len > MAX_HEAD) {
					r->outcome = OUT_RETRY;
					snprintf(r->detail, sizeof(r->detail), "CTD Relay's answer was too long.");
					done = true;
					break;
				}
				const size_t end = ws_head_end(e->up.head.data, e->up.head.len);
				if (!end)
					continue;
				const enum ws_answer a =
					ws_check_answer(e->up.head.data, end, e->up.key, UL_SUBPROTOCOL, &e->up.answer);
				if (a == WS_ANSWER_REFUSED) {
					e->up.phase = PH_PROBLEM;
					ws_buf_append(&problem, e->up.head.data + end, e->up.head.len - end);
					continue;
				}
				if (a != WS_ANSWER_OK) {
					r->outcome = OUT_RETRY;
					snprintf(r->detail, sizeof(r->detail),
						 "CTD Relay didn't take the OBS uplink (no WebSocket answer).");
					done = true;
					break;
				}
				e->up.phase = PH_OPEN;
				e->up_open = true;
				if (e->up.head.len > end)
					ws_decoder_feed(&e->up.dec, e->up.head.data + end, e->up.head.len - end);
				ws_buf_free(&e->up.head);
				char *hello = ul_make_hello(e->plugin_version, e->obs_version);
				send_control(e, hello);
				e->hello_sent_at = now_ms();
			} else if (e->up.phase == PH_PROBLEM) {
				if (problem.len < MAX_PROBLEM)
					ws_buf_append(&problem, buf, (size_t)n);
				continue;
			} else if (!ws_decoder_feed(&e->up.dec, buf, (size_t)n)) {
				r->outcome = OUT_RETRY;
				done = true;
				break;
			}
			/* decode everything that arrived */
			for (;;) {
				const uint8_t *data;
				size_t len;
				int code;
				const enum ws_event ev = ws_decoder_next(&e->up.dec, &data, &len, &code);
				if (ev == WS_EV_NONE)
					break;
				if (ev == WS_EV_TEXT) {
					uint32_t chn;
					const uint8_t *payload;
					size_t plen;
					if (!ul_split_frame(data, len, &chn, &payload, &plen)) {
						logf_(e, 1, "obs uplink: a frame from CTD Relay without a channel");
						uplink_close(e, 1002, "");
						r->outcome = OUT_RETRY;
						done = true;
						break;
					}
					if (chn == 0) {
						if (!on_control(e, payload, plen)) {
							uplink_close(e, 1002, "");
							r->outcome = OUT_RETRY;
							done = true;
							break;
						}
					} else {
						struct channel *ch = find_channel(e, chn);
						if (ch)
							relay_to_obs(e, ch, payload, plen);
						/* else: it crossed a close on the way */
					}
				} else if (ev == WS_EV_PING) {
					uint8_t mask[4];
					new_mask(mask);
					ws_encode(&e->up.out, WS_OP_PONG, mask, NULL, 0, data, len);
				} else if (ev == WS_EV_CLOSE) {
					char reason[124];
					const size_t rl = len < sizeof(reason) - 1 ? len : sizeof(reason) - 1;
					memcpy(reason, data, rl);
					reason[rl] = '\0';
					logf_(e, code == 1000 || code == 1001 ? 0 : 1,
					      "obs uplink: CTD Relay closed it (%d%s%s)", code, *reason ? ": " : "",
					      reason);
					uplink_close(e, code == 1005 ? 1000 : code, "");
					result_for_action(r, ul_after_close(code, false), 30);
					snprintf(r->detail, sizeof(r->detail), "%s", reason);
					if (code == 4304 && r->retry_ms < 30000)
						r->retry_ms = 30000;
					done = true;
					break;
				} else if (ev == WS_EV_BINARY) {
					logf_(e, 1, "obs uplink: CTD Relay sent a binary frame");
					uplink_close(e, 1003, "");
					r->outcome = OUT_RETRY;
					done = true;
					break;
				} else if (ev == WS_EV_TOO_BIG || ev == WS_EV_ERROR) {
					logf_(e, 1, "obs uplink: a malformed or oversized frame from CTD Relay");
					uplink_close(e, ev == WS_EV_TOO_BIG ? 1009 : 1002, "");
					r->outcome = OUT_RETRY;
					done = true;
					break;
				}
			}
		}
		if (done)
			break;

		/* a refusal: its body has arrived (or enough of it) */
		if (e->up.phase == PH_PROBLEM &&
		    (e->up.eof ||
		     (e->up.answer.content_length >= 0 && problem.len >= (size_t)e->up.answer.content_length) ||
		     problem.len >= MAX_PROBLEM ||
		     elapsed(now, e->up.started, (uint64_t)scaled(e, HANDSHAKE_TIMEOUT_MS)))) {
			char code[48];
			ws_problem_code(problem.data, problem.len, code, sizeof(code));
			const int status = e->up.answer.status;
			logf_(e, 1, "obs uplink: CTD Relay refused it (%d%s%s)", status, *code ? " " : "", code);
			result_for_action(r, ul_after_refusal(status, code), e->up.answer.retry_after_s);
			snprintf(r->detail, sizeof(r->detail), "HTTP %d%s%s", status, *code ? " " : "", code);
			conn_free(&e->up);
			break;
		}
		if (e->up.phase == PH_HANDSHAKE &&
		    elapsed(now, e->up.started, (uint64_t)scaled(e, HANDSHAKE_TIMEOUT_MS))) {
			r->outcome = OUT_RETRY;
			snprintf(r->detail, sizeof(r->detail), "CTD Relay didn't answer in time.");
			conn_free(&e->up);
			break;
		}
		if (e->up_open && !e->welcomed &&
		    elapsed(now, e->hello_sent_at, (uint64_t)scaled(e, WELCOME_TIMEOUT_MS))) {
			uplink_close(e, 1002, "");
			r->outcome = OUT_RETRY;
			snprintf(r->detail, sizeof(r->detail), "CTD Relay didn't welcome the OBS uplink.");
			break;
		}
		if (e->up_open && elapsed(now, e->last_rx, (uint64_t)scaled(e, e->timeout_ms))) {
			logf_(e, 1, "obs uplink: nothing from CTD Relay for %d s, reconnecting", e->timeout_ms / 1000);
			uplink_close(e, 1001, "");
			r->outcome = OUT_RETRY;
			snprintf(r->detail, sizeof(r->detail), "CTD Relay stopped answering.");
			break;
		}
		/* the sessions */
		for (struct channel *ch = e->channels, *next; ch; ch = next) {
			next = ch->next;
			pump_channel(e, ch, buf);
		}
		if (!conn_flush(&e->up)) {
			r->outcome = OUT_RETRY;
			snprintf(r->detail, sizeof(r->detail), "The connection to CTD Relay dropped.");
			break;
		}
	}
	r->was_stable = e->welcomed_at && now_ms() - e->welcomed_at >= (uint64_t)scaled(e, UL_STABLE_AFTER_MS);
	if (e->up.curl)
		uplink_close(e, 1001, "");
	drop_all_channels(e, false, 0, NULL);
	ws_buf_free(&problem);
	free(buf);
	e->welcomed_at = 0;
}

/* -------------------------------------------------------------- the API */

struct ul_engine *ul_engine_create(const struct ul_callbacks *callbacks, const char *plugin_version,
				   const char *obs_version)
{
	struct ul_engine *e = calloc(1, sizeof(*e));
	if (!e)
		return NULL;
	if (callbacks)
		e->cb = *callbacks;
	snprintf(e->plugin_version, sizeof(e->plugin_version), "%s", plugin_version ? plugin_version : "");
	snprintf(e->obs_version, sizeof(e->obs_version), "%s", obs_version ? obs_version : "");
	LOCK_INIT(&e->lock);
	e->scale = 1.0;
	e->up.sock = CURL_SOCKET_BAD;
	e->max_channels = UL_MAX_CHANNELS;
	e->timeout_ms = UL_DEAD_AFTER_MS;
	return e;
}

static void wipe_free(char **s)
{
	if (*s) {
		memset(*s, 0, strlen(*s));
		free(*s);
	}
	*s = NULL;
}

void ul_engine_destroy(struct ul_engine *e)
{
	if (!e)
		return;
	wipe_free(&e->api_base);
	wipe_free(&e->token);
	wipe_free(&e->app_id);
	LOCK_FREE(&e->lock);
	free(e);
}

static bool same_str(const char *a, const char *b)
{
	return strcmp(a ? a : "", b ? b : "") == 0;
}

static char *dup_or_null(const char *s)
{
	return s && *s ? strdup(s) : NULL;
}

void ul_engine_set(struct ul_engine *e, const char *api_base, const char *token, const char *app_id, unsigned access,
		   bool enabled)
{
	LOCK(&e->lock);
	if (!same_str(e->api_base, api_base) || !same_str(e->token, token) || !same_str(e->app_id, app_id) ||
	    e->access != access || e->enabled != enabled) {
		wipe_free(&e->api_base);
		wipe_free(&e->token);
		wipe_free(&e->app_id);
		e->api_base = dup_or_null(api_base);
		e->token = dup_or_null(token);
		e->app_id = dup_or_null(app_id);
		e->access = access;
		e->enabled = enabled;
		e->generation++;
	}
	UNLOCK(&e->lock);
}

void ul_engine_stop(struct ul_engine *e)
{
	e->stop_requested = 1;
}

void ul_engine_status(struct ul_engine *e, struct ul_status *out)
{
	LOCK(&e->lock);
	*out = e->status;
	UNLOCK(&e->lock);
}

void ul_engine_set_time_scale(struct ul_engine *e, double scale)
{
	e->scale = scale > 0 ? scale : 1.0;
}

/* waits ms, or less if asked to stop or the settings change; true if the wait ran out */
static bool wait_ms(struct ul_engine *e, int ms)
{
	const uint64_t until = now_ms() + (uint64_t)ms;
	while (now_ms() < until) {
		if (e->stop_requested || settings_changed(e))
			return false;
		const uint64_t left = until - now_ms();
		sleep_ms(left < 100 ? (int)left + 1 : 100);
	}
	return true;
}

void ul_engine_run(struct ul_engine *e)
{
	random_bytes(&rng_state, sizeof(rng_state));
	if (!rng_state)
		rng_state = 0x9E3779B97F4A7C15ull;
	bool stopped = false;
	while (!e->stop_requested) {
		LOCK(&e->lock);
		const unsigned gen = e->generation;
		char *base = dup_or_null(e->api_base);
		char *token = dup_or_null(e->token);
		char *app_id = dup_or_null(e->app_id);
		const bool enabled = e->enabled && base && token && app_id;
		UNLOCK(&e->lock);
		if (gen != e->seen_generation) {
			e->seen_generation = gen;
			e->attempt = 0;
			stopped = false;
		}
		if (!enabled || stopped) {
			LOCK(&e->lock);
			const bool was_off = e->status.state == UL_STATE_OFF;
			UNLOCK(&e->lock);
			if (!enabled && !was_off) /* once, not every second */
				publish(e, UL_STATE_OFF, UL_STOP_NONE, "");
			wipe_free(&base);
			wipe_free(&token);
			wipe_free(&app_id);
			wait_ms(e, 1000);
			continue;
		}
		struct result r;
		run_uplink(e, base, token, app_id, &r);
		wipe_free(&base);
		wipe_free(&token);
		wipe_free(&app_id);
		if (r.outcome == OUT_STOPPED)
			continue;
		if (r.outcome == OUT_STOP) {
			stopped = true;
			publish(e, UL_STATE_STOPPED, r.stop, r.detail);
			continue;
		}
		if (r.was_stable)
			e->attempt = 0;
		double rnd;
		uint32_t rb;
		random_bytes(&rb, sizeof(rb));
		rnd = (double)rb / 4294967296.0;
		int wait = ul_backoff_ms(e->attempt, rnd);
		if (e->attempt < 100)
			e->attempt++;
		if (r.outcome == OUT_RETRY_AT && r.retry_ms > wait)
			wait = r.retry_ms;
		if (r.outcome == OUT_REGISTER) {
			LOCK(&e->lock);
			e->status.register_app = true;
			UNLOCK(&e->lock);
		}
		publish(e, UL_STATE_WAITING, UL_STOP_NONE, r.detail);
		wait_ms(e, scaled(e, wait));
		LOCK(&e->lock);
		e->status.register_app = false;
		UNLOCK(&e->lock);
	}
	publish(e, UL_STATE_OFF, UL_STOP_NONE, "");
}
