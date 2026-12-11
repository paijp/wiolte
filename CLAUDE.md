# Notes for Claude: driving a Wio LTE board with this repository

This repository lets Claude build firmware for a Wio LTE (STM32F439 + EC21),
put it on the board and read what it does, through a server Claude can reach
with a shell (e.g. an `exec_command` connector) and a browser tab the user
keeps open. Read README.md for the design; this file is the operating manual.

Site-specific details (host name, install directory, device IDs, tokens) are
deliberately not in this repository. On the server, find the install with
`ls /var/www/*/wiolte-serial` (or ask the user); the directory holding
`wiolte-serial` also holds `index.php`, `serial.php`, `data/` and `web/`.

## Rules

- **Never overwrite `data/<ID>/firmware.bin` without keeping the old one**
  (`cp -p firmware.bin firmware.bin.bak-<crc>`). Other chats use the same
  board and server; a replaced image is installed by the board on its next
  poll. Check `ls -l data/<ID>/` and the end of `data/<ID>/log.txt` first.
- Any image you give the board must contain WioOTA (`Ota.poll()` in
  `loop()`, `Ota.setSerial(&SerialUSB)`), or the next update needs DFU mode
  and the user's hands.
- The board's ID is the IMSI or IMEI Beam adds; `ls data/` shows it.

## Three ways to reach the board

| | needs | how |
|---|---|---|
| OTA over LTE | the server reachable from the board | put the image at `data/<ID>/firmware.bin`; the board fetches it on its next poll (15 s default) and resets |
| Commands over LTE | same | `echo "<command>" >> data/<ID>/cmd.txt`; replies appear in `data/<ID>/log.txt` |
| USB serial through the browser | the user has the page open (`web/#t=<token>`) and connected | `./wiolte-serial ...` below; works while the server's LTE path is down |

Built-in commands (any firmware with WioOTA, over LTE or USB serial):
`reset`, `interval <s>`, `poll off` / `poll on`, `offline-reset <s>` (0 disables
the reset after 10 min without the server).

## USB serial relay (`wiolte-serial`, run in the install directory as root)

```
./wiolte-serial new [hours]          mint a token, print the page URL for the user
./wiolte-serial list                 tokens, expiry, log size
./wiolte-serial tail [token] [bytes] end of the serial log (default: newest token)
./wiolte-serial send "<line>"        type a line to the board
./wiolte-serial run "<command>" [sec]  send, then print the board's reply until
                                     "agent: done|error" (OtaAgent) or sec seconds
./wiolte-serial flash <file.bin>     write an application image (0x08010000)
                                     over USB serial; the board resets afterwards
```

The page polls for jobs every 3 s and only while its serial port is
connected. After any reset of the board (flash, `reset`, OTA) USB
re-enumerates: on Android the user must tap "reconnect" on the page (it
vibrates); until then jobs wait. So prefer commands that do not reset.

Lines in the serial log: `· ...` are the page's own messages; `[12345] <- AT...`
are the WioLTE library's AT trace (OtaDiag only); everything else is the board.

## OtaAgent: network tests without reflashing

`rel/OtaAgent.ino.bin` (also in releases) takes test commands over USB serial
or `cmd.txt`, runs them over LTE and prints the result, then
`agent: done <command>`:

```
http get <url>                 HTTP/1.1 over a TCP socket (WioOTA's path)
http post <url> <body>
qhttp get <url>                the EC21's own HTTP client (AT+QHTTP*); for comparison
qhttp post <url> <body>
tcp <host> <port> <text>       raw TCP, \r \n \t escapes
at <AT command>                every reply line, e.g. at AT+CSQ, at AT+CEREG?
rssi
lte status | lte reattach | lte off | lte on
repeat <n> <ms> <command>      n runs; prints min/median/max ms and failures
ping, led <r> <g> <b>
```

OtaAgent answers serial commands from boot, before LTE is up (it retries
LTE every 10 s in the background), so `at ...` works even with no SIM.

Typical session (server reachable or not, as long as the page is connected):

```
./wiolte-serial run "poll off"                       # stop the periodic server polls
./wiolte-serial run "repeat 20 1000 http get http://beam.soracom.io:18080/?a=poll&crc=0" 120
./wiolte-serial run "at AT+QIDNSGIP=1,\"beam.soracom.io\"" 20
./wiolte-serial run "poll on"
```

URLs through SORACOM Beam's website entry point are
`http://beam.soracom.io:18080/<path>`; Beam forwards to the server it is
configured for, adding `X-Soracom-IMSI` / `X-Soracom-IMEI`.

## Building

CI (`.github/workflows/build.yml`) builds the bootloader and the examples on
every push and commits the images to `rel/` on main. A sketch of your own
needs the same build properties (see README.md, "スケッチ"):
`build.ldscript=ld/flash.ld`, `build.vect=VECT_TAB_FLASH`. This container
cannot reach the Arduino package servers; build through CI.

## Known behaviour

- Measured with OtaAgent on SORACOM (rssi -83): `http get` through Beam,
  10 runs, min 253 / median 321 / max 721 ms. The EC21's own client
  (`qhttp get`) was ~0.3 s too once the server sent `Connection: close`
  and nginx had `keepalive_timeout 0` for the endpoint.
- With no SIM, WioLTE's `TurnOnOrReset()` fails although the module
  answers `AT`; `at AT+CPIN?` then says `+CME ERROR: 10`.

- The EC21's HTTP client (`AT+QHTTPGET/POST`) waits ~30 s before connecting
  on about every other request. WioOTA uses plain sockets (~0.24 s median).
- `Ota.poll()` blocks during a request (up to ~30 s when the server is
  unreachable); serial input is read between requests.
- A 128 KB image downloads over LTE in ~12 s (16 KB chunks).
