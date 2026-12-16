/*
 * dctick - a lightweight live cryptocurrency tracker for the terminal
 * SPDX-License-Identifier: MIT
 *
 * Single thread, one keep-alive TLS connection, no timers besides ppoll().
 * The process sleeps until a key is pressed or the next refresh is due, and
 * only screen rows that changed are sent to the terminal.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

#define VERSION       "1.0.0"
#define BINANCE_HOST  "data-api.binance.vision"
#define GECKO_HOST    "api.coingecko.com"
#define MAX_COINS     16
#define MAX_ROWS      200
#define MAX_COLS      500
#define MAX_POINTS    1000
#define MAX_RESPONSE  (4u << 20)
#define KEEP_BUFFER   (64u << 10)
#define HTTP_TIMEOUT  10000 /* ms, whole request */
#define GECKO_MIN_MS  60000 /* CoinGecko refreshes its free data once a minute */
#define MAX_PRICE     1e15

enum { R_1H, R_24H, R_7D, R_30D, R_90D, R_1Y, R_ALL, NRANGES };

static const struct range {
	const char *name, *interval; /* Binance candle size */
	int step, limit;             /* candle length in seconds, candle count */
	int days, refresh;           /* CoinGecko window and refetch period (s) */
} ranges[NRANGES] = {
	{ "1h",  "1m",  60,     60,         1,   300 },
	{ "24h", "5m",  300,    288,        1,   300 },
	{ "7d",  "30m", 1800,   336,        7,   3600 },
	{ "30d", "2h",  7200,   360,        30,  3600 },
	{ "90d", "6h",  21600,  360,        90,  21600 },
	{ "1y",  "1d",  86400,  365,        365, 86400 },
	{ "all", "1w",  604800, MAX_POINTS, 365, 86400 },
};

struct point {
	int64_t t; /* unix seconds; the candle's closing time */
	double c;
	float h, l;
};

struct series {
	struct point *v;
	int n;
	int64_t fetched; /* monotonic ms, 0 = never */
};

enum source { SRC_NONE, SRC_BINANCE, SRC_GECKO };

struct coin {
	char arg[48];  /* what the user typed, upper case */
	char sym[16];  /* ticker shown in the UI */
	char id[80];   /* Binance pair or CoinGecko id */
	char name[40];
	enum source src;
	double price, change, high, low, volume, mcap;
	int64_t updated; /* unix seconds */
	int64_t next;    /* monotonic ms of the next refresh */
	int fails;
	char error[96];
	struct series s[NRANGES];
};

enum result { OK, E_FAIL, E_NOTFOUND };

static struct coin coins[MAX_COINS];
static int ncoins, cur, range_sel = R_24H;
static int interval_ms = 5000;
static char currency[12] = "USD";
static int once, use_color = 1, unicode;

static volatile sig_atomic_t quit, resized = 1;
static int dirty = 1, suspend_req;
static sigset_t wait_mask; /* signal mask that is active only while sleeping */

static void render(void);
static void read_keys(void);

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

__attribute__((format(printf, 2, 3)))
static void fail(struct coin *c, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(c->error, sizeof c->error, fmt, ap);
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

static struct {
	SSL_CTX *ctx;
	SSL *ssl;
	SSL_SESSION *session; /* resumed on reconnect: much cheaper handshake */
	const char *host, *session_host;
	int fd;
	int retry_after;
	const char *error;
} net = { .fd = -1 };

static struct {
	char *p;
	size_t len, cap;
} buf;

static int on_new_session(SSL *ssl, SSL_SESSION *s)
{
	(void)ssl;
	SSL_SESSION_free(net.session);
	net.session = s;
	net.session_host = net.host;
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
	if (net.ssl) {
		ERR_clear_error();
		/* Without this OpenSSL marks the session as not resumable. */
		SSL_set_shutdown(net.ssl, SSL_SENT_SHUTDOWN | SSL_RECEIVED_SHUTDOWN);
		SSL_free(net.ssl);
		net.ssl = NULL;
	}
	if (net.fd >= 0)
		close(net.fd);
	net.fd = -1;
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
		r = wait_fds(p, once ? 1 : 2, left);
		if (r > 0 && p[1].revents)
			read_keys();
		if (!once && (dirty || resized))
			render();
		if (r > 0 && p[0].revents)
			return 1;
	}
	return 0;
}

/* Returns 1 if the TLS operation that returned r should be retried. */
static int tls_retry(int r, int64_t deadline)
{
	switch (SSL_get_error(net.ssl, r)) {
	case SSL_ERROR_WANT_READ:
		return net_wait(net.fd, POLLIN, deadline);
	case SSL_ERROR_WANT_WRITE:
		return net_wait(net.fd, POLLOUT, deadline);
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
	net.host = host;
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
			net.fd = fd;
			break;
		}
		close(fd);
	}
	freeaddrinfo(list);
	if (net.fd < 0)
		return 0;
	setsockopt(net.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

	net.error = "TLS setup failed";
	net.ssl = SSL_new(net.ctx);
	if (!net.ssl || !SSL_set_tlsext_host_name(net.ssl, host) ||
	    !SSL_set1_host(net.ssl, host) || !SSL_set_fd(net.ssl, net.fd)) {
		net_close();
		return 0;
	}
	if (net.session && net.session_host == host)
		SSL_set_session(net.ssl, net.session);
	net.error = "TLS handshake failed";
	do {
		ERR_clear_error();
		r = SSL_connect(net.ssl);
	} while (r != 1 && tls_retry(r, deadline));
	if (r != 1) {
		if (SSL_get_verify_result(net.ssl) != X509_V_OK)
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
		r = SSL_read(net.ssl, buf.p + buf.len, (int)(buf.cap - buf.len - 1));
	} while (r <= 0 && tls_retry(r, deadline));
	if (r > 0) {
		buf.len += (size_t)r;
		buf.p[buf.len] = 0;
		return 1;
	}
	return SSL_get_error(net.ssl, r) == SSL_ERROR_ZERO_RETURN ? 0 : -1;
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
		r = SSL_write(net.ssl, req, reqlen);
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

static int http_get(const char *host, const char *path, const char **body)
{
	char req[512];
	int64_t deadline = mono_ms() + HTTP_TIMEOUT;
	int n = snprintf(req, sizeof req,
		"GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: dctick/" VERSION "\r\n"
		"Accept: application/json\r\n\r\n", path, host);

	if (n < 0 || n >= (int)sizeof req)
		return 0;
	if (buf.cap > KEEP_BUFFER) { /* give memory back after large replies */
		free(buf.p);
		buf.p = NULL;
		buf.cap = 0;
	}
	while (!quit) {
		int reused = net.ssl && net.host == host;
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

/* These cover exactly what the two APIs return; this is no general parser. */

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

static int valid_time(double ms)
{
	return ms > 0 && ms < 1e14;
}

static enum result http_error(struct coin *c, int status, const char *who)
{
	if (!status)
		fail(c, "%s: %s", who, net.error);
	else if (status == 429 || status == 418)
		fail(c, "%s: rate limit reached", who);
	else
		fail(c, "%s: HTTP error %d", who, status);
	return E_FAIL;
}

static enum result binance_ticker(struct coin *c, const char *pair)
{
	char path[128];
	const char *b, *end;
	double price, open;
	int status;

	snprintf(path, sizeof path, "/api/v3/ticker/24hr?type=MINI&symbol=%s", pair);
	status = http_get(BINANCE_HOST, path, &b);
	if (status == 400 || status == 403 || status == 451)
		return E_NOTFOUND;
	if (status != 200)
		return http_error(c, status, "Binance");
	end = b + strlen(b);
	price = json_num(b, end, "lastPrice");
	/* Delisted pairs keep answering with their final, long outdated price. */
	if (!valid_price(price) ||
	    json_num(b, end, "closeTime") / 1000 < (double)time(NULL) - 86400)
		return E_NOTFOUND;
	open = json_num(b, end, "openPrice");
	c->price = price;
	c->change = open > 0 ? (price / open - 1) * 100 : 0;
	c->high = json_num(b, end, "highPrice");
	c->low = json_num(b, end, "lowPrice");
	c->volume = json_num(b, end, "quoteVolume");
	c->updated = time(NULL);
	return OK;
}

static struct point *series_alloc(struct series *s, int cap)
{
	if (!s->v)
		s->v = malloc((size_t)cap * sizeof *s->v);
	return s->v;
}

static enum result binance_history(struct coin *c, int r)
{
	const struct range *rg = &ranges[r];
	struct series *s = &c->s[r];
	int cap = rg->limit + 1, n, status;
	int64_t now = time(NULL);
	char path[160];
	const char *p;

	n = snprintf(path, sizeof path, "/api/v3/klines?symbol=%s&interval=%s&limit=%d",
	             c->id, rg->interval, rg->limit);
	/* Fetch only new candles when the old ones are still usable. */
	if (s->n && now - s->v[s->n - 1].t < (int64_t)rg->limit * rg->step)
		snprintf(path + n, sizeof path - (size_t)n, "&startTime=%lld",
		         (long long)(s->v[s->n - 1].t - rg->step) * 1000);
	else
		s->n = 0;
	status = http_get(BINANCE_HOST, path, &p);
	if (status != 200)
		return http_error(c, status, "Binance");
	if (!series_alloc(s, cap)) {
		fail(c, "out of memory");
		return E_FAIL;
	}
	p += *p == '[';
	while ((p = strchr(p, '['))) {
		double f[5]; /* open time, open, high, low, close */
		struct point pt;
		int i;
		p++;
		for (i = 0; i < 5 && p; i++)
			p = json_value(p, &f[i]);
		if (!p)
			break;
		if (!valid_time(f[0]) || !valid_price(f[1]) || !valid_price(f[2]) ||
		    !valid_price(f[3]) || !valid_price(f[4]))
			continue;
		pt = (struct point){ (int64_t)(f[0] / 1000) + rg->step, f[4],
		                     (float)f[2], (float)f[3] };
		if (!s->n) /* start the line from the first candle's open */
			s->v[s->n++] = (struct point){ pt.t - rg->step, f[1],
			                               (float)f[1], (float)f[1] };
		if (pt.t < s->v[s->n - 1].t)
			continue;
		if (pt.t > s->v[s->n - 1].t) {
			if (s->n == cap)
				memmove(s->v, s->v + 1, (size_t)--s->n * sizeof *s->v);
			s->n++;
		}
		s->v[s->n - 1] = pt;
	}
	s->fetched = mono_ms();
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
	status = http_get(GECKO_HOST, path, &p);
	if (status != 200)
		return http_error(c, status, "CoinGecko");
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

static enum result gecko_ticker(struct coin *c)
{
	char path[200], cc[12], sym[16];
	const char *b, *end;
	double price;
	int status;

	to_case(cc, sizeof cc, currency, 0);
	snprintf(path, sizeof path, "/api/v3/coins/markets?vs_currency=%s&ids=%s",
	         cc, c->id);
	status = http_get(GECKO_HOST, path, &b);
	if (status == 400 || status == 404)
		return E_NOTFOUND;
	if (status != 200)
		return http_error(c, status, "CoinGecko");
	end = b + strlen(b);
	price = json_num(b, end, "current_price");
	if (!valid_price(price))
		return E_NOTFOUND;
	if (json_str(b, end, "symbol", sym, sizeof sym))
		to_case(c->sym, sizeof c->sym, sym, 1);
	json_str(b, end, "name", c->name, sizeof c->name);
	c->price = price;
	c->change = json_num(b, end, "price_change_percentage_24h");
	c->high = json_num(b, end, "high_24h");
	c->low = json_num(b, end, "low_24h");
	c->volume = json_num(b, end, "total_volume");
	c->mcap = json_num(b, end, "market_cap");
	c->updated = time(NULL);
	return OK;
}

static enum result gecko_history(struct coin *c, int r)
{
	struct series *s = &c->s[r];
	char path[200], cc[12];
	const char *p, *q, *end;
	int64_t from = r == R_1H ? (int64_t)time(NULL) - 3600 : 0;
	int status, count = 0, stride, k = 0;

	to_case(cc, sizeof cc, currency, 0);
	snprintf(path, sizeof path,
	         "/api/v3/coins/%s/market_chart?vs_currency=%s&days=%d",
	         c->id, cc, ranges[r].days);
	status = http_get(GECKO_HOST, path, &p);
	if (status != 200)
		return http_error(c, status, "CoinGecko");
	p = json_find(p, p + strlen(p), "prices");
	if (!p || *p != '[' || !series_alloc(s, MAX_POINTS + 1)) {
		fail(c, "CoinGecko: unexpected reply");
		return E_FAIL;
	}
	end = json_skip(p);
	for (q = ++p; q < end; q++)
		count += *q == '[';
	stride = count / MAX_POINTS + 1;
	s->n = 0;
	while ((p = memchr(p, '[', (size_t)(end - p)))) {
		double t, v;
		struct point *pt;
		const char *e = json_value(++p, &t);
		if (!e || !(e = json_value(e, &v)) || !valid_price(v) ||
		    !valid_time(t) || t / 1000 < (double)from ||
		    (s->n && (int64_t)(t / 1000) < s->v[s->n - 1].t))
			continue;
		if (k++ % stride == 0) {
			if (s->n > MAX_POINTS)
				break;
			pt = &s->v[s->n++];
			pt->h = pt->l = (float)v;
		}
		pt = &s->v[s->n - 1];
		pt->t = (int64_t)(t / 1000);
		pt->c = v;
		if ((float)v > pt->h)
			pt->h = (float)v;
		if ((float)v < pt->l)
			pt->l = (float)v;
	}
	s->fetched = mono_ms();
	return OK;
}

/* Prefer Binance (live trades); fall back to CoinGecko (nearly every coin). */
static enum result resolve(struct coin *c)
{
	enum result r = E_NOTFOUND;

	if (!strchr(c->arg, '-')) {
		snprintf(c->id, sizeof c->id, "%s%s", c->arg,
		         strcmp(currency, "USD") ? currency : "USDT");
		r = binance_ticker(c, c->id);
		if (r == OK) {
			c->src = SRC_BINANCE;
			return OK;
		}
	}
	if (quit || (r == E_FAIL && !c->fails))
		return r;
	if ((r = gecko_find(c)) == OK && (r = gecko_ticker(c)) == OK)
		c->src = SRC_GECKO;
	return r;
}

static int history_due(const struct coin *c, int r)
{
	const struct series *s = &c->s[r];
	int64_t age = mono_ms() - s->fetched;

	if (!s->fetched)
		return 1;
	if (c->src == SRC_GECKO)
		return age >= ranges[r].refresh * 1000LL;
	/* A new candle has started. The floor guards against clock skew. */
	return age >= 30000 && (!s->n || time(NULL) > s->v[s->n - 1].t);
}

static void refresh(struct coin *c)
{
	enum result res = OK;
	int r = range_sel;
	int due = mono_ms() >= c->next;

	if (!due && (c->fails || !c->src || !history_due(c, r)))
		return;
	if (!c->src)
		res = resolve(c);
	else if (due)
		res = c->src == SRC_BINANCE ? binance_ticker(c, c->id)
		                            : gecko_ticker(c);
	dirty = 1;
	if (res == OK && history_due(c, r)) {
		if (!once)
			render(); /* show the price while the chart loads */
		res = c->src == SRC_BINANCE ? binance_history(c, r)
		                            : gecko_history(c, r);
		dirty = 1;
	}
	if (quit)
		return;
	if (res == OK) {
		int64_t wait = interval_ms;
		if (c->src == SRC_GECKO && wait < GECKO_MIN_MS)
			wait = GECKO_MIN_MS;
		c->fails = 0;
		c->error[0] = 0;
		if (due)
			c->next = mono_ms() + wait;
	} else if (res == E_NOTFOUND && !c->src) {
		fail(c, "%s/%s was not found", c->arg, currency);
		c->fails = 1;
		c->next = INT64_MAX;
	} else {
		int64_t wait = 2000LL << (c->fails < 5 ? c->fails : 5);
		if (res == E_NOTFOUND)
			fail(c, "no current price available");
		if (net.retry_after > 0 && net.retry_after <= 3600 &&
		    wait < net.retry_after * 1000LL)
			wait = net.retry_after * 1000LL;
		net.retry_after = 0;
		c->fails++;
		c->next = mono_ms() + wait;
	}
}

/* ----------------------------------------------------------------- drawing */

#define BOLD   "1"
#define DIM    "90"
#define RED    "31"
#define GREEN  "32"
#define YELLOW "33"
#define CYAN   "1;36"
#define INVERT "7"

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
	if (code) {
		emits(";");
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

static void put_big(const char *code, double v)
{
	const char *unit = "";
	if (v >= 1e12)
		v /= 1e12, unit = "T";
	else if (v >= 1e9)
		v /= 1e9, unit = "B";
	else if (v >= 1e6)
		v /= 1e6, unit = "M";
	else if (v >= 1e3)
		v /= 1e3, unit = "K";
	putf(code, "%.2f%s", v, unit);
}

static void put_change(double pct)
{
	int up = pct >= 0;
	putf(up ? GREEN : RED, "%s %+.2f%%",
	     unicode ? (up ? "▲" : "▼") : (up ? "^" : "v"), pct);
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

/*
 * Line chart on a sub-cell grid: 2x4 dots per cell using Braille patterns,
 * or 1x2 with plain ASCII.
 */
static void draw_chart(const struct coin *c, const struct series *s, int h)
{
	static unsigned char cells[MAX_ROWS * MAX_COLS];
	static double label[MAX_ROWS];
	static const unsigned char bits[2][4] = { { 0x01, 0x02, 0x04, 0x40 },
	                                          { 0x08, 0x10, 0x20, 0x80 } };
	const int sx = unicode ? 2 : 1, sy = unicode ? 4 : 2;
	/*
	 * Round the right edge up to the candle size: the axis then stands still
	 * between candles and a price tick only redraws the rows it touches.
	 */
	const int snap = ranges[range_sel].step < 86400
	                 ? ranges[range_sel].step : 86400;
	int64_t t0 = s->v[0].t, t1 = (c->updated / snap + 1) * snap;
	double lo = c->price, hi = lo, step, tick;
	const char *color = c->price >= s->v[0].c ? GREEN : RED;
	int m = 0, i, x, y, w, dw, dh, dec, width, prev = -1, price_row;
	char tmp[80];

	/* The newest candle is still open; the live price takes its place. */
	while (m < s->n && s->v[m].t < t1) {
		if (s->v[m].c < lo)
			lo = s->v[m].c;
		if (s->v[m].c > hi)
			hi = s->v[m].c;
		m++;
	}
	if (!m)
		return;
	if (hi - lo < hi * 1e-6) {
		lo -= hi * 0.005;
		hi += hi * 0.005;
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
	dw = w * sx;
	dh = h * sy;
#define YPOS(v) ((int)((hi - (v)) / (hi - lo) * (dh - 1) + 0.5))

	memset(cells, 0, (size_t)(w * h));
	for (i = 0, x = 0; x < dw; x++) {
		double tx = (double)t0 + (double)(t1 - t0) * x / (dw - 1);
		double v, a, b;
		int top, bottom;
		/* Include every point this column covers so spikes survive. */
		a = hi;
		b = lo;
		while (i < m && (double)s->v[i].t <= tx) {
			if (s->v[i].c < a)
				a = s->v[i].c;
			if (s->v[i].c > b)
				b = s->v[i].c;
			i++;
		}
		if (x == dw - 1) {
			v = c->price;
		} else {
			const struct point *p = &s->v[i ? i - 1 : 0];
			double nt = (double)(i < m ? s->v[i].t : t1);
			double nv = i < m ? s->v[i].c : c->price;
			double dt = nt - (double)p->t;
			v = dt > 0 ? p->c + (nv - p->c) * (tx - (double)p->t) / dt : nv;
		}
		a = v < a ? v : a;
		b = v > b ? v : b;
		top = YPOS(b);
		bottom = YPOS(a);
		if (prev >= 0 && prev < top - 1)
			top = prev + 1;
		if (prev > bottom + 1)
			bottom = prev - 1;
		for (y = top; y <= bottom; y++)
			cells[y / sy * w + x / sx] |= bits[x % sx][y % sy];
		prev = YPOS(v);
	}

	memset(label, 0, sizeof label);
	for (tick = (double)(int64_t)(lo / step) * step; tick <= hi; tick += step)
		if (tick >= lo)
			label[YPOS(tick) / sy] = tick;
	price_row = YPOS(c->price) / sy;

	for (y = 0; y < h; y++) {
		const unsigned char *line = cells + y * w;
		begin_row();
		for (x = 0; x < w; x++) {
			unsigned b = line[x];
			if (!b) {
				int grid = label[y] > 0 && x % 4 == 0;
				put(grid ? DIM : NULL, !grid ? " " : unicode ? "·" : ".");
			} else if (unicode) {
				char u[4] = { (char)0xE2, (char)(0xA0 | b >> 6),
				              (char)(0x80 | (b & 0x3F)), 0 };
				put(color, u);
			} else {
				put(color, b == 1 ? "'" : b == 2 ? "," : "|");
			}
		}
		if (y == price_row) {
			put(NULL, " ");
			set_sgr(INVERT);
			putf(INVERT, " %*s ", width,
			     fmt_price(tmp, sizeof tmp, c->price, dec));
		} else if (label[y] > 0) {
			putf(DIM, "  %*s", width,
			     fmt_price(tmp, sizeof tmp, label[y], dec));
		}
		end_row();
	}
	begin_row();
	draw_time_axis(t0, t1, w);
	end_row();
#undef YPOS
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

static void draw_header(const struct coin *c)
{
	const char *quote = c->src == SRC_BINANCE && !strcmp(currency, "USD")
	                    ? "USDT" : currency;
	char right[48], stamp[12];
	time_t t = (time_t)c->updated;
	struct tm tm;
	int i, n;

	if (ncoins > 1) {
		begin_row();
		for (i = 0; i < ncoins; i++)
			putf(i == cur ? INVERT : DIM, " %s ", coins[i].sym);
		end_row();
	}

	begin_row();
	if (!c->updated) {
		putf(CYAN, " %s", c->sym);
		end_row();
		return;
	}
	putf(CYAN, " %s/%s", c->sym, quote);
	put(NULL, "  ");
	put_price(BOLD, c->price);
	put(NULL, "  ");
	put_change(c->change);
	put(DIM, " 24h");
	localtime_r(&t, &tm);
	strftime(stamp, sizeof stamp, "%H:%M:%S", &tm);
	n = snprintf(right, sizeof right, "%s %s",
	             c->src == SRC_BINANCE ? "Binance" : "CoinGecko", stamp);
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
		putf(i == range_sel ? INVERT : DIM, " %s ", ranges[i].name);
	/* The 24h figures are already in the header. */
	if (c->updated && s->n && range_sel != R_24H) {
		double hi = c->price, lo = c->price;
		for (i = 0; i < s->n; i++) {
			if (s->v[i].h > hi)
				hi = s->v[i].h;
			if (s->v[i].l < lo)
				lo = s->v[i].l;
		}
		put(NULL, "  ");
		put_change((c->price / s->v[0].c - 1) * 100);
		if (col + 34 <= cols) {
			put(DIM, "  High ");
			put_price(NULL, hi);
			put(DIM, "  Low ");
			put_price(NULL, lo);
		}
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
	draw_header(c);
	if (row < rows)
		draw_ranges(c, s);
	last = once ? rows : rows - 1;
	h = last - row - 1; /* one row for the time axis */
	if (h >= 3 && s->n && c->updated)
		draw_chart(c, s, h);
	if (once) {
		write_all(frame, flen);
		return;
	}
	while (row < last) {
		begin_row();
		if (!s->n && !c->fails && row == last - h / 2 - 1)
			put(DIM, "  Loading...");
		end_row();
	}
	if (row < rows) {
		begin_row();
		if (c->error[0])
			putf(YELLOW, " %s%s", c->error,
			     c->next == INT64_MAX ? "" : " - retrying, r = now");
		else
			putf(DIM, " 1-7 or %s range  %sr refresh  q quit",
			     unicode ? "←/→" : "left/right",
			     ncoins > 1 ? "tab coin  " : "");
		end_row();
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
	if (r >= 0 && r < NRANGES && r != range_sel) {
		range_sel = r;
		dirty = 1;
	}
}

static void select_coin(int delta)
{
	if (ncoins > 1) {
		cur = (cur + delta + ncoins) % ncoins;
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
	for (i = 0; i < n; i++) {
		char ch = k[i];
		if (ch == 27 && i + 2 < n && (k[i + 1] == '[' || k[i + 1] == 'O')) {
			i += 2;
			ch = k[i];
			if (ch == 'C')
				select_range(range_sel + 1);
			else if (ch == 'D')
				select_range(range_sel - 1);
			else if (ch == 'A' || ch == 'Z')
				select_coin(-1);
			else if (ch == 'B')
				select_coin(1);
		} else if (ch == 'q' || ch == 'Q' || ch == 3) {
			quit = 1;
		} else if (ch >= '1' && ch < '1' + NRANGES) {
			select_range(ch - '1');
		} else if (ch == '\t') {
			select_coin(1);
		} else if (ch == 'r' && coins[cur].next != INT64_MAX) {
			coins[cur].next = 0;
		} else if (ch == 26) {
			suspend_req = 1;
		}
	}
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
	struct sigaction sa = { .sa_handler = on_signal };
	sigset_t block;
	size_t i;

	sigemptyset(&block);
	for (i = 0; i < sizeof sigs / sizeof *sigs; i++) {
		sigaction(sigs[i], &sa, NULL);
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

/* -------------------------------------------------------------------- main */

static void usage(FILE *f)
{
	fputs("Usage: dctick [options] COIN...\n"
	      "\n"
	      "Live cryptocurrency prices and charts in the terminal.\n"
	      "\n"
	      "COIN is a ticker such as night or btc, or a CoinGecko id that\n"
	      "contains a dash, such as midnight-3.\n"
	      "\n"
	      "Options:\n"
	      "  -r, --range RANGE     1h, 24h, 7d, 30d, 90d, 1y or all (default 24h)\n"
	      "  -c, --currency CODE   quote currency (default usd)\n"
	      "  -i, --interval SEC    refresh interval, 1-3600 (default 5)\n"
	      "  -1, --once            print once and exit\n"
	      "      --ascii           draw with plain ASCII characters\n"
	      "      --unicode         draw with Braille characters\n"
	      "      --no-color        disable colors (also: NO_COLOR)\n"
	      "  -h, --help            show this help\n"
	      "  -V, --version         show version\n"
	      "\n"
	      "Keys: 1-7 or left/right = range, tab = next coin, r = refresh, q = quit\n",
	      f);
}

static void die(const char *what, const char *arg)
{
	fprintf(stderr, "dctick: %s%s%s\nTry 'dctick --help'.\n", what,
	        arg ? ": " : "", arg ? arg : "");
	exit(2);
}

static void add_coin(const char *s)
{
	struct coin *c = &coins[ncoins];
	if (*s == '$')
		s++;
	if (ncoins == MAX_COINS)
		die("too many coins, the limit is 16", NULL);
	if (!is_word(s, "-") || strlen(s) >= sizeof c->arg)
		die("invalid coin", s);
	to_case(c->arg, sizeof c->arg, s, 1);
	to_case(c->sym, sizeof c->sym, s, 1);
	ncoins++;
}

static void parse_args(int argc, char **argv)
{
	int i, only_coins = 0;

	for (i = 1; i < argc; i++) {
		const char *a = argv[i], *v;
#define IS(s, l) ((s && !strcmp(a, s)) || !strcmp(a, l))
#define VALUE() (i + 1 < argc ? argv[++i] : (die("missing value for", a), ""))
		if (only_coins || a[0] != '-') {
			add_coin(a);
		} else if (!strcmp(a, "--")) {
			only_coins = 1;
		} else if (IS("-h", "--help")) {
			usage(stdout);
			exit(0);
		} else if (IS("-V", "--version")) {
			puts("dctick " VERSION);
			exit(0);
		} else if (IS("-1", "--once")) {
			once = 1;
		} else if (IS(NULL, "--ascii")) {
			unicode = 0;
		} else if (IS(NULL, "--unicode")) {
			unicode = 1;
		} else if (IS(NULL, "--no-color")) {
			use_color = 0;
		} else if (IS("-r", "--range")) {
			int r;
			v = VALUE();
			for (r = 0; r < NRANGES && strcasecmp(v, ranges[r].name); r++)
				;
			if (r == NRANGES)
				die("unknown range", v);
			range_sel = r;
		} else if (IS("-c", "--currency")) {
			v = VALUE();
			if (!is_word(v, "") || strlen(v) > 8)
				die("invalid currency", v);
			to_case(currency, sizeof currency, v, 1);
		} else if (IS("-i", "--interval")) {
			char *end;
			long n;
			v = VALUE();
			n = strtol(v, &end, 10);
			if (end == v || *end || n < 1 || n > 3600)
				die("interval must be 1-3600 seconds", v);
			interval_ms = (int)n * 1000;
		} else if (a[1] != '-' && strlen(a) > 2) {
			add_coin(a + 1); /* "-night" works as well */
		} else {
			die("unknown option", a);
		}
#undef IS
#undef VALUE
	}
	if (!ncoins) {
		usage(stderr);
		exit(2);
	}
}

static int run_once(void)
{
	int status = 0;
	for (cur = 0; cur < ncoins && !quit; cur++) {
		struct coin *c = &coins[cur];
		refresh(c);
		if (c->error[0]) {
			fprintf(stderr, "dctick: %s\n", c->error);
			status = 1;
		}
		if (c->updated) {
			int n = ncoins;
			ncoins = 1; /* no tab bar */
			resized = 1;
			render();
			ncoins = n;
		}
	}
	return quit ? 1 : status;
}

int main(int argc, char **argv)
{
	const char *nc = getenv("NO_COLOR"), *term = getenv("TERM");

	unicode = locale_is_utf8();
	if ((nc && *nc) || !isatty(STDOUT_FILENO) || (term && !strcmp(term, "dumb")))
		use_color = 0;
	parse_args(argc, argv);
	if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
		once = 1;

	setenv("RES_OPTIONS", "timeout:2 attempts:2", 0); /* bound DNS stalls */
	prctl(PR_SET_TIMERSLACK, 50000000UL); /* let the kernel batch wakeups */
	setup_signals();
	if (!net_init()) {
		fputs("dctick: cannot initialize TLS\n", stderr);
		return 1;
	}
	if (once)
		return run_once();

	atexit(tui_leave);
	tui_enter();
	while (!quit) {
		struct coin *c = &coins[cur];
		struct pollfd p = { STDIN_FILENO, POLLIN, 0 };

		if (suspend_req) {
			suspend_req = 0;
			tui_leave();
			raise(SIGTSTP);
			tui_enter();
		}
		if (dirty || resized)
			render();
		refresh(c);
		if (c->next == INT64_MAX && ncoins == 1) {
			tui_leave();
			fprintf(stderr, "dctick: %s\n", c->error);
			return 1;
		}
		if (dirty || resized)
			render();
		/* A key pressed during the request may have changed the view. */
		if (quit || suspend_req || c != &coins[cur] ||
		    (!c->fails && history_due(c, range_sel)))
			continue;
		if (wait_fds(&p, 1, c->next - mono_ms()) > 0)
			read_keys();
	}
	net_close();
	return 0;
}
