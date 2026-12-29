#!/usr/bin/env python3
# Synthetic HTTP server for the httpdate test suite: answers HEAD with a Date
# stamped at request receipt, plus a mode-dependent delay or clock skew:
#   good     no delay              jitter   random 0-50 ms
#   spike    35% get 200-250 ms   spike1   exactly one 250 ms, on request 9
#   boundary 300 ms on requests 4-5, with Date stamped after the delay
#   alt      alternating 20/240 ms
#   badclock Date +5 s             huge     Date +2000 s (past the sanity limit)
#   baddate  unparseable Date      nodate   no Date header
#   hang     never responds
# Usage: noise_server.py <mode> <port>
import http.server, time, random, email.utils, sys

random.seed(20241220)   # fixed seed: identical delay sequences every run

MODE, PORT = sys.argv[1], int(sys.argv[2])
N = [0]

class H(http.server.BaseHTTPRequestHandler):
    def do_HEAD(self):
        if MODE == "hang":
            time.sleep(30)
            return
        t = time.time() + {"badclock": 5.0, "huge": 2000.0}.get(MODE, 0.0)
        if MODE == "boundary":
            N[0] += 1
            if N[0] in (4, 5):
                time.sleep(0.300)
                t = time.time()
        elif MODE == "alt":
            N[0] += 1
            time.sleep(0.24 if N[0] % 2 == 0 else 0.02)
        elif MODE == "spike" and random.random() < 0.35:
            time.sleep(0.2 + random.random() * 0.05)
        elif MODE == "spike1":
            N[0] += 1
            if N[0] == 9:
                time.sleep(0.25)
        elif MODE == "jitter":
            time.sleep(random.random() * 0.05)
        self.send_response_only(200)   # send_response would auto-add a valid Date
        if MODE == "baddate":
            self.send_header("Date", "xxxxxxxxxxxxxxxxxxxxxxxxxx")   # unparseable
        elif MODE != "nodate":
            self.send_header("Date", email.utils.formatdate(t, usegmt=True))
        self.send_header("Content-Length", "0")
        self.end_headers()
    def log_message(self, *a):
        pass

http.server.HTTPServer(("127.0.0.1", PORT), H).serve_forever()
