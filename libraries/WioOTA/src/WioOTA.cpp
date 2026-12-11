#include "WioOTA.h"
#include "wioota_layout.h"
#include "wioota_flash.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AIRCR	(*(volatile uint32_t *)0xe000ed0cUL)

static char s_buf[WIOOTA_CHUNK + 1];	/* shared by log POST / poll / chunk GET */
static char s_rx[WIOOTA_CHUNK + 2048];	/* raw HTTP response (headers + body) */

static void ota_logf(Print *out, const char *fmt, ...)
{
	char b[96];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	out->print(b);
}

static void system_reset(void)
{
	__asm volatile("dsb");
	AIRCR = 0x05fa0004UL;		/* VECTKEY | SYSRESETREQ */
	for (;;)
		;
}

WioOTA::WioOTA()
	: _wio(NULL), _base(NULL), _interval(10000), _last(0), _first(true),
	  _handler(NULL), _echo(NULL), _timing(false), _serial(NULL), _slen(0), _sfw(false),
	  _sfwLen(0), _sfwCrc(0), _sfwOff(0), _sfwLast(0), _lastOk(0), _offlineReset(600000UL), _polling(true),
	  _head(0), _tail(0)
{
}

void WioOTA::begin(WioLTE &wio, const char *baseUrl, unsigned long intervalMs)
{
	_wio = &wio;
	_base = baseUrl;
	parseUrl(baseUrl);
	_interval = intervalMs;
	_first = true;
	_lastOk = millis();
	bootReport();
}

/* Split "http://host[:port][/path]" into host, port, path. */
static void split_url(const char *u, char *host, int hostSize, int *port, char *path, int pathSize)
{
	const char *p = u, *h;
	int n;

	if (strncmp(p, "http://", 7) == 0)
		p += 7;
	h = p;
	while (*p && *p != ':' && *p != '/')
		p++;
	n = p - h < hostSize - 1 ? p - h : hostSize - 1;
	memcpy(host, h, n);
	host[n] = 0;
	*port = 80;
	if (*p == ':') {
		*port = atoi(p + 1);
		while (*p && *p != '/')
			p++;
	}
	snprintf(path, pathSize, "%s", *p ? p : "/");
}

void WioOTA::parseUrl(const char *u)
{
	split_url(u, _host, sizeof(_host), &_port, _path, sizeof(_path));
}

int WioOTA::request(const char *method, const char *url, const char *body, int bodyLen,
	char *out, int outSize, int *status)
{
	char host[64], path[256];
	int port;

	if (_wio == NULL)
		return -1;
	split_url(url, host, sizeof(host), &port, path, sizeof(path));
	return httpTo(host, port, path, NULL, method, body, bodyLen, out, outSize, status);
}

int WioOTA::http(const char *method, const char *query, const char *body, int bodyLen,
	char *out, int outSize, int *status)
{
	return httpTo(_host, _port, _path, query, method, body, bodyLen, out, outSize, status);
}

static int ci_prefix(const char *s, const char *pre)
{
	for (; *pre; s++, pre++)
		if ((*s | 0x20) != (*pre | 0x20))
			return 0;
	return 1;
}

/*
 * One HTTP/1.1 request over a plain TCP socket (AT+QIOPEN etc.).
 * The module's own HTTP client (AT+QHTTPGET/POST) was seen to wait ~30 s
 * before connecting on every other request; raw sockets do not.
 * Returns the body length copied to out (NUL-terminated), or -1.
 */
int WioOTA::httpTo(const char *host, int port, const char *path, const char *query,
	const char *method, const char *body, int bodyLen, char *out, int outSize, int *status)
{
	char hdr[384];
	int id, n, got = 0, hl, clen = -1, off;
	unsigned long t0;
	char *p, *end;

	*status = -1;
	id = _wio->SocketOpen(host, port, WioLTE::SOCKET_TCP);
	if (id < 0)
		return -1;
	n = snprintf(hdr, sizeof(hdr),
		"%s %s%s%s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n"
		"Content-Type: text/plain\r\nContent-Length: %d\r\n\r\n",
		method, path, query ? (strchr(path, '?') ? "&" : "?") : "", query ? query : "",
		host, port, bodyLen);
	if (n >= (int)sizeof(hdr) || !_wio->SocketSend(id, (const byte *)hdr, n))
		goto fail;
	for (off = 0; off < bodyLen; off += n) {
		n = bodyLen - off < 1024 ? bodyLen - off : 1024;
		if (!_wio->SocketSend(id, (const byte *)body + off, n))
			goto fail;
	}
	/* Read until Content-Length is satisfied (the server always sends it). */
	t0 = millis();
	while (millis() - t0 < 30000) {
		if ((int)sizeof(s_rx) - 1 - got < 1500)
			break;			/* QIRD may return up to 1500 bytes */
		n = _wio->SocketReceive(id, (byte *)s_rx + got, sizeof(s_rx) - 1 - got);
		if (n < 0)
			goto fail;
		if (n == 0) {
			delay(10);
			continue;
		}
		got += n;
		s_rx[got] = 0;
		end = strstr(s_rx, "\r\n\r\n");
		if (end == NULL)
			continue;
		hl = end + 4 - s_rx;
		if (clen < 0) {
			*status = strncmp(s_rx, "HTTP/1.", 7) == 0 ? atoi(s_rx + 9) : -1;
			for (p = s_rx; p && p < end; p = strstr(p, "\r\n") ? strstr(p, "\r\n") + 2 : NULL)
				if (ci_prefix(p, "content-length:"))
					clen = atoi(p + 15);
			if (clen < 0)
				goto fail;	/* no chunked support; the server sends a length */
		}
		if (got - hl >= clen)
			break;
	}
	_wio->SocketClose(id);
	end = strstr(s_rx, "\r\n\r\n");
	if (got == 0 || end == NULL || clen < 0 || got - (end + 4 - s_rx) < clen || clen > outSize - 1)
		return -1;
	memcpy(out, end + 4, clen);
	out[clen] = 0;
	return clen;
fail:
	_wio->SocketClose(id);
	return -1;
}

/* Describe what the bootloader did with the last update record. */
void WioOTA::bootReport()
{
	const struct wioota_meta *m = (const struct wioota_meta *)WIOOTA_META_ADDR;

	if (m->magic != WIOOTA_MAGIC)
		print("wioota: boot (no update record; written by DFU)\n");
	else if (m->fail == 0)
		ota_logf(this, "wioota: boot (update REJECTED by bootloader: staging crc != %08lx)\n",
			(unsigned long)m->crc);
	else if (m->done == 0)
		ota_logf(this, "wioota: boot (running image %lu bytes crc %08lx, installed by bootloader)\n",
			(unsigned long)m->len, (unsigned long)m->crc);
	else
		print("wioota: boot (update record pending; bootloader did not copy it)\n");
}

uint32_t WioOTA::currentCrc() const
{
	const struct wioota_meta *m = (const struct wioota_meta *)WIOOTA_META_ADDR;

	if (m->magic == WIOOTA_MAGIC && m->done == 0 && m->fail != 0)
		return m->crc;
	return 0;
}

size_t WioOTA::write(uint8_t c)
{
	if (_echo)
		_echo->write(c);
	if (_head - _tail >= WIOOTA_LOG_SIZE)
		return 0;		/* full: drop newest */
	_log[_head % WIOOTA_LOG_SIZE] = c ? c : '?';
	_head++;
	return 1;
}

void WioOTA::url(char *buf, int size, const char *query)
{
	const char *sep = strchr(_base, '?') ? "&" : "?";

	snprintf(buf, size, "%s%s%s", _base, sep, query);
}

bool WioOTA::postLog()
{
	char rb[16];
	uint32_t n = _head - _tail, i;
	int code = 0;

	if (n == 0)
		return true;
	if (n > WIOOTA_POST_MAX)
		n = WIOOTA_POST_MAX;
	for (i = 0; i < n; i++)
		s_buf[i] = _log[(_tail + i) % WIOOTA_LOG_SIZE];
	s_buf[n] = 0;
	unsigned long t0 = millis();
	bool posted = http("POST", "a=log", s_buf, n, rb, sizeof(rb), &code) >= 0;
	if (_timing)
		ota_logf(this, "timing: log POST %lu ms ok=%d code=%d bytes=%lu\n",
			millis() - t0, posted, code, (unsigned long)n);
	if (!posted) {
		diag("wioota: log POST failed (no HTTP response; check LTE / Beam)");
		return false;
	}
	if (code != 200) {
		char m[64];

		snprintf(m, sizeof(m), "wioota: log POST HTTP %d", code);
		diag(m);
		return false;
	}
	_tail += n;
	return true;
}

bool WioOTA::fetch(char *resp, int size)
{
	char q[48];
	int len, code;

	snprintf(q, sizeof(q), "a=poll&crc=%08lx", (unsigned long)currentCrc());
	unsigned long t0 = millis();
	len = http("GET", q, NULL, 0, resp, size, &code);
	if (len >= 0 && code != 200) {
		char m[48];

		snprintf(m, sizeof(m), "wioota: poll GET HTTP %d", code);
		diag(m);
		return false;
	}
	if (_timing)
		ota_logf(this, "timing: poll GET %lu ms len=%d\n", millis() - t0, len);
	if (len < 0) {
		diag("wioota: poll GET failed (no HTTP response; check LTE / Beam)");
		return false;
	}
	resp[len] = 0;
	/* Every server reply starts with "ok"; anything else is e.g. an error page. */
	if (strncmp(resp, "ok\n", 3) != 0) {
		char m[100];
		int i;

		snprintf(m, sizeof(m), "wioota: unexpected poll reply (%d bytes): %.60s", len, resp);
		for (i = 0; m[i]; i++)
			if (m[i] == '\r' || m[i] == '\n')
				m[i] = ' ';
		diag(m);
		return false;
	}
	memmove(resp, resp + 3, len - 2);
	return true;
}

/*
 * Diagnostics go to the echo stream (USB serial) only: they describe
 * why the server could not be reached, so queueing them for the
 * server would be pointless.  Repeats are suppressed.
 */
void WioOTA::diag(const char *msg)
{
	static char last[100];

	if (_echo == NULL || strcmp(last, msg) == 0)
		return;
	strncpy(last, msg, sizeof(last) - 1);
	_echo->println(msg);
}

void WioOTA::handleLine(char *line)
{
	if (strncmp(line, "fw ", 3) == 0) {
		char *p;
		uint32_t len = strtoul(line + 3, &p, 10);
		uint32_t crc = strtoul(p, NULL, 16);

		if (crc != currentCrc())
			update(len, crc);	/* resets on success */
		return;
	}
	if (strcmp(line, "reset") == 0) {
		print("wioota: reset by command\n");
		postLog();
		system_reset();
	}
	if (strcmp(line, "poll off") == 0 || strcmp(line, "poll on") == 0) {
		_polling = line[6] == 'n';
		if (_polling)
			_lastOk = millis();	/* no offline reset for the paused time */
		ota_logf(this, "wioota: server polling %s\n", _polling ? "on" : "off");
		return;
	}
	if (strncmp(line, "offline-reset ", 14) == 0) {
		_offlineReset = strtoul(line + 14, NULL, 10) * 1000UL;
		ota_logf(this, "wioota: offline-reset %lu s%s\n", _offlineReset / 1000,
			_offlineReset ? "" : " (disabled)");
		return;
	}
	if (strncmp(line, "interval ", 9) == 0) {
		long sec = atol(line + 9);

		if (sec >= 1 && sec <= 86400) {
			_interval = sec * 1000UL;
			ota_logf(this, "wioota: interval %ld s\n", sec);
		} else {
			print("wioota: interval must be 1..86400 s\n");
		}
		return;
	}
	if (_handler)
		_handler(line);
}

bool WioOTA::poll(bool force)
{
	char *p, *line;

	pollSerial();
	if (_sfw)
		return false;		/* a serial firmware transfer is in progress */
	if (_wio == NULL || !_polling)
		return false;
	if (!force && !_first && millis() - _last < _interval)
		return false;
	_first = false;
	_last = millis();

	postLog();		/* a failed upload must not block updates */
	if (!fetch(s_buf, 1024)) {
		if (_offlineReset && millis() - _lastOk > _offlineReset) {
			ota_logf(this, "wioota: no server for %lu s, resetting to reconnect\n",
				(millis() - _lastOk) / 1000);
			system_reset();
		}
		_last = millis();
		return false;
	}
	_lastOk = millis();
	diag("wioota: server OK");

	/* Split before dispatching: an update reuses s_buf. */
	static char resp[1025];
	strcpy(resp, s_buf);
	for (p = resp; (line = strsep(&p, "\n")) != NULL; ) {
		size_t l = strlen(line);

		if (l > 0 && line[l - 1] == '\r')
			line[--l] = 0;
		if (l > 0)
			handleLine(line);
	}
	_last = millis();
	return true;
}

/* ---------------- serial: commands and firmware ---------------- */

static int b64val(int c)
{
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '+') return 62;
	if (c == '/') return 63;
	return -1;
}

/* Decode base64 (no padding needed); returns the byte count or -1. */
static int b64decode(const char *in, uint8_t *out, int max)
{
	uint32_t acc = 0;
	int bits = 0, n = 0, v;

	for (; *in && *in != '='; in++) {
		if ((v = b64val(*in)) < 0)
			return -1;
		acc = acc << 6 | v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (n >= max)
				return -1;
			out[n++] = acc >> bits;
		}
	}
	return n;
}

void WioOTA::serialReply(const char *fmt, ...)
{
	char b[96];
	va_list ap;

	if (_serial == NULL)
		return;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	_serial->print(b);
	_serial->print("\n");
}

void WioOTA::pollSerial()
{
	if (_serial == NULL)
		return;
	while (_serial->available() > 0) {
		int c = _serial->read();

		if (c == '\r' || c == '\n') {
			_sline[_slen] = 0;
			if (_slen > 0)
				serialLine(_sline);
			_slen = 0;
		} else if (_slen < (int)sizeof(_sline) - 1) {
			_sline[_slen++] = c;
		}
	}
	/* An abandoned transfer must not keep the network polls off forever. */
	if (_sfw && millis() - _sfwLast > 120000UL) {
		_sfw = false;
		print("wioota: serial firmware transfer timed out\n");
	}
}

/*
 * "@fw <len> <crc hex>"	start: erases the staging area		-> "@ok 0"
 * "@d <off> <base64>"	data at off (must follow the previous)	-> "@ok <next off>"
 * "@end"			check the CRC, record, reset		-> "@done"
 * Errors answer "@err <reason>" and abort the transfer.
 */
void WioOTA::serialLine(char *line)
{
	static uint8_t chunk[768];
	struct wioota_meta m;
	char *p;
	int n;

	if (line[0] != '@') {
		handleLine(line);
		return;
	}
	_sfwLast = millis();
	if (strncmp(line, "@fw ", 4) == 0) {
		_sfwLen = strtoul(line + 4, &p, 10);
		_sfwCrc = strtoul(p, NULL, 16);
		_sfwOff = 0;
		if (_sfwLen == 0 || _sfwLen > WIOOTA_APP_SIZE) {
			_sfw = false;
			serialReply("@err bad size %lu", (unsigned long)_sfwLen);
			return;
		}
		wf_unlock();
		n = wf_erase_range(WIOOTA_STAGE_ADDR, _sfwLen);
		wf_lock();
		if (n) {
			_sfw = false;
			serialReply("@err erase failed");
			return;
		}
		_sfw = true;
		ota_logf(this, "wioota: serial update %lu bytes crc %08lx\n",
			(unsigned long)_sfwLen, (unsigned long)_sfwCrc);
		serialReply("@ok 0");
		return;
	}
	if (!_sfw) {
		serialReply("@err no transfer");
		return;
	}
	if (strncmp(line, "@d ", 3) == 0) {
		uint32_t off = strtoul(line + 3, &p, 10);

		while (*p == ' ')
			p++;
		n = b64decode(p, chunk, sizeof(chunk));
		if (off != _sfwOff || n <= 0 || off + n > _sfwLen) {
			serialReply("@err at %lu (expected %lu)", (unsigned long)off, (unsigned long)_sfwOff);
			return;		/* keep the transfer: the host may resend */
		}
		wf_unlock();
		n = wf_program(WIOOTA_STAGE_ADDR + off, chunk, n) ? -1 : n;
		wf_lock();
		if (n < 0) {
			_sfw = false;
			serialReply("@err program failed");
			return;
		}
		_sfwOff += n;
		serialReply("@ok %lu", (unsigned long)_sfwOff);
		return;
	}
	if (strcmp(line, "@end") == 0) {
		_sfw = false;
		if (_sfwOff != _sfwLen || wf_crc32(WIOOTA_STAGE_ADDR, _sfwLen) != _sfwCrc) {
			serialReply("@err crc mismatch");
			return;
		}
		m.magic = WIOOTA_MAGIC;
		m.len = _sfwLen;
		m.crc = _sfwCrc;
		m.done = 0xffffffffUL;
		m.fail = 0xffffffffUL;
		wf_unlock();
		n = wf_erase_sector(WIOOTA_META_SECTOR) || wf_program(WIOOTA_META_ADDR, &m, sizeof(m));
		wf_lock();
		if (n) {
			serialReply("@err record write failed");
			return;
		}
		print("wioota: rebooting into firmware from serial\n");
		serialReply("@done");
		delay(200);		/* let the reply leave before USB goes away */
		system_reset();
	}
	serialReply("@err unknown %s", line);
}

bool WioOTA::update(uint32_t len, uint32_t crc)
{
	char q[64];
	uint32_t off;
	struct wioota_meta m;

	if (len == 0 || len > WIOOTA_APP_SIZE) {
		ota_logf(this, "wioota: bad image size %lu\n", (unsigned long)len);
		return false;
	}
	ota_logf(this, "wioota: update %lu bytes crc %08lx\n", (unsigned long)len, (unsigned long)crc);
	postLog();

	wf_unlock();
	if (wf_erase_range(WIOOTA_STAGE_ADDR, len)) {
		wf_lock();
		print("wioota: erase failed\n");
		return false;
	}
	for (off = 0; off < len; ) {
		uint32_t n = len - off;
		int got = -1, retry;

		if (n > WIOOTA_CHUNK)
			n = WIOOTA_CHUNK;
		snprintf(q, sizeof(q), "a=fw&o=%lu&n=%lu&crc=%08lx",
			(unsigned long)off, (unsigned long)n, (unsigned long)crc);
		for (retry = 0; retry < 3; retry++) {
			int code;

			got = http("GET", q, NULL, 0, s_buf, sizeof(s_buf), &code);
			if (code != 200)
				got = -1;
			if (got == (int)n)
				break;
		}
		if (got != (int)n || wf_program(WIOOTA_STAGE_ADDR + off, s_buf, n)) {
			wf_lock();
			ota_logf(this, "wioota: download failed at %lu\n", (unsigned long)off);
			return false;
		}
		off += n;
	}
	if (wf_crc32(WIOOTA_STAGE_ADDR, len) != crc) {
		wf_lock();
		print("wioota: crc mismatch\n");
		return false;
	}
	m.magic = WIOOTA_MAGIC;
	m.len = len;
	m.crc = crc;
	m.done = 0xffffffffUL;
	m.fail = 0xffffffffUL;
	if (wf_erase_sector(WIOOTA_META_SECTOR) ||
	    wf_program(WIOOTA_META_ADDR, &m, sizeof(m))) {
		wf_lock();
		print("wioota: record write failed\n");
		return false;
	}
	wf_lock();
	print("wioota: rebooting into new firmware\n");
	postLog();
	system_reset();
	return true;
}
