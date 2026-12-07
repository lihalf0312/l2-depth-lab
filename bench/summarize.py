"""Nearest-rank empirical percentiles. Microseconds per record."""
import csv
import math
import sys
from collections import defaultdict
series=defaultdict(list)
with open(sys.argv[1]) as f:
    for row in csv.DictReader(f):
        if row["result"] in ("applied","await_bridge"):
            series[row["mode"],row["result"]].append(int(row["ns"]))
print("mode,result,n,p50_us,p95_us,p99_us")
for (mode,result),values in sorted(series.items()):
    values.sort()
    pct=[values[math.ceil(len(values)*p)-1]/1000 for p in (.50,.95,.99)]
    print(f"{mode},{result},{len(values)}," + ",".join(f"{x:.3f}" for x in pct))
