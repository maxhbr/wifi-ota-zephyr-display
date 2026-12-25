#!/usr/bin/env python3
"""SMP-over-UDP bench tool for the OTA chain (milestones 3+4).

Speaks the SMP wire protocol (8-byte big-endian header + CBOR
payload) against the board's mcumgr UDP transport (port 1337) with
no external deps — the CBOR maps here are hand-encoded/decoded
(the payloads stay small enough for definite-length short forms
plus a bstr for image data chunks).

Ops (zephyr/include/zephyr/mgmt/mcumgr/mgmt/mgmt_defines.h):
  MGMT_OP_READ=0, READ_RSP=1, MGMT_OP_WRITE=2, WRITE_RSP=3
Errors come back as {"err":{"group":G,"rc":N}} (the non-legacy
encoding — CONFIG_MCUMGR_SMP_LEGACY_RC_BEHAVIOUR is not set), so a
failing command is still a WRITE_RSP/READ_RSP packet whose payload
contains an "err" map: check for that, not for op != RSP.

Groups / ids (v4.3.0):
  OS  = 0:  echo id 0 (read, {"d":str}); reset id 5 (WRITE, {}
             suffices — os_mgmt_reset ignores decode errors and
             only optionally reads "force"; it schedules
             sys_reboot from the workqueue, so a reply IS expected
             before the board goes away)
  IMG = 1:  state id 0 (read = list, write = {"hash":bstr[,
             "confirm":bool} — there is NO "test" key in v4.3.0:
             a hash WITHOUT confirm marks the slot pending-test),
             upload id 1 (write, see upload_image())

Usage:
  smp-probe.py <ip>                    # milestone-3 probe: echo + list
  smp-probe.py <ip> --loop             # ... retried every 2 s
  smp-probe.py state   <ip>            # image list (slots, versions, flags)
  smp-probe.py upload  <ip> <signed.bin> [--chunk N] [--pacing-ms MS]
  smp-probe.py test    <ip> <sha-hex>  # mark slot pending-test (state write)
  smp-probe.py confirm <ip> [<sha-hex>]  # confirm active slot (state write)
  smp-probe.py reset   <ip>            # OS reset (reboot into pending image)
"""
import hashlib
import socket
import struct
import sys
import time

MGMT_OP_READ = 0
MGMT_OP_READ_RSP = 1
MGMT_OP_WRITE = 2
MGMT_OP_WRITE_RSP = 3
SMP_VERSION = 0  # protocol version 1 lives in the version bits

GROUP_OS = 0
GROUP_IMG = 1

OS_ECHO = 0
OS_RESET = 5
IMG_STATE = 0
IMG_UPLOAD = 1

# chunk sizing: the whole datagram must fit CONFIG_MCUMGR_TRANSPORT_UDP_MTU
# (1500) minus IP/UDP headers (~28), and the WINC1500's single RX buffer
# (CONFIG_WIFI_WINC1500_BUF_CTR=1, MAX_PACKET_SIZE=1500) makes the driver
# drop rather than queue when a second datagram races the first — hence
# the default 1024-byte data chunks + pacing between datagrams.
DEFAULT_CHUNK = 1024
DEFAULT_PACING_S = 0.01
RESP_TIMEOUT_S = 3.0
RETRIES = 2

MGMT_ERR = {
	0: "EOK", 1: "EUNKNOWN", 2: "ENOMEM", 3: "EINVAL", 4: "ETIMEOUT",
	5: "ENOENT", 6: "EBADSTATE", 7: "EMSGSIZE", 8: "ENOTSUP", 9: "ECOMMAND",
}


# ---------------------------------------------------------------- CBOR ----

def _head(major, val):
	"""Definite-length head: only short (<=23) and u8/u16 forms needed."""
	if val < 24:
		return bytes([(major << 5) | val])
	if val < 0x100:
		return bytes([(major << 5) | 24, val])
	if val < 0x10000:
		return bytes([(major << 5) | 25]) + struct.pack(">H", val)
	if val < 0x100000000:
		return bytes([(major << 5) | 26]) + struct.pack(">I", val)
	if val < 0x10000000000000000:
		return bytes([(major << 5) | 27]) + struct.pack(">Q", val)
	raise ValueError(f"value too large for this encoder: {val}")


def cbor_tstr(s: str) -> bytes:
	return _head(3, len(s.encode())) + s.encode()


def cbor_bstr(b: bytes) -> bytes:
	return _head(2, len(b)) + b


def cbor_uint(v: int) -> bytes:
	return _head(0, v)


def cbor_bool(v: bool) -> bytes:
	return b"\xf5" if v else b"\xf4"


def cbor_map(pairs) -> bytes:
	"""Encode a flat map; values must already be encoded CBOR items."""
	return _head(5, len(pairs)) + b"".join(cbor_tstr(k) + v for k, v in pairs)


class CborParser:
	"""Tiny CBOR walker — just enough for SMP reply payloads (flat
	maps with tstr keys, uint/bstr/bool/nint/map values)."""

	def __init__(self, data: bytes):
		self.d = data
		self.i = 0

	def _take(self, n):
		if self.i + n > len(self.d):
			raise ValueError("truncated CBOR")
		b = self.d[self.i:self.i + n]
		self.i += n
		return b

	def item(self):
		b = self._take(1)[0]
		major, val = b >> 5, b & 0x1F
		if major == 7 and val < 24:  # simple values: false/true/null/undef
			return {20: False, 21: True, 22: None}.get(val)
		if val == 31:  # indefinite length: bstr/tstr/map/list until 0xff break
			if major in (4, 5):
				out = []
				while self.d[self.i] != 0xFF:
					k = self.item()
					out.append((k, self.item()) if major == 5 else k)
				self.i += 1  # consume the break
				return dict(out) if major == 5 else out
			raise ValueError(f"indefinite length unsupported for major {major}")
		if val < 24:
			ai = val
		elif val == 24:
			ai = self._take(1)[0]
		elif val == 25:
			ai = struct.unpack(">H", self._take(2))[0]
		elif val == 26:
			ai = struct.unpack(">I", self._take(4))[0]
		elif val == 27:
			ai = struct.unpack(">Q", self._take(8))[0]
		elif major == 7:  # simple: false/true/null
			return {20: False, 21: True, 22: None, 23: None}.get(ai)
		else:
			raise ValueError(f"unsupported AI {val}")
		if major == 0:
			return ai
		if major == 1:
			return -1 - ai
		if major == 2:
			return self._take(ai)
		if major == 3:
			return self._take(ai).decode(errors="replace")
		if major in (4, 5):
			out = []
			for _ in range(ai):
				k = self.item()
				v = self.item() if major == 5 else None
				out.append((k, v) if major == 5 else k)
			return dict(out) if major == 5 else out
		raise ValueError(f"unsupported major {major}")


def parse_cbor(data: bytes):
	"""Parse a CBOR item, or None on empty/undecodable input."""
	if not data:
		return None
	try:
		return CborParser(data).item()
	except (ValueError, IndexError, struct.error):
		return None


# ---------------------------------------------------------------- SMP -----

def smp_packet(op, group, ident, seq, payload=b"") -> bytes:
	# SMP header fields are BIG-ENDIAN (network order) per the
	# MCUmgr wire spec — the first live probe packed little-endian
	# and the board answered {"rc": 9} (payload-length decode
	# error) from a 13-byte payload it read as 3328.
	hdr = struct.pack(">BBHHBB",
	                  op | (SMP_VERSION << 3), 0, len(payload),
	                  group, seq, ident)
	return hdr + payload


class SmpClient:
	"""UDP SMP client: send a packet, await its reply.

	Seq handling: smp_make_rsp_hdr() echoes the request's seq
	(transport/src smp.c), so replies carry OUR seq — but matching
	is not strict (the earlier echo test passed with any seq), and
	a lost packet's late reply could be mistaken for the current
	one. Increment seq per request; on timeout-retry, reuse the
	same seq so a late previous reply is detectable by seq
	mismatch (re-recv). A pending reboot (reset) is the one case
	where NO reply may come at all.
	"""

	def __init__(self, addr, timeout=RESP_TIMEOUT_S):
		self.addr = addr
		self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
		self.sock.settimeout(timeout)
		self.seq = 0

	def _next_seq(self):
		self.seq = (self.seq + 1) & 0xFF
		return self.seq

	def transact(self, op, group, ident, payload=b"", name="", allow_no_reply=False):
		seq = self._next_seq()
		packet = smp_packet(op, group, ident, seq, payload)
		for attempt in range(1 + RETRIES):
			self.sock.sendto(packet, self.addr)
			try:
				data, _ = self.sock.recvfrom(2048)
			except socket.timeout:
				if allow_no_reply:
					print(f"{name}: no reply (treated as {attempt} success — board may have rebooted already)")
					return None
				if attempt >= RETRIES:
					print(f"{name}: TIMEOUT after {1 + RETRIES} tries, giving up")
					return None
				print(f"{name}: timeout, retry {attempt + 1}/{RETRIES}")
				continue
			# A late reply from a lost earlier datagram would have an
			# old seq — drain it and wait again for ours.
			rseq = data[6]
			if rseq != seq:
				print(f"{name}: stale reply seq={rseq} (want {seq}), draining")
				continue
			rsp_op = data[0] & 0x7
			(length,) = struct.unpack(">H", data[2:4])
			(rgroup,) = struct.unpack(">H", data[4:6])
			rident = data[7]
			pl = data[8:8 + length]
			# Any reply to op X must be op X's response form; group/id echo.
			want = MGMT_OP_READ_RSP if op == MGMT_OP_READ else MGMT_OP_WRITE_RSP
			if rsp_op != want or rgroup != group or rident != ident:
				print(f"{name}: reply op={rsp_op} group={rgroup} id={rident} "
				      f"len={length} does not match request — giving up")
				print(f"  payload: {pl!r}")
				return None
			return pl
		return None

	@staticmethod
	def check_err(name, reply):
		"""Bail loudly on an {"err":{...}} reply. Returns True if OK."""
		if reply is None:
			return False
		parsed = parse_cbor(reply)
		if isinstance(parsed, dict) and "err" in parsed:
			err = parsed["err"]
			rc = err.get("rc", "?")
			grp = err.get("group", "?")
			print(f"{name}: ERROR group={grp} rc={rc} "
			      f"({MGMT_ERR.get(rc, '?') if isinstance(rc, int) else '?'})")
			print(f"  raw: {parsed!r}")
			return False
		return parsed


def fmt_hash(b):
	return b.hex() if isinstance(b, bytes) else str(b)


# ------------------------------------------------------------- commands ---

def print_state(parsed):
	"""Pretty-print an image-list/state reply: {"images":[...],
	"splitStatus":0}. v4.3.0 encodes per-slot booleans
	(pending/confirmed/active/permanent); older stacks used a
	"flags" bitmask — both are handled."""
	print(f"  splitStatus: {parsed.get('splitStatus', '?')}")
	for img in parsed.get("images", []):
		mark = []
		if img.get("active"):
			mark.append("active")
		if img.get("pending"):
			mark.append("pending")
		if img.get("confirmed"):
			mark.append("confirmed")
		if img.get("permanent"):
			mark.append("permanent")
		if isinstance(img.get("flags"), int):  # pre-v4.1 bitmask form
			f = img["flags"]
			mark += [n for bit, n in ((0x01, "pending"), (0x04, "permanent"),
			                          (0x08, "active")) if f & bit and n not in mark]
		state = f" [{'|'.join(mark)}]" if mark else ""
		print(f"  slot {img.get('slot')}: v{img.get('version', '?')} "
		      f"hash={fmt_hash(img.get('hash'))} "
		      f"bootable={img.get('bootable', '?')}{state}")


def cmd_state(client, name="state"):
	"""Image list read (IMG group id 0, READ, {}): slots + versions."""
	reply = client.transact(MGMT_OP_READ, GROUP_IMG, IMG_STATE,
	                        b"\xa0", name)
	parsed = SmpClient.check_err(name, reply)
	if parsed is False or parsed is None:
		return None
	print_state(parsed)
	return parsed


def cmd_echo(client):
	payload = cbor_map([("d", cbor_tstr("hello-ota"))])
	reply = client.transact(MGMT_OP_READ, GROUP_OS, OS_ECHO, payload, "echo")
	parsed = SmpClient.check_err("echo", reply)
	if parsed is False or parsed is None:
		return None
	print(f"  reply: {parsed!r}")
	return parsed


def cmd_upload(client, image_path, chunk=DEFAULT_CHUNK, pacing=DEFAULT_PACING_S):
	"""Stream a signed image to the board's next inactive slot via
	IMG group id 1 (WRITE).

	First packet: {"image":0,"data":<0..chunk>,"off":0,"len":<total>}
	(image 0 = let img_mgmt_upload_inspect() find the unused slot
	automatically — for a single updatable image that is the slot
	opposite the active one, slot1 in practice, but never hardcoded).
	Replies carry {"off":N}: N == total means done; otherwise the next
	packet continues at N (the board's counter, which may differ from
	ours if it rejected a chunk). Optional "sha" on the FIRST packet
	enables the board's resume-on-disconnect bookkeeping: send the
	full sha256 of the file.
	"""
	with open(image_path, "rb") as f:
		data = f.read()
	total = len(data)
	sha = hashlib.sha256(data).digest()
	print(f"upload: {image_path} ({total} bytes, sha256 {sha.hex()})")
	print(f"  chunks of {chunk} bytes, {pacing * 1000:.0f} ms pacing, "
	      f"image=0 (auto-select inactive slot)")

	off = 0
	while off < total:
		first = off == 0
		pairs = [("image", cbor_uint(0)),
		         ("data", cbor_bstr(data[off:off + chunk])),
		         ("off", cbor_uint(off))]
		if first:
			pairs.append(("len", cbor_uint(total)))
			pairs.append(("sha", cbor_bstr(sha)))
		payload = cbor_map(pairs)
		nth = 1 + off // chunk
		reply = client.transact(MGMT_OP_WRITE, GROUP_IMG, IMG_UPLOAD,
		                        payload, f"upload[{nth} off={off}]")
		parsed = SmpClient.check_err("upload", reply)
		if parsed is False or parsed is None:
			print(f"upload: FAILED at offset {off} (chunk {nth})")
			return None
		if not isinstance(parsed, dict) or "off" not in parsed:
			print(f"upload: reply has no offset: {parsed!r}")
			return None
		newoff = parsed["off"]
		extra = ""
		if "match" in parsed:
			extra = f" match={parsed['match']}"
			if parsed["match"] is False:
				print(f"upload: board reports sha MISMATCH — aborting")
				return None
		if "sha" in parsed:
			print(f"upload: final sha from board: {fmt_hash(parsed['sha'])}")
		print(f"  chunk {nth}: off {off} -> {newoff} ({newoff}/{total}){extra}")
		if newoff <= off and newoff != total:
			print("upload: board did not advance offset — aborting")
			return None
		if newoff > total:
			print("upload: board offset beyond image size — aborting")
			return None
		off = newoff
		time.sleep(pacing)
	print(f"upload: COMPLETE ({total} bytes, {1 + (total - 1) // chunk} chunks)")
	print(f"  uploaded sha256: {sha.hex()}")
	return sha


def cmd_state_write(client, sha_bytes, confirm, name):
	"""IMG group id 0 WRITE: {"hash":bstr,"confirm":bool}. v4.3.0 has no
	"test" key — a hash with confirm=false (or absent) marks the slot
	pending-test; confirm=true (with the active slot's hash or no hash)
	marks it permanent. Reply echoes the full image state."""
	pairs = [("hash", cbor_bstr(sha_bytes))] if sha_bytes else []
	if confirm:
		pairs.append(("confirm", cbor_bool(True)))
	payload = cbor_map(pairs) if pairs else b"\xa0"
	reply = client.transact(MGMT_OP_WRITE, GROUP_IMG, IMG_STATE, payload, name)
	parsed = SmpClient.check_err(name, reply)
	if parsed is False or parsed is None:
		return None
	if isinstance(parsed, dict) and "images" in parsed:
		print_state(parsed)
	elif isinstance(parsed, dict):
		print(f"  reply: {parsed!r}")
	return parsed


def cmd_reset(client):
	"""OS group id 5 WRITE, empty map. os_mgmt_reset() (with the RESET
	hook unset) only optionally decodes "force"/"boot_mode", schedules
	sys_reboot() from the system workqueue after
	CONFIG_MCUMGR_GRP_OS_RESET_MS and returns 0 — so a (short) reply
	IS expected before the board goes away, but treat silence as
	acceptable too (reboot may win the race)."""
	reply = client.transact(MGMT_OP_WRITE, GROUP_OS, OS_RESET, b"\xa0",
	                        "reset", allow_no_reply=True)
	if reply is None:
		return None
	parsed = SmpClient.check_err("reset", reply)
	if parsed is False:
		return None
	print(f"  reset accepted, board is rebooting (reply: {parsed!r})")
	return parsed


# --------------------------------------------------------------- driver ---

def parse_int(s):
	v = int(s, 0)
	if v <= 0:
		raise ValueError
	return v


def main():
	argv = sys.argv[1:]
	cmd = argv[0] if argv else None

	def die(msg, show_usage=True):
		print(f"error: {msg}")
		if show_usage:
			print(__doc__)
		sys.exit(2)

	if cmd in ("state", "upload", "test", "confirm", "reset", "echo"):
		if len(argv) < 2:
			die(f"missing <ip> for '{cmd}'")
		ip = argv[1]
		client = SmpClient((ip, 1337))
		if cmd == "state":
			st = cmd_state(client)
			sys.exit(0 if st is not None else 1)
		if cmd == "echo":
			r = cmd_echo(client)
			sys.exit(0 if r is not None else 1)
		if cmd == "upload":
			if len(argv) < 3:
				die("missing <signed.bin>")
			chunk = DEFAULT_CHUNK
			pacing = DEFAULT_PACING_S
			args = argv[3:]
			while args:
				if args[0] == "--chunk":
					if len(args) < 2:
						die("--chunk needs a size")
					chunk = parse_int(args[1])
					args = args[2:]
				elif args[0] == "--pacing-ms":
					if len(args) < 2:
						die("--pacing-ms needs a value")
					pacing = parse_int(args[1]) / 1000.0
					args = args[2:]
				else:
					die(f"unknown argument {args[0]!r}")
			if chunk + 8 + 64 > 1500 - 28:
				die(f"chunk {chunk} leaves no headroom under the 1500-byte MTU")
			ok = cmd_upload(client, argv[2], chunk, pacing)
			sys.exit(0 if ok is not None else 1)
		if cmd == "test":
			if len(argv) < 3:
				die("missing <sha-hex> (from `state` output)")
			try:
				sha = bytes.fromhex(argv[2])
			except ValueError:
				die(f"bad sha hex: {argv[2]!r}")
			if len(sha) != 32:
				die(f"sha must be 32 bytes (64 hex chars), got {len(sha)}")
			st = cmd_state_write(client, sha, confirm=False, name="test")
			sys.exit(0 if st is not None else 1)
		if cmd == "confirm":
			if len(argv) >= 3:
				try:
					sha = bytes.fromhex(argv[2])
					if len(sha) != 32:
						die(f"sha must be 32 bytes, got {len(sha)}")
				except ValueError:
					die(f"bad sha hex: {argv[2]!r}")
				st = cmd_state_write(client, sha, confirm=True, name="confirm")
			else:
				# no hash: confirm the currently active slot
				st = cmd_state_write(client, None, confirm=True, name="confirm")
			sys.exit(0 if st is not None else 1)
		if cmd == "reset":
			r = cmd_reset(client)
			sys.exit(0 if r is not None else 1)

	# default: milestone-3 acceptance probe (echo + image list)
	if not argv:
		die("missing <board-ip>")
	ip = argv[0]
	port = int(argv[1]) if len(argv) > 1 else 1337
	addr = (ip, port)
	client = SmpClient(addr)

	if "--loop" in argv:
		n = 0
		while True:
			ok_echo = cmd_echo(client)
			if ok_echo is not None:
				print(f"MILESTONE 3 ACCEPTANCE: PASS (after {n} probes)")
				sys.exit(0)
			n += 1
			time.sleep(2)

	print(f"probing SMP/UDP at {ip}:{port}")
	ok_echo = cmd_echo(client)
	ok_img = cmd_state(client, name="image list")
	if ok_echo is not None and ok_img is not None:
		print("MILESTONE 3 ACCEPTANCE: PASS")
		sys.exit(0)
	print("MILESTONE 3 ACCEPTANCE: FAIL")
	sys.exit(1)


if __name__ == "__main__":
	main()
