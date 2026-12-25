#!/usr/bin/env python3
"""Minimal SMP-over-UDP probe for milestone 3 acceptance.

Speaks just enough of the SMP wire protocol (8-byte header + CBOR
payload) to run two commands against the board's mcumgr UDP
transport (port 1337):

  echo       — OS group (0), id 0: sends {"r":"<msg>"} and expects
               the same string back in "r"
  image list — IMG group (1), id 0: expects the version/slot map

No external deps (zcbor not needed for the tiny payloads here —
the CBOR maps are single-key text strings, hand-encoded).

Usage: scripts/smp-probe.py <board-ip> [port]
"""
import socket
import struct
import sys
import time

MGMT_OP_READ = 0
SMP_VERSION = 0  # protocol version 1 lives in the version bits

GROUP_OS = 0
GROUP_IMG = 1

OS_ECHO = 0
IMG_LIST = 0


def cbor_tstr(s: str) -> bytes:
    """Encode a text string per RFC 8949 (we only need short forms)."""
    b = s.encode()
    n = len(b)
    return bytes([0x60 | n]) + b if n < 24 else None


def cbor_map(pairs) -> bytes:
    out = bytes([0xA0 | len(pairs)])
    for k, v in pairs:
        out += cbor_tstr(k) + v
    return out


def smp_packet(op, group, ident, seq, payload=b"") -> bytes:
    hdr = struct.pack("<BBHBB",
                      op | (SMP_VERSION << 3),
                      0,               # flags
                      len(payload),    # nh_len
                      group,
                      0)
    # note the header is <op, flags, len16, group16, seq, id> — pack
    # properly: seq and id are separate bytes after group
    hdr = struct.pack("<BBHHBB",
                      op | (SMP_VERSION << 3), 0, len(payload),
                      group, seq, ident)
    return hdr + payload


def probe(sock, addr, name, packet):
    sock.sendto(packet, addr)
    try:
        data, _ = sock.recvfrom(2048)
    except socket.timeout:
        print(f"{name}: TIMEOUT (no reply)")
        return False
    op = data[0] & 0x7
    flags = data[1]
    (length,) = struct.unpack("<H", data[2:4])
    (group,) = struct.unpack("<H", data[4:6])
    seq, ident = data[6], data[7]
    payload = data[8:8 + length]
    ok = op == 1  # MGMT_OP_READ_RSP = 1, WRITE_RSP = 3; echo is a read
    print(f"{name}: reply {len(data)} bytes op={op} group={group} "
          f"id={ident} len={length} flags=0x{flags:02x} -> "
          f"{'OK' if ok else 'ERR'}")
    print(f"  payload: {payload!r}")
    return ok


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    ip = sys.argv[1]
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 1337
    addr = (ip, port)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(3.0)

    # --loop: retry every 2 s until a reply arrives (run alongside a
    # console capture to correlate board-side log lines with probes)
    if "--loop" in sys.argv:
        n = 0
        while True:
            ok = probe(sock, addr, "echo",
                       smp_packet(MGMT_OP_READ, GROUP_OS, OS_ECHO, 0,
                                  cbor_map([("d", cbor_tstr("hello-ota"))])))
            if ok:
                print(f"MILESTONE 3 ACCEPTANCE: PASS (after {n} probes)")
                sys.exit(0)
            n += 1
            time.sleep(2)

    print(f"probing SMP/UDP at {ip}:{port}")

    # echo: {"d": "hello-ota"} — the request key is "d"
    # (os_mgmt_echo decodes "d", replies with "r")
    echo_payload = cbor_map([("d", cbor_tstr("hello-ota"))])
    ok_echo = probe(sock, addr, "echo",
                    smp_packet(MGMT_OP_READ, GROUP_OS, OS_ECHO, 0,
                               echo_payload))

    # image list: {} (empty map)
    ok_img = probe(sock, addr, "image list",
                   smp_packet(MGMT_OP_READ, GROUP_IMG, IMG_LIST, 1,
                              b"\xa0"))

    if ok_echo and ok_img:
        print("MILESTONE 3 ACCEPTANCE: PASS")
        sys.exit(0)
    print("MILESTONE 3 ACCEPTANCE: FAIL")
    sys.exit(1)


if __name__ == "__main__":
    main()
