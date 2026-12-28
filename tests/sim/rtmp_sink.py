"""Tiny local RTMP server for the live tests. Usage: rtmp_sink.py <port file> <out.flv> [pause_at_s pause_s]
Prints one line of JSON about what arrived. Never leaves this machine."""
import json, socket, struct, sys, time

out = open(sys.argv[2], "wb")
pause_at, pause_s = (float(x) for x in sys.argv[3:5]) if len(sys.argv) > 4 else (0, 0)
srv = socket.create_server(("127.0.0.1", 0))
srv.settimeout(40)
open(sys.argv[1], "w").write(str(srv.getsockname()[1]))
c, _ = srv.accept()
c.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
c.settimeout(20)
f = c.makefile("rb")

def take(n):
    b = f.read(n)
    if len(b) != n: raise EOFError
    return b

def s(t): return b"\2" + struct.pack(">H", len(t)) + t.encode()
def n(v): return b"\0" + struct.pack(">d", v)
def obj(d): return b"\3" + b"".join(struct.pack(">H", len(k)) + k.encode() + s(v) for k, v in d.items()) + b"\0\0\x09"
def send(body, stream=0):
    m = b"\x03\0\0\0" + len(body).to_bytes(3, "big") + b"\x14" + stream.to_bytes(4, "little")
    c.sendall(m + b"".join((b"\xc3" if i else b"") + body[i:i + 128] for i in range(0, len(body), 128)))

take(1); c1 = take(1536)
c.sendall(b"\3" + b"\0" * 8 + b"\1" * 1528 + c1); take(1536)
out.write(b"FLV\1\5\0\0\0\x09\0\0\0\0")
r = dict(video=0, audio=0, idr=0, seq_v=0, seq_a=0, framerate=0, videodatarate=0, back=0, max_gap_v=0, bytes=0, first_v=None, last_v=0, last_a=0, max_frame=0)
size, st, last, t0, paused = 128, {}, {8: 0, 9: 0}, None, False
try:
    while True:
        h = take(1)[0]; fmt, cs = h >> 6, h & 63
        x = st.setdefault(cs, dict(ts=0, len=0, type=0, got=b""))
        if fmt < 3: x["ts"] = int.from_bytes(take(3), "big")
        if fmt < 2: x["len"] = int.from_bytes(take(3), "big"); x["type"] = take(1)[0]
        if fmt == 0: take(4)
        x["got"] += take(min(size, x["len"] - len(x["got"])))
        if len(x["got"]) < x["len"]: continue
        body, x["got"], kind, ts = x["got"], b"", x["type"], x["ts"]
        if kind == 1: size = int.from_bytes(body, "big")
        elif kind == 20:
            name = body[3:3 + body[2]].decode()
            if name == "connect": send(s("_result") + n(1) + obj({"fmsVer": "x"}) + obj({"code": "NetConnection.Connect.Success"}))
            elif name == "createStream": send(s("_result") + n(4) + b"\5" + n(1))
            elif name == "publish": send(s("onStatus") + n(0) + b"\5" + obj({"level": "status", "code": "NetStream.Publish.Start"}), 1)
        elif kind in (8, 9, 18):
            if kind == 18:
                body = body[body.index(b"onMetaData") - 3:]
                for k in ("framerate", "videodatarate"):
                    i = body.index(k.encode()) + len(k); r[k] = struct.unpack(">d", body[i + 1:i + 9])[0]
            elif body[1] == 0: r["seq_v" if kind == 9 else "seq_a"] += 1
            else:
                if ts < last[kind]: r["back"] += 1
                if kind == 9:
                    if r["video"]: r["max_gap_v"] = max(r["max_gap_v"], ts - last[9])
                    else: r["first_v"] = ts
                    r["video"] += 1; r["idr"] += body[0] >> 4 == 1; r["last_v"] = ts; r["max_frame"] = max(r["max_frame"], len(body))
                    if t0 is None: t0 = time.time()
                    if pause_s and not paused and time.time() - t0 > pause_at: paused = True; time.sleep(pause_s)
                else: r["audio"] += 1; r["last_a"] = ts
                last[kind] = ts
            r["bytes"] += len(body)
            out.write(bytes([kind]) + len(body).to_bytes(3, "big") + (ts & 0xffffff).to_bytes(3, "big") + bytes([ts >> 24]) + b"\0\0\0" + body + (len(body) + 11).to_bytes(4, "big"))
except (EOFError, OSError):
    pass
out.close()
print(json.dumps(r))
