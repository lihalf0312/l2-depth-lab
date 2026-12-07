"""Exercise only loopback HTTPS/WSS; generate a fresh ephemeral test cert."""
import base64
import hashlib
import json
import socketserver
import ssl
import subprocess
import sys
import tempfile
import threading
from pathlib import Path


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def get_request(self):
        sock, address = super().get_request()
        sock.settimeout(15)
        try:
            return self.context.wrap_socket(sock, server_side=True), address
        except OSError:
            sock.close()
            raise


class Handler(socketserver.StreamRequestHandler):
    def handle(self):
        line = self.rfile.readline()
        if not line:
            return
        headers = {}
        while True:
            entry = self.rfile.readline()
            if entry in (b"\r\n", b""):
                break
            k, v = entry.split(b":", 1)
            headers[k.lower()] = v.strip()
        svc = self.server
        if not svc.websocket:
            if not line.startswith(b"GET /fapi/v1/depth?symbol=BTCUSDT&limit=1000 "):
                raise ValueError("unexpected REST path")
            if svc.scenario == "access":
                self.wfile.write(b"HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                return
            with svc.lock:
                svc.calls += 1
                seq = 100 if svc.calls == 1 else 200
            body = json.dumps(dict(lastUpdateId=seq, bids=[["99","2"]],
                                   asks=[["101","3"]])).encode()
            self.wfile.write(b"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                             + str(len(body)).encode() + b"\r\n\r\n" + body)
            svc.ready[seq].set()
            return
        if not line.startswith(b"GET /public/stream?streams=btcusdt@depth "):
            raise ValueError("unexpected WSS path")
        with svc.lock:
            svc.calls += 1
            attempt = svc.calls
        key = headers[b"sec-websocket-key"]
        mask = base64.b64encode(hashlib.sha1(key + b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest())
        self.wfile.write(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                         b"Connection: Upgrade\r\nSec-WebSocket-Accept: " + mask + b"\r\n\r\n")
        if svc.scenario == "access":
            svc.stop.wait(4)
            return
        seq = 100 if attempt == 1 else 200
        if not svc.ready[seq].wait(4):
            return
        for u in (seq + 1, seq + 2):
            data = dict(s="BTCUSDT", e="depthUpdate", U=seq if u == seq+1 else u,
                        u=u, pu=u-1, b=[["100","1"]], a=[])
            body = json.dumps(dict(stream="btcusdt@depth", data=data),separators=(",",":")).encode()
            size = len(body)
            prefix = bytes([0x81,size]) if size < 126 else bytes([0x81,126])+size.to_bytes(2,"big")
            self.wfile.write(prefix+body)
        if svc.scenario == "recovery" and attempt == 1:
            # Orderly WebSocket close; the next connection must reacquire a snapshot.
            self.wfile.write(bytes([0x88,2,3,232]))
            try:
                self.rfile.read(2)
            except OSError:
                pass
        else:
            svc.stop.wait(17)


def require(ok, details):
    if not ok:
        raise AssertionError(details)


def main(capture, replay, scenario):
    with tempfile.TemporaryDirectory() as path:
        p = Path(path)
        cert, key, journal = (p / name for name in ("cert.pem","key.pem","fixture.jsonl"))
        subprocess.run(["openssl","req","-x509","-newkey","rsa:2048","-nodes","-days","1",
                        "-subj","/CN=localhost","-addext","subjectAltName=DNS:localhost",
                        "-keyout",str(key),"-out",str(cert)],
                       check=True, capture_output=True, timeout=10)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(cert,key)
        stop, ready = threading.Event(), {i:threading.Event() for i in (100,200)}
        with Server(("127.0.0.1",0),Handler) as w, Server(("127.0.0.1",0),Handler) as h:
            threads = []
            for server, websocket in ((w,True),(h,False)):
                server.context, server.websocket, server.scenario = context, websocket, scenario
                server.calls, server.lock, server.stop, server.ready = 0, threading.Lock(), stop, ready
                t = threading.Thread(target=server.serve_forever, kwargs=dict(poll_interval=.05),daemon=True)
                t.start()
                threads.append(t)
            try:
                seconds = {"recovery":4,"idle":13,"access":4,"parity":2}[scenario]
                run = subprocess.run([capture,str(journal),"--seconds",str(seconds),
                                      "--fixture",str(w.server_address[1]),str(h.server_address[1]),str(cert)],
                                     capture_output=True,text=True,timeout=seconds+6)
                wanted = 2 if scenario=="access" else 0
                require(run.returncode==wanted,(run.returncode,run.stderr))
                rows=[json.loads(line) for line in run.stdout.splitlines()]
                trusted=[x["u"] for x in rows if x["trusted"]]
                records=[json.loads(line) for line in journal.read_text().splitlines()]
                require(records[0]["source"]=="synthetic",records[0])
                require(len(records)==len(rows)+1,(len(records),len(rows)))
                if scenario=="access":
                    require(w.calls==h.calls==1 and not trusted and "HTTP 403" in run.stderr,run.stderr)
                elif scenario=="parity":
                    require(trusted==[101,102],trusted)
                else:
                    require(trusted==[101,102,201,202],(trusted,run.stderr))
                    first_end=next(i for i,x in enumerate(rows) if x.get("u")==102)
                    second_start=next(i for i,x in enumerate(rows) if x.get("u")==201)
                    require(any(x["result"]=="reset" and not x["trusted"]
                                for x in rows[first_end+1:second_start]),rows)
                    if scenario=="idle":
                        require("WSS read timeout" in run.stderr,run.stderr)
                offline=subprocess.run([replay,"replay",str(journal)],check=True,capture_output=True,text=True,timeout=5)
                require(offline.stdout==run.stdout,"offline states differ from capture states")
            finally:
                stop.set()
                for server in (w,h):server.shutdown()
                for t in threads:t.join(timeout=1)


if __name__=="__main__":
    main(*sys.argv[1:])
