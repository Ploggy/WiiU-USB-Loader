#!/usr/bin/env python3
"""Wii U UDP log receiver: prints what the app and plugin send with WHBLogUdp (UDP port 4405).

Usage: python tools/udplog.py [--log FILE] [--port 4405]    (Ctrl+C to stop)
Needs only Python 3's standard library. Run it on a PC on the same network as the console.
"""
import argparse
import socket


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", type=int, default=4405)
    ap.add_argument("--log", help="also append every line to this file")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("", args.port))
    print(f"Listening for Wii U logs on UDP {args.port} ... (Ctrl+C to stop)", flush=True)
    log = open(args.log, "a", encoding="utf-8") if args.log else None
    try:
        while True:
            data, _ = sock.recvfrom(65535)
            text = data.decode("utf-8", "replace").rstrip("\r\n\0")
            print(text, flush=True)
            if log:
                log.write(text + "\n")
                log.flush()
    except KeyboardInterrupt:
        pass
    finally:
        sock.close()
        if log:
            log.close()


if __name__ == "__main__":
    main()
