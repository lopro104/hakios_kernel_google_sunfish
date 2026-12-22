#!/usr/bin/env python3
"""usbmux_test.py PROGRAM: usbmux_host.c (drivers/board/usbmux_core.h), spoken to as usbmuxd does (its device.c), without a phone."""
import hashlib, os, random, socket, struct, subprocess, sys, threading
ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
for s in (ours, theirs):
    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
os.set_inheritable(theirs.fileno(), True)
p = subprocess.Popen([sys.argv[1], str(theirs.fileno())], close_fds=False)
ours.settimeout(10)
seq = 0
def send(proto, body, long=True):
    global seq
    h = struct.pack('>IHH', 0xfeedface, seq & 0xffff, 0) if long else b''
    seq += long
    ours.send(struct.pack('>II', proto, 8 + len(h) + len(body)) + h + body)
def recv(long=True):
    d = ours.recv(1 << 17); proto, n = struct.unpack('>II', d[:8]); assert n == len(d), (n, len(d))
    if long: assert d[8:12] == b'\xfe\xed\xfa\xce'
    return proto, d[16 if long else 8:]
def seg(sp, dp, s, a, flags, data=b'', win=512): send(6, struct.pack('>HHIIBBHHH', sp, dp, s, a, 0x50, flags, win, 0, 0) + data)
def got():
    proto, b = recv(); assert proto == 6
    sp, dp, s, a, off, fl, win = struct.unpack('>HHIIBBH', b[:16]); return sp, dp, s, a, fl, win << 8, b[20:]
send(0, struct.pack('>III', 2, 0, 0), False)
assert recv(False) == (0, struct.pack('>III', 2, 0, 0)); send(2, b'\x07'); print('version, setup: ok')
srv = socket.socket(); srv.bind(('127.0.0.1', 0)); srv.listen(); port = srv.getsockname()[1]
closed = socket.socket(); closed.bind(('127.0.0.1', 0)); cp = closed.getsockname()[1]
seg(1, cp, 0, 0, 2); r = got(); assert r[4] & 4 and r[:2] == (cp, 1); print('a port nobody listens on: refused')
seg(2, port, 0, 0, 2); r = got(); assert r[4] == 18 and r[3] == 1 and r[5] == 131072 - 0, r; c, _ = srv.accept()
seg(2, port, 1, 1, 16); mine, his = 1, 1; win = r[5]
up = random.randbytes(3_000_000); down = random.randbytes(3_000_000); back = []
def server():
    h = hashlib.sha256(); n = 0
    while n < len(up): d = c.recv(65536); h.update(d); n += len(d)
    back.append(h.digest() == hashlib.sha256(up).digest()); c.sendall(down)
t = threading.Thread(target=server); t.start(); acked = 1; got_down = b''
while len(got_down) < len(down):
    while mine - 1 < len(up) and mine - acked < win:
        n = min(49152 - 36, win - (mine - acked), len(up) - (mine - 1)); seg(2, port, mine, his, 16, up[mine - 1:mine - 1 + n]); mine += n
    r = got(); assert r[4] == 16, r; acked, win = r[3], r[5]
    if r[6]:
        assert r[2] == his; his += len(r[6]); got_down += r[6]; assert len(r[6]) <= 16348; seg(2, port, mine, his, 16)
t.join(); assert back == [True] and got_down == down; print('3 MB each way: ok')
c.close(); r = got(); assert r[4] & 4; print('the server closes: RST')
seg(3, port, 0, 0, 2); got(); c, _ = srv.accept(); seg(3, port, 1, 1, 16); seg(3, port, 1, 1, 4); c.settimeout(5); assert c.recv(1) == b''; print('the computer closes: closed')
seg(4, port, 0, 0, 2); got(); c, _ = srv.accept(); seg(4, port, 1, 1, 16, win=4); c.sendall(b'x' * 5000)
r = got(); assert len(r[6]) == 1024, len(r[6]); ours.settimeout(0.3)
try: got(); raise SystemExit('sent past the window')
except TimeoutError: print('the window is kept')
ours.settimeout(10); seg(4, port, 1, 1025, 16); r = got(); assert len(r[6]) == 3976
def syn(port): return struct.pack('>II', 6, 36) + struct.pack('>IHH', 0xfeedface, 0, 0) + struct.pack('>HHIIBBHHH', port, cp, 0, 0, 0x50, 2, 512, 0, 0)
ours.send(syn(9)[:20]); ours.send(syn(9)[20:] + syn(10)); assert {got()[1], got()[1]} == {9, 10}; print('packets cut and joined: ok')
assert p.poll() is None; p.kill(); print('ALL OK')
