#!/usr/bin/env python3
"""Send a notification to the wifi-ota-zephyr-display board.

Two endpoints, one tool:

    scripts/notify.py msg <ip> [options] <text...>     chat bubble
    scripts/notify.py img <ip> [options] <image-file>  fullscreen image

The msg text is sent verbatim (trailing whitespace trimmed); the
board caps it at 512 bytes and answers 413 beyond that. The image
is converted to the board's raw contract — RGB565 little-endian,
exactly 480x272 — before upload; 480x272 inputs pass through
untouched, anything else is scaled (aspect-preserving, black bars).
The conversion needs Pillow; anything it opens works (PNG, JPEG,
BMP, GIF first frame...).

Options:
  -t, --timeout SECONDS   auto-dismiss after SECONDS (behaves like
                           pressing the notification's x). Default:
                           no timeout (persists). Sent as the
                           `Timeout:` header; the board also accepts
                           `?timeout=N` on the URL directly.

Exit code 0 + "ok" only when the board answered 200.
"""

import argparse
import sys
import urllib.request

IMG_W, IMG_H = 480, 272


def send_msg(ip: str, text: str, timeout_s) -> int:
    data = text.strip().encode()
    headers = {}
    if timeout_s is not None:
        headers["Timeout"] = str(timeout_s)
    req = urllib.request.Request(
        f"http://{ip}:8080/msg", data=data, method="POST",
        headers=headers)
    with urllib.request.urlopen(req, timeout=30) as r:
        print(f"{r.status} {r.read().decode().strip()}")
        return 0 if r.status == 200 else 1


def convert(path: str) -> bytes:
    """Any Pillow-openable file -> raw little-endian RGB565, 480x272.

    Pillow has no RGB565 packer anymore (the RGB;16 raw encoder is
    long gone), so pack the 888 bytes by hand — half a megabyte of
    pixel math, fast enough (~1 s) for a notification pusher.
    """
    from PIL import Image

    im = Image.open(path)
    # exact contract: 480x272; scale smaller/differently-shaped inputs
    # aspect-preserving onto a black canvas
    im = im.convert("RGB")
    canvas = Image.new("RGB", (IMG_W, IMG_H), (0, 0, 0))
    scale = min(IMG_W / im.width, IMG_H / im.height)
    if scale != 1:
        im = im.resize((max(1, round(im.width * scale)),
                        max(1, round(im.height * scale))))
    canvas.paste(im, ((IMG_W - im.width) // 2, (IMG_H - im.height) // 2))

    raw = canvas.tobytes("raw", "RGB")  # 3 bytes/pixel, row-major
    out = bytearray(len(raw) // 3 * 2)
    for i, j in zip(range(0, len(raw), 3), range(0, len(out), 2)):
        px = ((raw[i] >> 3) << 11) | ((raw[i+1] >> 2) << 5) | (raw[i+2] >> 3)
        out[j] = px & 0xFF
        out[j+1] = px >> 8
    return bytes(out)


def send_img(ip: str, path: str, timeout_s) -> int:
    data = convert(path)
    assert len(data) == IMG_W * IMG_H * 2, f"bad payload size {len(data)}"
    headers = {}
    if timeout_s is not None:
        headers["Timeout"] = str(timeout_s)
    req = urllib.request.Request(
        f"http://{ip}:8080/img", data=data, method="POST",
        headers=headers)
    with urllib.request.urlopen(req, timeout=60) as r:
        print(f"{r.status} {r.read().decode().strip()}")
        return 0 if r.status == 200 else 1


def main() -> int:
    ap = argparse.ArgumentParser(
        prog="notify.py", description=__doc__.strip(),
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("kind", choices=["msg", "img"])
    ap.add_argument("ip")
    ap.add_argument("payload", nargs="+",
                    help="text words (msg) or image file (img)")
    ap.add_argument("-t", "--timeout", type=int, default=None,
                    metavar="SECONDS",
                    help="auto-dismiss after N seconds, like the x")
    args = ap.parse_args()

    if args.timeout is not None and not 0 <= args.timeout <= 86400:
        print("timeout must be 0..86400 s", file=sys.stderr)
        return 2

    if args.kind == "msg":
        return send_msg(args.ip, " ".join(args.payload), args.timeout)
    if len(args.payload) != 1:
        print("img takes exactly one file", file=sys.stderr)
        return 2
    return send_img(args.ip, args.payload[0], args.timeout)


if __name__ == "__main__":
    sys.exit(main())
