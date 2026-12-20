#!/usr/bin/env python3
# Minimal HTTPS+HTTP/2 server for the httpdate test suite: answers HEAD with
# a Date header over h2 (ALPN), covering the HTTP/2 code path locally.
# Usage: h2_server.py <port> <cert.pem> <key.pem>
import socket, ssl, sys, time, email.utils
import h2.connection, h2.events, h2.config

PORT, CERT, KEY = int(sys.argv[1]), sys.argv[2], sys.argv[3]

ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(CERT, KEY)
ctx.set_alpn_protocols(["h2"])

sock = socket.socket()
sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
sock.bind(("127.0.0.1", PORT))
sock.listen(4)

while True:
    raw, _ = sock.accept()
    try:
        conn = ctx.wrap_socket(raw, server_side=True)
    except (ssl.SSLError, OSError):
        raw.close()
        continue
    if conn.selected_alpn_protocol() != "h2":
        conn.close()
        continue
    h2conn = h2.connection.H2Connection(config=h2.config.H2Configuration(client_side=False))
    h2conn.initiate_connection()
    conn.sendall(h2conn.data_to_send())
    try:
        while True:
            data = conn.recv(65535)
            if not data:
                break
            events = h2conn.receive_data(data)
            for event in events:
                if isinstance(event, h2.events.RequestReceived):
                    h2conn.send_headers(event.stream_id, [
                        (":status", "200"),
                        ("date", email.utils.formatdate(time.time(), usegmt=True)),
                        ("content-length", "0"),
                    ], end_stream=True)
            out = h2conn.data_to_send()
            if out:
                conn.sendall(out)
            if any(isinstance(e, h2.events.ConnectionTerminated) for e in events):
                break
    except (ssl.SSLError, OSError):
        pass
    conn.close()
