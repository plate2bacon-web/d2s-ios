#!/usr/bin/env python3
"""Extract raw <Blob=...> bytes from Note 10+ /dev/bbd_patch dump into bcm_sensorhub_a1.bin."""
import pathlib
import re
import sys

src = pathlib.Path("other_folders/d2s_vendor_fw/ssp_fw/bbd_patch.bin")
dst = pathlib.Path("other_folders/d2s_vendor_fw/ssp_fw/bcm_sensorhub_a1.bin")

raw = src.read_bytes()
for tag in (b"FormatVersion", b"Crc", b"BlobLength", b"AsicVersion", b"PatchLevel",
            b"PostPatchLevel", b"CustomerVersion", b"Name", b"Type", b"PatchAddress"):
    m = re.search(rb"<" + tag + rb"=([^>\r\n]+)>", raw)
    if m:
        print(f"{tag.decode()}: {m.group(1).decode()}")

m_blob = re.search(rb"<Blob=([0-9A-Fa-f\r\n\s]+)>", raw)
if not m_blob:
    sys.exit("ERROR: <Blob=...> not found in bbd_patch.bin")

hex_str = re.sub(rb"\s+", b"", m_blob.group(1)).decode("ascii")
blob = bytes.fromhex(hex_str)
m_len = re.search(rb"<BlobLength=([0-9]+)>", raw)
if m_len and int(m_len.group(1)) != len(blob):
    sys.exit(f"ERROR: BlobLength={m_len.group(1).decode()} != decoded {len(blob)}")

dst.write_bytes(blob)
print(f"Wrote {dst} ({len(blob)} bytes)")
