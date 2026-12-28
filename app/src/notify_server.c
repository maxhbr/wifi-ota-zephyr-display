/* wifi-ota-zephyr-display — TCP server bring-up (milestone 7.1).
 *
 * The board's new purpose is a notification display: it LISTENS on
 * TCP :8080 and receives messages/images pushed from the LAN. This
 * milestone proves the inbound direction through the WINC1500
 * offload — listen/accept/recv on an accepted socket have never
 * been exercised on this bench (the OTA chain rides UDP, and the
 * removed CO2 client only ever dialed out). Every earlier surprise
 * in this driver was in a code path nobody had run (UDP recvfrom
 * arming, the rx re-arm leak, the pre-connect recv poison); the
 * server path gets the same treatment: bring it up in isolation,
 * log every step, verify against a live curl before building HTTP
 * on top of it.
 *
 * Scope of this iteration, deliberately minimal: accept one
 * connection at a time, read what arrives, log the first line,
 * echo it back, close. No HTTP parsing yet (7.2), no UI (7.3+).
 *
 * Threading mirrors the old co2 module: a self-starting
 * K_THREAD_DEFINE poller (never on the heartbeat thread) that
 * waits for the DHCP lease first — a listen before the iface has
 * an address is legal but useless, and it would burn an ASF socket
 * slot before the network exists.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/socket.h>

LOG_MODULE_REGISTER(notify_server);

#define PORT 8080

/* One accept + one read cycle per connection; 5 s is enough for a
 * curl to finish its request on a LAN and short enough that a wedged
 * client cannot hold the single-connection server hostage. */
#define RECV_TIMEOUT_MS 5000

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

static void serve_one(int client)
{
	static char buf[256];
	int len = zsock_recv(client, buf, sizeof(buf) - 1, 0);

	if (len < 0) {
		LOG_WRN("recv: %d", -errno);
	} else if (len == 0) {
		LOG_INF("client closed without a request");
	} else {
		buf[len] = '\0';
		/* print only the first line: the request line is all this
		 * milestone needs to see ("GET / HTTP/1.1\r\n...") */
		char *nl = strchr(buf, '\r');

		if (nl) {
			*nl = '\0';
		}
		LOG_INF("request: \"%s\"", buf);

		/* Echo the line back — proves the TX direction on the
		 * ACCEPTED socket (its own ASF socket id, not the
		 * listen socket's). */
		zsock_send(client, buf, strlen(buf), 0);
	}
	zsock_close(client);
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

	for (;;) {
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
				}
				accept_fails = 0;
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
