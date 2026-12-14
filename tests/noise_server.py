#!/usr/bin/env python3
# Synthetic HTTP server for the httpdate test suite. Serves a Date header
# with controllable noise. Modes:
#   good     - correct Date, no delay
#   jitter   - correct Date, random 0-50 ms delay
#   spike    - correct Date, 35% of requests delayed 200-250 ms
#   alt      - correct Date, alternating 20 ms / 240 ms delay (guaranteed
#              ~220 ms jitter in every bisection, for deterministic tests)
#   delay    - correct Date, constant 300 ms delay
#   badclock - Date shifted +5 s, no delay
#   hang     - accepts the connection, never responds (client timeout)
# The Date is stamped at request receipt, like a real server.
# Usage: noise_server.py <mode> <port>
import http.server, time, random, email.utils, sys

MODE = sys.argv[1]
PORT = int(sys.argv[2])

COUNT = [0]

class H(http.server.BaseHTTPRequestHandler):
    def do_HEAD(self):
        if MODE == "hang":
            time.sleep(30)
            return
        t = time.time() + (5.0 if MODE == "badclock" else 0.0)
        if MODE == "alt":
            COUNT[0] += 1
            time.sleep(0.24 if COUNT[0] % 2 == 0 else 0.02)
        elif MODE == "spike" and random.random() < 0.35:
            time.sleep(0.2 + random.random() * 0.05)
        elif MODE == "jitter":
            time.sleep(random.random() * 0.05)
        elif MODE == "delay":
            time.sleep(0.3)
        self.send_response(200)
        self.send_header("Date", email.utils.formatdate(t, usegmt=True))
        self.send_header("Content-Length", "0")
        self.end_headers()
    def log_message(self, *a): pass

http.server.HTTPServer(("127.0.0.1", PORT), H).serve_forever()
