"""Generate an entirely synthetic benchmark journal on stdout."""
import json


def emit(kind, payload=None, **fields):
    print(json.dumps(dict(kind=kind, **fields, **({"payload": payload}
          if payload is not None else {})), separators=(",", ":")))


emit("header", schema=1, market="Binance USD-M BTCUSDT", source="synthetic")
emit("snapshot", dict(lastUpdateId=100, bids=[[str(i), "2"] for i in range(100,1100)],
                      asks=[[str(i), "3"] for i in range(1200,2200)]))
for i in range(4416):
    emit("diff", dict(s="BTCUSDT",e="depthUpdate",U=100+i,u=101+i,pu=100+i,
                      b=[[str(1080+(i%20)),str(1+i%7)]],
                      a=[[str(1200+(i%20)),str(1+i%5)]]))
