"""Exercise the shipped collector against two TLS servers on ephemeral loopback ports."""
import argparse
import asyncio
import hashlib
import json
from pathlib import Path
import signal
import ssl
import subprocess
import tempfile
import time

from websockets.legacy.server import serve

FIXTURE = Path(__file__).resolve().parents[1] / "fixtures/synthetic.jsonl"
EVENTS = [json.loads(x) for x in FIXTURE.read_text().splitlines()]

async def exercise(args, tmp):
    trace = []
    changed = asyncio.Condition()
    epoch = 0
    rest_calls = 0
    failures = []

    async def seen(predicate):
        async with changed:
            await asyncio.wait_for(changed.wait_for(lambda: predicate(trace)), 5)

    async def websocket(ws, path):
        nonlocal epoch
        epoch += 1
        n = epoch
        try:
            assert path == "/public/stream?streams=btcusdt@depth"
            async def send(i):
                await ws.send(json.dumps({"stream":"btcusdt@depth", "data":EVENTS[i]["payload"]}))
            if args.scenario != "recovery":
                await ws.wait_closed()
                return
            if n == 1:
                await send(1)
                await send(2)
                await seen(lambda rows: any(r.get("u") == 100 for r in rows))
                await send(4)
                await send(5)
                # Event ending at 106 is deliberately omitted.
                await send(7)
            elif n == 2:
                await send(9)
                await seen(lambda rows: any(r.get("u") == 108 for r in rows))
                await send(10)
                await seen(lambda rows: any(r.get("u") == 110 for r in rows))
                await ws.close(1001, "synthetic disconnect")
            elif n == 3:
                await send(10)
                await seen(lambda rows: sum(r.get("result") == "bridged" for r in rows) == 3)
                await ws.send(json.dumps({"stream":"btcusdt@depth","data":{
                    "e":"depthUpdate","s":"BTCUSDT","U":111,"u":112,"pu":110,
                    "b":[["99.00000001","0"]],"a":[["102","7.125"]]}}))
            else:
                raise AssertionError(f"unexpected epoch {n}")
            await ws.wait_closed()
        except Exception as exc:
            failures.append(repr(exc))
            await ws.close()

    async def https(reader, writer):
        nonlocal rest_calls
        try:
            request = await reader.readuntil(b"\r\n\r\n")
            assert request.startswith(b"GET /fapi/v1/depth?symbol=BTCUSDT&limit=1000 HTTP/1.1\r\n")
            rest_calls += 1
            status = "200 OK"
            body = EVENTS[3]["payload"]
            if args.scenario == "access":
                status, body = "451 Unavailable For Legal Reasons", {}
            elif args.scenario == "recovery":
                n = rest_calls
                # The response is held until the real process confirms it buffered the frame.
                await seen(lambda rows: sum(r.get("result") == "buffered" for r in rows) >= n+1)
                if n == 2:
                    body = EVENTS[8]["payload"]
                if n == 3:
                    body = {"lastUpdateId":110,"bids":[["99.00000001","1"],["99","2.5"],["98","3"]],
                            "asks":[["102","5"]]}
            data = json.dumps(body).encode()
            writer.write(f"HTTP/1.1 {status}\r\nContent-Length: {len(data)}\r\nConnection: close\r\n\r\n".encode() + data)
            await writer.drain()
        except Exception as exc:
            failures.append(repr(exc))
        finally:
            writer.close()

    cert, key = tmp / "cert.pem", tmp / "key.pem"
    subprocess.run(["openssl","req","-x509","-newkey","rsa:2048","-nodes","-days","1",
                    "-keyout",str(key),"-out",str(cert),"-subj","/CN=localhost",
                    "-addext","subjectAltName=DNS:localhost"],check=True,capture_output=True)
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(cert,key)
    journal = args.keep if args.keep else tmp / "capture.jsonl"
    async with serve(websocket,"127.0.0.1",0,ssl=tls) as wss, \
               await asyncio.start_server(https,"127.0.0.1",0,ssl=tls) as rest:
        port = lambda server: str(server.sockets[0].getsockname()[1])
        start = time.perf_counter()
        proc = await asyncio.create_subprocess_exec(args.capture,str(journal),"--seconds","30",
                    "--fixture",port(wss),port(rest),str(cert),
                    stdout=asyncio.subprocess.PIPE,stderr=asyncio.subprocess.PIPE)
        lines = []
        try:
            async def drain():
                async for line in proc.stdout:
                    lines.append(line)
                    async with changed:
                        r = json.loads(line)
                        trace.append(r)
                        changed.notify_all()
                    if r.get("u") == 112:
                        proc.send_signal(signal.SIGTERM)
                    if args.scenario == "idle" and r["result"] == "await_bridge" and epoch == 2:
                        proc.send_signal(signal.SIGTERM)
            await asyncio.wait_for(drain(), 23)
            code = await proc.wait()
        finally:
            if proc.returncode is None:
                proc.kill()
                await proc.wait()
        elapsed = time.perf_counter() - start
        stderr = (await proc.stderr.read()).decode()
    assert not failures, failures
    journal_rows = [json.loads(x) for x in journal.read_text().splitlines()]
    assert journal_rows[0]["source"] == "synthetic"
    assert [r["recv_unix_ms"] for r in journal_rows[1:]]
    replay = subprocess.check_output([args.replay,"replay",str(journal)])
    assert replay == b"".join(lines)
    assert subprocess.check_output([args.replay,"replay",str(journal)]) == replay
    if args.scenario == "recovery":
        assert code == 0 and (epoch,rest_calls) == (3,3), stderr
        assert [r["result"] for r in trace] == [
            "buffered","buffered","bridged","stale","applied","gap","reset",
            "buffered","bridged","applied","reset","buffered","bridged","applied","reset"], trace
        assert trace[5] == {"result":"gap","trusted":False}
        assert trace[-2] == {"result":"applied","trusted":True,"u":112,
                             "bid":["99.00000000","2.50000000"],"ask":["102.00000000","7.12500000"]}
        assert trace[-1] == {"result":"reset","trusted":False}
    elif args.scenario == "idle":
        assert code == 2 and (epoch,rest_calls) == (2,2) and "timeout" in stderr, stderr
        assert all(not r["trusted"] for r in trace)
    else:
        assert code == 2 and epoch == 1 and "451" in stderr, stderr
        assert all(not r["trusted"] for r in trace)
    print(stderr.strip())
    print(f"scenario={args.scenario} elapsed_s={elapsed:.3f} trace_rows={len(trace)} "
          f"trace_sha256={hashlib.sha256(replay).hexdigest()}")

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("capture")
    parser.add_argument("replay")
    parser.add_argument("scenario", choices=["recovery","idle","access"])
    parser.add_argument("--keep",type=Path,help="retain the synthetic journal at a new path")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        asyncio.run(exercise(args,Path(directory)))
