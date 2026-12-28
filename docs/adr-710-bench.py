"""Alternate two builds of adr-710-registry.cpp and emit raw timings."""
import subprocess
import sys

before, after = sys.argv[1:]
builds = [('before', before), ('after', after)]
print("round,build,connections,peer_calls,ns")
for i in range(12):
    for name, binary in builds[::(-1)**i]:
        rows = subprocess.check_output([binary], text=True)
        for row in rows.splitlines():
            print(i + 1, name, row, sep=",")
