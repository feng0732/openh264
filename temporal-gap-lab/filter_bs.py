#!/usr/bin/env python3 -I
"""Filter an OpenH264 Annex-B stream at access-unit (frame) granularity.

Modes:
  prefix K   : keep VCL AUs whose predicted temporal id <= K  (K=0..3, TL=4)
  keep-list  : keep an explicit comma-separated list of AU ordinals
  drop-list  : drop explicit AU ordinals (everything else kept)

Always preserves parameter-set NALs (SPS/PPS, types 7/8) and any non-VCL
NALs that precede the first VCL. Writes a filtered .264 and a keep map JSON
mapping output frame ordinal -> source AU ordinal and TID.

Also can emit per-AU chunk files (one AU per file) for a test harness.
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bsanalyze import find_start_codes  # noqa: E402

TID_SEQ = [0, 3, 2, 3, 1, 3, 2, 3]  # TL=4 dyadic table, index = au_ordinal & 7


def split_aus(buf):
    """Group NALs into AUs. Returns list of dicts with bytes and vcl ordinal.

    Each AU group: all non-VCL NALs since the previous VCL plus the VCL NAL
    that closes the group. In our lab stream every frame is exactly one VCL
    NAL and SPS/PPS ride with AU0.
    """
    codes = find_start_codes(buf)
    nals = []
    for idx, (sc_begin, sc_len, nal_begin) in enumerate(codes):
        end = codes[idx + 1][0] if idx + 1 < len(codes) else len(buf)
        nals.append({"bytes": buf[sc_begin:end], "hdr": buf[nal_begin]})
    aus = []
    pending = bytearray()
    vcl_ord = -1
    for nal in nals:
        t = nal["hdr"] & 0x1F
        if t in (1, 5):
            vcl_ord += 1
            pending += nal["bytes"]
            aus.append({"ord": vcl_ord, "tid": TID_SEQ[vcl_ord & 7],
                        "is_idr": t == 5, "data": bytes(pending)})
            pending = bytearray()
        else:
            pending += nal["bytes"]
    if pending:
        # trailing non-VCL NALs (none expected) -> attach as standalone group
        aus.append({"ord": vcl_ord + 1, "tid": -1, "is_idr": False,
                    "data": bytes(pending), "nonvcl": True})
    return aus


def main():
    src = sys.argv[1]
    mode = sys.argv[2]          # prefix | keep | drop
    spec = sys.argv[3]          # K or "0,4,8"
    out = sys.argv[4]
    keep_json = sys.argv[5] if len(sys.argv) > 5 else out + ".keep.json"
    chunk_dir = sys.argv[6] if len(sys.argv) > 6 else None

    buf = open(src, "rb").read()
    aus = split_aus(buf)

    if mode == "prefix":
        k = int(spec)
        keep = [a["ord"] for a in aus if a["tid"] <= k and not a.get("nonvcl")]
    elif mode == "keep":
        wanted = {int(x) for x in spec.split(",") if x != ""}
        keep = [a["ord"] for a in aus if a["ord"] in wanted]
    elif mode == "drop":
        dropped = {int(x) for x in spec.split(",") if x != ""}
        keep = [a["ord"] for a in aus if a["ord"] not in dropped and not a.get("nonvcl")]
    else:
        raise SystemExit(f"unknown mode {mode}")

    keep_set = set(keep)
    out_bytes = bytearray()
    keep_map = []
    out_ord = 0
    for a in aus:
        if a.get("nonvcl"):
            out_bytes += a["data"]
            continue
        if a["ord"] in keep_set:
            out_bytes += a["data"]
            keep_map.append({"out_ord": out_ord, "src_au": a["ord"], "tid": a["tid"],
                             "is_idr": a["is_idr"]})
            if chunk_dir:
                os.makedirs(chunk_dir, exist_ok=True)
                with open(os.path.join(chunk_dir, f"au_{out_ord:04d}_src{a['ord']:04d}.264"), "wb") as fh:
                    fh.write(a["data"])
            out_ord += 1

    with open(out, "wb") as fh:
        fh.write(bytes(out_bytes))
    with open(keep_json, "w") as fh:
        json.dump({"mode": mode, "spec": spec, "kept": keep_map}, fh, indent=1)
    tids = {}
    for m in keep_map:
        tids[m["tid"]] = tids.get(m["tid"], 0) + 1
    print(f"{os.path.basename(out)}: kept {len(keep_map)}/{len([a for a in aus if not a.get('nonvcl')])} AUs "
          f"by TID counts {dict(sorted(tids.items()))} -> {keep_json}")


if __name__ == "__main__":
    main()
