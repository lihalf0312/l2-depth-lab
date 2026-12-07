"""Black-box checks against the same command used for research replays."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

exe = sys.argv[1]
fixture = Path(__file__).resolve().parents[1] / "fixtures/synthetic.jsonl"

def replay(path, *args, check=True):
    return subprocess.run([exe, "replay", str(path), *args], capture_output=True, check=check)

def rows(data):
    return [json.loads(x) for x in data.splitlines()]

def write(path, records):
    path.write_text("".join(json.dumps(r) + "\n" for r in records))

out = replay(fixture, "--dump").stdout
assert out == replay(fixture, "--dump").stdout
v = rows(out)
assert [x["result"] for x in v[:-1]] == [
    "buffered", "buffered", "bridged", "stale", "applied", "applied",
    "applied", "await_bridge", "bridged", "applied"]
assert v[2]["bid"] == ["100.00000000", "1.25000001"]
assert v[3]["bid"] == v[2]["bid"]
assert v[4]["bid"] == ["99.00000000", "3.00000000"]
assert v[5]["ask"] == ["102.00000000", "5.00000000"]
assert v[-1]["levels"] == {
    "u": 110, "asks": [["102.00000000", "5.00000000"]],
    "bids": [["99.00000001","1.00000000"], ["99.00000000","2.50000000"],
             ["98.00000000","3.00000000"]]}
fault = rows(replay(fixture, "--drop-u", "106", "--dump").stdout)
gap = next(i for i, r in enumerate(fault) if r.get("result") == "gap")
assert fault[gap] == {"result": "gap", "trusted": False}
assert fault[gap+1]["result"] == "bridged" and fault[gap+1]["u"] == 108
assert fault[-1] == v[-1]

records = rows(fixture.read_bytes())
with tempfile.TemporaryDirectory() as temp:
    path = Path(temp) / "variant.jsonl"
    write(path, [records[0], records[3], records[7]])
    assert rows(replay(path).stdout)[-1] == {"result":"gap", "trusted":False}
    write(path, [records[0]] + [records[1]] * 257)
    assert rows(replay(path).stdout)[-1] == {"result":"overflow", "trusted":False}
    for invalid in ["1.000000001", "-1", "92233720368.54775808", "1e2", ""]:
        r = json.loads(json.dumps(records[2]))
        r["payload"]["b"][0][1] = invalid
        write(path, [records[0], r])
        assert replay(path, check=False).returncode != 0
    write(path, records[:4] + [{"kind":"reset","reason":"disconnect"}])
    assert rows(replay(path, "--dump").stdout)[-2:] == [
        {"result":"reset","trusted": False}, {"levels":None}]
print("Verified deterministic full depth, buffering, bridge, stale, deletion, gap, recovery, limits and reset.")
