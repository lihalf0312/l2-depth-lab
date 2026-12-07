"""Compare every published top and the final full book with a small independent integer oracle."""
import json
import random
import subprocess
import sys
import tempfile
from pathlib import Path

seed = 202812
rng = random.Random(seed)
base = 2**53 + 17
header = {"schema":1,"kind":"header","source":"synthetic","market":"Binance USD-M BTCUSDT"}
def fixed(n):
    return f"{n//10**8}.{n%10**8:08}"
def frame(first, last, previous, bids, asks):
    return {"kind":"diff","payload":{"e":"depthUpdate","s":"BTCUSDT","U":first,
            "u":last,"pu":previous,"b":bids,"a":asks}}
def snapshot(seq, bids, asks):
    return {"kind":"snapshot","payload":{"lastUpdateId":seq,"bids":bids,"asks":asks}}
def run(path, records):
    path.write_text("".join(json.dumps(r) + "\n" for r in records))
    result = subprocess.check_output([sys.argv[1],"replay",str(path),"--dump"])
    return [json.loads(line) for line in result.splitlines()]

records = [header, snapshot(base, [], []), frame(base-1, base+2, base-3, [], [])]
expected = []
bid, ask = {}, {}
seq = base + 2
for _ in range(400):
    updates = [[],[]]
    for side, changes, direction in [(bid, updates[0], -1),(ask, updates[1], 1)]:
        for _ in range(rng.randrange(1,5)):
            price = 100*10**8 + direction*rng.randrange(1,40)
            qty = rng.choice([0,0,1,30,4210123456])
            changes.append([fixed(price),fixed(qty)])
            if qty:
                side[price] = qty
            else:
                side.pop(price,None)
    end = seq + rng.randrange(1,5)
    records.append(frame(seq+1,end,seq,*updates))
    seq = end
    def top(side, best):
        return [fixed(best(side)),fixed(side[best(side)])] if side else None
    expected.append({"result":"applied","trusted":True,"u":seq,"bid":top(bid,max),"ask":top(ask,min)})
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "reference.jsonl"
    actual = run(path,records)
    assert actual[2:-1] == expected
    assert actual[-1]["levels"] == {"u":seq,
            "bids":[[fixed(k),fixed(bid[k])] for k in sorted(bid,reverse=True)],
            "asks":[[fixed(k),fixed(ask[k])] for k in sorted(ask)]}
    # Removing all 1000 covered bids exposes unknown resting depth.
    levels = [[str(k),"1"] for k in range(2,1002)]
    events = [header,snapshot(base,levels,[]),frame(base,base,base-1,[],[]),
              frame(base+1,base+1,base,[[p,"0"] for p,_ in levels]+[["1","1"]],[])]
    assert run(path,events)[-2:] == [{"result":"depth_exhausted","trusted":False},{"levels":None}]
print(f"seed={seed} matched {len(expected)} successive tops and all final levels")
