/*
 * dcfolio - a lightweight live cryptocurrency tracker for the terminal
 * SPDX-License-Identifier: MIT
 *
 * Single thread, one keep-alive TLS connection, no timers besides ppoll().
 * The process sleeps until a key is pressed or the next refresh is due, and
 * only screen rows that changed are sent to the terminal.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

#define DCKIT_IMPLEMENTATION
#include "dckit.h"

#define VERSION       "2.1.3"
#define MAX_COINS     16
#define MAX_ASSETS    16
#define MAX_ARGS      64
#define MAX_LINE      1024    /* in the configuration file */
#define MAX_ROWS      200
#define MAX_COLS      500
#define MAX_POINTS    1000
#define MAX_RESPONSE  (4u << 20)
#define KEEP_BUFFER   (64u << 10)
#define MAX_PATH      1600
#define HISTORY_SIZE  65536   /* bytes of past alerts that are kept */
#define HTTP_TIMEOUT  10000   /* ms, whole request */
#define MAX_PRICE     1e15
#define DUE_SLACK     300     /* ms, lets neighbouring refreshes share a wakeup */
#define LIST_HISTORY  1800000 /* ms between sparkline updates */
#define CHANGE_MAXAGE 21600000 /* ms, see needed_history() */
#define RATES_AGE     3600000 /* ms between exchange rate updates */
#define MESSAGE_TIME  30000   /* ms a message stays at the bottom */
#define NEVER         INT64_MAX

enum { R_1H, R_24H, R_7D, R_30D, R_90D, R_1Y, R_ALL, NRANGES };

static const struct range {
	const char *name;
	const char *interval; /* Binance: candle size, its length, candle count */
	int step, limit;
	int kraken_step;
	int days, refresh;    /* CoinGecko: window and refetch period (s) */
} ranges[NRANGES] = {
	{ "1h",  "1m",  60,     60,         60,     1,   300 },
	{ "24h", "5m",  300,    288,        300,    1,   300 },
	{ "7d",  "30m", 1800,   336,        1800,   7,   3600 },
	{ "30d", "2h",  7200,   360,        3600,   30,  3600 },
	{ "90d", "6h",  21600,  360,        14400,  90,  21600 },
	{ "1y",  "1d",  86400,  365,        86400,  365, 86400 },
	{ "all", "1w",  604800, MAX_POINTS, 604800, 365, 86400 },
};

struct point {
	int64_t t; /* unix seconds; the candle's closing time */
	double c;
	float o, h, l;
	float v; /* traded volume in the quote currency */
};

struct series {
	struct point *v;
	int n, step;     /* step: seconds per point */
	int64_t fetched; /* monotonic ms, 0 = never */
};

/* In order of preference. */
enum source { SRC_NONE, SRC_BINANCE, SRC_KRAKEN, SRC_GECKO, NSOURCES };

struct coin {
	char arg[48];  /* what the user typed, upper case */
	char sym[16];  /* ticker shown in the UI */
	char id[80];   /* pair or coin id at the source */
	char name[40];
	enum source src;
	double price, high, low, volume, mcap;
	double change;        /* 24h, percent; NaN = not known yet */
	double above, below;  /* alert limits, 0 = none */
	double move;          /* alert when it moves this many percent, 0 = none */
	double base;          /* from this price, 0 = not known yet */
	double base_given;    /* base price in the configuration, 0 = none */
	double move_given;    /* move in the configuration, 0 = none */
	double above_given, below_given; /* limits there, 0 = none */
	int own_move;         /* move given on the command line: it is not saved */
	int unsaved;          /* the alerts could not be saved */
	double hold;          /* amount owned, 0 = none */
	double avg;           /* average purchase price, 0 = not given */
	int alert;            /* 1 = fired above, -1 = fired below */
	int own_limits;       /* limits given on the command line */
	int listed;           /* in the list that "dcfolio --watch" follows */
	int hidden;           /* configured, but removed in the live view */
	int fresh;            /* just added, not yet known to exist */
	int got;              /* set when a reply contained this coin */
	int64_t updated;      /* unix seconds */
	int64_t next;         /* monotonic ms of the next price request */
	int64_t hist_next;    /* do not request history before this */
	int fails, hist_fails;
	char error[96];
	struct series s[NRANGES];
};

/* Other things that are owned: money, and what has no market to ask. */
struct money {
	double v;
	char code[12];
	double rate;          /* to the quote currency, 0 = not known */
};

struct asset {
	char name[16];
	double hold;
	struct money price, avg; /* avg.v = 0: not given */
	int cash;             /* the name is a currency and has no price */
};

enum result { OK, E_FAIL, E_NOTFOUND };

static struct coin coins[MAX_COINS];
static int ncoins, cur, range_sel = R_24H;
static struct asset assets[MAX_ASSETS];
static int nassets;
static struct {
	int needed;           /* some asset is in another currency */
	int known, fails;     /* requests that succeeded or failed in a row */
	int64_t next;         /* monotonic ms */
	char error[96];
} rates;
static enum view { V_CHART, V_LIST, V_TOTAL, V_ALERTS, V_HELP, V_REPORT,
                   V_NONE } view;
static enum view back_to; /* the view before the last three */
static int interval_ms = 5000;
static char currency[12] = "USD";
static int once, line_mode, json_mode, use_color = 1, unicode;
static int watch; /* only alerts, no display */
static int candles, show_volume;
static char last_error[96], alert_text[96], command_error[96];
static const char left_to_watcher[] = "command left to dcfolio --watch";
static char notice[160]; /* answer to a key, shown until the next one */
static double notice_down, notice_up; /* prices at its end, 0 = none */
static int64_t alert_until, notice_until; /* monotonic ms */
/* What is being asked on the last row. */
static enum question {
	ASK_NONE, ASK_MOVE, ASK_ABOVE, ASK_BELOW, ASK_ADD, ASK_REMOVE
} asking;
static char answer[48];
static char add_request[48], remove_request[48]; /* see apply_requests() */
static int privacy; /* do not show what is owned */
static int from_list; /* no coins on the command line */
static int scrolled; /* in the alert history */
static char only_coin[16]; /* show only its past alerts, "" = all */
static enum { S_CONFIG, S_CHANGE, S_VALUE, S_NAME, NSORTS } sort_by;
static const char *const sorts[NSORTS] = { "config", "change", "value", "name" };
static int quiet_from = -1, quiet_to; /* minutes of the day, -1 = never */
static int withheld; /* there may be alerts for the next summary */
static int bell, picking; /* a theme is being chosen */

static volatile sig_atomic_t quit, resized = 1;
static int dirty = 1, suspend_req;
static sigset_t wait_mask; /* signal mask that is active only while sleeping */

static void render(void);
static void read_keys(void);
static int price_decimals(double v);
static const char *quote_name(const struct coin *c);
static int64_t backoff(int fails);

/* The holding and its price as far as they may be shown. */
static double owned(const struct coin *c)
{
	return privacy ? 0 : c->hold;
}

static double paid(const struct coin *c)
{
	return privacy ? 0 : c->avg;
}

static double asset_price(const struct asset *a)
{
	return a->price.v * a->price.rate;
}

static double asset_value(const struct asset *a)
{
	return a->hold * asset_price(a);
}

/* What was paid, 0 = not known. */
static double asset_cost(const struct asset *a)
{
	/* Without a value to compare with it would look like a loss. */
	return asset_price(a) > 0 ? a->hold * a->avg.v * a->avg.rate : 0;
}

static double assets_value(void)
{
	double sum = 0;
	int i;
	for (i = 0; i < nassets; i++)
		sum += asset_value(&assets[i]);
	return sum;
}

/* Is the value of some asset not known? */
static int assets_partial(void)
{
	int i;
	for (i = 0; i < nassets && asset_price(&assets[i]) > 0; i++)
		;
	return i < nassets;
}

/* A list is of use for one coin as well when there are assets below it. */
static int has_list(void)
{
	return ncoins > 1 || nassets;
}

/* ---------------------------------------------------------------- helpers */

static int64_t mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int wait_fds(struct pollfd *p, nfds_t n, int64_t ms)
{
	struct timespec ts;
	if (ms < 0)
		ms = 0;
	ts.tv_sec = ms / 1000;
	ts.tv_nsec = ms % 1000 * 1000000;
	return ppoll(p, n, &ts, &wait_mask);
}

__attribute__((format(printf, 1, 2)))
static void fail(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(last_error, sizeof last_error, fmt, ap);
	va_end(ap);
}

static void to_case(char *dst, size_t size, const char *src, int upper)
{
	size_t i;
	for (i = 0; src[i] && i + 1 < size; i++) {
		char ch = src[i];
		if (upper && ch >= 'a' && ch <= 'z')
			ch -= 32;
		else if (!upper && ch >= 'A' && ch <= 'Z')
			ch += 32;
		dst[i] = ch;
	}
	dst[i] = 0;
}

static int is_word(const char *s, const char *extra)
{
	if (!*s)
		return 0;
	for (; *s; s++)
		if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') ||
		      (*s >= 'A' && *s <= 'Z') || strchr(extra, *s)))
			return 0;
	return 1;
}

/* ------------------------------------------------------------ HTTPS client */

static const struct {
	const char *name, *host;
	int min_interval; /* ms between price requests */
} sources[NSOURCES] = {
	[SRC_NONE]    = { "-", NULL, 1000 }, /* pair vanished, looking again */
	[SRC_BINANCE] = { "Binance", "data-api.binance.vision", 1000 },
	[SRC_KRAKEN]  = { "Kraken", "api.kraken.com", 2000 },
	/* CoinGecko refreshes its free data once a minute. */
	[SRC_GECKO]   = { "CoinGecko", "api.coingecko.com", 60000 },
};

/* One keep-alive connection per source, opened on first use. */
struct conn {
	SSL *ssl;
	SSL_SESSION *session; /* resumed on reconnect: much cheaper handshake */
	int fd;               /* 0 = closed */
};
static struct conn conns[NSOURCES];

static struct {
	SSL_CTX *ctx;
	struct conn *c; /* the connection in use */
	int retry_after;
	const char *error;
} net;

static struct {
	char *p;
	size_t len, cap;
} buf;

static int on_new_session(SSL *ssl, SSL_SESSION *s)
{
	struct conn *c = SSL_get_app_data(ssl);
	SSL_SESSION_free(c->session);
	c->session = s;
	return 1; /* we keep the reference */
}

static int net_init(void)
{
	net.ctx = SSL_CTX_new(TLS_client_method());
	if (!net.ctx || !SSL_CTX_set_default_verify_paths(net.ctx))
		return 0;
	SSL_CTX_set_min_proto_version(net.ctx, TLS1_2_VERSION);
	SSL_CTX_set_verify(net.ctx, SSL_VERIFY_PEER, NULL);
	SSL_CTX_set_mode(net.ctx, SSL_MODE_RELEASE_BUFFERS);
	SSL_CTX_set_session_cache_mode(net.ctx,
		SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL);
	SSL_CTX_sess_set_new_cb(net.ctx, on_new_session);
	return 1;
}

static void net_close(void)
{
	struct conn *c = net.c;

	if (c->ssl) {
		ERR_clear_error();
		/* Without this OpenSSL marks the session as not resumable. */
		SSL_set_shutdown(c->ssl, SSL_SENT_SHUTDOWN | SSL_RECEIVED_SHUTDOWN);
		SSL_free(c->ssl);
		c->ssl = NULL;
	}
	if (c->fd)
		close(c->fd);
	c->fd = 0;
}

/* Sleep until fd is ready while keeping the UI responsive. */
static int net_wait(int fd, short events, int64_t deadline)
{
	while (!quit) {
		struct pollfd p[2] = { { fd, events, 0 }, { STDIN_FILENO, POLLIN, 0 } };
		int64_t left = deadline - mono_ms();
		int r;
		if (left <= 0) {
			net.error = "connection timed out";
			return 0;
		}
		r = wait_fds(p, once || watch ? 1 : 2, left);
		if (r > 0 && p[1].revents)
			read_keys();
		if (!once && !watch && (dirty || resized))
			render();
		if (r > 0 && p[0].revents)
			return 1;
	}
	return 0;
}

/* Returns 1 if the TLS operation that returned r should be retried. */
static int tls_retry(int r, int64_t deadline)
{
	switch (SSL_get_error(net.c->ssl, r)) {
	case SSL_ERROR_WANT_READ:
		return net_wait(net.c->fd, POLLIN, deadline);
	case SSL_ERROR_WANT_WRITE:
		return net_wait(net.c->fd, POLLOUT, deadline);
	}
	return 0;
}

static int net_connect(const char *host, int64_t deadline)
{
	struct addrinfo hints = { .ai_flags = AI_ADDRCONFIG,
	                          .ai_socktype = SOCK_STREAM };
	struct addrinfo *list, *ai;
	int r, one = 1;

	net_close();
	if (getaddrinfo(host, "443", &hints, &list)) {
		net.error = "cannot resolve host (offline?)";
		return 0;
	}
	net.error = "cannot connect";
	for (ai = list; ai && !quit; ai = ai->ai_next) {
		int err = 0;
		socklen_t len = sizeof err;
		int64_t limit = mono_ms() + 3000;
		int fd = socket(ai->ai_family,
		                SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		if (fd < 0)
			continue;
		if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0 ||
		    (errno == EINPROGRESS &&
		     net_wait(fd, POLLOUT, limit < deadline ? limit : deadline) &&
		     !getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) && !err)) {
			net.c->fd = fd;
			break;
		}
		close(fd);
	}
	freeaddrinfo(list);
	if (!net.c->fd)
		return 0;
	setsockopt(net.c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

	net.error = "TLS setup failed";
	net.c->ssl = SSL_new(net.ctx);
	if (!net.c->ssl || !SSL_set_tlsext_host_name(net.c->ssl, host) ||
	    !SSL_set1_host(net.c->ssl, host) || !SSL_set_fd(net.c->ssl, net.c->fd)) {
		net_close();
		return 0;
	}
	SSL_set_app_data(net.c->ssl, net.c);
	if (net.c->session)
		SSL_set_session(net.c->ssl, net.c->session);
	net.error = "TLS handshake failed";
	do {
		ERR_clear_error();
		r = SSL_connect(net.c->ssl);
	} while (r != 1 && tls_retry(r, deadline));
	if (r != 1) {
		if (SSL_get_verify_result(net.c->ssl) != X509_V_OK)
			net.error = "TLS certificate verification failed";
		net_close();
		return 0;
	}
	return 1;
}

/* Append to buf. Returns 1 on data, 0 on clean EOF, -1 on error. */
static int net_read(int64_t deadline)
{
	int r;
	if (buf.cap - buf.len < 4096) {
		size_t cap = buf.cap ? buf.cap * 2 : 16384;
		char *p = cap <= MAX_RESPONSE ? realloc(buf.p, cap) : NULL;
		if (!p) {
			net.error = "response too large";
			return -1;
		}
		buf.p = p;
		buf.cap = cap;
	}
	do {
		ERR_clear_error();
		r = SSL_read(net.c->ssl, buf.p + buf.len, (int)(buf.cap - buf.len - 1));
	} while (r <= 0 && tls_retry(r, deadline));
	if (r > 0) {
		buf.len += (size_t)r;
		buf.p[buf.len] = 0;
		return 1;
	}
	return SSL_get_error(net.c->ssl, r) == SSL_ERROR_ZERO_RETURN ? 0 : -1;
}

/* Decode a chunked body in place, reading more as needed. */
static int read_chunked(size_t body, int64_t deadline)
{
	size_t in = body, out = body;
	for (;;) {
		char *eol, *end;
		unsigned long size;
		size_t data;
		while (!(eol = memmem(buf.p + in, buf.len - in, "\r\n", 2)))
			if (net_read(deadline) <= 0)
				return 0;
		size = strtoul(buf.p + in, &end, 16);
		if (end == buf.p + in || size > MAX_RESPONSE)
			return 0;
		data = (size_t)(eol - buf.p) + 2;
		if (!size) { /* skip trailers up to the empty line */
			in = data - 2;
			while (!memmem(buf.p + in, buf.len - in, "\r\n\r\n", 4))
				if (net_read(deadline) <= 0)
					return 0;
			break;
		}
		while (buf.len < data + size + 2)
			if (net_read(deadline) <= 0)
				return 0;
		memmove(buf.p + out, buf.p + data, size);
		out += size;
		in = data + size + 2;
	}
	buf.len = out;
	buf.p[out] = 0;
	return 1;
}

static const char *header(const char *name)
{
	const char *p = strcasestr(buf.p, name);
	return p ? p + strlen(name) : NULL;
}

/* Returns the HTTP status or 0. *body stays valid until the next request. */
static int exchange(const char *req, int reqlen, const char **body,
                    int64_t deadline)
{
	char *eoh;
	const char *h;
	size_t start;
	int r, status, keep;

	buf.len = 0;
	do {
		ERR_clear_error();
		r = SSL_write(net.c->ssl, req, reqlen);
	} while (r <= 0 && tls_retry(r, deadline));
	if (r <= 0)
		return 0;
	do {
		if (net_read(deadline) <= 0)
			return 0;
	} while (!(eoh = memmem(buf.p, buf.len, "\r\n\r\n", 4)));

	if (sscanf(buf.p, "HTTP/1.%*c %d", &status) != 1)
		return 0;
	start = (size_t)(eoh - buf.p) + 4;
	eoh[2] = 0; /* header lookups stop here */
	h = header("\r\nRetry-After:");
	net.retry_after = h ? atoi(h) : 0;
	h = header("\r\nConnection:");
	keep = !h || strncasecmp(h + strspn(h, " "), "close", 5);

	h = header("\r\nTransfer-Encoding:");
	if (h && !strncasecmp(h + strspn(h, " "), "chunked", 7)) {
		if (!read_chunked(start, deadline))
			return 0;
	} else if ((h = header("\r\nContent-Length:"))) {
		unsigned long len = strtoul(h, NULL, 10);
		if (len > MAX_RESPONSE)
			return 0;
		while (buf.len < start + len)
			if (net_read(deadline) <= 0)
				return 0;
	} else {
		while ((r = net_read(deadline)) > 0)
			;
		if (r < 0)
			return 0;
		keep = 0;
	}
	if (!keep)
		net_close();
	*body = buf.p + start;
	return status;
}

static int http_get(enum source src, const char *path, const char **body)
{
	const char *host = sources[src].host;
	char req[MAX_PATH + 256];
	int64_t deadline = mono_ms() + HTTP_TIMEOUT;
	int n = snprintf(req, sizeof req,
		"GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: dcfolio/" VERSION "\r\n"
		"Accept: application/json\r\n\r\n", path, host);

	if (n < 0 || n >= (int)sizeof req)
		return 0;
	if (buf.cap > KEEP_BUFFER) { /* give memory back after large replies */
		free(buf.p);
		buf.p = NULL;
		buf.cap = 0;
	}
	net.c = &conns[src];
	net.retry_after = 0;
	while (!quit) {
		int reused = net.c->ssl != NULL;
		int status;
		if (!reused && !net_connect(host, deadline))
			return 0;
		net.error = "connection lost";
		status = exchange(req, n, body, deadline);
		if (status)
			return status;
		net_close();
		/* An idle keep-alive connection may be gone: reconnect once. */
		if (!reused || mono_ms() >= deadline)
			return 0;
	}
	return 0;
}

/* -------------------------------------------------------------------- JSON */

/* These cover exactly what the three APIs return; this is no general parser. */

static const char *json_skip(const char *p) /* past an object or array */
{
	int depth = 0;
	for (; *p; p++) {
		if (*p == '"') {
			for (p++; *p && *p != '"'; p++)
				if (*p == '\\' && p[1])
					p++;
			if (!*p)
				break;
		} else if (*p == '{' || *p == '[') {
			depth++;
		} else if (*p == '}' || *p == ']') {
			if (--depth <= 0)
				return p + 1;
		}
	}
	return p;
}

static const char *json_find(const char *p, const char *end, const char *key)
{
	char pat[48];
	int n = snprintf(pat, sizeof pat, "\"%s\":", key);
	const char *m = memmem(p, (size_t)(end - p), pat, (size_t)n);
	return m ? m + n : NULL;
}

/* Parse one number, quoted or not; returns the position after it or NULL. */
static const char *json_value(const char *p, double *v)
{
	char *end;
	while (*p == '"' || *p == ',' || *p == ' ')
		p++;
	*v = strtod(p, &end);
	if (end == p || !__builtin_isfinite(*v))
		return NULL;
	return *end == '"' ? end + 1 : end;
}

static double json_num(const char *p, const char *end, const char *key)
{
	double v;
	p = json_find(p, end, key);
	return p && json_value(p, &v) ? v : 0;
}

/* Copies printable ASCII only, so a reply can never inject escape codes. */
static int json_str(const char *p, const char *end, const char *key,
                    char *dst, size_t size)
{
	size_t n = 0;
	*dst = 0;
	p = json_find(p, end, key);
	if (!p || *p++ != '"')
		return 0;
	for (; p < end && *p != '"' && n + 1 < size; p++) {
		if (*p < 32 || *p > 126 || *p == '\\')
			break;
		dst[n++] = *p;
	}
	dst[n] = 0;
	return n > 0;
}

/* -------------------------------------------------------------- price data */

static int valid_price(double v)
{
	return v > 0 && v < MAX_PRICE;
}

static int valid_move(double percent)
{
	return percent >= 0.1 && percent <= 100;
}

static int valid_time(double seconds)
{
	return seconds > 0 && seconds < 1e11;
}

static enum result http_error(enum source src, int status)
{
	const char *who = sources[src].name;
	if (!status)
		fail("%s: %s", who, net.error);
	else if (status == 429 || status == 418)
		fail("%s: rate limit reached", who);
	else
		fail("%s: HTTP error %d", who, status);
	return E_FAIL;
}

static void set_price(struct coin *c, double price, double high, double low,
                      double volume)
{
	c->price = price;
	c->high = high;
	c->low = low;
	c->volume = volume;
	c->updated = time(NULL);
	c->got = 1;
}

/* Join coin ids into path: PREFIX a SEP b SEP c SUFFIX. */
static void join_ids(char *path, const char *prefix, const char *sep,
                     const char *suffix, struct coin **list, int n)
{
	int i, len = snprintf(path, MAX_PATH, "%s", prefix);
	for (i = 0; i < n && len < MAX_PATH; i++)
		len += snprintf(path + len, (size_t)(MAX_PATH - len), "%s%s",
		                i ? sep : "", list[i]->id);
	if (len < MAX_PATH)
		snprintf(path + len, (size_t)(MAX_PATH - len), "%s", suffix);
}

static enum result binance_ticker(struct coin **list, int n)
{
	char path[MAX_PATH], id[32];
	const char *p, *end;
	int i, status;

	join_ids(path, "/api/v3/ticker/24hr?type=MINI&symbols=%5B%22",
	         "%22,%22", "%22%5D", list, n);
	status = http_get(SRC_BINANCE, path, &p);
	if (status == 400 || status == 403 || status == 451)
		return E_NOTFOUND;
	if (status != 200)
		return http_error(SRC_BINANCE, status);
	for (p += *p == '['; *p == '{'; p = end + (*end == ',')) {
		end = json_skip(p);
		if (!json_str(p, end, "symbol", id, sizeof id))
			continue;
		for (i = 0; i < n; i++) {
			struct coin *c = list[i];
			double price = json_num(p, end, "lastPrice");
			double open = json_num(p, end, "openPrice");
			/* Delisted pairs keep answering with their last price. */
			if (strcmp(id, c->id) || !valid_price(price) ||
			    json_num(p, end, "closeTime") / 1000 <
			    (double)time(NULL) - 86400)
				continue;
			set_price(c, price, json_num(p, end, "highPrice"),
			          json_num(p, end, "lowPrice"),
			          json_num(p, end, "quoteVolume"));
			c->change = open > 0 ? (price / open - 1) * 100
			                     : __builtin_nan("");
		}
	}
	return OK;
}

/* Kraken reports errors inside a 200 reply. Returns the result object. */
static enum result kraken_get(const char *path, const char **p)
{
	const char *end, *err;
	int status = http_get(SRC_KRAKEN, path, p);

	if (status != 200)
		return http_error(SRC_KRAKEN, status);
	end = *p + strlen(*p);
	err = json_find(*p, end, "error");
	if (err && err[0] == '[' && err[1] != ']') {
		if (strstr(err, "Unknown asset pair"))
			return E_NOTFOUND;
		if (strstr(err, "limit") || strstr(err, "Too many"))
			return http_error(SRC_KRAKEN, 429);
		fail("Kraken: request failed");
		return E_FAIL;
	}
	*p = json_find(*p, end, "result");
	if (!*p || **p != '{') {
		fail("Kraken: unexpected reply");
		return E_FAIL;
	}
	return OK;
}

/* Element i of the array stored under key. */
static double json_item(const char *p, const char *end, const char *key, int i)
{
	double v = 0;
	p = json_find(p, end, key);
	if (!p || *p != '[')
		return 0;
	for (p++; p && i >= 0; i--)
		p = json_value(p, &v);
	return p ? v : 0;
}

/* Kraken has no 24h change, so look the old price up in the 24h candles. */
static void kraken_change(struct coin *c)
{
	const struct series *s = &c->s[R_24H];
	int64_t from = (int64_t)time(NULL) - 86400;
	int i = 0;

	while (i < s->n && s->v[i].t <= from)
		i++;
	c->change = i < s->n ? (c->price / (double)s->v[i].o - 1) * 100
	                     : __builtin_nan("");
}

static enum result kraken_ticker(struct coin **list, int n)
{
	char path[MAX_PATH];
	const char *p, *q, *end;
	enum result r;
	int i;

	join_ids(path, "/0/public/Ticker?pair=", ",", "", list, n);
	if ((r = kraken_get(path, &p)) != OK)
		return r;
	if (n == 1 && p[1] == '"') { /* learn the canonical name, e.g. XXBTZEUR */
		char id[32];
		size_t len = strcspn(p + 2, "\"");
		if (len < sizeof id) {
			memcpy(id, p + 2, len);
			id[len] = 0;
			if (is_word(id, ""))
				strcpy(list[0]->id, id);
		}
	}
	end = json_skip(p);
	for (i = 0; i < n; i++) {
		struct coin *c = list[i];
		const char *qend;
		double price;
		q = json_find(p, end, c->id);
		if (!q || *q != '{')
			continue;
		qend = json_skip(q);
		price = json_item(q, qend, "c", 0);
		if (!valid_price(price) || json_item(q, qend, "t", 1) < 1)
			continue; /* no trades in 24 hours */
		set_price(c, price, json_item(q, qend, "h", 1),
		          json_item(q, qend, "l", 1),
		          json_item(q, qend, "v", 1) * json_item(q, qend, "p", 1));
		kraken_change(c);
	}
	return OK;
}

static enum result gecko_ticker(struct coin **list, int n)
{
	char path[MAX_PATH], prefix[80], cc[12], id[80], sym[16];
	const char *p, *end;
	int i, status;

	to_case(cc, sizeof cc, currency, 0);
	snprintf(prefix, sizeof prefix,
	         "/api/v3/coins/markets?vs_currency=%s&ids=", cc);
	join_ids(path, prefix, ",", "", list, n);
	status = http_get(SRC_GECKO, path, &p);
	if (status == 400 || status == 404)
		return E_NOTFOUND;
	if (status != 200)
		return http_error(SRC_GECKO, status);
	for (p += *p == '['; *p == '{'; p = end + (*end == ',')) {
		end = json_skip(p);
		if (!json_str(p, end, "id", id, sizeof id))
			continue;
		for (i = 0; i < n; i++) {
			struct coin *c = list[i];
			double price = json_num(p, end, "current_price");
			if (strcmp(id, c->id) || !valid_price(price))
				continue;
			set_price(c, price, json_num(p, end, "high_24h"),
			          json_num(p, end, "low_24h"),
			          json_num(p, end, "total_volume"));
			c->change = json_num(p, end, "price_change_percentage_24h");
			c->mcap = json_num(p, end, "market_cap");
			json_str(p, end, "name", c->name, sizeof c->name);
			if (json_str(p, end, "symbol", sym, sizeof sym) &&
			    is_word(sym, "-_."))
				to_case(c->sym, sizeof c->sym, sym, 1);
		}
	}
	return OK;
}

/* The prices are in dollar coins, which are taken as dollars everywhere. */
static const char *rate_code(const char *code)
{
	return !strcmp(code, "USDT") || !strcmp(code, "USDC") ? "USD" : code;
}

/* How much of a currency one bitcoin is worth, 0 = not listed. */
static double per_bitcoin(const char *p, const char *end, const char *code)
{
	char key[12];
	double v;
	to_case(key, sizeof key, rate_code(code), 0);
	p = json_find(p, end, key);
	v = p && *p == '{' ? json_num(p, json_skip(p), "value") : 0;
	return valid_price(v) ? v : 0;
}

static void set_rate(struct money *m, const char *p, const char *end)
{
	const double from = per_bitcoin(p, end, m->code);
	if (strcmp(rate_code(m->code), rate_code(currency)))
		m->rate = from > 0 ? per_bitcoin(p, end, currency) / from : 0;
}

/* One small reply has the rates of all currencies. */
static void fetch_rates(void)
{
	const char *p, *end;
	const int status = http_get(SRC_GECKO, "/api/v3/exchange_rates", &p);
	int i;

	dirty = 1;
	if (quit)
		return;
	if (status == 200) {
		end = p + strlen(p);
		if (per_bitcoin(p, end, "BTC") > 0) {
			for (i = 0; i < nassets; i++) {
				set_rate(&assets[i].price, p, end);
				set_rate(&assets[i].avg, p, end);
			}
			rates.known = 1;
			rates.fails = 0;
			rates.error[0] = 0;
			rates.next = mono_ms() + RATES_AGE;
			return;
		}
		fail("CoinGecko: unexpected reply");
	} else {
		http_error(SRC_GECKO, status);
	}
	snprintf(rates.error, sizeof rates.error, "%s", last_error);
	rates.next = backoff(rates.fails++);
}

static enum result fetch_prices(enum source src, struct coin **list, int n)
{
	int i;
	for (i = 0; i < n; i++)
		list[i]->got = 0;
	return src == SRC_BINANCE ? binance_ticker(list, n)
	     : src == SRC_KRAKEN ? kraken_ticker(list, n)
	     : gecko_ticker(list, n);
}

static int series_alloc(struct series *s)
{
	if (!s->v)
		s->v = malloc((MAX_POINTS + 1) * sizeof *s->v);
	if (!s->v)
		fail("out of memory");
	return s->v != NULL;
}

/* Binance and Kraken: download candles, only the new ones when possible. */
static enum result candle_history(struct coin *c, int r)
{
	const struct range *rg = &ranges[r];
	const int kraken = c->src == SRC_KRAKEN;
	const int step = kraken ? rg->kraken_step : rg->step;
	const int limit = (int)((int64_t)rg->step * rg->limit / step);
	struct series *s = &c->s[r];
	int64_t now = time(NULL), since;
	char path[MAX_PATH];
	const char *p;

	if (!series_alloc(s))
		return E_FAIL;
	s->step = step;
	if (s->n && now - s->v[s->n - 1].t < (int64_t)limit * step) {
		since = s->v[s->n - 1].t - step;
	} else {
		s->n = 0;
		since = now - (int64_t)(limit + 1) * step;
	}
	if (kraken) {
		enum result res;
		snprintf(path, sizeof path,
		         "/0/public/OHLC?pair=%s&interval=%d&since=%lld",
		         c->id, step / 60, (long long)since - 1);
		if ((res = kraken_get(path, &p)) != OK) {
			if (res == E_NOTFOUND)
				fail("Kraken: no history");
			return E_FAIL;
		}
		p = json_find(p, p + strlen(p), c->id);
	} else {
		int status;
		snprintf(path, sizeof path, "/api/v3/klines?symbol=%s&interval=%s"
		         "&limit=%d&startTime=%lld", c->id, rg->interval,
		         MAX_POINTS, (long long)since * 1000);
		status = http_get(SRC_BINANCE, path, &p);
		if (status != 200)
			return http_error(SRC_BINANCE, status);
	}
	if (p)
		p += *p == '[';
	while (p && (p = strchr(p, '['))) {
		/*
		 * Open time, open, high, low, close, then
		 * Binance: volume, close time, quote volume
		 * Kraken:  average price, volume, trade count
		 */
		double f[8], volume;
		struct point pt;
		int i;
		p++;
		for (i = 0; i < 8 && p; i++)
			p = json_value(p, &f[i]);
		if (!p)
			break;
		if (!kraken)
			f[0] /= 1000;
		if (!valid_time(f[0]) || !valid_price(f[1]) || !valid_price(f[2]) ||
		    !valid_price(f[3]) || !valid_price(f[4]))
			continue;
		volume = kraken ? f[5] * f[6] : f[7];
		pt = (struct point){ (int64_t)f[0] + step, f[4],
		                     (float)f[1], (float)f[2], (float)f[3],
		                     valid_price(volume) ? (float)volume : 0 };
		if (s->n && pt.t < s->v[s->n - 1].t)
			continue;
		if (!s->n || pt.t > s->v[s->n - 1].t) {
			if (s->n > limit || s->n > MAX_POINTS)
				memmove(s->v, s->v + 1, (size_t)--s->n * sizeof *s->v);
			s->n++;
		}
		s->v[s->n - 1] = pt;
	}
	return OK;
}

static enum result gecko_find(struct coin *c)
{
	char path[160], lower[48], sym[48];
	const char *p, *end;
	int status;

	to_case(lower, sizeof lower, c->arg, 0);
	if (strchr(lower, '-')) { /* a CoinGecko id such as "midnight-3" */
		snprintf(c->id, sizeof c->id, "%s", lower);
		return OK;
	}
	snprintf(path, sizeof path, "/api/v3/search?query=%s", lower);
	status = http_get(SRC_GECKO, path, &p);
	if (status != 200)
		return http_error(SRC_GECKO, status);
	p = json_find(p, p + strlen(p), "coins");
	if (!p || *p != '[')
		return E_NOTFOUND;
	/* Sorted by market cap, so the first exact match is the major one. */
	for (p++; *p == '{'; p = end + (*end == ',')) {
		end = json_skip(p);
		if (json_str(p, end, "symbol", sym, sizeof sym) &&
		    !strcasecmp(sym, lower) &&
		    json_str(p, end, "id", c->id, sizeof c->id) &&
		    is_word(c->id, "-_."))
			return OK;
	}
	return E_NOTFOUND;
}

static enum result gecko_history(struct coin *c, int r)
{
	struct series *s = &c->s[r];
	char path[200], cc[12];
	const char *p, *q, *end;
	int64_t from = r == R_1H ? (int64_t)time(NULL) - 3900 : 0, first = 0;
	int status, count = 0, stride, k = 0;
	double prev = 0;

	to_case(cc, sizeof cc, currency, 0);
	snprintf(path, sizeof path,
	         "/api/v3/coins/%s/market_chart?vs_currency=%s&days=%d",
	         c->id, cc, ranges[r].days);
	status = http_get(SRC_GECKO, path, &p);
	if (status != 200)
		return http_error(SRC_GECKO, status);
	p = json_find(p, p + strlen(p), "prices");
	if (!p || *p != '[') {
		fail("CoinGecko: unexpected reply");
		return E_FAIL;
	}
	if (!series_alloc(s))
		return E_FAIL;
	end = json_skip(p);
	for (q = ++p; q < end; q++)
		count += *q == '[';
	stride = count / MAX_POINTS + 1;
	s->n = 0;
	while ((p = memchr(p, '[', (size_t)(end - p)))) {
		double t, v;
		struct point *pt;
		const char *e = json_value(++p, &t);
		if (!e || !(e = json_value(e, &v)) || !valid_price(v))
			continue;
		t /= 1000;
		if (!valid_time(t) || t < (double)from ||
		    (s->n && (int64_t)t < s->v[s->n - 1].t))
			continue;
		if (prev <= 0) { /* the first sample opens the first point */
			prev = v;
			first = (int64_t)t;
			continue;
		}
		if (k++ % stride == 0) {
			if (s->n > MAX_POINTS)
				break;
			pt = &s->v[s->n++];
			pt->o = pt->h = pt->l = (float)prev;
			pt->v = 0;
		}
		pt = &s->v[s->n - 1];
		pt->t = (int64_t)t;
		pt->c = prev = v;
		if ((float)v > pt->h)
			pt->h = (float)v;
		if ((float)v < pt->l)
			pt->l = (float)v;
	}
	if (s->n)
		s->step = (int)((s->v[s->n - 1].t - first) / s->n);
	if (s->step < 1)
		s->step = 1;
	return OK;
}

/* Find the first source that knows the coin and get its price. */
static enum result resolve(struct coin *c)
{
	enum result r, worst = E_NOTFOUND;
	enum source src;

	for (src = SRC_BINANCE; src < NSOURCES && !quit; src++) {
		if (src == SRC_GECKO) {
			r = gecko_find(c);
		} else if (strchr(c->arg, '-')) {
			continue;
		} else {
			snprintf(c->id, sizeof c->id, "%s%s", c->arg,
			         src == SRC_BINANCE && !strcmp(currency, "USD")
			         ? "USDT" : currency);
			r = OK;
		}
		if (r == OK)
			r = fetch_prices(src, &c, 1);
		if (r == OK && c->got) {
			c->src = src;
			return OK;
		}
		if (r == E_FAIL) {
			worst = E_FAIL;
			if (!c->fails) /* try the same source again first */
				break;
		}
	}
	return worst;
}

/* --------------------------------------------------------------- scheduling */

static const char *clock_text(int64_t when, char *out, size_t size)
{
	time_t t = (time_t)when;
	struct tm tm;
	localtime_r(&t, &tm);
	strftime(out, size, "%H:%M:%S", &tm);
	return out;
}

/* Commands from the configuration file, run when an alert fires. */
struct command {
	char text[MAX_LINE];
	char *argv[MAX_ARGS + 1];
};
static struct command on_above, on_below, on_move, on_summary;
static int children;

static const char *const placeholders[] = {
	"coin", "price", "limit", "currency", "change", "time",
	"move", "base",     /* only for on_move */
	"summary", "count", /* only for on_summary */
};
enum {
	NPLACEHOLDERS = sizeof placeholders / sizeof *placeholders,
	P_MOVE = 6, P_SUMMARY = 8
};

/*
 * If s starts with %word%, return its length and set *which to the index of
 * the placeholder, or to NPLACEHOLDERS if it is unknown. Otherwise return 0.
 */
static size_t placeholder_at(const char *s, int *which)
{
	size_t n;
	if (*s != '%')
		return 0;
	n = strspn(s + 1, "abcdefghijklmnopqrstuvwxyz_");
	if (!n || s[n + 1] != '%')
		return 0;
	for (*which = 0; *which < NPLACEHOLDERS; ++*which)
		if (strlen(placeholders[*which]) == n &&
		    !strncmp(s + 1, placeholders[*which], n))
			break;
	return n + 2;
}

/*
 * Start the command without a shell: every word of the template stays one
 * argument whatever the values are. Output is discarded to keep the screen
 * intact, and nobody waits for the command here; see reap_commands().
 */
static void run_command(const struct command *cmd, const char *const *values)
{
	static char text[MAX_LINE * 4];
	char *argv[MAX_ARGS + 1];
	posix_spawn_file_actions_t files;
	posix_spawnattr_t attr;
	sigset_t defaults;
	size_t used = 0;
	pid_t pid;
	int i, err;

	if (!cmd->argv[0])
		return;

	for (i = 0; cmd->argv[i]; i++) {
		const char *s = cmd->argv[i];
		argv[i] = text + used;
		while (*s) {
			int which;
			size_t skip = placeholder_at(s, &which), n = skip ? 0 : 1;
			const char *from = s;
			if (skip) {
				from = values[which];
				n = strlen(from);
			}
			if (used + n + 1 >= sizeof text) {
				snprintf(command_error, sizeof command_error,
				         "alert command too long");
				return;
			}
			memcpy(text + used, from, n);
			used += n;
			s += skip ? skip : 1;
		}
		text[used++] = 0;
	}
	argv[i] = NULL;

	/* Give the command normal signal handling and its own process group. */
	sigemptyset(&defaults);
	sigaddset(&defaults, SIGPIPE);
	posix_spawnattr_init(&attr);
	posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK |
	                         POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
	posix_spawnattr_setsigmask(&attr, &wait_mask);
	posix_spawnattr_setsigdefault(&attr, &defaults);
	posix_spawnattr_setpgroup(&attr, 0);
	posix_spawn_file_actions_init(&files);
	posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&files, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_adddup2(&files, 1, 2);
	err = posix_spawnp(&pid, argv[0], &files, &attr, argv, environ);
	posix_spawn_file_actions_destroy(&files);
	posix_spawnattr_destroy(&attr);
	if (err)
		snprintf(command_error, sizeof command_error, "cannot run %.40s: %s",
		         argv[0], strerror(err));
	else
		children++;
}

static void run_alert(const struct command *cmd, const struct coin *c,
                      double limit, double move, double base)
{
	char values[P_SUMMARY][32];
	const char *list[NPLACEHOLDERS] = { NULL };
	int i;

	if (!cmd->argv[0])
		return;
	snprintf(values[0], sizeof values[0], "%s", c->sym);
	snprintf(values[1], sizeof values[1], "%.*f", price_decimals(c->price),
	         c->price);
	snprintf(values[2], sizeof values[2], "%.10g%s", limit,
	         cmd == &on_move ? "%" : "");
	snprintf(values[3], sizeof values[3], "%s", quote_name(c));
	if (__builtin_isnan(c->change))
		strcpy(values[4], "?");
	else
		snprintf(values[4], sizeof values[4], "%+.1f%%", c->change);
	clock_text(c->updated, values[5], sizeof values[5]);
	snprintf(values[6], sizeof values[6], "%+.2f%%", move);
	snprintf(values[7], sizeof values[7], "%.*f", price_decimals(base), base);
	for (i = 0; i < P_SUMMARY; i++)
		list[i] = values[i];
	run_command(cmd, list);
}

/* Collect finished alert commands; called whenever the program is awake. */
static void reap_commands(void)
{
	int status;
	while (children && waitpid(-1, &status, WNOHANG) > 0) {
		children--;
		if (status) {
			snprintf(command_error, sizeof command_error,
			         "alert command failed (%s %d)",
			         WIFEXITED(status) ? "exit code" : "signal",
			         WIFEXITED(status) ? WEXITSTATUS(status)
			                           : WTERMSIG(status));
			dirty = 1;
		}
	}
}

/*
 * While "dcfolio --watch" runs, it holds a shared lock on a file. The live view
 * then leaves the commands to it, or every message would be sent twice.
 */
static int open_lock(void)
{
	const char *dir = getenv("XDG_RUNTIME_DIR");
	char path[256];
	if (!dir || *dir != '/' ||
	    snprintf(path, sizeof path, "%s/dcfolio-watch.lock", dir) >=
	    (int)sizeof path)
		return -1;
	return open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
}

static int watcher_running(void)
{
	int fd = open_lock(), busy;
	if (fd < 0)
		return 0;
	busy = flock(fd, LOCK_EX | LOCK_NB) && errno == EWOULDBLOCK;
	close(fd);
	return busy;
}

static void log_line(FILE *f, const char *text)
{
	const time_t now = time(NULL);
	char stamp[24];
	struct tm tm;

	localtime_r(&now, &tm);
	strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm);
	fprintf(f, "%s %s\n", stamp, text);
}

/* Returns the length, or 0 if the path is too long. */
static int state_dir(char *out, size_t size)
{
	const char *dir = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
	const int given = dir && *dir == '/';
	const int n = snprintf(out, size, "%s%s/dcfolio",
	                       given ? dir : home ? home : "",
	                       given ? "" : "/.local/state");
	return n < (int)size ? n : 0;
}

/* Create the directories above the last slash. */
static void make_dirs(char *path)
{
	char *p;
	for (p = path + 1; (p = strchr(p, '/')); p++) {
		*p = 0;
		mkdir(path, 0700);
		*p = '/';
	}
}

enum access { A_READ, A_WRITE, A_CREATE };

/* Open and lock a file with something to remember between runs. */
static int open_state(const char *name, enum access access)
{
	const int flags = O_CLOEXEC | (access == A_READ ? O_RDONLY : O_RDWR) |
	                  (access == A_CREATE ? O_CREAT : 0);
	char path[600];
	int fd, n = state_dir(path, sizeof path);

	if (!n || snprintf(path + n, sizeof path - (size_t)n, "/%s", name) >=
	    (int)sizeof path - n) {
		errno = ENAMETOOLONG;
		return -1;
	}
	fd = open(path, flags, 0600);
	if (fd < 0 && errno == ENOENT && access == A_CREATE) {
		make_dirs(path);
		fd = open(path, flags, 0600);
	}
	if (fd >= 0)
		flock(fd, access == A_READ ? LOCK_SH : LOCK_EX);
	return fd;
}

/* Returns the length read; the text is always terminated. */
static size_t read_state(int fd, char *out, size_t size)
{
	const ssize_t n = fd < 0 ? 0 : pread(fd, out, size - 1, 0);
	out[n > 0 ? n : 0] = 0;
	return n > 0 ? (size_t)n : 0;
}

static int write_state(int fd, const char *text, size_t n)
{
	return pwrite(fd, text, n, 0) == (ssize_t)n && !ftruncate(fd, (off_t)n);
}

static void close_state(int fd)
{
	if (fd >= 0)
		close(fd); /* unlocks it as well */
}

/* A past alert; one line of text in the file "alerts", the oldest first. */
struct entry {
	long long t;
	int quiet;   /* the command was left to the summary */
	char sym[16], quote[12];
	double price;
	double from; /* base price of a move alert, otherwise 0 */
	char what[64];
};
static char history[HISTORY_SIZE + 1];

static void load_history(void)
{
	const int fd = open_state("alerts", A_READ);
	read_state(fd, history, sizeof history);
	close_state(fd);
}

static int parse_entry(const char *line, struct entry *e)
{
	return sscanf(line, "%lld %d %15s %11s %lf %lf %63[^\n]", &e->t, &e->quiet,
	              e->sym, e->quote, &e->price, &e->from, e->what) == 7 &&
	       valid_price(e->price);
}

static void add_history(const struct coin *c, const char *what, double from,
                        int quiet)
{
	const int fd = open_state("alerts", A_CREATE);
	char line[200];
	size_t have, n;
	char *keep = history;
	int ok = 0;

	if (fd >= 0) {
		have = read_state(fd, history, sizeof history);
		n = (size_t)snprintf(line, sizeof line, "%lld %d %s %s %.10g %.10g %s\n",
		                     (long long)c->updated, quiet, c->sym,
		                     quote_name(c), c->price, from, what);
		if (have + n > HISTORY_SIZE) { /* drop the older half */
			keep = strchr(history + have / 2, '\n');
			keep = keep ? keep + 1 : history + have;
			have -= (size_t)(keep - history);
			ok = write_state(fd, keep, have);
		} else {
			ok = 1;
		}
		ok = ok && pwrite(fd, line, n, (off_t)have) == (ssize_t)n;
	}
	if (!ok)
		snprintf(command_error, sizeof command_error,
		         "cannot save the alert history: %s", strerror(errno));
	close_state(fd);
}

static int is_quiet(void)
{
	const time_t now = time(NULL);
	struct tm tm;
	int m;

	if (quiet_from < 0)
		return 0;
	localtime_r(&now, &tm);
	m = tm.tm_hour * 60 + tm.tm_min;
	return quiet_from < quiet_to ? m >= quiet_from && m < quiet_to
	                             : m >= quiet_from || m < quiet_to;
}

/*
 * After the quiet hours, tell about their alerts with one command. The time of
 * the last summary is saved, so only one dcfolio sends it, also after a restart.
 */
static void send_summary(void)
{
	static struct { struct entry first, last; int n; } groups[2 * MAX_COINS];
	char text[1200] = "", count[16], stamp[32];
	const char *values[NPLACEHOLDERS] = { NULL }, *line;
	long long last = 0, newest;
	int fd, i, ngroups = 0, total = 0;
	size_t n = 0;

	withheld = 0;
	if (!on_summary.argv[0] || (fd = open_state("summary", A_CREATE)) < 0)
		return;
	read_state(fd, stamp, sizeof stamp);
	sscanf(stamp, "%lld", &last);
	if (last < (long long)time(NULL) - 86400)
		last = (long long)time(NULL) - 86400;
	newest = last;
	load_history();
	for (line = history; *line; line += strcspn(line, "\n"), line += !!*line) {
		struct entry e;
		if (!parse_entry(line, &e) || !e.quiet || e.t <= last)
			continue;
		for (i = 0; i < ngroups && strcmp(groups[i].first.sym, e.sym); i++)
			;
		if (i == 2 * MAX_COINS)
			continue;
		if (i == ngroups) {
			ngroups++;
			groups[i].first = e;
			groups[i].n = 0;
		}
		groups[i].last = e;
		groups[i].n++;
		total++;
		if (e.t > newest)
			newest = e.t;
	}
	for (i = 0; i < ngroups && n < sizeof text; i++) {
		const struct entry *a = &groups[i].first, *b = &groups[i].last;
		const double from = valid_price(a->from) ? a->from : a->price;
		n += (size_t)snprintf(text + n, sizeof text - n, "%s%s ", i ? "; " : "",
		                      a->sym);
		if (n >= sizeof text)
			break;
		if (groups[i].n == 1)
			n += (size_t)snprintf(text + n, sizeof text - n, "%s at %.*f %s",
			                      b->what, price_decimals(b->price), b->price,
			                      b->quote);
		else
			n += (size_t)snprintf(text + n, sizeof text - n,
			                      "%d alerts, %.*f to %.*f %s (%+.1f%%)",
			                      groups[i].n, price_decimals(from), from,
			                      price_decimals(b->price), b->price, b->quote,
			                      (b->price / from - 1) * 100);
	}
	if (total) {
		snprintf(stamp, sizeof stamp, "%lld\n", newest);
		write_state(fd, stamp, strlen(stamp));
	}
	close_state(fd);
	if (!total)
		return;
	if (watch)
		log_line(stdout, "sending the summary of the quiet hours");
	snprintf(count, sizeof count, "%d", total);
	values[P_SUMMARY] = text;
	values[P_SUMMARY + 1] = count;
	run_command(&on_summary, values);
}

/*
 * what: the reason in words, such as "above 0.035"
 * cmd: NULL if another dcfolio has run it
 * sole: no other dcfolio will report the same
 */
static void fire_alert(const struct coin *c, const struct command *cmd,
                       const char *what, double limit, double move, double base,
                       int sole)
{
	char stamp[12], text[160];

	if (watch) {
		snprintf(text, sizeof text, "%s %s, now %.*f %s", c->sym, what,
		         price_decimals(c->price), c->price, quote_name(c));
		log_line(stdout, text);
	}
	bell = !is_quiet();
	snprintf(alert_text, sizeof alert_text, "ALERT %s %s at %s", c->sym, what,
	         clock_text(c->updated, stamp, sizeof stamp));
	alert_until = mono_ms() + MESSAGE_TIME;
	if (once || !cmd) /* status bars would repeat it on every run */
		return;
	if (!watch && !sole && watcher_running()) {
		if (cmd->argv[0])
			strcpy(command_error, left_to_watcher);
		return;
	}
	add_history(c, what, base, is_quiet());
	if (is_quiet())
		withheld = 1;
	else
		run_alert(cmd, c, limit, move, base);
}

static int has_alert(const struct coin *c)
{
	return c->above > 0 || c->below > 0 || c->move > 0;
}

static int beyond_limit(const struct coin *c)
{
	if (!c->updated)
		return 0;
	if (c->above > 0 && c->price >= c->above)
		return 1;
	return c->below > 0 && c->price <= c->below ? -1 : 0;
}

/*
 * The alerts of a coin as they are saved. The configured values tell whether
 * the configuration has changed since: if so, it wins over what is saved.
 */
struct saved {
	double price;      /* base price, 0 = the next price becomes it */
	double from;       /* the one before it if an alert moved it, otherwise 0 */
	double given;      /* base price in the configuration, 0 = none */
	double move;       /* percent, 0 = off, -1 = nothing is saved */
	double move_given; /* percent in the configuration, 0 = none */
	double above, above_given, below, below_given; /* limits, 0 = none */
};

/* Without its file an alert still works, but starts over in the next run. */
static void alerts_unsaved(struct coin *c)
{
	snprintf(command_error, sizeof command_error,
	         "cannot save the alerts of %s: %s", c->sym, strerror(errno));
	c->unsaved = 1;
}

/*
 * The live view and "dcfolio --watch" share the file, so only the one that
 * notices a move first reports it.
 */
static int open_saved(struct coin *c, enum access access)
{
	char name[80];
	int fd;

	if (c->unsaved)
		return -1;
	snprintf(name, sizeof name, "%.47s_%.11s.base", c->arg, currency);
	fd = open_state(name, access);
	if (fd < 0 && (access == A_CREATE || (access == A_WRITE && errno != ENOENT)))
		alerts_unsaved(c);
	return fd;
}

/* What to save for a coin that has no file. */
static struct saved new_saved(const struct coin *c)
{
	return (struct saved){
		.given = c->base_given,
		.price = c->own_move ? 0 : c->base,
		.move = c->own_move ? c->move_given : c->move,
		.move_given = c->move_given,
		.above = c->own_limits ? c->above_given : c->above,
		.above_given = c->above_given,
		.below = c->own_limits ? c->below_given : c->below,
		.below_given = c->below_given,
	};
}

static struct saved read_saved(const struct coin *c, int fd)
{
	const struct saved none = { .move = -1 };
	struct saved b = none;
	double *const prices[] = { &b.price, &b.from, &b.given, &b.above,
	                           &b.above_given, &b.below, &b.below_given };
	char text[240];
	size_t i;
	int n;

	read_state(fd, text, sizeof text);
	n = sscanf(text, "%lf %lf %lf %lf %lf %lf %lf %lf %lf", &b.price, &b.from,
	           &b.given, &b.move, &b.move_given, &b.above, &b.above_given,
	           &b.below, &b.below_given);
	if (n == 3) /* from version 1.8, which had no size here */
		b.move = b.move_given = c->move_given;
	if (n == 3 || n == 5) { /* before 1.10 there were no limits */
		b.above = b.above_given = c->above_given;
		b.below = b.below_given = c->below_given;
	} else if (n != 9) {
		return none;
	}
	if (!valid_move(b.move) && b.move != 0)
		return none;
	for (i = 0; i < sizeof prices / sizeof *prices; i++)
		if (!valid_price(*prices[i]))
			*prices[i] = 0;
	if (b.move <= 0)
		b.price = 0;
	if (!valid_move(b.move_given))
		b.move_given = 0;
	return b;
}

static void write_saved(struct coin *c, int fd, const struct saved *b)
{
	char text[240];
	const int n = snprintf(text, sizeof text, "%.17g %.17g %.17g %.17g %.17g "
	                       "%.17g %.17g %.17g %.17g\n", b->price, b->from,
	                       b->given, b->move, b->move_given, b->above,
	                       b->above_given, b->below, b->below_given);
	if (fd >= 0 && !write_state(fd, text, (size_t)n))
		alerts_unsaved(c);
}

/* Where a move alert fires next: side 1 = above the base price, -1 = below. */
static double move_limit(const struct coin *c, int side)
{
	return c->move > 0 ? c->base * (1 + side * c->move / 100) : 0;
}

/*
 * Everything but the next limits, which follow if there is a base price.
 * old: the base price before this one, 0 = none
 */
static void describe_move(char *out, size_t size, const struct coin *c,
                          double old)
{
	char was[40] = "";

	if (c->move <= 0) {
		snprintf(out, size, "%s move alert is off", c->sym);
		return;
	}
	if (c->base <= 0) {
		snprintf(out, size, "%s move alert %.4g%% from the next price", c->sym,
		         c->move);
		return;
	}
	if (old > 0 && old != c->base)
		snprintf(was, sizeof was, " (was %.*f)", price_decimals(old), old);
	snprintf(out, size, "%s move alert %.4g%% from %.*f%s, next at ", c->sym,
	         c->move, price_decimals(c->base), c->base, was);
}

static void log_move(const struct coin *c, double old)
{
	const double up = move_limit(c, 1), down = move_limit(c, -1);
	char text[160];
	size_t n;

	if (!watch)
		return;
	describe_move(text, sizeof text, c, old);
	n = strlen(text);
	if (up > 0)
		snprintf(text + n, sizeof text - n, "%.*f and %.*f",
		         price_decimals(down), down, price_decimals(up), up);
	log_line(stdout, text);
}

static void describe_limits(char *out, size_t size, const struct coin *c)
{
	char above[40] = "", below[40] = "";
	if (c->above > 0)
		snprintf(above, sizeof above, " above %.10g", c->above);
	if (c->below > 0)
		snprintf(below, sizeof below, " below %.10g", c->below);
	if (*above || *below)
		snprintf(out, size, "%s alert%s%s", c->sym, above, below);
	else
		snprintf(out, size, "%s price limits are off", c->sym);
}

/* Take over limits that another dcfolio has saved. */
static void adopt_limits(struct coin *c, const struct saved *b)
{
	char text[120];
	if (b->move < 0 || c->own_limits ||
	    (b->above == c->above && b->below == c->below))
		return;
	c->above = b->above;
	c->below = b->below;
	c->alert = 0;
	describe_limits(text, sizeof text, c);
	if (watch)
		log_line(stdout, text);
}

/* Combine the configuration with what is saved. Called once for each coin. */
static void load_alerts(struct coin *c)
{
	int fd = open_saved(c, once ? A_READ : A_WRITE);
	struct saved b = read_saved(c, fd), before = b;

	if (!c->own_move)
		c->base = c->move > 0 ? c->base_given : 0;
	if (b.move < 0) {
		close_state(fd);
		return;
	}
	if (b.move_given != c->move_given) {
		if (b.move <= 0 || c->move_given <= 0)
			b.price = b.from = 0;
		b.move = b.move_given = c->move_given;
	}
	if (b.given != c->base_given) {
		if (c->base_given > 0 && b.move > 0) {
			b.price = c->base_given;
			b.from = 0;
		}
		b.given = c->base_given;
	}
	if (b.above_given != c->above_given)
		b.above = b.above_given = c->above_given;
	if (b.below_given != c->below_given)
		b.below = b.below_given = c->below_given;
	if (b.above > 0 && b.below >= b.above) { /* the other one is outdated */
		b.above = b.above_given;
		b.below = b.below_given;
	}
	if (memcmp(&b, &before, sizeof b) && !once)
		write_saved(c, fd, &b);
	if (!c->own_move) {
		c->move = b.move;
		c->base = b.price;
	}
	if (!c->own_limits) {
		c->above = b.above;
		c->below = b.below;
	}
	close_state(fd);
}

/* Change the size of the move alert (0 = off), or only its base price. */
static void set_move(struct coin *c, double move, int new_base)
{
	const double old = c->base;
	int fd = c->own_move ? -1 : open_saved(c, A_CREATE);
	struct saved b = read_saved(c, fd);

	if (b.move < 0)
		b = new_saved(c);
	/* An alert that was off starts from the current price. */
	if (c->move <= 0 || move <= 0)
		new_base = 1;
	if (new_base)
		c->base = move > 0 && c->updated ? c->price : 0;
	else if (b.price > 0)
		c->base = b.price;
	b.price = c->base;
	b.from = 0;
	b.move = c->move = move;
	write_saved(c, fd, &b);
	close_state(fd);
	describe_move(notice, sizeof notice, c, old);
	notice_down = move_limit(c, -1);
	notice_up = move_limit(c, 1);
	notice_until = mono_ms() + MESSAGE_TIME;
	dirty = 1;
}

/* Change the upper or the lower limit, 0 = off. */
static void set_limit(struct coin *c, int upper, double price)
{
	int fd = c->own_limits ? -1 : open_saved(c, A_CREATE);
	struct saved b = read_saved(c, fd);

	if (b.move < 0)
		b = new_saved(c);
	*(upper ? &c->above : &c->below) = price;
	b.above = c->above;
	b.below = c->below;
	c->alert = 0;
	write_saved(c, fd, &b);
	close_state(fd);
	describe_limits(notice, sizeof notice, c);
	notice_up = 0;
	notice_until = mono_ms() + MESSAGE_TIME;
	dirty = 1;
}

static void fire_move(const struct coin *c, const struct command *cmd,
                      double from, double to, int sole)
{
	const double move = (to / from - 1) * 100;
	char what[64];
	snprintf(what, sizeof what, "%+.2f%% from %.*f", move,
	         price_decimals(from), from);
	fire_alert(c, cmd, what, c->move, move, from, sole);
}

/*
 * Compare the price with the base price. An alert makes the price the new base,
 * so the next alert takes a further move of the same size, either way.
 */
static void check_move(struct coin *c)
{
	const double old = c->base;
	struct saved b;
	double move;
	int fd, sole;

	if (once || !c->updated) /* only shown */
		return;
	fd = open_saved(c, c->move > 0 && !c->own_move ? A_CREATE : A_WRITE);
	b = read_saved(c, fd);
	adopt_limits(c, &b);
	if (c->own_move) { /* only the limits are saved */
		close_state(fd);
		fd = -1;
		b.move = -1;
	}
	if (b.move < 0) { /* not saved, or the file was removed */
		b = new_saved(c);
		b.move = c->move;
		b.price = old > 0 ? old : c->price;
		if (c->move > 0)
			write_saved(c, fd, &b);
	} else if (b.move > 0 && b.price <= 0) { /* an alert without a base yet */
		b.price = c->price;
		b.from = 0;
		write_saved(c, fd, &b);
	}
	if (b.move != c->move || (b.move > 0 && b.price != old)) {
		/* This is the first price, or another dcfolio made the change. */
		const int told = b.from > 0 && old > 0;
		c->move = b.move;
		c->base = b.price;
		if (told)
			fire_move(c, NULL, b.from, b.price, 0);
		else
			log_move(c, old);
	}
	if (c->move <= 0) {
		c->base = 0;
		close_state(fd);
		return;
	}

	move = (c->price / c->base - 1) * 100;
	if (move < 0)
		move = -move;
	if (move + 1e-9 < c->move) {
		close_state(fd);
		return;
	}
	b.from = c->base;
	b.price = c->base = c->price;
	write_saved(c, fd, &b);
	sole = c->own_move || (fd >= 0 && !c->unsaved);
	close_state(fd);
	fire_move(c, &on_move, b.from, b.price, sole);
}

/*
 * The watcher follows only coins with an alert, so it has to look at the files
 * of the others to notice alerts that are set in the live view.
 */
static void sync_alerts(void)
{
	struct coin *c;

	for (c = coins; c < coins + ncoins; c++) {
		int fd = open_saved(c, A_READ);
		const struct saved b = read_saved(c, fd);
		close_state(fd);
		if (b.move < 0)
			continue;
		adopt_limits(c, &b);
		if (b.move != c->move && !c->own_move) {
			c->move = b.move;
			c->base = b.price;
			log_move(c, 0);
		}
		if (!has_alert(c)) /* a problem with it no longer matters */
			c->error[0] = 0;
	}
}

/* Returns a descriptor that becomes readable when a saved alert changes. */
static int watch_saved(void)
{
	char path[600];
	int fd, n = state_dir(path, sizeof path - 1);

	if (!n)
		return -1;
	strcpy(path + n, "/");
	make_dirs(path);
	fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	if (fd >= 0 && inotify_add_watch(fd, path, IN_MODIFY) < 0) {
		close(fd);
		fd = -1;
	}
	return fd;
}

static void check_alert(struct coin *c)
{
	int hit;

	check_move(c); /* also takes over new limits */
	hit = beyond_limit(c);

	if (hit && hit != c->alert) {
		const double limit = hit > 0 ? c->above : c->below;
		char what[32];
		snprintf(what, sizeof what, "%s %.10g", hit > 0 ? "above" : "below",
		         limit);
		fire_alert(c, hit > 0 ? &on_above : &on_below, what, limit, 0, 0,
		           c->own_limits || !c->listed);
	}
	/* Re-arm only after a clear retreat, so hovering does not ring twice. */
	if (hit)
		c->alert = hit;
	else if ((c->alert > 0 && c->price < c->above * 0.995) ||
	         (c->alert < 0 && c->price > c->below * 1.005))
		c->alert = 0;
}

static int64_t backoff(int fails)
{
	int64_t wait = 2000LL << (fails < 5 ? fails : 5);
	if (net.retry_after > 0 && net.retry_after <= 3600 &&
	    wait < net.retry_after * 1000LL)
		wait = net.retry_after * 1000LL;
	return mono_ms() + wait;
}

/* Record the outcome of a price request and schedule the next one. */
static void settle(struct coin *c, enum result r)
{
	dirty = 1;
	if (quit)
		return;
	if (r == OK) {
		int64_t wait = interval_ms;
		if (wait < sources[c->src].min_interval)
			wait = sources[c->src].min_interval;
		c->next = mono_ms() + wait;
		c->fails = 0;
		if (!c->hist_fails)
			c->error[0] = 0;
		/* Kraken's 24h change arrives next, and the alert may quote it. */
		if (!__builtin_isnan(c->change) || c->src != SRC_KRAKEN ||
		    c->hist_fails)
			check_alert(c);
	} else if (r == E_NOTFOUND) {
		snprintf(c->error, sizeof c->error, "%s/%s was not found",
		         c->arg, currency);
		c->fails = 1;
		c->next = NEVER;
	} else {
		snprintf(c->error, sizeof c->error, "%s", last_error);
		c->next = backoff(c->fails++);
	}
}

/* Coins that are on screen or have an alert are kept up to date. */
static int wanted(const struct coin *c)
{
	return view == V_LIST || view == V_REPORT ||
	       (view == V_CHART && c == &coins[cur]) ||
	       (view == V_TOTAL && c->hold > 0) || has_alert(c) || c->fresh;
}

static int rates_wanted(void)
{
	return rates.needed && nassets && !privacy && (!line_mode || json_mode) &&
	       (view == V_LIST || view == V_TOTAL || view == V_REPORT);
}

static int price_due(const struct coin *c)
{
	if (once)
		return !c->updated && !c->fails;
	return c->next != NEVER && mono_ms() + DUE_SLACK >= c->next;
}

static int history_due(const struct coin *c, int r)
{
	const struct series *s = &c->s[r];
	int64_t age = mono_ms() - s->fetched;

	if (!s->fetched)
		return 1;
	if (view == V_LIST)
		return age >= LIST_HISTORY;
	if (c->src == SRC_GECKO)
		return age >= ranges[r].refresh * 1000LL;
	/* Candles and volume also show the one in progress: update it at times. */
	if (candles || show_volume) {
		int64_t limit = s->step * 200LL; /* a fifth of its length */
		if (age >= (limit < 30000 ? 30000 : limit > 900000 ? 900000 : limit))
			return 1;
	}
	/* A new candle has started. The floor guards against clock skew. */
	return age >= 30000 && (!s->n || time(NULL) > s->v[s->n - 1].t);
}

/* Returns the range whose history should be fetched now, or -1. */
static int needed_history(const struct coin *c)
{
	const struct series *day = &c->s[R_24H];

	if (!wanted(c) || !c->updated || c->fails || mono_ms() < c->hist_next ||
	    (once && c->hist_fails))
		return -1;
	if (!line_mode) {
		if (view == V_LIST && history_due(c, R_24H))
			return R_24H;
		if (((view == V_CHART && c == &coins[cur]) || view == V_REPORT ||
		     (view == V_TOTAL && c->hold > 0)) && history_due(c, range_sel))
			return range_sel;
	}
	/* kraken_change() needs candles, but they stay useful for hours. */
	if (c->src == SRC_KRAKEN &&
	    (!day->fetched || mono_ms() - day->fetched > CHANGE_MAXAGE))
		return R_24H;
	return -1;
}

static void forget_source(struct coin *c)
{
	int r;
	for (r = 0; r < NRANGES; r++) {
		c->s[r].n = 0;
		c->s[r].fetched = 0;
	}
	c->src = SRC_NONE;
	c->next = 0;
}

/*
 * Make at most one round of requests. Returns 0 when there is nothing to do,
 * so the caller can react to keys between rounds.
 */
static int work(void)
{
	struct coin *list[MAX_COINS], *c;
	enum source src;
	enum result res;
	int i, n, r, due;

	for (c = coins; c < coins + ncoins; c++)
		if (wanted(c) && !c->src && price_due(c)) {
			settle(c, resolve(c));
			return 1;
		}

	/* One request covers every coin of a source. */
	for (src = SRC_BINANCE; src < NSOURCES; src++) {
		for (n = due = 0, c = coins; c < coins + ncoins; c++)
			if (c->src == src && wanted(c)) {
				list[n++] = c;
				due |= price_due(c);
			}
		if (!due)
			continue;
		res = fetch_prices(src, list, n);
		if (res == OK)
			fail("%s: no current price", sources[src].name);
		for (i = 0; i < n; i++) {
			if (res == E_NOTFOUND) /* some pair vanished: look again */
				forget_source(list[i]);
			else
				settle(list[i], list[i]->got ? OK : E_FAIL);
		}
		return 1;
	}

	if (rates_wanted() && (once ? !rates.known && !rates.fails
	                            : mono_ms() + DUE_SLACK >= rates.next)) {
		fetch_rates();
		return 1;
	}

	for (c = coins; c < coins + ncoins; c++) {
		if ((r = needed_history(c)) < 0)
			continue;
		res = c->src == SRC_GECKO ? gecko_history(c, r)
		                          : candle_history(c, r);
		dirty = 1;
		if (quit)
			return 1;
		if (res == OK) {
			c->s[r].fetched = mono_ms();
			c->hist_fails = 0;
			c->error[0] = 0;
			if (c->src == SRC_KRAKEN) {
				kraken_change(c);
				check_alert(c);
			}
		} else {
			snprintf(c->error, sizeof c->error, "%s", last_error);
			c->hist_next = backoff(c->hist_fails++);
		}
		return 1;
	}
	return 0;
}

/* Milliseconds until work() has something to do again. */
static int64_t idle_time(void)
{
	int64_t now = mono_ms(), next = now + 3600000;
	const struct coin *c;

	if (rates_wanted() && rates.next < next)
		next = rates.next;
	for (c = coins; c < coins + ncoins; c++) {
		if (!wanted(c))
			continue;
		if (c->next < next)
			next = c->next;
		if (c->hist_fails && c->hist_next > now && c->hist_next < next)
			next = c->hist_next;
	}
	return next - now;
}

/* ----------------------------------------------------------------- drawing */

/*
 * SGR codes by role; NULL is plain text. The first theme uses the 16 standard
 * colors, and mono none. The codes of the others are made from the themes that
 * all dc programs share (dckit.h).
 */
struct theme {
	const char *name;
	const char *up, *down, *title, *dim, *warn, *average, *selected, *alert;
};
static const struct theme plain = {
	"default", "32", "31", "1;36", "90", "33", "36", "7", "1;7;33"
}, mono = {
	"mono", "1", NULL, "1", "2", "1", NULL, "7", "1;7"
};
static struct theme theme = {
	"default", "32", "31", "1;36", "90", "33", "36", "7", "1;7;33"
};
static int theme_no = -1, theme_was; /* before one is being chosen */
static int color_bits = 8;
static int paint = 1; /* 0 = keep the background of the terminal */
static char ground[64]; /* codes for the background and plain text, or "" */

static void use_theme(int i)
{
	static char code[8][64];
	static const int roles[6] = {
		DK_GOOD, DK_BAD, DK_ACCENT, DK_DIM, DK_WARN, DK_ACCENT2
	};
	const struct dk_theme *t = dk_theme_get(i);
	char a[24], b[24];
	int k;

	theme_no = i < 0 || i >= dk_theme_count() ? 0 : i;
	ground[0] = 0;
	/* On paper there is only the terminal's own background. */
	if (paint && !once && color_bits > 4 && t->kind != DK_DEFAULT &&
	    t->kind != DK_TERMINAL)
		snprintf(ground, sizeof ground, ";%s;%s",
		         dk_sgr(a, sizeof a, t->c[DK_BG], 1, color_bits),
		         dk_sgr(b, sizeof b, t->c[DK_TEXT], 0, color_bits));
	if (t->kind == DK_MONO || t->kind == DK_DEFAULT ||
	    t->kind == DK_TERMINAL || color_bits <= 4) {
		theme = t->kind == DK_MONO ? mono : plain;
		theme.name = t->name;
		return;
	}
	for (k = 0; k < 6; k++)
		snprintf(code[k], sizeof code[k], "%s%s", k == 2 ? "1;" : "",
		         dk_sgr(a, sizeof a, t->c[roles[k]], 0, color_bits));
	snprintf(code[6], sizeof code[6], "%s;%s",
	         dk_sgr(a, sizeof a, t->c[DK_SEL_FG], 0, color_bits),
	         dk_sgr(b, sizeof b, t->c[DK_SEL_BG], 1, color_bits));
	snprintf(code[7], sizeof code[7], "1;%s;%s",
	         dk_sgr(a, sizeof a, t->c[DK_BG], 0, color_bits),
	         dk_sgr(b, sizeof b, t->c[DK_WARN], 1, color_bits));
	theme = (struct theme){ t->name, code[0], code[1], code[2], code[3],
	                        code[4], code[5], code[6], code[7] };
}

#define BOLD     "1"
#define UP       (theme.up)
#define DOWN     (theme.down)
#define TITLE    (theme.title)
#define DIM      (theme.dim)
#define WARN     (theme.warn)
#define AVERAGE  (theme.average)
#define SELECTED (theme.selected)
#define ALERT    (theme.alert)

static char frame[512 << 10]; /* pages are only touched when needed */
static size_t flen;
static uint64_t row_hash[MAX_ROWS];
static int rows = 24, cols = 80;
static int row, col;
static size_t row_start, row_text;
static const char *sgr;

static void emit(const char *s, size_t n)
{
	if (flen + n <= sizeof frame) {
		memcpy(frame + flen, s, n);
		flen += n;
	}
}

static void emits(const char *s)
{
	emit(s, strlen(s));
}

static void set_sgr(const char *code)
{
	if (!use_color || sgr == code)
		return;
	emits("\033[0");
	emits(ground);
	if (code) {
		/* tmux ignores a sequence of more than 64 bytes. */
		emits(ground[0] ? "m\033[" : ";");
		emits(code);
	}
	emits("m");
	sgr = code;
}

static void put(const char *code, const char *s)
{
	set_sgr(code);
	while (*s && col < cols) {
		size_t n = 1;
		while ((s[n] & 0xC0) == 0x80)
			n++;
		emit(s, n);
		s += n;
		col++;
	}
}

__attribute__((format(printf, 2, 3)))
static void putf(const char *code, const char *fmt, ...)
{
	char tmp[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	put(code, tmp);
}

static void pad_to(int c)
{
	while (col < c && col < cols)
		put(NULL, " ");
}

static void begin_row(void)
{
	row_start = flen;
	if (!once) {
		char tmp[16];
		snprintf(tmp, sizeof tmp, "\033[%dH", row + 1);
		emits(tmp);
	}
	row_text = flen;
	col = 0;
	sgr = NULL;
	if (use_color && ground[0]) {
		emits("\033[0");
		emits(ground);
		emits("m");
	}
}

/* Finish a row, dropping it again if the terminal already shows the same. */
static void end_row(void)
{
	uint64_t h = 1469598103934665603u;
	size_t i;

	set_sgr(NULL);
	if (once) {
		emits("\n");
	} else {
		if (col < cols)
			emits("\033[K");
		for (i = row_text; i < flen; i++)
			h = (h ^ (unsigned char)frame[i]) * 1099511628211u;
		if (h == row_hash[row])
			flen = row_start;
		row_hash[row] = h;
	}
	row++;
}

static void write_all(const char *p, size_t n)
{
	while (n) {
		ssize_t w = write(STDOUT_FILENO, p, n);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			quit = 1;
			return;
		}
		p += w;
		n -= (size_t)w;
	}
}

static int price_decimals(double v)
{
	int d = 4;
	if (v >= 100 || v <= 0)
		return 2;
	for (; v < 0.1 && d < 14; d++)
		v *= 10;
	return d;
}

static const char *fmt_price(char *out, size_t size, double v, int dec)
{
	char tmp[64];
	size_t n = 0, i, digits;
	snprintf(tmp, sizeof tmp, "%.*f", dec, v);
	digits = strcspn(tmp, ".");
	for (i = 0; tmp[i] && n + 2 < size; i++) {
		if (i && i < digits && (digits - i) % 3 == 0 && tmp[i - 1] != '-')
			out[n++] = ',';
		out[n++] = tmp[i];
	}
	out[n] = 0;
	return out;
}

static void put_price(const char *code, double v)
{
	char tmp[80];
	put(code, fmt_price(tmp, sizeof tmp, v, price_decimals(v)));
}

static const char *fmt_big(char *out, size_t size, double v)
{
	static const struct { double size; const char *unit; } units[] = {
		{ 1e12, "T" }, { 1e9, "B" }, { 1e6, "M" }, { 1e3, "K" }, { 1, "" },
	};
	int i = 0;
	while (i < 4 && v < units[i].size)
		i++;
	snprintf(out, size, "%.2f%s", v / units[i].size, units[i].unit);
	return out;
}

static void put_big(const char *code, double v)
{
	char tmp[64];
	put(code, fmt_big(tmp, sizeof tmp, v));
}

static void put_change(double pct)
{
	int up = pct >= 0;
	if (__builtin_isnan(pct))
		put(DIM, "--");
	else
		putf(up ? UP : DOWN, "%s %+.2f%%",
		     unicode ? (up ? "▲" : "▼") : (up ? "^" : "v"), pct);
}

static int change_width(double pct)
{
	return __builtin_isnan(pct) ? 2 : snprintf(NULL, 0, "%+.2f%%", pct) + 2;
}

static double nice_step(double raw)
{
	double p = 1, m;
	while (p * 10 <= raw)
		p *= 10;
	while (p > raw)
		p /= 10;
	m = raw / p;
	return p * (m <= 1 ? 1 : m <= 2 ? 2 : m <= 5 ? 5 : 10);
}

static void draw_time_axis(int64_t t0, int64_t t1, int w)
{
	static const int steps[] = {
		300, 600, 900, 1800, 3600, 7200, 10800, 21600, 43200, 86400,
		2 * 86400, 3 * 86400, 7 * 86400, 14 * 86400, 30 * 86400, 61 * 86400,
		91 * 86400, 182 * 86400, 365 * 86400, 730 * 86400,
	};
	int64_t span = t1 - t0, t, step;
	const char *fmt = span <= 2 * 86400 ? "%H:%M"
	                : span <= 400 * 86400LL ? "%d %b" : "%b %Y";
	time_t tt = (time_t)t1;
	struct tm tm;
	long off;
	size_t i = 0;

	localtime_r(&tt, &tm);
	off = tm.tm_gmtoff;
	while (i + 1 < sizeof steps / sizeof *steps &&
	       ((span > 2 * 86400 && steps[i] < 86400) || span / steps[i] > w / 12))
		i++;
	step = steps[i];
	for (t = ((t0 + off) / step + 1) * step - off; t <= t1; t += step) {
		char tmp[16];
		int x;
		tt = (time_t)t;
		localtime_r(&tt, &tm);
		tt += off - tm.tm_gmtoff; /* stay aligned across DST changes */
		localtime_r(&tt, &tm);
		strftime(tmp, sizeof tmp, fmt, &tm);
		x = (int)((double)(tt - t0) / (double)span * (w - 1)) -
		    (int)strlen(tmp) / 2;
		if (x < 0 || x + (int)strlen(tmp) > w || (col && x < col + 2))
			continue;
		pad_to(x);
		put(DIM, tmp);
	}
}

/* Map a value to a row of n, 0 at the top. */
static int ypos(double v, double lo, double hi, int n)
{
	int y = (int)((hi - v) / (hi - lo) * (n - 1) + 0.5);
	return y < 0 ? 0 : y >= n ? n - 1 : y;
}

/*
 * The line as drawn: the first point's open, all closes before t1, and the
 * live price at t1 in place of the candle that is still open.
 */
static struct { int64_t t; double c; } line[MAX_POINTS + 3];
static int line_len;

static void build_line(const struct coin *c, const struct series *s,
                       double *lo, double *hi)
{
	/*
	 * Round the right edge up to the candle size: the axis then stands still
	 * between candles and a price tick only redraws the rows it touches.
	 */
	const int snap = s->step < 86400 ? s->step : 86400;
	const int64_t t1 = (c->updated / snap + 1) * snap;
	int i, n = 0;

	line[n].t = s->v[0].t - s->step;
	line[n++].c = (double)s->v[0].o;
	if (line[0].t >= t1)
		line[0].t = t1 - 1;
	for (i = 0; i < s->n && s->v[i].t < t1; i++) {
		line[n].t = s->v[i].t;
		line[n++].c = s->v[i].c;
	}
	line[n].t = t1;
	line[n++].c = c->price;
	line_len = n;
	*lo = *hi = c->price;
	for (i = 0; i < n; i++) {
		if (line[i].c < *lo)
			*lo = line[i].c;
		if (line[i].c > *hi)
			*hi = line[i].c;
	}
}

/* Dots per cell: Braille patterns give 2x4, plain ASCII 1x2. */
static unsigned char cells[MAX_ROWS * MAX_COLS];

static void raster_line(double lo, double hi, int w, int h)
{
	static const unsigned char bits[2][4] = { { 0x01, 0x02, 0x04, 0x40 },
	                                          { 0x08, 0x10, 0x20, 0x80 } };
	const int sx = unicode ? 2 : 1, sy = unicode ? 4 : 2;
	const int dw = w * sx, dh = h * sy;
	const double t0 = (double)line[0].t;
	const double span = (double)line[line_len - 1].t - t0;
	int i = 0, x, y, prev = -1;

	if (hi - lo < hi * 1e-6) { /* flat */
		lo -= hi * 0.005;
		hi += hi * 0.005;
	}
	memset(cells, 0, (size_t)(w * h));
	for (x = 0; x < dw; x++) {
		double tx = t0 + span * x / (dw - 1);
		double v, a = hi, b = lo;
		int top, bottom;
		/* Include every point this column covers so spikes survive. */
		while (i < line_len && (double)line[i].t <= tx) {
			if (line[i].c < a)
				a = line[i].c;
			if (line[i].c > b)
				b = line[i].c;
			i++;
		}
		if (i == 0 || i == line_len || x == dw - 1) {
			v = line[i ? line_len - 1 : 0].c;
		} else {
			double pt = (double)line[i - 1].t, dt = (double)line[i].t - pt;
			v = line[i - 1].c + (line[i].c - line[i - 1].c) * (tx - pt) / dt;
		}
		a = v < a ? v : a;
		b = v > b ? v : b;
		top = ypos(b, lo, hi, dh);
		bottom = ypos(a, lo, hi, dh);
		if (prev >= 0 && prev < top - 1)
			top = prev + 1;
		if (prev > bottom + 1)
			bottom = prev - 1;
		for (y = top; y <= bottom; y++)
			cells[y / sy * w + x / sx] |= bits[x % sx][y % sy];
		prev = ypos(v, lo, hi, dh);
	}
}

/* What a row of the chart shows where the price does not cover it. */
enum fill { F_NONE, F_GRID, F_ABOVE, F_BELOW, F_AVERAGE, F_BASE };

static void put_empty(int x, enum fill fill)
{
	if (fill == F_ABOVE || fill == F_BELOW)
		put(WARN, unicode ? "─" : "-");
	else if (fill == F_AVERAGE || fill == F_BASE)
		put(AVERAGE, unicode ? "╌" : "-");
	else if (fill == F_GRID && x % 4 == 0)
		put(DIM, unicode ? "·" : ".");
	else
		put(NULL, " ");
}

static void put_line_row(int y, int w, const char *color, enum fill fill)
{
	int x;
	for (x = 0; x < w; x++) {
		unsigned b = cells[y * w + x];
		if (!b) {
			put_empty(x, fill);
		} else if (unicode) {
			char u[4] = { (char)0xE2, (char)(0xA0 | b >> 6),
			              (char)(0x80 | (b & 0x3F)), 0 };
			put(color, u);
		} else {
			put(color, b == 1 ? "'" : b == 2 ? "," : "|");
		}
	}
}

static void high_low(const struct coin *c, const struct series *s,
                     double *high, double *low)
{
	int i;
	*high = *low = c->price;
	for (i = 0; i < s->n; i++) {
		if (s->v[i].h > *high)
			*high = s->v[i].h;
		if (s->v[i].l < *low)
			*low = s->v[i].l;
	}
}

/*
 * Candles and volume: points are merged until there is at most one bar per
 * column. Bars are aligned to absolute time, so they do not regroup when the
 * window moves on.
 */
static struct point bars[MAX_COLS]; /* t = 0: no data */
static int nbars;
static int64_t bars_start, bar_len;

static void build_bars(const struct coin *c, const struct series *s, int w)
{
	int64_t a = s->v[0].t - s->step, b = s->v[s->n - 1].t - s->step;
	int64_t per = (b - a) / s->step / w + 1;
	struct point *last = NULL;
	int i;

	/* Samples from CoinGecko are unevenly spaced; pairs hide the gaps. */
	if (c->src == SRC_GECKO && per < 2)
		per = 2;
	while (b / (per * s->step) - a / (per * s->step) >= w)
		per++;
	bar_len = per * s->step;
	bars_start = a / bar_len * bar_len;
	nbars = (int)(b / bar_len - a / bar_len) + 1;
	memset(bars, 0, (size_t)nbars * sizeof *bars);
	for (i = 0; i < s->n; i++) {
		const struct point *p = &s->v[i];
		last = &bars[(p->t - s->step - bars_start) / bar_len];
		if (!last->t) {
			*last = *p;
			continue;
		}
		last->c = p->c;
		last->v += p->v;
		if (p->h > last->h)
			last->h = p->h;
		if (p->l < last->l)
			last->l = p->l;
	}
	/* The newest candle is still open: bring it up to the live price. */
	last->c = c->price;
	if ((float)c->price > last->h)
		last->h = (float)c->price;
	if ((float)c->price < last->l)
		last->l = (float)c->price;
}

/* The bar shown in column x of w when the axis runs from t0 to t1. */
static int bar_at(int x, int w, int64_t t0, int64_t t1)
{
	double t = (double)t0 + (double)(t1 - t0) * (x + 0.5) / w;
	double k = (t - (double)bars_start) / (double)bar_len;
	return k < 0 || k >= nbars ? -1 : (int)k;
}

/* Two half cells per row; each is empty, wick or body. */
static void put_candle_row(int y, int w, int h, double lo, double hi,
                           enum fill fill)
{
	static const char *const glyph[2][3][3] = {
		{ { " ", ",", "#" }, { "'", "|", "#" }, { "#", "#", "#" } },
		{ { " ", "╷", "╻" }, { "╵", "│", "╽" }, { "╹", "╿", "┃" } },
	};
	const int64_t t0 = bars_start, t1 = bars_start + nbars * bar_len;
	int x, first = 0;

	for (x = 0; x < w; x++) {
		int k = bar_at(x, w, t0, t1), part[2] = { 0, 0 }, i, end;
		const struct point *p;

		if (!x || k != bar_at(x - 1, w, t0, t1))
			first = x;
		for (end = x; end + 1 < w && bar_at(end + 1, w, t0, t1) == k; end++)
			;
		/* A wide bar draws its candle in the middle column. */
		if (k < 0 || !bars[k].t || x != (first + end) / 2) {
			put_empty(x, fill);
			continue;
		}
		p = &bars[k];
		for (i = 0; i < 2; i++) {
			int at = 2 * y + i;
			int open = ypos((double)p->o, lo, hi, 2 * h);
			int close = ypos(p->c, lo, hi, 2 * h);
			if (at >= (open < close ? open : close) &&
			    at <= (open < close ? close : open))
				part[i] = 2;
			else if (at >= ypos((double)p->h, lo, hi, 2 * h) &&
			         at <= ypos((double)p->l, lo, hi, 2 * h))
				part[i] = 1;
		}
		if (part[0] || part[1])
			put(p->c >= (double)p->o ? UP : DOWN,
			    glyph[unicode][part[0]][part[1]]);
		else
			put_empty(x, fill);
	}
}

/* Row y of h; the bars grow from the bottom in eighths of a cell. */
static void put_volume_row(int y, int w, int h, double max,
                           int64_t t0, int64_t t1)
{
	int x;
	for (x = 0; x < w; x++) {
		int k = bar_at(x, w, t0, t1), fill = 0;
		if (k >= 0 && bars[k].v > 0) {
			int level = (int)((double)bars[k].v / max * h * 8 + 0.5);
			fill = (level > 0 ? level : 1) - (h - 1 - y) * 8;
		}
		if (fill <= 0) {
			put(NULL, " ");
		} else if (unicode) {
			char u[4] = { (char)0xE2, (char)0x96,
			              (char)(0x80 + (fill > 8 ? 8 : fill)), 0 };
			put(DIM, u);
		} else {
			put(DIM, fill >= 8 ? "|" : fill >= 4 ? ":" : ".");
		}
	}
}

static int has_volume(const struct coin *c)
{
	return c->src != SRC_GECKO; /* it has only rolling 24h totals */
}

/* Draws h rows and the time axis below them. */
static void draw_chart(const struct coin *c, const struct series *s, int h)
{
	static const char *const marks[2][6] = { { "", "", ">", "<", "@", "=" },
	                                         { "", "", "≥", "≤", "@", "=" } };
	const struct { double v; unsigned char fill; } levels[] = {
		{ c->above, F_ABOVE }, { c->below, F_BELOW },
		{ move_limit(c, 1), F_ABOVE }, { move_limit(c, -1), F_BELOW },
		{ paid(c), F_AVERAGE }, { c->move > 0 ? c->base : 0, F_BASE },
	};
	const int nlevels = sizeof levels / sizeof *levels;
	static double label[MAX_ROWS];
	static unsigned char fill[MAX_ROWS];
	double span, bottom, top, lo, hi, step, tick, max_volume = 0;
	int64_t t0, t1;
	int i, y, w, dec, width, price_row, pair, vh = 0;
	char tmp[80];

	if (show_volume && has_volume(c) && h >= 6)
		vh = h / 5;
	h -= vh;

	build_line(c, s, &lo, &hi);
	if (candles)
		high_low(c, s, &hi, &lo);
	if (hi - lo < hi * 1e-6) {
		lo -= hi * 0.005;
		hi += hi * 0.005;
	}
	/*
	 * Make room for limits that are not too far away to squeeze the chart.
	 * The two limits of a move alert are shown together, so they may be
	 * a little further.
	 */
	bottom = lo;
	top = hi;
	span = hi - lo;
	pair = levels[2].v > 0 && levels[2].v <= top + span &&
	       levels[3].v >= bottom - span;
	for (i = 0; i < nlevels; i++) {
		const double v = levels[i].v;
		const double room = pair && (i == 2 || i == 3) ? span : span / 2;
		if (v <= 0 || v < bottom - room || v > top + room)
			continue;
		if (v < lo)
			lo = v;
		if (v > hi)
			hi = v;
	}
	step = nice_step((hi - lo) / (h / 3 > 2 ? h / 3 : 2));
	/* Leave a little slack so that a new high or low rarely rescales. */
	tick = step / 5;
	lo = (double)(int64_t)(lo / tick) * tick;
	hi = (double)((int64_t)(hi / tick) + 1) * tick;
	for (dec = 0, tick = step; tick < 0.999 && dec < 18; dec++)
		tick *= 10;
	if (dec < price_decimals(c->price))
		dec = price_decimals(c->price);
	width = (int)strlen(fmt_price(tmp, sizeof tmp, hi, dec));
	w = cols - width - 3;
	if (w < 8)
		return;

	t0 = line[0].t;
	t1 = line[line_len - 1].t;
	if (candles || vh)
		build_bars(c, s, w);
	if (candles) {
		t0 = bars_start;
		t1 = bars_start + nbars * bar_len;
	} else {
		raster_line(lo, hi, w, h);
	}
	memset(label, 0, sizeof label);
	memset(fill, 0, sizeof fill);
	for (tick = (double)(int64_t)(lo / step) * step; tick <= hi; tick += step)
		if (tick >= lo) {
			label[ypos(tick, lo, hi, h)] = tick;
			fill[ypos(tick, lo, hi, h)] = F_GRID;
		}
	for (i = nlevels - 1; i >= 0; i--) { /* limits hide the rest */
		const double v = levels[i].v;
		if (v > 0 && v >= lo && v <= hi) {
			label[ypos(v, lo, hi, h)] = v;
			fill[ypos(v, lo, hi, h)] = levels[i].fill;
		}
	}
	price_row = ypos(c->price, lo, hi, h);

	for (y = 0; y < h; y++) {
		begin_row();
		if (candles)
			put_candle_row(y, w, h, lo, hi, fill[y]);
		else
			put_line_row(y, w, c->price >= line[0].c ? UP : DOWN,
			             fill[y]);
		if (y == price_row) {
			put(NULL, " ");
			putf(beyond_limit(c) ? ALERT : SELECTED, " %*s ", width,
			     fmt_price(tmp, sizeof tmp, c->price, dec));
		} else if (fill[y] >= F_ABOVE) {
			putf(fill[y] >= F_AVERAGE ? AVERAGE : WARN, " %s%*s",
			     marks[unicode][fill[y]], width,
			     fmt_price(tmp, sizeof tmp, label[y], dec));
		} else if (label[y] > 0) {
			putf(DIM, "  %*s", width,
			     fmt_price(tmp, sizeof tmp, label[y], dec));
		}
		end_row();
	}
	for (i = 0; vh && i < nbars; i++)
		if ((double)bars[i].v > max_volume)
			max_volume = (double)bars[i].v;
	for (y = 0; y < vh; y++) {
		begin_row();
		put_volume_row(y, w, vh, max_volume, t0, t1);
		if (y == 0 && max_volume > 0)
			putf(DIM, "  %*s", width, fmt_big(tmp, sizeof tmp, max_volume));
		end_row();
	}
	begin_row();
	draw_time_axis(t0, t1, w);
	end_row();
}

static void update_size(void)
{
	struct winsize ws;
	if (!ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) && ws.ws_col && ws.ws_row) {
		rows = ws.ws_row < MAX_ROWS ? ws.ws_row : MAX_ROWS;
		cols = ws.ws_col < MAX_COLS ? ws.ws_col : MAX_COLS;
	}
	if (once) {
		rows = rows > 25 ? 24 : rows - 1;
	} else {
		memset(row_hash, 0, sizeof row_hash);
		emits("\033[0m\033[2J");
	}
}

static const char *quote_name(const struct coin *c)
{
	return c->src == SRC_BINANCE && !strcmp(currency, "USD") ? "USDT"
	                                                         : currency;
}

/* Money: two decimals, more for tiny amounts. */
static const char *fmt_value(char *out, size_t size, double v)
{
	double a = v < 0 ? -v : v;
	return fmt_price(out, size, v, a >= 1 || a <= 0 ? 2 : price_decimals(a));
}

static const char *fmt_gain(char *out, size_t size, double v)
{
	if (__builtin_isnan(v)) {
		snprintf(out, size, "--");
	} else {
		out[0] = v < 0 ? '-' : '+';
		fmt_value(out + 1, size - 1, v < 0 ? -v : v);
	}
	return out;
}

/* How much the value of the holding has changed in 24 hours. */
static double holding_gain(const struct coin *c)
{
	double value = c->hold * c->price;
	return c->change > -100 ? value - value / (1 + c->change / 100)
	                        : __builtin_nan("");
}

/* Profit or loss with its percentage of the cost, e.g. "-57.75 -27.5%". */
static const char *fmt_profit(char *out, size_t size, double value, double cost)
{
	size_t n;
	fmt_gain(out, size, value - cost);
	n = strlen(out);
	snprintf(out + n, size - n, " %+.1f%%", (value / cost - 1) * 100);
	return out;
}

static const char *gain_color(double v)
{
	return __builtin_isnan(v) ? DIM : v < 0 ? DOWN : UP;
}

static int text_width(const char *s)
{
	int n = 0;
	for (; *s; s++)
		n += (*s & 0xC0) != 0x80;
	return n;
}

/* How much is told about a move alert besides its size. */
enum detail { D_NONE, D_LIMITS, D_BASE };

/* The limits of a coin, or "". A custom command is marked with custom. */
static const char *fmt_alerts(char *out, size_t size, const struct coin *c,
                              const char *above, const char *below,
                              const char *move, const char *custom,
                              enum detail detail)
{
	const double up = move_limit(c, 1), down = move_limit(c, -1);
	char limits[80] = "";
	int n = 0;
	*out = 0;
	if (up > 0 && detail == D_BASE)
		snprintf(limits, sizeof limits, " from %.*f: %.*f / %.*f",
		         price_decimals(c->base), c->base, price_decimals(down), down,
		         price_decimals(up), up);
	else if (up > 0 && detail == D_LIMITS)
		snprintf(limits, sizeof limits, " %.*f-%.*f", price_decimals(down),
		         down, price_decimals(up), up);
	if (c->above > 0)
		n = snprintf(out, size, "%s%.10g%s", above, c->above,
		             on_above.argv[0] ? custom : "");
	if (c->below > 0)
		n += snprintf(out + n, size - (size_t)n, "%s%s%.10g%s", n ? " " : "",
		              below, c->below, on_below.argv[0] ? custom : "");
	if (c->move > 0)
		snprintf(out + n, size - (size_t)n, "%s%s%.4g%%%s%s", n ? " " : "",
		         move, c->move, limits, on_move.argv[0] ? custom : "");
	return out;
}

/* As shown in the list, e.g. ">=0.035* <=0.025*" with real symbols. */
static const char *short_alerts(char *out, size_t size, const struct coin *c,
                                enum detail detail)
{
	return fmt_alerts(out, size, c, unicode ? "≥" : ">",
	                  unicode ? "≤" : "<", unicode ? "±" : "", "*", detail);
}

static int order[MAX_COINS]; /* indexes of the coins as they are shown */

static double sort_value(const struct coin *c)
{
	const double v = sort_by == S_CHANGE ? c->change : c->hold * c->price;
	return !c->updated || __builtin_isnan(v) ? -1e300 : v;
}

static void update_order(void)
{
	/* The order by value would tell which holdings are the largest. */
	const int by = privacy && sort_by == S_VALUE ? S_CONFIG : (int)sort_by;
	int i, j;
	for (i = 0; i < ncoins; i++) { /* insertion sort: few coins, stable */
		const struct coin *c = &coins[i];
		for (j = i; j > 0 && by != S_CONFIG; j--) {
			const struct coin *o = &coins[order[j - 1]];
			if (by == S_NAME ? strcmp(o->sym, c->sym) <= 0
			                 : sort_value(o) >= sort_value(c))
				break;
			order[j] = order[j - 1];
		}
		order[j] = i;
	}
}

static int shown_at(int coin)
{
	int i;
	for (i = 0; i + 1 < ncoins && order[i] != coin; i++)
		;
	return i;
}

static void draw_header(const struct coin *c)
{
	char right[48], stamp[12];
	int i, n;

	if (ncoins > 1) {
		begin_row();
		for (i = 0; i < ncoins; i++)
			putf(order[i] == cur ? SELECTED
			     : beyond_limit(&coins[order[i]]) ? WARN : DIM,
			     " %s ", coins[order[i]].sym);
		end_row();
	}

	begin_row();
	if (!c->updated) {
		putf(TITLE, " %s", c->sym);
		end_row();
		return;
	}
	putf(TITLE, " %s/%s", c->sym, quote_name(c));
	put(NULL, "  ");
	put_price(beyond_limit(c) ? ALERT : BOLD, c->price);
	put(NULL, "  ");
	put_change(c->change);
	put(DIM, " 24h");
	n = snprintf(right, sizeof right, "%s %s", sources[c->src].name,
	             clock_text(c->updated, stamp, sizeof stamp));
	if (col + n + 3 <= cols) {
		pad_to(cols - n - 1);
		put(DIM, right);
	}
	end_row();

	if (rows < 10)
		return;
	begin_row();
	put(DIM, " High ");
	put_price(NULL, c->high);
	put(DIM, "  Low ");
	put_price(NULL, c->low);
	put(DIM, "  Vol ");
	put_big(NULL, c->volume);
	if (c->mcap > 0) {
		put(DIM, "  Cap ");
		put_big(NULL, c->mcap);
	}
	if (c->name[0] && col + (int)strlen(c->name) + 3 <= cols) {
		pad_to(cols - (int)strlen(c->name) - 1);
		put(DIM, c->name);
	}
	end_row();
	if (owned(c) > 0) {
		char tmp[80];
		const double gain = holding_gain(c);
		begin_row();
		putf(DIM, " Holding ");
		putf(NULL, "%.10g", owned(c));
		put(DIM, " = ");
		put(BOLD, fmt_value(tmp, sizeof tmp, owned(c) * c->price));
		putf(NULL, " %s  ", quote_name(c));
		put(gain_color(gain), fmt_gain(tmp, sizeof tmp, gain));
		put(DIM, " 24h");
		if (paid(c) > 0) {
			put(DIM, "  Avg ");
			putf(NULL, "%.10g", paid(c));
			put(DIM, "  P/L ");
			put(gain_color(c->price - paid(c)),
			    fmt_profit(tmp, sizeof tmp, owned(c) * c->price,
			               owned(c) * paid(c)));
		}
	}
	if (has_alert(c)) {
		char tmp[200];
		enum detail d = D_BASE + 1;
		do
			fmt_alerts(tmp, sizeof tmp, c, " above ", " below ", " move ",
			           " (custom)", --d);
		while (d > D_NONE && text_width(tmp) + 6 > cols);
		/* Share the row with the holding when there is room. */
		if (owned(c) > 0 && col + 9 + text_width(tmp) <= cols) {
			put(NULL, "  ");
		} else {
			if (owned(c) > 0)
				end_row();
			begin_row();
		}
		put(DIM, " Alert");
		put(NULL, tmp);
	}
	if (owned(c) > 0 || has_alert(c))
		end_row();
	if (rows >= 16) {
		begin_row();
		end_row();
	}
}

static void draw_ranges(const struct coin *c, const struct series *s)
{
	int i;

	begin_row();
	for (i = 0; i < NRANGES; i++)
		putf(i == range_sel ? SELECTED : DIM, " %s ", ranges[i].name);
	if (c->updated && show_volume && !has_volume(c))
		put(DIM, "  no volume data");
	/* The 24h figures are already in the header. */
	if (c->updated && s->n && range_sel != R_24H) {
		double hi, lo;
		high_low(c, s, &hi, &lo);
		put(NULL, "  ");
		put_change((c->price / (double)s->v[0].o - 1) * 100);
		if (col + 34 <= cols) {
			put(DIM, "  High ");
			put_price(NULL, hi);
			put(DIM, "  Low ");
			put_price(NULL, lo);
		}
	}
	end_row();
}

static int alerts_shown; /* did the list have room for the limits? */

/* Why an asset has no value yet, or NULL. */
static const char *asset_problem(const struct asset *a, char *out, size_t size)
{
	if (asset_price(a) > 0)
		return NULL;
	if (!rates.known)
		snprintf(out, size, "%s", rates.error[0] ? rates.error : "...");
	else if (a->cash)
		snprintf(out, size, "not a known currency, it needs price=");
	else
		snprintf(out, size, "no exchange rate for %s", a->price.code);
	return out;
}

/* One block of rows per coin; taller terminals get taller sparklines. */
/* An amount owned; millions and more are short, "~" if that rounds them. */
static const char *fmt_amount(char *out, size_t size, double v)
{
	static const char units[] = "MBT";
	double unit = 1e6, shown;
	int i = 0;

	if (v < unit) {
		snprintf(out, size, "%.10g", v);
		return out;
	}
	for (;; i++, unit *= 1e3) {
		snprintf(out, size, "%.1f", v / unit);
		shown = strtod(out, NULL);
		if (shown < 1000 || !units[i + 1])
			break;
	}
	snprintf(out, size, "%s%.10g%c",
	         __builtin_fabs(shown * unit - v) > v * 1e-9 ? "~" : "", shown,
	         units[i]);
	return out;
}

/* How much of an asset is owned, and what one is worth if with_price. */
static const char *asset_note(char *text, size_t size, const struct asset *a,
                              int with_price)
{
	char amount[32];
	const int n = snprintf(text, size, "%s owned",
	                       fmt_amount(amount, sizeof amount, a->hold));
	if (with_price && !a->cash)
		snprintf(text + n, size - (size_t)n, ", %.10g %s each", a->price.v,
		         a->price.code);
	return text;
}

static void draw_list(int last)
{
	int i, y, first, fit, height, spark, w, left;
	int pair_w = 4, price_w = 5, value_w = 0, gain_w = 0, vol_w = 0;
	int alert_w = 0, limits_w = 0, profit_w = 0, gap;
	int note = 2; /* text after an asset: 2 = all, 1 = amount, 0 = none */
	enum detail detail = D_NONE;
	int held = 0, missing = 0, lines = privacy ? 0 : nassets;
	double total = 0, gain = 0;
	double cost = 0, worth = 0; /* only coins with a purchase price */
	int64_t newest = 0;
	char tmp[80];
#define WIDEN(var, text) do { \
		int n_ = text_width(text); \
		if (n_ > var) \
			var = n_; \
	} while (0)

	for (i = 0; i < ncoins; i++) {
		const struct coin *c = &coins[i];
		snprintf(tmp, sizeof tmp, "%s/%s", c->sym, quote_name(c));
		WIDEN(pair_w, tmp);
		WIDEN(alert_w, short_alerts(tmp, sizeof tmp, c, D_NONE));
		WIDEN(limits_w, short_alerts(tmp, sizeof tmp, c, D_LIMITS));
		held += owned(c) > 0;
		if (!c->updated) {
			missing += owned(c) > 0;
			continue;
		}
		WIDEN(price_w, fmt_price(tmp, sizeof tmp, c->price,
		                         price_decimals(c->price)));
		if (c->updated > newest)
			newest = c->updated;
		if (owned(c) > 0) {
			total += owned(c) * c->price;
			gain += holding_gain(c); /* unknown if any part is */
			WIDEN(value_w, fmt_value(tmp, sizeof tmp, owned(c) * c->price));
			WIDEN(gain_w, fmt_gain(tmp, sizeof tmp, holding_gain(c)));
			if (paid(c) > 0) {
				cost += owned(c) * paid(c);
				worth += owned(c) * c->price;
				WIDEN(profit_w, fmt_profit(tmp, sizeof tmp,
				                           owned(c) * c->price,
				                           owned(c) * paid(c)));
			}
		}
	}
	for (i = 0; i < lines; i++) {
		const struct asset *a = &assets[i];
		const double price = asset_price(a), value = asset_value(a);
		held++;
		WIDEN(pair_w, a->name);
		if (price <= 0) {
			missing++;
			continue;
		}
		WIDEN(price_w, fmt_price(tmp, sizeof tmp, price,
		                         price_decimals(price)));
		total += value;
		if (asset_cost(a) > 0) {
			cost += asset_cost(a);
			worth += value;
			WIDEN(profit_w, fmt_profit(tmp, sizeof tmp, value,
			                           asset_cost(a)));
		}
	}
	if (held) {
		WIDEN(value_w, "VALUE");
		WIDEN(value_w, fmt_value(tmp, sizeof tmp, total));
		WIDEN(gain_w, "24H +/-");
		WIDEN(gain_w, fmt_gain(tmp, sizeof tmp, gain));
		value_w += 2;
		gain_w += 2;
	}
	if (cost > 0) {
		WIDEN(profit_w, fmt_profit(tmp, sizeof tmp, worth, cost));
		profit_w += 2;
	}
	if (alert_w) {
		WIDEN(alert_w, "ALERTS");
		alert_w += 2;
		limits_w += 2;
	}
#undef WIDEN

	/* Drop the least important columns when they do not fit. */
	left = cols - pair_w - price_w - 15;
	if (value_w > left)
		value_w = profit_w = gain_w = 0;
	left -= value_w;
	if (profit_w > left)
		profit_w = 0;
	left -= profit_w;
	if (limits_w > alert_w && limits_w + gain_w + 20 <= left) {
		alert_w = limits_w; /* there is room for the sparkline as well */
		detail = D_LIMITS;
	}
	if (alert_w > left)
		alert_w = 0;
	left -= alert_w;
	if (gain_w > left)
		gain_w = 0;
	left -= gain_w;
	alerts_shown = alert_w > 0;
	if (left >= 9 + 3 + 16)
		vol_w = 9;
	left -= vol_w;
	w = left - 4 > 60 ? 60 : left - 4;

	begin_row();
	putf(DIM, " %-*s  %*s  %10s", pair_w, "COIN", price_w, "PRICE", "24H");
	if (value_w)
		putf(DIM, "%*s", value_w, "VALUE");
	if (profit_w)
		putf(DIM, "%*s", profit_w, "P/L");
	if (gain_w)
		putf(DIM, "%*s", gain_w, "24H +/-");
	if (alert_w)
		putf(DIM, "%*s", alert_w, "ALERTS");
	if (vol_w)
		putf(DIM, "%*s", vol_w, "VOLUME");
	if (w >= 8)
		putf(DIM, "   %.*s", w, "LAST 24 HOURS");
	if (newest && col + 11 <= cols) {
		pad_to(cols - 9);
		put(DIM, clock_text(newest, tmp, sizeof tmp));
	}
	end_row();

	if (held && last - row > 1)
		last--; /* for the total */
	else
		held = 0;
	if (lines > last - row - ncoins)
		lines = last - row > ncoins; /* one for all of them, or none */
	last -= lines;
	height = (last - row) / ncoins;
	height = height < 1 ? 1 : height > 3 ? 3 : height;
	/* An empty row above the total, unless the coins need it. */
	gap = held && lines && last - row > height * ncoins;
	last -= gap;
	spark = height > 1 ? height - 1 : 1; /* the rest is spacing */
	fit = (last - row) / height;
	i = shown_at(cur);
	first = i >= fit ? i - fit + 1 : 0;
	for (i = first; i < ncoins && i - first < fit; i++) {
		const struct coin *c = &coins[order[i]];
		const struct series *s = &c->s[R_24H];
		const int plot = c->updated && s->n && w >= 8;
		double lo, hi;

		if (plot) {
			build_line(c, s, &lo, &hi);
			raster_line(lo, hi, w, spark);
		}
		for (y = 0; y < height; y++) {
			begin_row();
			if (y == 0) {
				put(NULL, " ");
				snprintf(tmp, sizeof tmp, "%s/%s", c->sym, quote_name(c));
				putf(order[i] == cur && !once ? SELECTED : TITLE, "%-*s", pair_w, tmp);
				put(NULL, "  ");
			}
			if (y == 0 && c->updated) {
				const int own = owned(c) > 0;
				const double g = own ? holding_gain(c) : 0;
				fmt_price(tmp, sizeof tmp, c->price,
				          price_decimals(c->price));
				pad_to(col + price_w - (int)strlen(tmp));
				put(beyond_limit(c) ? ALERT : BOLD, tmp);
				pad_to(col + 12 - change_width(c->change));
				put_change(c->change);
				if (value_w)
					putf(NULL, "%*s", value_w, !own ? "" :
					     fmt_value(tmp, sizeof tmp, owned(c) * c->price));
				if (profit_w)
					putf(gain_color(c->price - paid(c)), "%*s", profit_w,
					     !own || paid(c) <= 0 ? "" :
					     fmt_profit(tmp, sizeof tmp, owned(c) * c->price,
					                owned(c) * paid(c)));
				if (gain_w)
					putf(gain_color(g), "%*s", gain_w, !own ? "" :
					     fmt_gain(tmp, sizeof tmp, g));
				if (alert_w) {
					short_alerts(tmp, sizeof tmp, c, detail);
					pad_to(col + alert_w - text_width(tmp));
					put(NULL, tmp);
				}
				if (vol_w)
					putf(NULL, "%*s", vol_w,
					     fmt_big(tmp, sizeof tmp, c->volume));
			} else if (y == 0) {
				put(c->error[0] ? WARN : DIM,
				    c->error[0] ? c->error : "...");
			}
			if (plot && y < spark) {
				pad_to(cols - left + 2);
				put_line_row(y, w, c->price >= line[0].c ? UP : DOWN,
				             F_NONE);
			}
			end_row();
		}
	}
	for (i = 0; i < lines && note; i++) /* the same for each of them */
		while (note && text_width(asset_note(tmp, sizeof tmp, &assets[i],
		                                     note == 2)) > w)
			note--;
	for (i = 0; i < lines; i++) {
		const int all = lines < nassets;
		const struct asset *a = &assets[i];
		double price = asset_price(a), value = asset_value(a);
		double paid_for = asset_cost(a), worth_now = value;
		const char *problem = asset_problem(a, tmp, sizeof tmp);
		int k;

		for (k = 1; all && k < nassets; k++) {
			value += asset_value(&assets[k]);
			if (paid_for <= 0)
				worth_now = 0;
			if (asset_cost(&assets[k]) > 0)
				worth_now += asset_value(&assets[k]);
			paid_for += asset_cost(&assets[k]);
		}
		begin_row();
		put(NULL, " ");
		putf(TITLE, "%-*s", pair_w, all ? "+" : a->name);
		put(NULL, "  ");
		if (!all && problem) {
			put(rates.known || rates.error[0] ? WARN : DIM, problem);
			end_row();
			continue;
		}
		if (all)
			snprintf(tmp, sizeof tmp, "%d more", nassets);
		else
			fmt_price(tmp, sizeof tmp, price, price_decimals(price));
		pad_to(col + price_w - (int)strlen(tmp));
		put(all ? DIM : BOLD, tmp);
		pad_to(col + 12);
		if (value_w)
			putf(NULL, "%*s", value_w, fmt_value(tmp, sizeof tmp, value));
		if (profit_w)
			putf(gain_color(worth_now - paid_for), "%*s", profit_w,
			     paid_for <= 0 ? "" :
			     fmt_profit(tmp, sizeof tmp, worth_now, paid_for));
		if (!all && note) {
			pad_to(cols - left + 2);
			put(DIM, asset_note(tmp, sizeof tmp, a, note == 2));
		}
		end_row();
	}
	if (gap) {
		begin_row();
		end_row();
	}
	if (held) {
		const double before = total - gain;
		begin_row();
		putf(BOLD, " %-*s", pair_w, "TOTAL");
		if (value_w) {
			const double pct = before > 0 ? gain / before * 100
			                              : __builtin_nan("");
			pad_to(pair_w + price_w + 15 - change_width(pct));
			put_change(pct);
			putf(BOLD, "%*s", value_w, fmt_value(tmp, sizeof tmp, total));
		} else {
			putf(BOLD, "  %s", fmt_value(tmp, sizeof tmp, total));
		}
		if (profit_w)
			putf(gain_color(worth - cost), "%*s", profit_w,
			     fmt_profit(tmp, sizeof tmp, worth, cost));
		if (gain_w)
			putf(gain_color(gain), "%*s", gain_w,
			     fmt_gain(tmp, sizeof tmp, gain));
		if (missing)
			put(WARN, " partial");
		end_row();
	}
}

/* The price at a time; i is where the search starts, as times only grow. */
static double price_at(const struct series *s, int *i, int64_t t)
{
	const struct point *a, *b;
	while (*i < s->n && s->v[*i].t < t)
		++*i;
	if (*i == 0 || *i == s->n)
		return s->v[*i ? s->n - 1 : 0].c;
	b = &s->v[*i];
	a = b - 1;
	return a->c + (b->c - a->c) * (double)(t - a->t) / (double)(b->t - a->t);
}

/*
 * All holdings together as if they were one coin: what the amounts owned now
 * were worth over time. It starts where every coin has a price. The assets have
 * no history, so they count at their present value all the time.
 */
static struct coin total;
static char no_history[60]; /* coins that are not in the chart */

static void build_total(void)
{
	static struct point points[MAX_POINTS];
	struct series *out = &total.s[range_sel];
	int64_t start = 0, end = 0, count;
	int at[MAX_COINS] = { 0 }, i, k, step = 1, all_paid = 1;
	const double flat = assets_value();
	double gain = 0, cost = 0, before;
	int held = 0;

	total = (struct coin){ .sym = "TOTAL", .price = flat };
	for (i = 0; i < nassets; i++) {
		const struct asset *a = &assets[i];
		const double paid_for = asset_cost(a);
		/* Money costs what it is worth. */
		cost += paid_for <= 0 && a->cash ? asset_value(a) : paid_for;
		all_paid &= paid_for > 0 || a->cash;
	}
	no_history[0] = 0;
	for (i = 0; i < ncoins; i++) {
		const struct coin *c = &coins[i];
		const struct series *s = &c->s[range_sel];
		if (c->hold <= 0)
			continue;
		held++;
		if (c->updated) {
			total.price += c->hold * c->price;
			gain += holding_gain(c);
			cost += c->hold * c->avg;
			all_paid &= c->avg > 0;
			if (c->updated > total.updated)
				total.updated = c->updated;
		}
		if (!c->updated || !s->n) {
			const size_t n = strlen(no_history);
			snprintf(no_history + n, sizeof no_history - n, " %s", c->sym);
			continue;
		}
		if (s->v[0].t > start)
			start = s->v[0].t;
		if (s->v[s->n - 1].t > end)
			end = s->v[s->n - 1].t;
		if (s->step > step)
			step = s->step;
	}
	if (!held && flat > 0)
		total.updated = time(NULL);
	before = total.price - gain;
	total.change = before > 0 ? gain / before * 100 : __builtin_nan("");
	if (!end || no_history[0])
		return;
	if (all_paid)
		total.avg = cost;
	if (end < start)
		end = start;
	while ((count = (end - start) / step + 1) > MAX_POINTS)
		step *= 2;
	out->v = points;
	out->step = step;
	out->n = (int)count;
	for (k = 0; k < out->n; k++) {
		struct point *p = &points[k];
		*p = (struct point){ .t = end - (count - 1 - k) * step,
		                     .c = (float)flat };
		for (i = 0; i < ncoins; i++)
			if (coins[i].hold > 0)
				p->c += coins[i].hold *
				        price_at(&coins[i].s[range_sel], &at[i], p->t);
		p->o = p->h = p->l = (float)p->c;
	}
}

/* The share of each coin and asset, the largest first. */
static void draw_shares(void)
{
	double value[MAX_COINS + MAX_ASSETS];
	int i, best;

	for (i = 0; i < ncoins; i++)
		value[i] = coins[i].updated ? coins[i].hold * coins[i].price : 0;
	for (i = 0; i < nassets; i++)
		value[ncoins + i] = asset_value(&assets[i]);
	begin_row();
	for (;;) {
		for (best = i = 0; i < ncoins + nassets; i++)
			if (value[i] > value[best])
				best = i;
		if (value[best] <= 0)
			break;
		putf(DIM, " %s ", best < ncoins ? coins[best].sym
		                                : assets[best - ncoins].name);
		putf(NULL, "%.1f%% ", value[best] / total.price * 100);
		value[best] = 0;
	}
	end_row();
}

static void draw_total(int last)
{
	const struct series *s = &total.s[range_sel];
	const int was_candles = candles, had_volume = show_volume;
	double gain, cost = 0, worth = 0;
	const char *quote = NULL;
	int i, h, unpaid = 0;
	char tmp[80];

	build_total();
	gain = total.change > -100
	       ? total.price - total.price / (1 + total.change / 100)
	       : __builtin_nan("");
	for (i = 0; i < ncoins; i++) {
		const struct coin *c = &coins[i];
		if (c->hold <= 0)
			continue;
		quote = !quote || !strcmp(quote, quote_name(c)) ? quote_name(c)
		                                                : currency;
		unpaid |= c->avg <= 0;
		if (c->updated && c->avg > 0) {
			cost += c->hold * c->avg;
			worth += c->hold * c->price;
		}
	}
	for (i = 0; i < nassets; i++) {
		const double paid_for = asset_cost(&assets[i]);
		unpaid |= paid_for <= 0 && !assets[i].cash;
		if (paid_for > 0) {
			cost += paid_for;
			worth += asset_value(&assets[i]);
		}
	}
	begin_row();
	put(TITLE, " Portfolio");
	if (total.updated) {
		putf(BOLD, "  %s", fmt_value(tmp, sizeof tmp, total.price));
		putf(NULL, " %s  ", quote ? quote : currency);
		put_change(total.change);
		put(DIM, " 24h  ");
		put(gain_color(gain), fmt_gain(tmp, sizeof tmp, gain));
		if (assets_partial())
			put(WARN, "  partial");
		if (col + 11 <= cols) {
			pad_to(cols - 9);
			put(DIM, clock_text(total.updated, tmp, sizeof tmp));
		}
	}
	end_row();
	if (cost > 0 && row < last) {
		begin_row();
		put(DIM, " Paid ");
		put(NULL, fmt_value(tmp, sizeof tmp, cost));
		put(DIM, "  P/L ");
		put(gain_color(worth - cost), fmt_profit(tmp, sizeof tmp, worth, cost));
		if (unpaid)
			put(DIM, "  of those with an average price");
		end_row();
	}
	if (row < last)
		draw_shares();
	if (rows >= 16 && row < last) {
		begin_row();
		end_row();
	}
	candles = show_volume = 0; /* they make no sense for a sum */
	if (row < last)
		draw_ranges(&total, s);
	h = last - row - 1;
	if (h >= 3 && s->n && total.updated) {
		draw_chart(&total, s, h);
	} else if (row < last && no_history[0]) {
		begin_row();
		putf(DIM, " Waiting for%s", no_history);
		end_row();
	} else if (row < last && !quote) {
		begin_row();
		put(DIM, " The chart needs a coin with hold=");
		end_row();
	}
	candles = was_candles;
	show_volume = had_volume;
}

static void put_entry(const struct entry *e)
{
	const time_t t = (time_t)e->t;
	char stamp[32];
	struct tm tm;

	if (!localtime_r(&t, &tm))
		return;
	strftime(stamp, sizeof stamp, "%d %b %H:%M:%S", &tm);
	begin_row();
	putf(DIM, " %s  ", stamp);
	putf(TITLE, "%-8s", e->sym);
	putf(*e->what == '-' || *e->what == 'b' ? DOWN : UP, " %-24s", e->what);
	putf(NULL, " %.*f %s", price_decimals(e->price), e->price, e->quote);
	if (e->quiet)
		put(DIM, "  quiet hours");
	end_row();
}

/* The coins that have past alerts, by name. */
static struct { char sym[16]; int n; } alert_coins[64];
static int nalert_coins;

static void find_alert_coins(void)
{
	const int max = sizeof alert_coins / sizeof *alert_coins;
	const char *p, *end;
	struct entry e;
	int i, diff = 1;

	load_history();
	nalert_coins = 0;
	for (p = history; (end = strchr(p, '\n')); p = end + 1) {
		if (!parse_entry(p, &e))
			continue;
		for (i = 0; i < nalert_coins; i++) {
			diff = strcmp(alert_coins[i].sym, e.sym);
			if (diff >= 0)
				break;
		}
		if (i == nalert_coins || diff) {
			if (nalert_coins == max)
				continue;
			memmove(&alert_coins[i + 1], &alert_coins[i],
			        (size_t)(nalert_coins - i) * sizeof *alert_coins);
			strcpy(alert_coins[i].sym, e.sym);
			alert_coins[i].n = 0;
			nalert_coins++;
		}
		alert_coins[i].n++;
	}
}

/* Position of the filter: 0 = all, 1 = the first of alert_coins. */
static int filter_at(void)
{
	int i;
	for (i = nalert_coins; i > 0; i--)
		if (!strcmp(alert_coins[i - 1].sym, only_coin))
			break;
	return i;
}

/* The filter, as much of it as fits in w columns. */
static void draw_filter(int at, int w)
{
	const int end = col + w;
	int i, first = at, used = 0;

	for (i = at; i >= 0; i--) { /* the chosen one is always shown */
		used += (i ? text_width(alert_coins[i - 1].sym) : 3) + 2;
		if (used > w)
			break;
		first = i;
	}
	for (i = first; i <= nalert_coins; i++) {
		const char *name = i ? alert_coins[i - 1].sym : "all";
		if (col + text_width(name) + 2 > end)
			break;
		putf(i == at ? SELECTED : DIM, " %s ", name);
	}
}

/* Past alerts, the newest first. */
static void draw_alerts(int last)
{
	const int room = last - row - 1;
	const char *p;
	char count[48];
	struct entry e;
	int i, at, n = 0, skip;

	find_alert_coins();
	at = filter_at();
	if (!at)
		only_coin[0] = 0; /* its alerts may be gone */
	for (i = 0; i < nalert_coins; i++)
		if (!at || i == at - 1)
			n += alert_coins[i].n;
	if (scrolled > n - 1)
		scrolled = n ? n - 1 : 0;
	begin_row();
	put(TITLE, " Alerts");
	if (n)
		snprintf(count, sizeof count, "  %d-%d of %d", scrolled + 1,
		         scrolled + room < n ? scrolled + room : n, n);
	else
		strcpy(count, "  none so far");
	if (nalert_coins > 1) {
		put(NULL, "  ");
		draw_filter(at, cols - col - text_width(count));
	}
	put(DIM, count);
	end_row();
	skip = scrolled;
	p = history + strlen(history);
	while (p > history && row < last) {
		const char *const end = p;

		for (p--; p > history && p[-1] != '\n'; p--)
			;
		if (end[-1] != '\n' || !parse_entry(p, &e) ||
		    (at && strcmp(e.sym, only_coin)) || skip-- > 0)
			continue;
		put_entry(&e);
	}
}

/* ------------------------------------------------------------------ report */

/* Seconds in the range, 0 = all there is. */
static int64_t range_seconds(int r)
{
	return r == R_ALL ? 0 : (int64_t)ranges[r].step * ranges[r].limit;
}

/* Percent since the start of the range; NaN = not known yet. */
static double period_change(const struct coin *c, int r)
{
	const struct series *s = &c->s[r];
	if (!c->updated)
		return __builtin_nan("");
	if (r == R_24H && !__builtin_isnan(c->change))
		return c->change; /* the same as in the list */
	if (!s->n || s->v[0].o <= 0)
		return __builtin_nan("");
	return (c->price / (double)s->v[0].o - 1) * 100;
}

static double period_volume(const struct coin *c, int r)
{
	const struct series *s = &c->s[r];
	double sum = 0;
	int i;
	if (!has_volume(c))
		return 0;
	if (r == R_24H && c->volume > 0)
		return c->volume;
	for (i = 0; i < s->n; i++)
		sum += (double)s->v[i].v;
	return sum;
}

/* How much the value of the holding has changed in the range. */
static double period_gain(const struct coin *c, int r)
{
	const double value = c->hold * c->price, pct = period_change(c, r);
	return pct > -100 ? value - value / (1 + pct / 100) : __builtin_nan("");
}

static const char *period_name(int r)
{
	static const char *const names[NRANGES] = {
		"the last hour", "the last 24 hours", "the last 7 days",
		"the last 30 days", "the last 90 days", "the last year",
		"all the history there is",
	};
	return names[r];
}

static void draw_report_total(void)
{
	const struct series *s = &total.s[range_sel];
	const char *quote = NULL;
	double gain = 0, value = assets_value(), hi, lo;
	int i, known = 1;
	char tmp[80];

	for (i = 0; i < ncoins; i++) {
		const struct coin *c = &coins[i];
		if (c->hold <= 0)
			continue;
		quote = !quote || !strcmp(quote, quote_name(c)) ? quote_name(c)
		                                                : currency;
		known &= !__builtin_isnan(period_gain(c, range_sel));
		if (c->updated) {
			value += c->hold * c->price;
			gain += period_gain(c, range_sel);
		}
	}
	begin_row();
	put(TITLE, " Portfolio");
	putf(BOLD, "  %s", fmt_value(tmp, sizeof tmp, value));
	putf(NULL, " %s", quote ? quote : currency);
	if (known && value - gain > 0) {
		put(NULL, "  ");
		put_change(gain / (value - gain) * 100);
		put(NULL, "  ");
		put(gain_color(gain), fmt_gain(tmp, sizeof tmp, gain));
		put(DIM, "  from ");
		put(NULL, fmt_value(tmp, sizeof tmp, value - gain));
	} else {
		put(DIM, "  waiting for prices");
	}
	if (assets_partial())
		put(WARN, "  partial");
	build_total();
	if (known && s->n && !no_history[0] && col + 40 <= cols) {
		hi = lo = total.price;
		for (i = 0; i < s->n; i++) {
			if (s->v[i].c > hi)
				hi = s->v[i].c;
			if (s->v[i].c < lo)
				lo = s->v[i].c;
		}
		put(DIM, "  High ");
		put(NULL, fmt_value(tmp, sizeof tmp, hi));
		put(DIM, "  Low ");
		put(NULL, fmt_value(tmp, sizeof tmp, lo));
	}
	end_row();
}

/* Alerts in the range, the newest first; returns how many there were. */
static int count_alerts(int64_t since)
{
	const char *p;
	struct entry e;
	int n = 0;
	for (p = history; *p; p = strchr(p, '\n') + 1) {
		if (!strchr(p, '\n'))
			break;
		n += parse_entry(p, &e) && e.t >= since;
	}
	return n;
}

static void draw_report(int last)
{
	int sorted[MAX_COINS], i, k, n = 0, held = 0, alerts;
	int pair_w = 4, price_w = 3, from_w = 4, hi_w = 4, lo_w = 4, vol_w = 0;
	int gain_w = 0, chg_w = 6, left;
	const int64_t span = range_seconds(range_sel);
	const int64_t since = span ? (int64_t)time(NULL) - span : 0;
	char tmp[80];
	const char *p;
#define WIDEN(var, text) do { \
		int n_ = text_width(text); \
		if (n_ > var) \
			var = n_; \
	} while (0)

	/* The best first; those without a change yet at the end. */
	for (i = 0; i < ncoins; i++) {
		const double pct = period_change(&coins[order[i]], range_sel);
		for (k = n; k > 0; k--) {
			const double other = period_change(&coins[sorted[k - 1]],
			                                   range_sel);
			if (__builtin_isnan(pct) ||
			    (!__builtin_isnan(other) && other >= pct))
				break;
			sorted[k] = sorted[k - 1];
		}
		sorted[k] = order[i];
		n++;
	}
	for (i = 0; i < ncoins; i++) {
		const struct coin *c = &coins[i];
		const int dec = price_decimals(c->price);
		double hi, lo, pct = period_change(c, range_sel);
		snprintf(tmp, sizeof tmp, "%s/%s", c->sym, quote_name(c));
		WIDEN(pair_w, tmp);
		if (!c->updated)
			continue;
		WIDEN(price_w, fmt_price(tmp, sizeof tmp, c->price, dec));
		if (change_width(pct) > chg_w)
			chg_w = change_width(pct);
		if (!__builtin_isnan(pct))
			WIDEN(from_w, fmt_price(tmp, sizeof tmp,
			                        c->price / (1 + pct / 100), dec));
		high_low(c, &c->s[range_sel], &hi, &lo);
		WIDEN(hi_w, fmt_price(tmp, sizeof tmp, hi, dec));
		WIDEN(lo_w, fmt_price(tmp, sizeof tmp, lo, dec));
		if (period_volume(c, range_sel) > 0)
			vol_w = 8;
		if (owned(c) > 0) {
			held = 1;
			WIDEN(gain_w, fmt_gain(tmp, sizeof tmp,
			                       period_gain(c, range_sel)));
		}
	}
#undef WIDEN
	if (held && gain_w < 3)
		gain_w = 3;
	/* Drop the least important columns when they do not fit. */
	left = cols - 1 - pair_w - 2 - chg_w - (price_w + 2);
	gain_w = held && gain_w + 2 <= left ? gain_w + 2 : 0;
	left -= gain_w;
	hi_w = hi_w + 2 <= left ? hi_w + 2 : 0;
	left -= hi_w;
	lo_w = hi_w && lo_w + 2 <= left ? lo_w + 2 : 0;
	left -= lo_w;
	from_w = from_w + 2 <= left ? from_w + 2 : 0;
	left -= from_w;
	vol_w = vol_w && vol_w + 2 <= left ? vol_w + 2 : 0;

	begin_row();
	put(TITLE, " Report");
	putf(DIM, "  %s", period_name(range_sel));
	if (col + 11 <= cols) {
		pad_to(cols - 9);
		put(DIM, clock_text(time(NULL), tmp, sizeof tmp));
	}
	end_row();
	if (row < last) {
		begin_row();
		for (i = 0; i < NRANGES; i++)
			putf(i == range_sel ? SELECTED : DIM, " %s ", ranges[i].name);
		end_row();
	}
	if (held && row + 2 < last) {
		begin_row();
		end_row();
		draw_report_total();
	}
	if (row + 2 < last) {
		begin_row();
		end_row();
	}
	if (row < last) {
		begin_row();
		putf(DIM, " %-*s  %*s  %*s", pair_w, "COIN", chg_w, "CHANGE",
		     price_w, "NOW");
		if (from_w)
			putf(DIM, "%*s", from_w, "FROM");
		if (hi_w)
			putf(DIM, "%*s", hi_w, "HIGH");
		if (lo_w)
			putf(DIM, "%*s", lo_w, "LOW");
		if (gain_w)
			putf(DIM, "%*s", gain_w, "+/-");
		if (vol_w)
			putf(DIM, "%*s", vol_w, "VOLUME");
		end_row();
	}
	for (i = 0; i < n && row < last; i++) {
		const struct coin *c = &coins[sorted[i]];
		const double pct = period_change(c, range_sel);
		const int dec = price_decimals(c->price);
		double hi, lo;

		begin_row();
		snprintf(tmp, sizeof tmp, "%s/%s", c->sym, quote_name(c));
		putf(TITLE, " %-*s  ", pair_w, tmp);
		if (!c->updated || (__builtin_isnan(pct) && !c->s[range_sel].fetched)) {
			put(c->error[0] ? WARN : DIM, c->error[0] ? c->error : "...");
			end_row();
			continue;
		}
		pad_to(col + chg_w - change_width(pct));
		put_change(pct);
		putf(BOLD, "  %*s", price_w, fmt_price(tmp, sizeof tmp, c->price, dec));
		high_low(c, &c->s[range_sel], &hi, &lo);
		if (from_w)
			putf(NULL, "%*s", from_w, __builtin_isnan(pct) ? "" :
			     fmt_price(tmp, sizeof tmp, c->price / (1 + pct / 100), dec));
		if (hi_w)
			putf(NULL, "%*s", hi_w, fmt_price(tmp, sizeof tmp, hi, dec));
		if (lo_w)
			putf(NULL, "%*s", lo_w, fmt_price(tmp, sizeof tmp, lo, dec));
		if (gain_w) {
			const double g = period_gain(c, range_sel);
			putf(gain_color(g), "%*s", gain_w, owned(c) <= 0 ? "" :
			     fmt_gain(tmp, sizeof tmp, g));
		}
		if (vol_w && period_volume(c, range_sel) > 0)
			putf(NULL, "%*s", vol_w,
			     fmt_big(tmp, sizeof tmp, period_volume(c, range_sel)));
		end_row();
	}

	load_history();
	alerts = count_alerts(since);
	if (row + 2 > last)
		return;
	begin_row();
	end_row();
	begin_row();
	put(TITLE, " Alerts");
	if (alerts)
		putf(DIM, "  %d in %s%s", alerts, period_name(range_sel),
		     alerts > last - row - 1 ? ", h shows them all" : "");
	else
		putf(DIM, "  none in %s", period_name(range_sel));
	end_row();
	p = history + strlen(history);
	while (p > history && row < last) {
		const char *const end = p;
		struct entry e;
		for (p--; p > history && p[-1] != '\n'; p--)
			;
		if (end[-1] == '\n' && parse_entry(p, &e) && e.t >= since)
			put_entry(&e);
	}
}

static void draw_help(int last)
{
	static const char *const keys[][2] = {
		{ "up down j k tab", "select a coin; up down = scroll the alerts" },
		{ "enter esc", "open the chart, go back" },
		{ "1-7 left right", "range of the chart" },
		{ "c v", "candles, volume" },
		{ "m", "move alert: each time the price moves this many percent" },
		{ "b", "count the move alert from the current price" },
		{ "u l", "upper and lower limit: alert at this price" },
		{ "h", "past alerts; left right tab = only those of one coin" },
		{ "p", "value of all holdings" },
		{ "d", "report: how the coins did over the range" },
		{ "x", "privacy mode: hide or show what you own" },
		{ "s", "sort the list by change, value or name" },
		{ "+ -", "add a coin, remove the selected one" },
		{ "t", "choose a color theme" },
		{ "r", "refresh now" },
		{ "q", "quit" },
	};
	size_t i;

	begin_row();
	put(TITLE, " Keys");
	end_row();
	for (i = 0; i < sizeof keys / sizeof *keys && row < last; i++) {
		begin_row();
		putf(BOLD, " %-16s", keys[i][0]);
		put(NULL, keys[i][1]);
		end_row();
	}
}

/* Key hints, the most important first; those that do not fit are left out. */
static void put_hints(const char *const *hints, int n)
{
	const char *gap = "";
	for (; n--; hints++) {
		if (!**hints || col + (int)strlen(gap) + text_width(*hints) > cols)
			continue;
		put(DIM, gap);
		put(DIM, *hints);
		gap = "  ";
	}
}

static int any_holding(void)
{
	int i;
	for (i = 0; i < ncoins && coins[i].hold <= 0; i++)
		;
	return i < ncoins || nassets;
}

static void draw_footer(const struct coin *c)
{
	const char *error = c->error;
	int i, custom = 0;

	for (i = 0; i < ncoins; i++)
		custom |= (coins[i].above > 0 && on_above.argv[0]) ||
		          (coins[i].below > 0 && on_below.argv[0]) ||
		          (coins[i].move > 0 && on_move.argv[0]);

	/* Coins without a price show their error in the list itself. */
	if (view != V_CHART)
		for (i = 0, error = ""; i < ncoins && !*error; i++)
			if (coins[i].updated || (view == V_TOTAL && coins[i].hold > 0))
				error = coins[i].error;
	if (view != V_CHART && !*error && rates_wanted())
		error = rates.error;

	begin_row();
	put(NULL, " ");
	if (asking) {
		const char *hint = "  enter save  esc cancel  0 = off";
		if (asking == ASK_MOVE)
			putf(BOLD, "Move alert for %s, percent: ", c->sym);
		else if (asking == ASK_ADD)
			put(BOLD, "Add coin: ");
		else if (asking == ASK_REMOVE)
			putf(BOLD, "Remove %s? ", c->sym);
		else
			putf(BOLD, "Alert when %s %s to: ", c->sym,
			     asking == ASK_ABOVE ? "rises" : "falls");
		if (asking == ASK_ADD)
			hint = "  such as sol, or sol:5@150 if you own 5 bought at 150";
		else if (asking == ASK_REMOVE)
			hint = "  y = yes";
		put(NULL, answer);
		put(SELECTED, " ");
		put(notice[0] ? WARN : DIM, notice[0] ? notice : hint);
		end_row();
		return;
	}
	if (alert_text[0]) {
		putf(ALERT, " %s ", alert_text);
		put(NULL, " ");
	}
	if (picking) {
		put(DIM, "Theme ");
		put(TITLE, theme.name);
		putf(DIM, "  %d/%d  %s next  enter keep  esc cancel", theme_no + 1,
		     dk_theme_count(), unicode ? "↑/↓" : "up/down");
		end_row();
		return;
	}
	if (command_error[0])
		putf(WARN, "%s  ", command_error);
	if (notice[0]) {
		put(NULL, notice);
		if (notice_up > 0) {
			putf(DOWN, "%.*f", price_decimals(notice_down), notice_down);
			put(NULL, " and ");
			putf(UP, "%.*f", price_decimals(notice_up), notice_up);
		}
		end_row();
		return;
	}
	if (*error) {
		putf(WARN, "%s%s", error,
		     view == V_CHART && c->next == NEVER ? ""
		                                         : " - retrying, r = now");
	} else if (view == V_LIST) {
		const char *const hints[] = {
			custom && alerts_shown ? "* custom alert" : "",
			unicode ? "↑/↓ select" : "up/down select", "enter chart",
			"q quit", "? keys", privacy ? "x show all" : "", "m move alert",
			c->move > 0 ? "b set base" : "", "u/l limits", "h alerts",
			owned(c) > 0 || (nassets && !privacy) ? "p portfolio" : "", "d report", "s sort",
			"+/- coins", !privacy && any_holding() ? "x privacy" : "",
		};
		put_hints(hints, sizeof hints / sizeof *hints);
	} else if (view == V_ALERTS || view == V_HELP) {
		const char *const hints[] = {
			"esc back", "q quit",
			view == V_HELP || nalert_coins < 2 ? ""
			: unicode ? "←/→ coin" : "left/right coin",
			view == V_HELP ? "" : unicode ? "↑/↓ scroll" : "up/down scroll",
		};
		put_hints(hints, sizeof hints / sizeof *hints);
	} else if (view == V_REPORT) {
		const char *const hints[] = {
			unicode ? "1-7 ←/→ range" : "1-7 range", "esc back", "q quit",
			"? keys", privacy ? "x show all" : any_holding() ? "x privacy" : "",
		};
		put_hints(hints, sizeof hints / sizeof *hints);
	} else if (view == V_TOTAL) {
		const char *const hints[] = {
			unicode ? "1-7 ←/→ range" : "1-7 range", "esc back", "q quit",
			"? keys", "what you own now, at past prices",
		};
		put_hints(hints, sizeof hints / sizeof *hints);
	} else {
		const char *const hints[] = {
			unicode ? "1-7 ←/→ range" : "1-7 range", "c candles", "v volume",
			ncoins > 1 ? "tab coin" : "", has_list() ? "esc list" : "",
			"q quit", "? keys", privacy ? "x show all" : "", "m move alert",
			c->move > 0 ? "b set base" : "", "u/l limits", "h alerts",
			"+/- coins", !privacy && any_holding() ? "x privacy" : "",
		};
		put_hints(hints, sizeof hints / sizeof *hints);
	}
	end_row();
}

static void render(void)
{
	const struct coin *c = &coins[cur];
	const struct series *s = &c->s[range_sel];
	int last, h;

	flen = 0;
	if (!once)
		emits("\033[?2026h"); /* synchronized update, ignored if unknown */
	if (resized) {
		resized = 0;
		update_size();
	}
	dirty = 0;
	row = 0;
	last = once ? rows : rows - 1;
	update_order();
	if (view == V_LIST) {
		if (last > 1)
			draw_list(last);
	} else if (view == V_TOTAL) {
		draw_total(last);
	} else if (view == V_ALERTS) {
		draw_alerts(last);
	} else if (view == V_HELP) {
		draw_help(last);
	} else if (view == V_REPORT) {
		draw_report(last);
	} else {
		draw_header(c);
		if (row < rows)
			draw_ranges(c, s);
		h = last - row - 1; /* one row for the time axis */
		if (h >= 3 && s->n && c->updated)
			draw_chart(c, s, h);
	}
	if (once) {
		write_all(frame, flen);
		return;
	}
	h = (row + last) / 2;
	while (row < last) {
		begin_row();
		if (view == V_CHART && !s->n && !c->error[0] && row == h)
			put(DIM, "  Loading...");
		end_row();
	}
	if (row < rows)
		draw_footer(c);
	if (bell) {
		bell = 0;
		emits("\a");
	}
	if (flen > 8) { /* more than the opening sequence */
		emits("\033[?2026l");
		write_all(frame, flen);
	}
}

/* ---------------------------------------------------------------- terminal */

static struct termios saved_tio;
static int in_tui;

static void tui_leave(void)
{
	static const char s[] = "\033[0m\033[?25h\033[?1049l";
	if (!in_tui)
		return;
	in_tui = 0;
	if (write(STDOUT_FILENO, s, sizeof s - 1) < 0)
		return;
	tcsetattr(STDIN_FILENO, TCSANOW, &saved_tio);
}

static void tui_enter(void)
{
	static const char s[] = "\033[?1049h\033[?25l";
	struct termios t;
	tcgetattr(STDIN_FILENO, &saved_tio);
	t = saved_tio;
	t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
	t.c_iflag &= ~(tcflag_t)IXON;
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	tcsetattr(STDIN_FILENO, TCSANOW, &t);
	write_all(s, sizeof s - 1);
	in_tui = 1;
	resized = dirty = 1;
}

static void select_range(int r)
{
	if ((view == V_CHART || view == V_TOTAL || view == V_REPORT) && r >= 0 &&
	    r < NRANGES &&
	    r != range_sel) {
		range_sel = r;
		dirty = 1;
	}
}

/* Show the past alerts of the next coin, or of all of them. */
static void select_filter(int delta)
{
	int at;

	find_alert_coins();
	at = (filter_at() + delta + nalert_coins + 1) % (nalert_coins + 1);
	strcpy(only_coin, at ? alert_coins[at - 1].sym : "");
	scrolled = 0;
	dirty = 1;
}

static void select_coin(int delta)
{
	if (view == V_ALERTS) {
		scrolled += delta;
		if (scrolled < 0)
			scrolled = 0;
		dirty = 1;
	} else if (ncoins > 1 && view != V_TOTAL && view != V_HELP &&
	           view != V_REPORT) {
		update_order();
		cur = order[(shown_at(cur) + delta + ncoins) % ncoins];
		dirty = 1;
	}
}

static void show_notice(const char *text)
{
	snprintf(notice, sizeof notice, "%s", text);
	notice_up = 0;
	notice_until = mono_ms() + MESSAGE_TIME;
	dirty = 1;
}

static int on_coins(void)
{
	return view == V_LIST || view == V_CHART;
}

/* Open one of the other views, or close it if it is open. */
static void open_view(enum view v)
{
	if (on_coins())
		back_to = view;
	view = view == v ? back_to : v;
	scrolled = 0;
	only_coin[0] = 0;
	dirty = 1;
}

static void toggle_view(void)
{
	if (!on_coins()) {
		open_view(view);
	} else if (has_list()) {
		view = view == V_LIST ? V_CHART : V_LIST;
		dirty = 1;
	}
}

static void retry_now(void)
{
	struct coin *c;
	for (c = coins; c < coins + ncoins; c++) {
		if (c->next != NEVER)
			c->next = 0;
		c->hist_next = 0;
	}
	if (rates.fails)
		rates.next = 0;
}

static void ask(enum question what)
{
	asking = what;
	answer[0] = 0;
	dirty = 1;
}

/* A key while something is being typed on the last row. */
static void answer_key(char ch)
{
	struct coin *c = &coins[cur];
	const int enter = ch == '\r' || ch == '\n';
	const size_t n = strlen(answer);
	char *end;
	double v;
	int digit, letter;

	dirty = 1;
	if (asking == ASK_REMOVE) {
		if (ch == 'y' || ch == 'Y')
			strcpy(remove_request, c->arg);
		asking = ASK_NONE;
		return;
	}
	if (ch == ',') /* the decimal separator of many keyboards */
		ch = '.';
	digit = (ch >= '0' && ch <= '9') || ch == '.';
	letter = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
	         ch == '-' || ch == ':' || ch == '@';
	if (digit || (asking == ASK_ADD && letter)) {
		if (n + 1 < (asking == ASK_ADD ? sizeof answer : 16)) {
			answer[n] = ch;
			answer[n + 1] = 0;
		}
	} else if ((ch == 127 || ch == 8) && n) {
		answer[n - 1] = 0;
	} else if (ch == 27 || (enter && !n)) {
		asking = ASK_NONE;
	} else if (enter && asking == ASK_ADD) {
		strcpy(add_request, answer);
		asking = ASK_NONE;
	} else if (enter) {
		v = strtod(answer, &end);
		if (end == answer || *end ||
		    (v != 0 && !(asking == ASK_MOVE ? valid_move(v) : valid_price(v)))) {
			show_notice(asking == ASK_MOVE
			            ? "  expected 0.1-100, or 0 = off"
			            : "  expected a price, or 0 = off");
		} else if (v > 0 && ((asking == ASK_ABOVE && v <= c->below) ||
		                     (asking == ASK_BELOW && c->above > 0 &&
		                      v >= c->above))) {
			show_notice("  the upper limit must be above the lower one");
		} else {
			if (asking == ASK_MOVE)
				set_move(c, v, 0);
			else
				set_limit(c, asking == ASK_ABOVE, v);
			asking = ASK_NONE;
		}
	}
}

/* Is there something to show as the portfolio? */
static void next_sort(void)
{
	char text[96];
	sort_by = (sort_by + 1) % NSORTS;
	if (privacy && sort_by == S_VALUE)
		sort_by = S_NAME;
	snprintf(text, sizeof text, "Sorted by %s, \"sort = %s\" in the "
	         "configuration file keeps it", sort_by == S_CONFIG
	         ? "configuration" : sorts[sort_by], sorts[sort_by]);
	show_notice(text);
}

static void toggle_privacy(void)
{
	privacy = !privacy;
	if (privacy && view == V_TOTAL)
		view = back_to;
	show_notice(privacy ? "Privacy mode is on, x turns it off"
	                    : "Privacy mode is off");
}

static void show_theme(int step)
{
	const int n = dk_theme_count();
	use_theme((theme_no + step + n) % n);
	dirty = 1;
}

/* A key while a theme is being chosen. */
static void pick_key(char ch)
{
	char own[512], how[80], text[128];

	if (ch == 't' || ch == 'j') {
		show_theme(1);
	} else if (ch == 'T' || ch == 'k') {
		show_theme(-1);
	} else if (ch == '\r' || ch == '\n') {
		picking = 0;
		dk_own_path(own, sizeof own, "dcfolio");
		dk_save_theme(own, theme.name, how, sizeof how);
		snprintf(text, sizeof text, "Theme %s, %s", theme.name, how);
		show_notice(text);
	} else if (ch == 27 || ch == 'q') {
		picking = 0;
		use_theme(theme_was);
		dirty = 1;
	}
}

static void read_keys(void)
{
	char k[64];
	ssize_t i, n = read(STDIN_FILENO, k, sizeof k);

	if (n <= 0) { /* the terminal is gone, e.g. the SSH session dropped */
		if (n == 0 || (errno != EINTR && errno != EAGAIN))
			quit = 1;
		return;
	}
	if (!asking && (alert_text[0] || command_error[0])) { /* acknowledged */
		alert_text[0] = command_error[0] = 0;
		dirty = 1;
	}
	if (notice[0]) {
		notice[0] = 0;
		dirty = 1;
	}
	for (i = 0; i < n; i++) {
		char ch = k[i];
		if (ch == 27 && i + 2 < n && (k[i + 1] == '[' || k[i + 1] == 'O')) {
			i += 2;
			ch = k[i];
			if (asking)
				continue;
			if (picking) {
				if (ch == 'A' || ch == 'D')
					show_theme(-1);
				else if (ch == 'B' || ch == 'C')
					show_theme(1);
				continue;
			}
			if (ch == 'P') /* F1 */
				open_view(V_HELP);
			else if ((ch == 'C' || ch == 'D') && view == V_ALERTS)
				select_filter(ch == 'C' ? 1 : -1);
			else if (ch == 'C')
				select_range(range_sel + 1);
			else if (ch == 'D')
				select_range(range_sel - 1);
			else if (ch == 'A' || ch == 'Z')
				select_coin(-1);
			else if (ch == 'B')
				select_coin(1);
		} else if (asking && ch != 3) {
			answer_key(ch);
		} else if (picking && ch != 3) {
			pick_key(ch);
		} else if (ch == 'q' || ch == 'Q' || ch == 3) {
			quit = 1;
		} else if (ch >= '1' && ch < '1' + NRANGES) {
			select_range(ch - '1');
		} else if (ch == '\t' && view == V_ALERTS) {
			select_filter(1);
		} else if (ch == '\t') {
			select_coin(1);
		} else if (ch == '\r' || ch == '\n') {
			toggle_view();
		} else if (ch == 127 || ch == 8 || (ch == 27 && n == 1)) {
			if (view != V_LIST)
				toggle_view();
		} else if (ch == 'c' && view == V_CHART) {
			candles = !candles;
			dirty = 1;
		} else if (ch == 'v' && view == V_CHART) {
			show_volume = !show_volume;
			dirty = 1;
		} else if (ch == 't' && use_color) {
			theme_was = theme_no;
			picking = dirty = 1;
		} else if (ch == 'j' || ch == 'k') {
			select_coin(ch == 'j' ? 1 : -1);
		} else if (ch == 'h') {
			open_view(V_ALERTS);
		} else if (ch == '?') {
			open_view(V_HELP);
		} else if (ch == 'x') {
			toggle_privacy();
		} else if (ch == 'd') {
			open_view(V_REPORT);
		} else if (ch == 'p') {
			if (privacy)
				show_notice("Privacy mode is on, x turns it off");
			else if (any_holding())
				open_view(V_TOTAL);
			else
				show_notice("no holdings yet, add them with hold= in the "
				            "configuration file");
		} else if (ch == 's' && on_coins()) {
			next_sort();
		} else if (ch == 'b' && coins[cur].move > 0 && on_coins()) {
			if (coins[cur].updated)
				set_move(&coins[cur], coins[cur].move, 1);
		} else if ((ch == 'm' || ch == 'b') && on_coins()) {
			ask(ASK_MOVE); /* b: there is no alert to change yet */
		} else if ((ch == 'u' || ch == 'l') && on_coins()) {
			ask(ch == 'u' ? ASK_ABOVE : ASK_BELOW);
		} else if (ch == '+' && on_coins()) {
			ask(ASK_ADD);
		} else if (ch == '-' && on_coins()) {
			if (ncoins > 1)
				ask(ASK_REMOVE);
			else
				show_notice("the only coin cannot be removed");
		} else if (ch == 'r') {
			retry_now();
		} else if (ch == 26) {
			suspend_req = 1;
		}
	}
}

/* Remove old messages. Returns when the next one goes. */
static int64_t expire_messages(void)
{
	const int64_t now = mono_ms();
	int64_t next = NEVER;

	if (alert_text[0] && now >= alert_until) {
		alert_text[0] = 0;
		if (!strcmp(command_error, left_to_watcher)) /* not a problem */
			command_error[0] = 0;
		dirty = 1;
	}
	if (notice[0] && !asking && now >= notice_until) {
		notice[0] = 0;
		dirty = 1;
	}
	if (alert_text[0])
		next = alert_until;
	if (notice[0] && !asking && notice_until < next)
		next = notice_until;
	return next;
}

static void on_signal(int sig)
{
	if (sig == SIGWINCH)
		resized = 1;
	else
		quit = 1;
}

static void setup_signals(void)
{
	static const int sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGWINCH };
	struct sigaction sa = { .sa_handler = on_signal }, old;
	sigset_t block;
	size_t i;

	sigemptyset(&block);
	for (i = 0; i < sizeof sigs / sizeof *sigs; i++) {
		sigaction(sigs[i], &sa, &old);
		if (watch && old.sa_handler == SIG_IGN) /* started with nohup */
			sigaction(sigs[i], &old, NULL);
		sigaddset(&block, sigs[i]);
	}
	/* Delivered only inside ppoll(), so no wakeup can be lost. */
	sigprocmask(SIG_BLOCK, &block, &wait_mask);
	for (i = 0; i < sizeof sigs / sizeof *sigs; i++)
		sigdelset(&wait_mask, sigs[i]);
	signal(SIGPIPE, SIG_IGN);
}

static int locale_is_utf8(void)
{
	const char *term = getenv("TERM");
	const char *v = getenv("LC_ALL");
	if (!v || !*v)
		v = getenv("LC_CTYPE");
	if (!v || !*v)
		v = getenv("LANG");
	/* The Linux console font has no Braille patterns. */
	return v && (strcasestr(v, "utf-8") || strcasestr(v, "utf8")) &&
	       (!term || strcmp(term, "linux"));
}

/* ------------------------------------------------------------------ setup */

static void usage(FILE *f)
{
	fputs("Usage: dcfolio [options] [COIN [coin options]]...\n"
	      "\n"
	      "Live cryptocurrency prices and charts in the terminal.\n"
	      "\n"
	      "COIN is a ticker such as night or btc, or a CoinGecko id that\n"
	      "contains a dash, such as midnight-3. Several coins open as a list.\n"
	      "COIN:AMOUNT, such as night:5000, also shows the value you hold, and\n"
	      "COIN:AMOUNT@PRICE your profit when you paid PRICE each on average.\n"
	      "Without coins, those in the configuration file are shown.\n"
	      "\n"
	      "Coin options, for the coin before them (or else the next one):\n"
	      "  -a, --above PRICE     alert when the price rises to PRICE\n"
	      "  -b, --below PRICE     alert when the price falls to PRICE\n"
	      "  -m, --move PERCENT    alert at each move of this size, such as 5%\n"
	      "\n"
	      "Options:\n"
	      "  -r, --range RANGE     1h, 24h, 7d, 30d, 90d, 1y or all (default 24h)\n"
	      "  -c, --currency CODE   quote currency (default usd)\n"
	      "  -i, --interval SEC    refresh interval, 1-3600 (default 5)\n"
	      "  -t, --theme NAME      default, midnight, nord, gruvbox, dracula, solarized,\n"
	      "                        ember, paper, snow, green, amber, contrast,\n"
	      "                        colorblind, mono, terminal, aurora, forest, candy,\n"
	      "                        lagoon, neon, fjord, harvest, tokyo-night,\n"
	      "                        catppuccin, rose-pine, slate or teletext\n"
	      "      --candles         draw candles instead of a line\n"
	      "      --volume          draw volume bars\n"
	      "  -w, --watch           only watch the alerts, for running in the background\n"
	      "  -1, --once            print once and exit\n"
	      "  -l, --line            print one short line and exit, for status bars\n"
	      "  -j, --json            print the values as JSON and exit\n"
	      "  -p, --private         do not show what you own (key: x)\n"
	      "      --ascii           draw with plain ASCII characters\n"
	      "      --unicode         draw with Braille characters\n"
	      "      --no-color        disable colors (also: NO_COLOR)\n"
	      "  -h, --help            show this help\n"
	      "  -V, --version         show version\n"
	      "\n"
	      "Keys: up/down or tab = coin, enter = chart, esc = list,\n"
	      "      1-7 or left/right = range, c = candles, v = volume,\n"
	      "      m = set a move alert, b = count it from the price now,\n"
	      "      u = upper limit, l = lower limit, h = past alerts,\n"
	      "      p = portfolio, d = report, s = sort, + = add a coin,\n"
	      "      - = remove it, r = refresh, t = theme,\n"
	      "      x = hide what you own, ? = show the keys, q = quit\n"
	      "\n"
	      "Configuration: ~/.config/dcfolio/config (see man 5 dcfolio)\n",
	      f);
}

static const char *config_path; /* set while the file is being read */
static int config_line;

__attribute__((noreturn))
static void die(const char *what, const char *arg)
{
	fputs("dcfolio: ", stderr);
	if (config_path)
		fprintf(stderr, "%s:%d: ", config_path, config_line);
	fprintf(stderr, "%s%s%s\n", what, arg ? ": " : "", arg ? arg : "");
	if (!config_path)
		fputs("Try 'dcfolio --help'.\n", stderr);
	exit(2);
}

static int read_number(const char *s, double *v)
{
	char *end;
	*v = strtod(s, &end);
	return end != s && !*end && valid_price(*v);
}

static double parse_number(const char *s)
{
	double v;
	if (!read_number(s, &v))
		die("invalid number", s);
	return v;
}

/*
 * COIN, COIN:AMOUNT or COIN:AMOUNT@AVERAGE_PRICE. The name has letters, digits
 * and the characters in marks. Returns what is wrong, or NULL.
 */
static const char *parse_named(struct coin *c, const char *s, const char *marks)
{
	char word[sizeof c->arg];
	size_t len;

	memset(c, 0, sizeof *c);
	if (*s == '$')
		s++;
	len = strcspn(s, ":");
	if (len >= sizeof word)
		return "invalid coin";
	memcpy(word, s, len);
	word[len] = 0;
	if (!is_word(word, marks))
		return "invalid coin";
	if (s[len]) {
		char amount[48];
		const char *at = strchr(s, '@');
		const char *from = s + len + 1;
		size_t n = at ? (size_t)(at - from) : strlen(from);
		if (n >= sizeof amount)
			return "invalid number";
		memcpy(amount, from, n);
		amount[n] = 0;
		if (!read_number(amount, &c->hold) ||
		    (at && !read_number(at + 1, &c->avg)))
			return "invalid number";
	}
	to_case(c->arg, sizeof c->arg, word, 1);
	to_case(c->sym, sizeof c->sym, word, 1);
	c->change = __builtin_nan("");
	return NULL;
}

static const char *parse_coin(struct coin *c, const char *s)
{
	return parse_named(c, s, "-");
}

static struct coin *add_coin(const char *s)
{
	const char *error;
	if (ncoins == MAX_COINS)
		die("too many coins, the limit is 16", NULL);
	if ((error = parse_coin(&coins[ncoins], s)))
		die(error, s);
	return &coins[ncoins++];
}

static void parse_move(struct coin *c, const char *s)
{
	char *end;

	c->move = strtod(s, &end);
	end += *end == '%';
	if (*end == '/')
		die("a move has no time any more, write it like 5%", s);
	if (!valid_move(c->move) || *end)
		die("expected a move of 0.1-100 percent, such as 5%", s);
}

/* Settings of one coin. Returns 0 if the name is unknown. */
static int coin_option(struct coin *c, const char *name, const char *value)
{
	if (!strcmp(name, "above"))
		c->above = parse_number(value);
	else if (!strcmp(name, "below"))
		c->below = parse_number(value);
	else if (!strcmp(name, "move"))
		parse_move(c, value);
	else if (!strcmp(name, "base"))
		c->base_given = parse_number(value);
	else if (!strcmp(name, "hold"))
		c->hold = parse_number(value);
	else if (!strcmp(name, "avg"))
		c->avg = parse_number(value);
	else
		return 0;
	return 1;
}

/* A price with an optional currency, such as 2.5 or 2.5usd. */
static void parse_money(struct money *m, const char *s)
{
	char *end;
	m->v = strtod(s, &end);
	if (end == s || !valid_price(m->v) ||
	    (*end && (!is_word(end, "") || strlen(end) > 8)))
		die("expected a price such as 2.5 or 2.5usd", s);
	to_case(m->code, sizeof m->code, end, 1);
}

static struct asset *add_asset(const char *s)
{
	struct asset *a = &assets[nassets];
	const char *error;
	struct coin c;

	if (nassets == MAX_ASSETS)
		die("too many assets, the limit is 16", NULL);
	/* The name is only shown, never a part of a request or a file name. */
	if ((error = parse_named(&c, s, "-/._+")))
		die(strstr(error, "coin") ? "invalid asset" : error, s);
	if (strlen(c.arg) >= sizeof a->name)
		die("the name is too long", s);
	memcpy(a->name, c.sym, sizeof a->name);
	a->hold = c.hold;
	a->avg.v = c.avg;
	nassets++;
	return a;
}

static int asset_option(struct asset *a, const char *name, const char *value)
{
	if (!strcmp(name, "hold"))
		a->hold = parse_number(value);
	else if (!strcmp(name, "price"))
		parse_money(&a->price, value);
	else if (!strcmp(name, "avg"))
		parse_money(&a->avg, value);
	else
		return 0;
	return 1;
}

/* Prices without a currency are in that of the file. */
static void finish_money(struct money *m, const char *code)
{
	if (!m->code[0])
		snprintf(m->code, sizeof m->code, "%.11s", code);
	if (!strcmp(rate_code(m->code), rate_code(currency)))
		m->rate = 1;
	else if (m->v > 0)
		rates.needed = 1;
}

static void finish_asset(struct asset *a, const char *file_currency)
{
	a->cash = a->price.v <= 0;
	if (a->cash)
		a->price.v = 1;
	finish_money(&a->price, a->cash ? a->name : file_currency);
	finish_money(&a->avg, file_currency);
}

/*
 * Fill in settings that c does not have yet. Prices are skipped when they are
 * in another currency than the one shown.
 */
static void inherit_options(struct coin *c, const struct coin *from, int prices)
{
	if (c->hold <= 0)
		c->hold = from->hold;
	if (c->move <= 0) {
		c->move = from->move;
		c->own_move = from->own_move;
		c->base_given = prices ? from->base_given : 0;
	}
	if (!prices)
		return;
	if (c->avg <= 0)
		c->avg = from->avg;
	if (c->above <= 0)
		c->above = from->above;
	if (c->below <= 0)
		c->below = from->below;
}

/*
 * The list of coins: those in the configuration file, then those that were
 * added in the live view. The file "coins" holds what was changed there, such
 * as "+SOL:5" and "-ETH", as the configuration file itself is never written.
 */
static struct coin known[2 * MAX_COINS];
static int nknown, nconfigured;
static char config_currency[sizeof currency];

static int find_known(const char *arg)
{
	int i;
	for (i = nknown - 1; i >= 0 && strcmp(known[i].arg, arg); i--)
		;
	return i;
}

/* clean: forget changes that the configuration file has made obsolete */
static void load_list(int clean)
{
	const int fd = open_state("coins", clean ? A_WRITE : A_READ);
	char text[4096], kept[4096 + 8], *item, *save;
	size_t n = 0, size = read_state(fd, text, sizeof text);
	int i;

	nknown = nconfigured;
	for (i = 0; i < nknown; i++)
		known[i].hidden = 0;
	for (item = strtok_r(text, "\n", &save); item;
	     item = strtok_r(NULL, "\n", &save)) {
		struct coin c;
		int use = 0;
		if (parse_coin(&c, item + 1))
			continue;
		if (*item == '-') {
			for (i = 0; i < nconfigured; i++)
				if (!strcmp(known[i].arg, c.arg))
					use = known[i].hidden = 1;
		} else if (*item == '+' && find_known(c.arg) < 0 &&
		           nknown < 2 * MAX_COINS) {
			known[nknown++] = c;
			use = 1;
		}
		if (use)
			n += (size_t)snprintf(kept + n, sizeof kept - n, "%s\n", item);
	}
	if (clean && fd >= 0 && n != size)
		write_state(fd, kept, n);
	close_state(fd);
}

/* Save that a coin was added or removed. */
static void edit_list(const struct coin *c, int add)
{
	const int fd = open_state("coins", A_CREATE);
	const int at = find_known(c->arg);
	const int configured = at >= 0 && at < nconfigured;
	char text[4096], kept[4096 + 160], *item, *save;
	size_t n = 0;

	read_state(fd, text, sizeof text);
	for (item = strtok_r(text, "\n", &save); item;
	     item = strtok_r(NULL, "\n", &save)) {
		struct coin other;
		if (!parse_coin(&other, item + 1) && strcmp(other.arg, c->arg))
			n += (size_t)snprintf(kept + n, sizeof kept - n, "%s\n", item);
	}
	if (!add && configured)
		n += (size_t)snprintf(kept + n, sizeof kept - n, "-%s\n", c->arg);
	if (add && !configured) {
		char hold[32] = "", avg[32] = "";
		if (c->hold > 0)
			snprintf(hold, sizeof hold, ":%.10g", c->hold);
		/* Like those in the file, prices are in its currency. */
		if (c->avg > 0 && !strcmp(currency, config_currency))
			snprintf(avg, sizeof avg, "@%.10g", c->avg);
		n += (size_t)snprintf(kept + n, sizeof kept - n, "+%s%s%s\n", c->arg,
		                      hold, avg);
	}
	if (fd < 0 || n >= sizeof text || !write_state(fd, kept, n))
		snprintf(command_error, sizeof command_error,
		         "cannot save the list of coins: %s", strerror(errno));
	close_state(fd);
	load_list(0);
}

/* Settings of the coin from the list. */
static void inherit_known(struct coin *c)
{
	const int prices = !strcmp(currency, config_currency);
	int i;

	for (i = 0; i < nknown; i++) {
		const struct coin *k = &known[i];
		if (strcmp(k->arg, c->arg))
			continue;
		inherit_options(c, k, prices);
		c->listed = !k->hidden;
		if (c->move_given <= 0)
			c->move_given = k->move;
		if (!prices)
			continue;
		if (c->base_given <= 0)
			c->base_given = k->base_given;
		if (c->above_given <= 0)
			c->above_given = k->above;
		if (c->below_given <= 0)
			c->below_given = k->below;
	}
}

static void remove_coin(int i)
{
	int r;
	for (r = 0; r < NRANGES; r++)
		free(coins[i].s[r].v);
	ncoins--;
	memmove(&coins[i], &coins[i + 1], (size_t)(ncoins - i) * sizeof *coins);
	memset(&coins[ncoins], 0, sizeof *coins);
	if (i == cur)
		asking = ASK_NONE;
	if (cur > i || cur == ncoins)
		cur = cur ? cur - 1 : 0;
	if (!has_list() && view == V_LIST)
		view = V_CHART;
	if (!has_list())
		back_to = V_CHART;
	dirty = 1;
}

static int find_coin(const char *arg)
{
	int i;
	for (i = ncoins - 1; i >= 0 && strcmp(coins[i].arg, arg); i--)
		;
	return i;
}

/* Make the coins those of the list. */
static void sync_list(int running)
{
	char text[80];
	int i;

	for (i = ncoins - 1; i >= 0; i--) {
		const int at = find_known(coins[i].arg);
		if (at >= 0 && !known[at].hidden)
			continue;
		if (running) {
			snprintf(text, sizeof text, "%s removed", coins[i].sym);
			log_line(stdout, text);
		}
		remove_coin(i);
	}
	for (i = 0; i < nknown && ncoins < MAX_COINS; i++) {
		struct coin *c = &coins[ncoins];
		if (known[i].hidden || find_coin(known[i].arg) >= 0)
			continue;
		parse_coin(c, known[i].arg);
		ncoins++;
		inherit_known(c);
		if (running) {
			snprintf(text, sizeof text, "%s added", c->sym);
			log_line(stdout, text);
			load_alerts(c);
		}
	}
}

/*
 * Add and remove coins as asked with a key. That waits until no request is
 * under way, as it would still use the coins.
 */
static void apply_requests(void)
{
	struct coin new;
	const char *error;
	char text[160];
	int i;

	if (add_request[0]) {
		error = parse_coin(&new, add_request);
		if (error) {
			snprintf(text, sizeof text, "%s: %s", error, add_request);
			show_notice(text);
		} else if ((i = find_coin(new.arg)) >= 0) {
			cur = i;
			show_notice("this coin is already here");
		} else if (ncoins == MAX_COINS) {
			show_notice("too many coins, the limit is 16");
		} else {
			cur = ncoins++;
			coins[cur] = new;
			inherit_known(&coins[cur]);
			load_alerts(&coins[cur]);
			coins[cur].fresh = 1;
		}
		add_request[0] = 0;
		dirty = 1;
	}
	if (remove_request[0]) {
		i = find_coin(remove_request);
		if (i >= 0 && ncoins > 1) {
			snprintf(text, sizeof text, "%s removed", coins[i].sym);
			if (from_list)
				edit_list(&coins[i], 0);
			remove_coin(i);
			show_notice(text);
		}
		remove_request[0] = 0;
	}
	/* A new coin is saved when its price has come. */
	for (i = ncoins - 1; i >= 0; i--) {
		struct coin *c = &coins[i];
		if (!c->fresh || (!c->updated && c->next != NEVER))
			continue;
		c->fresh = 0;
		if (c->updated) {
			if (from_list) {
				edit_list(c, 1);
				c->listed = 1;
			}
			snprintf(text, sizeof text, "%s added", c->sym);
		} else {
			snprintf(text, sizeof text, "%s", c->error);
			if (ncoins > 1)
				remove_coin(i);
		}
		show_notice(text);
	}
}

static int parse_switch(const char *s)
{
	if (strcmp(s, "yes") && strcmp(s, "no"))
		die("expected yes or no", s);
	return *s == 'y';
}

/* HOUR or HOUR:MINUTE. Returns where it ends, or NULL. */
static const char *parse_minutes(const char *s, int *out)
{
	int hour = 0, minute = 0, n;

	for (n = 0; n < 2 && *s >= '0' && *s <= '9'; n++)
		hour = hour * 10 + *s++ - '0';
	if (!n)
		return NULL;
	if (*s == ':') {
		for (n = 0, s++; n < 2 && *s >= '0' && *s <= '9'; n++)
			minute = minute * 10 + *s++ - '0';
		if (n != 2)
			return NULL;
	}
	*out = hour * 60 + minute;
	return hour < 24 && minute < 60 ? s : NULL;
}

/* Settings shared by the command line and the configuration file. */
static int global_option(const char *name, const char *value)
{
	if (!strcmp(name, "range")) {
		int r;
		for (r = 0; r < NRANGES && strcasecmp(value, ranges[r].name); r++)
			;
		if (r == NRANGES)
			die("unknown range", value);
		range_sel = r;
	} else if (!strcmp(name, "currency")) {
		if (!is_word(value, "") || strlen(value) > 8)
			die("invalid currency", value);
		to_case(currency, sizeof currency, value, 1);
	} else if (!strcmp(name, "interval")) {
		char *end;
		long n = strtol(value, &end, 10);
		if (end == value || *end || n < 1 || n > 3600)
			die("interval must be 1-3600 seconds", value);
		interval_ms = (int)n * 1000;
	} else if (!strcmp(name, "theme")) {
		theme_no = dk_theme_find(value);
		if (theme_no < 0)
			die("unknown theme", value);
	} else if (!strcmp(name, "sort")) {
		int i;
		for (i = 0; i < NSORTS && strcasecmp(value, sorts[i]); i++)
			;
		if (i == NSORTS)
			die("sort must be config, change, value or name", value);
		sort_by = i;
	} else if (!strcmp(name, "quiet")) {
		const char *end = parse_minutes(value, &quiet_from);
		if (end)
			end = *end == '-' ? parse_minutes(end + 1, &quiet_to) : NULL;
		if (!end || *end || quiet_from == quiet_to)
			die("expected quiet hours such as 23-07 or 22:30-7:00", value);
	} else if (!strcmp(name, "candles")) {
		candles = parse_switch(value);
	} else if (!strcmp(name, "volume")) {
		show_volume = parse_switch(value);
	} else {
		return 0;
	}
	return 1;
}

/* Split s into words; quotes and backslashes work as in a shell. */
static void parse_command(struct command *cmd, const char *s)
{
	char *out = cmd->text;
	int n = 0;

	while (*(s += strspn(s, " \t"))) {
		char quote = 0;
		const char *p;

		if (n == MAX_ARGS)
			die("too many words in the command", NULL);
		cmd->argv[n++] = out;
		for (; *s && (quote || (*s != ' ' && *s != '\t')); s++) {
			if (quote ? *s == quote : *s == '"' || *s == '\'') {
				quote = quote ? 0 : *s;
				continue;
			}
			if (*s == '\\' && quote != '\'' && s[1])
				s++;
			*out++ = *s;
		}
		if (quote)
			die("missing closing quote", NULL);
		*out++ = 0;
		for (p = cmd->argv[n - 1]; *p; p++) {
			int which;
			size_t len = placeholder_at(p, &which);
			if (!len)
				continue;
			if (which == NPLACEHOLDERS ||
			    (which >= P_SUMMARY) != (cmd == &on_summary) ||
			    (which >= P_MOVE && which < P_SUMMARY && cmd != &on_move))
				die("unknown placeholder", p);
			p += len - 1;
		}
	}
	if (!n)
		die("missing command", NULL);
	cmd->argv[n] = NULL;
}

/* Cut a comment: a # outside quotes that starts a word. */
static void strip_comment(char *s)
{
	char quote = 0, prev = ' ';
	for (; *s; prev = *s++) {
		if (*s == '#' && !quote && strchr(" \t", prev)) {
			*s = 0;
			return;
		}
		if (quote ? *s == quote : *s == '"' || *s == '\'')
			quote = quote ? 0 : *s;
	}
}

/*
 * "name = value" lines; # starts a comment. A coin line may carry settings:
 * coin = night hold=5000 avg=0.042 above=0.035 below=0.030
 * and so may one with something else that is owned:
 * asset = u-coin hold=120 price=2.5usd
 */
static void read_config(void)
{
	static const char space[] = " \t\r\n";
	static char path[512];
	const char *dir = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	char text[MAX_LINE];
	FILE *f;
	int n;

	if (dir && *dir)
		n = snprintf(path, sizeof path, "%s/dcfolio/config", dir);
	else if (home && *home)
		n = snprintf(path, sizeof path, "%s/.config/dcfolio/config", home);
	else
		return;
	if (n >= (int)sizeof path || !(f = fopen(path, "re")))
		return;
	config_path = path;
	for (config_line = 1; fgets(text, sizeof text, f); config_line++) {
		char *name, *value, *word, *save;
		struct asset *a = NULL;
		struct coin *c = NULL;
		size_t len;

		if (!strchr(text, '\n') && !feof(f))
			die("line too long", NULL);
		strip_comment(text);
		name = text + strspn(text, space);
		if (!*name)
			continue;
		value = strchr(name, '=');
		if (!value)
			die("expected name = value", NULL);
		*value++ = 0;
		name[strcspn(name, space)] = 0;
		value += strspn(value, space);
		for (len = strlen(value); len && strchr(space, value[len - 1]); len--)
			value[len - 1] = 0;
		if (!strcmp(name, "on_above") || !strcmp(name, "on_below") ||
		    !strcmp(name, "on_move") || !strcmp(name, "on_summary")) {
			parse_command(name[3] == 'a' ? &on_above :
			              name[3] == 'b' ? &on_below :
			              name[3] == 'm' ? &on_move : &on_summary, value);
			continue;
		}
		if (strcmp(name, "coin") && strcmp(name, "asset")) {
			if (!global_option(name, value))
				die("unknown setting", name);
			continue;
		}
		word = strtok_r(value, space, &save);
		if (!word)
			die("missing name", NULL);
		if (*name == 'a')
			a = add_asset(word);
		else
			c = add_coin(word);
		while ((word = strtok_r(NULL, space, &save))) {
			char *v = strchr(word, '=');
			if (!v)
				die("expected setting=value", word);
			*v++ = 0;
			if (a ? !asset_option(a, word, v) : !coin_option(c, word, v))
				die(a ? "unknown asset setting" : "unknown coin setting",
				    word);
		}
		if (a && a->hold <= 0)
			die("an asset needs hold", a->name);
	}
	fclose(f);
	config_path = NULL;
}

static int is_option(const char *arg, const char *brief, const char *full)
{
	return !strcmp(arg, brief) || !strcmp(arg, full);
}

static void parse_args(int argc, char **argv)
{
	static const struct { char key; const char *name; } valued[] = {
		{ 'r', "range" }, { 'c', "currency" }, { 'i', "interval" },
		{ 'a', "above" }, { 'b', "below" }, { 'm', "move" },
		{ 't', "theme" },
	};
	const size_t nvalued = sizeof valued / sizeof *valued;
	static struct coin early; /* options before any coin */
	int i, only_coins = 0, has_early = 0;

	/* Coins on the command line replace the configured ones. */
	memcpy(known, coins, sizeof coins);
	nknown = nconfigured = ncoins;
	memset(coins, 0, sizeof coins);
	memcpy(config_currency, currency, sizeof currency);
	ncoins = 0;

	for (i = 1; i < argc; i++) {
		const char *a = argv[i], *coin = NULL;
		size_t k = nvalued;
		if (!only_coins && a[0] == '-')
			for (k = 0; k < nvalued; k++)
				if ((a[1] == valued[k].key && !a[2]) ||
				    (a[1] == '-' && !strcmp(a + 2, valued[k].name)))
					break;
		if (k < nvalued) {
			if (++i == argc)
				die("missing value for", a);
			if (!global_option(valued[k].name, argv[i])) {
				has_early |= !ncoins;
				struct coin *c = ncoins ? &coins[ncoins - 1] : &early;
				coin_option(c, valued[k].name, argv[i]);
				if (valued[k].key == 'm')
					c->own_move = 1;
				else
					c->own_limits = 1;
			}
		} else if (only_coins || a[0] != '-') {
			coin = a;
		} else if (!strcmp(a, "--")) {
			only_coins = 1;
		} else if (is_option(a, "-h", "--help")) {
			usage(stdout);
			exit(0);
		} else if (is_option(a, "-V", "--version")) {
			puts("dcfolio " VERSION);
			exit(0);
		} else if (is_option(a, "-w", "--watch")) {
			watch = 1;
		} else if (is_option(a, "-1", "--once")) {
			once = 1;
		} else if (is_option(a, "-l", "--line")) {
			once = line_mode = 1;
		} else if (is_option(a, "-j", "--json")) {
			once = line_mode = json_mode = 1;
		} else if (!strcmp(a, "--candles")) {
			candles = 1;
		} else if (!strcmp(a, "--volume")) {
			show_volume = 1;
		} else if (is_option(a, "-p", "--private")) {
			privacy = 1;
		} else if (!strcmp(a, "--ascii")) {
			unicode = 0;
		} else if (!strcmp(a, "--unicode")) {
			unicode = 1;
		} else if (!strcmp(a, "--no-color")) {
			use_color = 0;
		} else if (a[1] && a[1] != '-' && a[2]) {
			coin = a + 1; /* "-night" works as well */
		} else {
			die("unknown option", a);
		}
		if (coin && add_coin(coin) == coins) {
			inherit_options(coins, &early, 1);
			coins[0].own_limits = early.own_limits;
		}
	}
	if (!watch && (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)))
		once = 1;
	load_list(!once);
	if (!ncoins) {
		if (has_early)
			die("coin options need a coin", NULL);
		from_list = 1;
		sync_list(0);
	} else {
		nassets = 0; /* they belong to the list in the file */
	}
	for (i = 0; i < nassets; i++)
		finish_asset(&assets[i], config_currency);
	if (!ncoins && nassets)
		die("assets are shown with coins, add one to the configuration", NULL);
	if (!ncoins) {
		usage(stderr);
		exit(2);
	}
	for (i = 0; i < ncoins; i++) {
		struct coin *c = &coins[i];
		inherit_known(c);
		if (c->above > 0 && c->below >= c->above)
			die("the upper limit must be above the lower one", c->arg);
		if (c->avg > 0 && c->hold <= 0)
			die("avg needs hold", c->arg);
		if (c->base_given > 0 && c->move <= 0)
			die("base needs move", c->arg);
	}
	view = has_list() ? V_LIST : V_CHART;
	if (!watch)
		return;
	if (once)
		die("--watch does not go with --once, --line or --json", NULL);
	view = V_NONE;
}

/* -------------------------------------------------------------------- main */

static void json_text(const char *key, const char *value)
{
	printf("\"%s\":\"", key);
	for (; *value; value++) {
		if (*value == '"' || *value == '\\')
			putchar('\\');
		putchar(*value);
	}
	putchar('"');
}

/* Unknown values are written as null, so every key is always there. */
static void json_number(const char *key, double value, int ok)
{
	if (ok && !__builtin_isnan(value))
		printf(",\"%s\":%.10g", key, value);
	else
		printf(",\"%s\":null", key);
}

static double round2(double v)
{
	char tmp[400];
	snprintf(tmp, sizeof tmp, "%.2f", v);
	return strtod(tmp, NULL);
}

static void print_json(void)
{
	const int extra = privacy ? 0 : nassets;
	const struct asset *a;
	const struct coin *c;

	puts("[");
	for (c = coins; c < coins + ncoins; c++) {
		const double value = owned(c) * c->price, cost = owned(c) * paid(c);
		const int ok = c->updated > 0;

		printf("  {");
		json_text("symbol", c->sym);
		putchar(',');
		json_text("currency", quote_name(c));
		putchar(',');
		if (ok && c->src)
			json_text("source", sources[c->src].name);
		else
			printf("\"source\":null");
		json_number("price", c->price, ok);
		json_number("change_24h_percent", round2(c->change), ok);
		json_number("high_24h", c->high, ok && c->high > 0);
		json_number("low_24h", c->low, ok && c->low > 0);
		json_number("volume_24h", c->volume, ok);
		json_number("market_cap", c->mcap, ok && c->mcap > 0);
		json_number("updated", (double)c->updated, ok);
		if (owned(c) > 0) {
			json_number("amount", owned(c), 1);
			json_number("value", value, ok);
			json_number("value_change_24h", holding_gain(c), ok);
			json_number("average_price", paid(c), paid(c) > 0);
			json_number("profit", value - cost, ok && paid(c) > 0);
			json_number("profit_percent",
			            paid(c) > 0 ? round2((c->price / paid(c) - 1) * 100) : 0,
			            ok && paid(c) > 0);
		}
		putchar(',');
		if (c->error[0])
			json_text("error", c->error);
		else
			printf("\"error\":null");
		puts(c + 1 < coins + ncoins || extra ? "}," : "}");
	}
	/* The same keys, so that the values of all objects can be summed. */
	for (a = assets; a < assets + extra; a++) {
		const double value = asset_value(a), cost = asset_cost(a);
		const double avg = a->avg.v * a->avg.rate;
		const int ok = value > 0, paid_for = cost > 0;
		char problem[96];

		printf("  {");
		json_text("symbol", a->name);
		putchar(',');
		json_text("currency", currency);
		printf(",\"source\":null");
		json_number("price", asset_price(a), ok);
		json_number("change_24h_percent", 0, 0);
		json_number("high_24h", 0, 0);
		json_number("low_24h", 0, 0);
		json_number("volume_24h", 0, 0);
		json_number("market_cap", 0, 0);
		json_number("updated", 0, 0);
		json_number("amount", a->hold, 1);
		json_number("value", value, ok);
		json_number("value_change_24h", 0, 0);
		json_number("average_price", avg, avg > 0);
		json_number("profit", value - cost, ok && paid_for);
		json_number("profit_percent",
		            paid_for ? round2((value / cost - 1) * 100) : 0,
		            ok && paid_for);
		putchar(',');
		if (asset_problem(a, problem, sizeof problem))
			json_text("error", problem);
		else
			printf("\"error\":null");
		puts(a + 1 < assets + extra ? "}," : "}");
	}
	puts("]");
}

static int run_once(void)
{
	const struct coin *c;
	int status = 0, shown = 0, i;

	if (line_mode)
		view = V_LIST; /* prices of all coins */
	while (!quit && work())
		;
	if (quit)
		return 1;
	if (json_mode)
		print_json();
	for (c = coins; c < coins + ncoins; c++) {
		if (c->error[0]) {
			fprintf(stderr, "dcfolio: %s\n", c->error);
			status = 1;
		}
		if (!c->updated || json_mode)
			continue;
		if (line_mode) {
			printf("%s%s %.*f", shown ? "  " : "", c->sym,
			       price_decimals(c->price), c->price);
			if (!__builtin_isnan(c->change))
				printf(" %+.1f%%", c->change);
		}
		shown++;
	}
	for (i = 0; i < nassets && rates_wanted(); i++) {
		char problem[96];
		if (asset_problem(&assets[i], problem, sizeof problem)) {
			fprintf(stderr, "dcfolio: %s: %s\n", assets[i].name, problem);
			status = 1;
		}
	}
	if (line_mode && shown)
		putchar('\n');
	else if (shown)
		render();
	return status;
}

/* Log new problems. One failed request is nothing unusual: it is repeated. */
static void log_problems(void)
{
	static char logged[MAX_COINS][sizeof coins->error];
	static int trouble;
	int i, j, failing = 0;

	if (command_error[0])
		log_line(stderr, command_error);
	command_error[0] = 0;
	for (i = 0; i < ncoins; i++) {
		const struct coin *c = &coins[i];
		if (!c->error[0]) {
			logged[i][0] = 0;
			continue;
		}
		failing = 1;
		if ((c->fails < 2 && c->hist_fails < 2 && c->next != NEVER) ||
		    !strcmp(logged[i], c->error))
			continue;
		for (j = 0; j < ncoins && strcmp(logged[j], c->error); j++)
			;
		if (j == ncoins) /* not yet reported for another coin either */
			log_line(stderr, c->error);
		strcpy(logged[i], c->error);
		trouble = 1;
	}
	if (trouble && !failing) {
		log_line(stderr, "prices are available again");
		trouble = 0;
	}
}

/* Take over what was changed in the live view. */
static void sync_watched(void)
{
	if (from_list) {
		load_list(0);
		sync_list(1);
	}
	sync_alerts();
}

static int run_watch(void)
{
	struct pollfd p = { watch_saved(), POLLIN, 0 };
	int i, n = 0, lock = open_lock();
	char text[80], events[4096];
	int64_t wait;

	if (lock >= 0)
		flock(lock, LOCK_SH); /* held until the process ends */
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (i = 0; i < ncoins; i++)
		n += has_alert(&coins[i]);
	snprintf(text, sizeof text, "watching %d coin%s", n, n == 1 ? "" : "s");
	log_line(stdout, n ? text : "no alerts yet, press m in dcfolio to set one");
	for (i = 0; i < ncoins; i++)
		if (coins[i].move > 0 && coins[i].base > 0)
			log_move(&coins[i], 0);
	sync_watched(); /* changes made before watch_saved() */
	while (!quit) {
		const int busy = work();
		if (withheld && !is_quiet())
			send_summary();
		reap_commands();
		log_problems();
		if (busy)
			continue;
		for (i = 0; i < ncoins && coins[i].next == NEVER; i++)
			;
		if (i == ncoins && ncoins) /* no coin was found */
			return 1;
		wait = idle_time();
		if (p.fd < 0 && wait > 60000)
			wait = 60000; /* nothing tells about changes */
		if (wait_fds(&p, 1, wait) > 0) {
			while (read(p.fd, events, sizeof events) > 0)
				;
			sync_watched();
		} else if (p.fd < 0) {
			sync_watched();
		}
	}
	return 0;
}

/*
 * Up to version 1.13 the name was dctick. Take over a directory from then, but
 * never replace one that is already in use: rename() refuses to do that.
 */
static void adopt_directory(const char *base, const char *sub)
{
	char old[512], new[512];

	if (snprintf(old, sizeof old, "%s%s/dctick", base, sub) >=
	    (int)sizeof old ||
	    snprintf(new, sizeof new, "%s%s/dcfolio", base, sub) >=
	    (int)sizeof new)
		return;
	if (!rename(old, new))
		fprintf(stderr, "dcfolio: moved %s to %s\n", old, new);
	else if (errno != ENOENT && errno != ENOTEMPTY && errno != EEXIST &&
	         errno != EISDIR && errno != ENOTDIR)
		fprintf(stderr, "dcfolio: cannot move %s to %s: %s\n", old, new,
		        strerror(errno));
}

/* An old watcher would go on writing to the old place. */
static int old_watcher_running(void)
{
	const char *dir = getenv("XDG_RUNTIME_DIR");
	char path[256];
	int fd, busy;

	if (!dir || *dir != '/' ||
	    snprintf(path, sizeof path, "%s/dctick-watch.lock", dir) >=
	    (int)sizeof path || (fd = open(path, O_RDWR | O_CLOEXEC)) < 0)
		return 0;
	busy = flock(fd, LOCK_EX | LOCK_NB) && errno == EWOULDBLOCK;
	close(fd);
	return busy;
}

static void adopt_dctick(int argc, char **argv)
{
	const char *config = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	const char *state = getenv("XDG_STATE_HOME");
	int i;

	for (i = 1; i < argc; i++) /* these change nothing */
		if (is_option(argv[i], "-h", "--help") ||
		    is_option(argv[i], "-V", "--version"))
			return;
	if (old_watcher_running()) {
		fputs("dcfolio: \"dctick --watch\" is still running. Stop it first, "
		      "for example with\n"
		      "  systemctl --user disable --now dctick\n", stderr);
		exit(2);
	}
	if (config && *config)
		adopt_directory(config, "");
	else if (home && *home)
		adopt_directory(home, "/.config");
	if (state && *state == '/')
		adopt_directory(state, "");
	else if (home && *home)
		adopt_directory(home, "/.local/state");
}

int main(int argc, char **argv)
{
	const char *nc = getenv("NO_COLOR"), *term = getenv("TERM");
	struct dk_config shared;
	int i;

	unicode = locale_is_utf8();
	if ((nc && *nc) || !isatty(STDOUT_FILENO) || (term && !strcmp(term, "dumb")))
		use_color = 0;
	adopt_dctick(argc, argv);
	dk_load(&shared); /* first, because options may name the user's themes */
	if (shared.ascii == 1)
		unicode = 0;
	if (shared.color == 0)
		use_color = 0;
	read_config();
	parse_args(argc, argv);
	color_bits = shared.color > 0 ? shared.color : dk_color_bits() == 24 ? 24 : 8;
	paint = shared.background != 0;
	use_theme(theme_no < 0 ? shared.theme : theme_no);

	setenv("RES_OPTIONS", "timeout:2 attempts:2", 0); /* bound DNS stalls */
	prctl(PR_SET_TIMERSLACK, 50000000UL); /* let the kernel batch wakeups */
	setup_signals();
	if (!net_init()) {
		fputs("dcfolio: cannot initialize TLS\n", stderr);
		return 1;
	}
	for (i = 0; i < ncoins; i++)
		load_alerts(&coins[i]);
	withheld = !once && on_summary.argv[0];
	if (watch)
		return run_watch();
	if (once)
		return run_once();

	atexit(tui_leave);
	tui_enter();
	while (!quit) {
		struct pollfd p = { STDIN_FILENO, POLLIN, 0 };
		int64_t wait, expiry;

		if (suspend_req) {
			suspend_req = 0;
			tui_leave();
			raise(SIGTSTP);
			tui_enter();
		}
		if (withheld && !is_quiet())
			send_summary();
		reap_commands();
		apply_requests();
		expiry = expire_messages();
		if (dirty || resized)
			render();
		if (work())
			continue;
		for (i = 0; i < ncoins && coins[i].next == NEVER; i++)
			;
		if (i == ncoins) { /* nothing left to show */
			tui_leave();
			for (i = 0; i < ncoins; i++)
				fprintf(stderr, "dcfolio: %s\n", coins[i].error);
			return 1;
		}
		wait = idle_time();
		if (expiry != NEVER && expiry - mono_ms() < wait)
			wait = expiry - mono_ms();
		if (wait_fds(&p, 1, wait) > 0)
			read_keys();
	}
	return 0;
}
