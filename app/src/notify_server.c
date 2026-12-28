/* wifi-ota-zephyr-display — notification server (milestone 7).
 *
 * The board's purpose: a notification display. It LISTENS on
 * TCP :8080 and receives pushes from the LAN. Two endpoints:
 *
 *   POST /msg   body is plain text  -> chat bubble (7.3)
 *   POST /img   body is a raw RGB565 480x272 image -> fullscreen
 *               overlay (7.4), 261120 bytes exactly
 *
 * This iteration (7.2) is the HTTP skeleton: parse the request
 * line + Content-Length, dispatch by method+path, drain the body
 * into a bounded buffer, answer with real status codes
 * (200 / 404 / 413 / 405). The bodies are logged until the UI
 * consumes them.
 *
 * Implementation notes, all learned on this bench:
 * - hand-rolled over plain zsock sockets; the experimental
 *   in-tree HTTP_SERVER wants sendmsg/recvmsg/poll-offload that the
 *   winc1500 offload vtable does not implement.
 * - the accepted socket needs its own rx arming (patch 0002) but
 *   NOT a second winc1500_rx_pool buffer beyond smp_udp's —
 *   BUF_CTR=2 covers listen-idle + one accepted socket.
 * - keep-alive is not worth the socket-id budget on a 7-socket
 *   ASF table whose allocator never reuses low ids: one request
 *   per connection, then close. Every sender (curl, python) copes.
 * - recv() has a bounded timeout (CONFIG_NET_CONTEXT_RCVTIMEO);
 *   a silent or vanishing client must not wedge the single-threaded
 *   accept loop.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/socket.h>

#include "img_buf.h"
#include "ui/ui.h"

LOG_MODULE_REGISTER(notify_server);

#define PORT 8080
#define RECV_TIMEOUT_MS 5000

/* Header buffer: request line + headers, bounded. A request whose
 * headers do not fit is answered 413 — senders that cannot keep
 * headers under 2 KB on a 260-byte body are broken anyway. */
#define HDR_BUF_LEN 2048

/* Longest accepted message text; a longer POST is stored truncated
 * (the UI row is 480 px wide — 512 B wraps into a few lines fine). */
#define MSG_MAX 512

/* Raw fullscreen image: 480x272 RGB565, exactly. */
#define IMG_LEN (480 * 272 * 2)

/* One request's parse result. */
struct http_req {
	char method[8];
	char path[64];		/* query string stripped */
	long content_length;	/* -1 = absent */
	long timeout_s;		/* -1 = absent; 0 = persist */
};

/* Upper bound on a requested lifetime: a chatty sender can ask
 * for at most a day; beyond that use 400 (catches strtol abuse on
 * garbage like "99999999999999999999" and keeps the UI honest). */
#define TIMEOUT_MAX_S 86400

/* Minimal helpers: no libc strstr chains over untrusted input, the
 * parser below walks the buffer with explicit lengths instead. */

static int send_all(int sock, const char *buf, size_t len)
{
	while (len > 0) {
		ssize_t n = zsock_send(sock, buf, len, 0);

		if (n < 0) {
			return -1;
		}
		buf += n;
		len -= n;
	}
	return 0;
}

static void respond(int sock, int code, const char *reason,
		    const char *body)
{
	static char head[128];
	int len = body ? strlen(body) : 0;

	int n = snprintf(head, sizeof(head),
			 "HTTP/1.1 %d %s\r\n"
			 "Content-Length: %d\r\n"
			 "Connection: close\r\n"
			 "\r\n",
			 code, reason, len);

	if (n < 0 || n >= (int)sizeof(head)) {
		return;
	}
	send_all(sock, head, n);
	if (len) {
		send_all(sock, body, len);
	}
}

/* Parse the request line and Content-Length out of a received
 * header block. Returns 0 on a parseable request, -1 otherwise. */
static int parse_request(struct http_req *req, const char *hdr)
{
	/* request line: METHOD SP PATH SP HTTP/x.y */
	char *sp = strchr(hdr, ' ');

	if (sp == NULL || sp == hdr || (sp - hdr) >= (long)sizeof(req->method)) {
		return -1;
	}
	memcpy(req->method, hdr, sp - hdr);
	req->method[sp - hdr] = '\0';

	const char *path = sp + 1;

	sp = strchr(path, ' ');
	if (sp == NULL || sp == path || (sp - path) >= (long)sizeof(req->path)) {
		return -1;
	}
	memcpy(req->path, path, sp - path);
	req->path[sp - path] = '\0';
	req->content_length = -1;
	req->timeout_s = -1;

	/* query string: "?timeout=N" (parsed below; the path used
	 * for routing must not carry it) */
	char *q = strchr(req->path, '?');

	if (q != NULL) {
		*q = '\0';
	}

	/* Content-Length: value (case-insensitive token, one header
	 * per line, \r\n-terminated). Walk lines, compare with the
	 * fixed length so no token can match a longer header name
	 * (e.g. "Content-Length" vs "X-Content-Length" is fine — the
	 * colon must immediately follow). */
	const char *line = strstr(hdr, "\r\n");

	if (line == NULL) {
		goto query; /* request line only, no headers */
	}
	line += 2;
	while (line < hdr + HDR_BUF_LEN && *line != '\0') {
		static const char key_len[] = "Content-Length";
		static const char key_tmo[] = "Timeout";
		const size_t llen = sizeof(key_len) - 1;
		const size_t tlen = sizeof(key_tmo) - 1;

		/* headers are unordered — no break on first hit,
		 * scan every line for both keys (last one wins) */
		if (strncasecmp(line, key_len, llen) == 0 &&
		    line[llen] == ':') {
			req->content_length =
				strtol(line + llen + 1, NULL, 10);
		}
		if (strncasecmp(line, key_tmo, tlen) == 0 &&
		    line[tlen] == ':') {
			req->timeout_s =
				strtol(line + tlen + 1, NULL, 10);
		}
		char *eol = strstr(line, "\r\n");

		if (eol == NULL) {
			break;
		}
		line = eol + 2;
	}

query:
	/* "?timeout=N" overrides the header when both appear (the
	 * param is the per-call knob, the header the per-client
	 * default). One-shot token check after the fixed name —
	 * no strstr chains over untrusted input. */
	if (q != NULL) {
		q++;
		while (*q != '\0') {
			if (strncmp(q, "timeout=", 8) == 0) {
				req->timeout_s = strtol(q + 8, NULL, 10);
				break;
			}
			while (*q != '\0' && *q != '&') {
				q++;
			}
			if (*q == '&') {
				q++;
			}
		}
	}
	return 0;
}

/* Read until the full header block ("\r\n\r\n") is in buf or the
 * bound hits. Returns total bytes in buf (including any body bytes
 * already riding along after the header block), or -1. */
static int read_head(int client, char *buf, size_t cap)
{
	size_t have = 0;

	while (have < cap - 1) {
		ssize_t n = zsock_recv(client, buf + have, cap - 1 - have, 0);

		if (n <= 0) {
			return -1;
		}
		have += n;
		buf[have] = '\0';
		if (strstr(buf, "\r\n\r\n") != NULL) {
			break;
		}
	}
	return have;
}

/* Drain a body of exactly `len` bytes: read and discard in chunks.
 * Returns 0 if fully drained, -1 on short read. */
static int drain_body(int client, size_t len)
{
	static char sink[512];

	while (len > 0) {
		size_t want = MIN(len, sizeof(sink));
		ssize_t n = zsock_recv(client, sink, want, 0);

		if (n <= 0) {
			return -1;
		}
		len -= n;
	}
	return 0;
}

/* Same, but the drained bytes land in the caller's buffer (the
 * /img SDRAM target) instead of the bit bucket. */
static int drain_into(int client, uint8_t *dest, size_t len)
{
	while (len > 0) {
		ssize_t n = zsock_recv(client, dest, len, 0);

		if (n <= 0) {
			return -1;
		}
		dest += n;
		len -= n;
	}
	return 0;
}

static void handle_msg(int client, struct http_req *req,
		       const char *body, size_t body_len)
{
	static char msg[MSG_MAX];

	size_t n = MIN(body_len, MSG_MAX - 1);

	memcpy(msg, body, n);
	msg[n] = '\0';

	/* strip trailing CR/LF so a curl --data 'hi' does not carry
	 * the terminal newline into the stored text */
	while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) {
		msg[--n] = '\0';
	}

	LOG_INF("/msg: \"%s\" (timeout %ld s)", msg, req->timeout_s);
	ui_notify_message(msg, req->timeout_s);
	respond(client, 200, "OK", "ok\n");
}

static void handle_img(int client, struct http_req *req,
		       const char *body, size_t body_len)
{
	/* 7.2 contract check: the declared body is consumed either
	 * way — answering 413 with the sender still pumping would RST
	 * mid-send (curl shows a broken pipe instead of the code). */
	if (req->content_length != IMG_LEN) {
		LOG_WRN("/img: content-length %ld != %d",
			req->content_length, IMG_LEN);
		if (req->content_length > 0) {
			drain_body(client, req->content_length - MIN(body_len,
								   (size_t)req->content_length));
		}
		respond(client, 413, "Payload Too Large", "exact 261120 bytes\n");
		return;
	}

	/* 7.4: the body drains straight into the SDRAM2 buffer the
	 * lv_image will point at. The first chunk rides in the header
	 * read's tail (the header buffer's leftover bytes); the rest
	 * streams in 512 B pieces. */
	uint8_t *img = img_buf_get();
	size_t have = MIN(body_len, (size_t)IMG_LEN);

	memcpy(img, body, have);
	if (drain_into(client, img + have, IMG_LEN - have) < 0) {
		LOG_WRN("/img: body short read: %d", -errno);
		respond(client, 400, "Bad Request", "short body\n");
		return;
	}

	LOG_INF("/img: %d B accepted (timeout %ld s)", IMG_LEN,
		req->timeout_s);
	ui_notify_image(req->timeout_s);
	respond(client, 200, "OK", "ok\n");
}

static void serve_one(int client)
{
	static char buf[HDR_BUF_LEN];

	int have = read_head(client, buf, sizeof(buf));

	if (have < 0) {
		LOG_WRN("recv: %d (timeout or closed)", -errno);
		zsock_close(client);
		return;
	}

	struct http_req req;

	if (parse_request(&req, buf) < 0) {
		respond(client, 400, "Bad Request", "bad request line\n");
		zsock_close(client);
		return;
	}

	/* body bytes that already rode along inside the header reads */
	/* Termination check: if the header block never ended inside the
	 * buffer, this request cannot be parsed reliably — the body
	 * offset would be garbage. Refuse it. */
	const char *term = strstr(buf, "\r\n\r\n");

	if (term == NULL) {
		respond(client, 413, "Payload Too Large", "headers too big\n");
		zsock_close(client);
		return;
	}
	size_t hdr_end = term - buf + 4;
	size_t body_len = have > hdr_end ? have - hdr_end : 0;
	const char *body = buf + hdr_end;

	LOG_INF("%s %s (Content-Length: %ld, %zu B on wire so far)",
		req.method, req.path, req.content_length, body_len);

	/* timeout: absent (-1) or 0..TIMEOUT_MAX_S; a present but
	 * out-of-range value is a 400 — silent clamping would let a
	 * sender believe a garbage value took effect. */
	if (req.timeout_s < -1 || req.timeout_s > TIMEOUT_MAX_S) {
		LOG_WRN("timeout %ld out of range", req.timeout_s);
		respond(client, 400, "Bad Request", "timeout 0..86400 s\n");
		zsock_close(client);
		return;
	}

	if (strcmp(req.path, "/msg") == 0) {
		if (strcmp(req.method, "POST") != 0) {
			respond(client, 405, "Method Not Allowed", "POST only\n");
		} else if (req.content_length > MSG_MAX) {
			/* still drain politely, then refuse: the sender gets
			 * its answer after we consumed what it sent */
			drain_body(client, req.content_length - body_len);
			respond(client, 413, "Payload Too Large", "max 512 bytes\n");
		} else {
			/* The header buffer doubles as the body buffer:
			 * HDR_BUF_LEN (2048) comfortably holds headers plus
			 * a MSG_MAX (512) body, so the body is assembled in
			 * place. body_len bytes already rode along with the
			 * headers; read the declared remainder. */
			size_t want = (size_t)MAX(req.content_length, 0);

			if (body_len > want) {
				/* sender put more bytes on the wire than
				 * declared - the surplus is garbage either way */
				want = body_len;
			}
			while (body_len < want) {
				ssize_t n = zsock_recv(client,
						       (char *)body + body_len,
						       want - body_len, 0);

				if (n <= 0) {
					LOG_WRN("body short read: %d", -errno);
					zsock_close(client);
					return;
				}
				body_len += n;
			}
			handle_msg(client, &req, body, body_len);
		}
	} else if (strcmp(req.path, "/img") == 0) {
		if (strcmp(req.method, "POST") != 0) {
			respond(client, 405, "Method Not Allowed", "POST only\n");
		} else {
			handle_img(client, &req, body, body_len);
		}
	} else {
		respond(client, 404, "Not Found", "try POST /msg or POST /img\n");
	}

	zsock_close(client);
}

static int wait_for_network(void)
{
	for (;;) {
		struct net_if *iface = net_if_get_default();

		if (iface != NULL &&
		    net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED) != NULL) {
			return 0;
		}
		k_msleep(1000);
	}
}

static int make_listen_socket(void)
{
	struct sockaddr_in addr = { 0 };
	int sock = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

	if (sock < 0) {
		LOG_ERR("socket: %d", -errno);
		return -1;
	}

	addr.sin_family = AF_INET;
	addr.sin_port = htons(PORT);
	addr.sin_addr.s_addr = INADDR_ANY;

	if (zsock_bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		LOG_ERR("bind: %d", -errno);
		zsock_close(sock);
		return -1;
	}
	if (zsock_listen(sock, 1) < 0) {
		LOG_ERR("listen: %d", -errno);
		zsock_close(sock);
		return -1;
	}
	return sock;
}

static void notify_server_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	wait_for_network();

	int lsock = make_listen_socket();

	if (lsock < 0) {
		/* A fatal setup error: retry from scratch in a minute —
		 * e.g. the ASF socket table may have been full while the
		 * wifi was re-associating. */
		LOG_WRN("listen socket failed, retrying in 60 s");
		k_sleep(K_SECONDS(60));
		lsock = make_listen_socket();
		if (lsock < 0) {
			LOG_ERR("listen socket failed twice, giving up");
			return;
		}
	}

	LOG_INF("listening on :%u", PORT);

	int accept_fails = 0;

	while (lsock >= 0) {
		struct sockaddr_in cli;
		socklen_t clen = sizeof(cli);
		int client = zsock_accept(lsock, (struct sockaddr *)&cli, &clen);

		if (client < 0) {
			LOG_WRN("accept: %d", -errno);
			if (++accept_fails >= 3) {
				/* The listen socket may have died with the wifi
				 * link (reassociation): rebuild it instead of
				 * spinning on a dead socket forever. */
				LOG_WRN("accept failing repeatedly, re-listening");
				zsock_close(lsock);
				k_sleep(K_SECONDS(1));
				lsock = make_listen_socket();
				if (lsock < 0) {
					LOG_WRN("re-listen failed, retrying in 60 s");
					k_sleep(K_SECONDS(60));
					lsock = make_listen_socket();
				}
				accept_fails = 0;
				if (lsock < 0) {
					continue;
				}
			}
			k_sleep(K_SECONDS(1));
			continue;
		}
		accept_fails = 0;

		char ip[NET_IPV4_ADDR_LEN];

		net_addr_ntop(AF_INET, &cli.sin_addr, ip, sizeof(ip));
		LOG_INF("accepted %s:%u", ip, ntohs(cli.sin_port));

		/* Bound every connection so a stuck client cannot wedge
		 * the single-threaded loop. Needs CONFIG_NET_CONTEXT_RCVTIMEO
		 * (prj.conf) — without it the setsockopt is ENOPROTOOPT and
		 * this would log it and recv would block forever.
		 */
		struct zsock_timeval tv = { .tv_sec = RECV_TIMEOUT_MS / 1000 };

		if (zsock_setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
				     &tv, sizeof(tv)) < 0) {
			LOG_WRN("SO_RCVTIMEO failed (%d), recv may block",
				-errno);
		}

		serve_one(client);
	}
}

K_THREAD_DEFINE(notify_server_tid, 4096, notify_server_thread,
		NULL, NULL, NULL, 7, 0, 0);
