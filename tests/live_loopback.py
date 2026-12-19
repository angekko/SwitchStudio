"""Publish an ARM replay FLV to a local FFmpeg receiver, no key or external network."""
import ctypes as c
from pathlib import Path
import os
import select
import socket
import subprocess as sp
import sys
import tempfile
import time


IO = c.CFUNCTYPE(c.c_bool, c.c_void_p, c.c_size_t)
Pending = c.CFUNCTYPE(c.c_int)
Clock = c.CFUNCTYPE(c.c_uint64)
Random = c.CFUNCTYPE(None, c.c_void_p, c.c_size_t)


class Transport(c.Structure):
    _fields_ = [('read', IO), ('write', IO), ('pending', Pending), ('clock', Clock), ('random', Random)]


class Span(c.Structure):
    _fields_ = [('buf', c.c_char_p), ('n', c.c_size_t)]


def run(lib, flv, client):
    @IO
    def receive(buf, n):
        try:
            while n:
                data = client.recv(n)
                if not data:
                    return False
                c.memmove(buf, data, len(data))
                buf += len(data)
                n -= len(data)
            return True
        except OSError:
            return False

    @IO
    def send(buf, n):
        try:
            client.sendall(c.string_at(buf, n))
            return True
        except OSError:
            return False

    io = Transport(receive, send, Pending(lambda: int(bool(select.select([client], [], [], 0)[0]))),
                   Clock(lambda: int(time.monotonic()*1000)), Random(lambda buf,n: c.memmove(buf,os.urandom(n),n)))
    lib.rtmp_send.restype = lib.rtmp_pump.restype = c.c_bool
    rc = lib.rtmp_open(c.byref(io), b"local-test")
    if rc:
        raise RuntimeError(f"RTMP setup {rc}")
    with flv.open("rb") as f:
        f.seek(13)
        while h := f.read(11):
            kind = h[0]
            size = int.from_bytes(h[1:4],"big")
            ts = int.from_bytes(h[4:7],"big") | (h[7]<<24)
            body = f.read(size)
            f.read(4)
            if kind not in (8, 9):
                continue
            spans = (Span*3)(Span(body[:9],len(body[:9])),Span(body[9:5000],len(body[9:5000])),
                             Span(body[5000:],len(body[5000:])))
            if not lib.rtmp_send(kind,ts,spans,3) or not lib.rtmp_pump():
                raise RuntimeError(f"send failed at {ts}")
    lib.rtmp_cleanup()


def main():
    lib = c.CDLL(str(Path(sys.argv[1]).resolve()))
    flv = Path(sys.argv[2])
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0))
        addr = sock.getsockname()
    with tempfile.TemporaryDirectory() as folder:
        result = Path(folder)/"rx.flv"
        proc = sp.Popen(["ffmpeg","-nostdin","-v","quiet","-listen","1","-timeout","6",
                         "-i",f"rtmp://127.0.0.1:{addr[1]}/live2/local-test","-c","copy",str(result)])
        try:
            time.sleep(.5)
            with socket.create_connection(addr,timeout=5) as client:
                run(lib,flv,client)
            if proc.wait(10):
                raise RuntimeError("Receiver failed")
            for track in ("v","a"):
                def digest(path):
                    return sp.check_output(["ffmpeg","-v","error","-xerror","-i",path,
                                            "-map","0:"+track,"-c","copy","-f","hash","-"])
                if digest(flv)!=digest(result):
                    raise RuntimeError(f"payload mismatch: {track}")
                print(track,"identical")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


if __name__ == "__main__":
    main()
