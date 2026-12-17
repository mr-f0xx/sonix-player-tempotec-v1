#!/usr/bin/env python3
# The bionic combined tzdata, from TZif files truncated to their v1 part:
# the guest's older tzcode reads only the 32-bit block. Regenerate when the
# guest tree's /system/usr/share/zoneinfo/tzdata is missing (the bionic's
# failure is graceful -- the login continues -- but the flow's timezone
# reads answer empty until this exists).
import struct, sys, os

def tzif_v1_size(blob):
    if len(blob) < 44 or blob[:4] not in (b"TZif", b"TZif2", b"TZif3"):
        return len(blob)
    counts = struct.unpack(">6I", blob[20:44])
    return min(44 + sum(counts), len(blob))

ZONES = ["GMT", "UTC", "Asia/Tokyo", "US/Eastern", "US/Pacific", "Europe/London",
         "Europe/Berlin", "Europe/Paris", "Europe/Moscow", "Asia/Shanghai",
         "America/New_York", "America/Los_Angeles", "Etc/UTC", "Etc/GMT"]
SRC = "/usr/share/zoneinfo"

entries = []
for zone in ZONES:
    path = os.path.join(SRC, zone)
    if not os.path.exists(path):
        continue
    blob = bytearray(open(path, "rb").read())
    blob = blob[:tzif_v1_size(bytes(blob))]
    blob[4] = 0  # the version byte: the guest's older tzcode wants plain v1
    entries.append((zone, bytes(blob)))

version = b"tzdata2024a\0"
index_offset = 12 + 12
index_size = len(entries) * 52
data_offset = index_offset + index_size

index_blob = b""
data_blob = b""
for name, blob in entries:
    index_blob += name.encode().ljust(40, b"\0")[:40] + struct.pack(">iii", len(data_blob), len(blob), 0)
    data_blob += blob

out = version + struct.pack(">iii", index_offset, data_offset, index_offset + index_size + len(data_blob))
out += index_blob + data_blob
open(sys.argv[1], "wb").write(out)
print("packed", len(entries), "zones ->", sys.argv[1])
