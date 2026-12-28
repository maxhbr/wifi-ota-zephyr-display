#!/usr/bin/env python3
"""Send a notification to the wifi-ota-zephyr-display board.

Two endpoints, one tool:

    scripts/notify.py msg <ip> <text...>     chat bubble on the messages page
    scripts/notify.py img <ip> <image-file>  fullscreen image (any Pillow format)

The msg text is sent verbatim (trailing whitespace trimmed); the
board caps it at 512 bytes and answers 413 beyond that. The image
is converted to the board's raw contract — RGB565 little-endian,
exactly 480x272 — before upload; 480x272 inputs pass through
untouched, anything else is scaled (aspect-preserving, black bars).
The conversion needs Pillow; anything it opens works (PNG, JPEG,
BMP, GIF first frame...).

Exit code 0 + "ok" only when the board answered 200.
"""

import sys
import urllib.request

IMG_W, IMG_H = 480, 272


def send_msg(ip: str, text: str) -> int:
    data = text.strip().encode()
    req = urllib.request.Request(
        f"http://{ip}:8080/msg", data=data, method="POST")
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


def send_img(ip: str, path: str) -> int:
    data = convert(path)
    assert len(data) == IMG_W * IMG_H * 2, f"bad payload size {len(data)}"
    req = urllib.request.Request(
        f"http://{ip}:8080/img", data=data, method="POST")
    with urllib.request.urlopen(req, timeout=60) as r:
        print(f"{r.status} {r.read().decode().strip()}")
        return 0 if r.status == 200 else 1


def main() -> int:
    if len(sys.argv) < 3 or sys.argv[1] not in ("msg", "img"):
        print(__doc__.strip(), file=sys.stderr)
        return 2
    kind, ip = sys.argv[1], sys.argv[2]
    if kind == "msg":
        if len(sys.argv) < 4:
            print("msg needs text", file=sys.stderr)
            return 2
        return send_msg(ip, " ".join(sys.argv[3:]))
    if len(sys.argv) < 4:
        print("img needs a file", file=sys.stderr)
        return 2
    return send_img(ip, sys.argv[3])


if __name__ == "__main__":
    sys.exit(main())
