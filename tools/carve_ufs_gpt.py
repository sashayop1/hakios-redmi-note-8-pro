#!/usr/bin/env python3
"""Carve a 4 GiB 'xnusys' partition off the end of 'userdata' on 4096-byte UFS GPT."""
import binascii, struct, sys, uuid

SECTOR = 4096
TOTAL = 15620096
SHRINK = "userdata"
NEW_NAME = "xnusys"
NEW_SECTORS = 1048576  # 4 GiB in 4096-byte blocks
NEW_TYPE = uuid.UUID("0fc63daf-8483-4772-8e79-3d69d8477de4")
ALIGN = 256  # 1 MiB in 4K blocks

def crc32(b):
    return binascii.crc32(b) & 0xffffffff

def name_of(e):
    return e[56:128].decode("utf-16-le").rstrip("\0")

def parse(hdr):
    sig, rev, hsize, hcrc, _, mylba, altlba, first, last = struct.unpack_from("<8sIIIIQQQQ", hdr, 0)
    guid = hdr[56:72]
    entlba, nent, esz, entcrc = struct.unpack_from("<QIII", hdr, 72)
    assert sig == b"EFI PART", f"bad sig {sig}"
    hcheck = bytearray(hdr[:hsize])
    struct.pack_into("<I", hcheck, 16, 0)
    assert crc32(bytes(hcheck)) == hcrc, "bad header crc"
    return dict(rev=rev, hsize=hsize, mylba=mylba, altlba=altlba, first=first, last=last,
                guid=guid, entlba=entlba, nent=nent, esz=esz, hcrc=hcrc, entcrc=entcrc)

def build_header(h, entries, mylba, altlba, entlba):
    out = bytearray(h["hsize"])
    struct.pack_into("<8sIIII", out, 0, b"EFI PART", h["rev"], h["hsize"], 0, 0)
    struct.pack_into("<QQQQ", out, 24, mylba, altlba, h["first"], h["last"])
    out[56:72] = h["guid"]
    struct.pack_into("<QIII", out, 72, entlba, h["nent"], h["entsize"] if "entsize" in h else h["esz"], crc32(entries))
    struct.pack_into("<I", out, 16, crc32(bytes(out)))
    return bytes(out).ljust(SECTOR, b"\0")

pri = bytearray(open("sdc_gpt_pri.bin", "rb").read())
sec = bytearray(open("sdc_gpt_sec.bin", "rb").read())
h = parse(pri[SECTOR:2*SECTOR])
hs = parse(sec[32*SECTOR:33*SECTOR])
assert h["altlba"] == TOTAL - 1, f"altlba={h['altlba']}"

esz, nent = h["esz"], h["nent"]
ents = pri[h["entlba"]*SECTOR : h["entlba"]*SECTOR + nent*esz]
assert crc32(bytes(ents)) == h["entcrc"], "primary entries crc mismatch"

entries = [bytearray(ents[i*esz : (i+1)*esz]) for i in range(nent)]
victim = next(i for i, e in enumerate(entries) if name_of(e) == SHRINK)
free = next(i for i, e in enumerate(entries) if e[0:16] == b"\0"*16)
vstart, vend = struct.unpack_from("<QQ", entries[victim], 32)
new_start = (vend + 1 - NEW_SECTORS) & ~(ALIGN - 1)
new_end = vend
assert new_start > vstart + ALIGN

struct.pack_into("<QQ", entries[victim], 32, vstart, new_start - 1)
e = entries[free]
e[0:16] = NEW_TYPE.bytes_le
e[16:32] = uuid.uuid4().bytes_le
struct.pack_into("<QQQ", e, 32, new_start, new_end, 0)
e[56:128] = NEW_NAME.encode("utf-16-le").ljust(72, b"\0")

new_ents = b"".join(bytes(x) for x in entries)
pri[h["entlba"]*SECTOR : h["entlba"]*SECTOR + len(new_ents)] = new_ents
pri[SECTOR:2*SECTOR] = build_header(h, new_ents, 1, TOTAL - 1, h["entlba"])

sec[0:len(new_ents)] = new_ents
sec[32*SECTOR:33*SECTOR] = build_header(h, new_ents, TOTAL - 1, 1, TOTAL - 33)

open("sdc_gpt_pri_new.bin", "wb").write(pri)
open("sdc_gpt_sec_new.bin", "wb").write(sec)
print(f"userdata: {vstart}..{new_start-1} ({(new_start-vstart)*SECTOR/2**30:.2f} GiB)")
print(f"xnusys:   {new_start}..{new_end} ({(new_end-new_start+1)*SECTOR/2**30:.2f} GiB) entry={free}")
