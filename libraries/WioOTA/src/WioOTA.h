/*
 * WioOTA - log upload, command polling and self firmware update for
 * Wio LTE over SORACOM (Beam / HTTP).
 *
 *	#include <WioLTEforArduino.h>
 *	#include <WioOTA.h>
 *
 *	WioLTE Wio;
 *	WioOTA Ota;
 *
 *	void setup() {
 *		... Wio.Init(), TurnOnOrReset(), Activate() ...
 *		Ota.begin(Wio, "http://beam.soracom.io:18080/");
 *		Ota.onCommand(handler);
 *	}
 *	void loop() {
 *		Ota.println("hello");	// buffered, sent on the next poll
 *		Ota.poll();		// call often; talks to the server every interval
 *	}
 *
 * The sketch must be linked for the bootloader (start 0x08010000); see
 * the repository README for the arduino-cli build properties.
 */
#ifndef WIOOTA_H
#define WIOOTA_H

#include <Arduino.h>
#include <WioLTEforArduino.h>

#ifndef WIOOTA_LOG_SIZE
#define WIOOTA_LOG_SIZE		4096
#endif
#ifndef WIOOTA_POST_MAX
#define WIOOTA_POST_MAX		1024	/* log bytes per request */
#endif
#ifndef WIOOTA_CHUNK
#define WIOOTA_CHUNK		16384	/* firmware bytes per request */
#endif

class WioOTA : public Print {
public:
	typedef void (*CommandHandler)(const char *line);

	WioOTA();

	/* baseUrl: server endpoint, e.g. "http://beam.soracom.io:18080/" */
	void begin(WioLTE &wio, const char *baseUrl, unsigned long intervalMs = 15000);
	void setInterval(unsigned long intervalMs) { _interval = intervalMs; }
	void onCommand(CommandHandler handler) { _handler = handler; }
	/* Also copy log output to another stream (e.g. SerialUSB). */
	void setEcho(Print *echo) { _echo = echo; }
	/*
	 * Take commands and firmware from a serial port too (e.g. SerialUSB),
	 * read on every poll() call.  A plain line is a command, as from the
	 * server; "@fw" / "@d" / "@end" lines carry a firmware image (see
	 * web/app.js), which is checked and installed like an OTA update.
	 * Also echoes the log there unless setEcho() chose another stream.
	 */
	void setSerial(Stream *s) { _serial = s; if (!_echo) _echo = s; }
	/*
	 * Reset (and so reconnect LTE) when the server has not answered for
	 * this long; 0 disables.  Default 10 minutes.  The built-in command
	 * "offline-reset <s>" changes it.
	 */
	void setOfflineReset(unsigned long ms) { _offlineReset = ms; }
	/*
	 * Pause / resume the periodic server polls (also the built-in commands
	 * "poll off" / "poll on").  Serial input is still handled while paused.
	 */
	void setPolling(bool on) { _polling = on; }
	/*
	 * One HTTP request to any http:// URL over a plain TCP socket (the same
	 * path the server polls use).  Returns the body length copied to out
	 * (NUL-terminated) or -1; *status gets the HTTP status or -1.
	 */
	int request(const char *method, const char *url, const char *body, int bodyLen,
		char *out, int outSize, int *status);
	/* Log how long each HTTP request took ("timing: ..." lines). */
	void setTiming(bool on) { _timing = on; }

	/*
	 * Call from loop().  When the interval has elapsed (or force is
	 * true) it uploads buffered log, fetches commands and, if the
	 * server offers a different firmware, downloads it and resets.
	 * Returns true if the server was reached.
	 */
	bool poll(bool force = false);

	/* Print what the bootloader did at the last reset (called by begin()). */
	void bootReport();

	/* CRC-32 of the running image as recorded by the bootloader (0 if unknown). */
	uint32_t currentCrc() const;

	virtual size_t write(uint8_t c);
	using Print::write;

private:
	bool postLog();
	void pollSerial();
	void serialLine(char *line);
	void serialReply(const char *fmt, ...);
	void diag(const char *msg);
	bool fetch(char *resp, int size);
	void handleLine(char *line);
	bool update(uint32_t len, uint32_t crc);
	void url(char *buf, int size, const char *query);
	void parseUrl(const char *u);
	int http(const char *method, const char *query, const char *body, int bodyLen,
		char *out, int outSize, int *status);
	int httpTo(const char *host, int port, const char *path, const char *query,
		const char *method, const char *body, int bodyLen, char *out, int outSize, int *status);

	WioLTE *_wio;
	const char *_base;
	char _host[64];
	int _port;
	char _path[96];
	unsigned long _interval;
	unsigned long _last;
	bool _first;
	CommandHandler _handler;
	Print *_echo;
	bool _timing;
	Stream *_serial;
	char _sline[1024];
	int _slen;
	bool _sfw;
	uint32_t _sfwLen, _sfwCrc, _sfwOff;
	unsigned long _sfwLast;
	unsigned long _lastOk;
	unsigned long _offlineReset;
	bool _polling;

	char _log[WIOOTA_LOG_SIZE];
	volatile uint32_t _head, _tail;	/* free-running indices */
};

#endif
