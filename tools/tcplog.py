#!/usr/bin/env python3
"""Wii U system log receiver (Aroma's TCP syslog): OSReport output from the whole console.

Shows Aroma, its modules, plugins and apps that call WHBLogCafeInit(), and crash reports.
On the console: Aroma menu (L + D-Pad Down + Minus on the GamePad) > Aroma Base Plugin > Debug >
"Enables logging and shell access via TCP" = true.

Usage: python tools/tcplog.py [--log FILE]    (Ctrl+C to stop)
How it works: the PC broadcasts a beacon on UDP 4445 until the console connects back to it on TCP 7965.
Needs only Python 3's standard library. Allow TCP 7965 through the PC's firewall.
"""
import argparse
import select
import socket
import time

TCP_PORT = 7965
BEACON_PORT = 4445
BEACON = b"WIIU_TCP_SYSLOG_BEACON_V1"


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--log", help="also append every line to this file")
    ap.add_argument("--broadcast", default="255.255.255.255",
                    help="beacon address (default 255.255.255.255; use your subnet's, e.g. 192.168.0.255, if needed)")
    args = ap.parse_args()
    log = open(args.log, "a", encoding="utf-8") if args.log else None

    def emit(line):
        print(line, flush=True)
        if log:
            log.write(line + "\n")
            log.flush()

    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind(("", TCP_PORT))
    server.listen(1)
    print(f"Listening on TCP {TCP_PORT}, beaconing on UDP {BEACON_PORT} to {args.broadcast} ... (Ctrl+C to stop)",
          flush=True)

    client = None
    try:
        while True:
            if client is None:
                try:
                    udp.sendto(BEACON, (args.broadcast, BEACON_PORT))
                except OSError:
                    pass
                if select.select([server], [], [], 0.5)[0]:
                    client, addr = server.accept()
                    client.setblocking(False)
                    print(f"[+] Console connected from {addr[0]}", flush=True)
                    pending, last_beat = "", time.monotonic()
                continue
            try:
                if select.select([client], [], [], 0.1)[0]:
                    data = client.recv(8192)
                    if not data:
                        raise ConnectionError("closed")
                    pending += data.decode("utf-8", "replace").replace("\0", "")
                    *lines, pending = pending.replace("\r\n", "\n").replace("\r", "\n").split("\n")
                    for line in lines:
                        if line:
                            emit(line)
                if time.monotonic() - last_beat >= 1:  # keep-alive, as the PowerShell version does
                    client.send(b"\0")
                    last_beat = time.monotonic()
            except (OSError, ConnectionError):
                print("[-] Console disconnected, waiting again...", flush=True)
                client.close()
                client = None
    except KeyboardInterrupt:
        pass
    finally:
        if client:
            client.close()
        server.close()
        udp.close()
        if log:
            log.close()


if __name__ == "__main__":
    main()
