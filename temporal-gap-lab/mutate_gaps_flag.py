#!/usr/bin/env python3 -I
"""Flip SPS gaps_in_frame_num_value_allowed_flag 1->0 in an Annex-B file.

The flag is located by re-parsing the first SPS RBSP with the same minimal
syntax walk as bsanalyze. The mutated RBSP is re-escaped to EBSP and the SPS
NAL is replaced in place (start code preserved); all other NALs are untouched.
"""
import os  # noqa: E402
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bsanalyze import BitReader, unescape, find_start_codes  # noqa: E402


def find_gaps_bit(rbsp):
    br = BitReader(rbsp)
    profile = br.bits(8)
    br.bits(8)
    br.bits(8)
    br.ue()  # sps_id
    if profile in (100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135):
        chroma = br.ue()
        if chroma == 3:
            br.bit()
        br.ue(); br.ue(); br.bit()
        if br.bit():
            for _ in range(8 if chroma != 1 else 2):
                if br.bit():
                    size = 16 if _ < 4 else 64
                    last = nxt = 8
                    for _k in range(size):
                        if nxt != 0:
                            nxt = (last + br.se() + 256) % 256
                        if nxt != 0:
                            last = nxt
    br.ue()  # log2_max_frame_num_minus4
    poc_type = br.ue()
    if poc_type == 0:
        br.ue()
    elif poc_type == 1:
        br.bit(); br.se(); br.se()
        n = br.ue()
        for _ in range(n):
            br.se()
    br.ue()  # max_num_ref_frames
    gaps_bit_pos = br.pos
    gaps_val = br.bit()
    return gaps_bit_pos, gaps_val


def escape_rbsp(rbsp):
    out = bytearray()
    zeros = 0
    for b in rbsp:
        if zeros == 2 and b <= 3:
            out.append(0x03)
            zeros = 0
        out.append(b)
        zeros = zeros + 1 if b == 0 else 0
    return bytes(out)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    buf = open(src, "rb").read()
    codes = find_start_codes(buf)
    sps_idx = None
    for k, (scb, scl, nb) in enumerate(codes):
        if buf[nb] & 0x1F == 7:
            sps_idx = k
            break
    if sps_idx is None:
        raise SystemExit("no SPS found")
    scb, scl, nb = codes[sps_idx]
    end = codes[sps_idx + 1][0] if sps_idx + 1 < len(codes) else len(buf)
    nal_raw = buf[nb:end]
    hdr = nal_raw[0]
    rbsp = unescape(nal_raw[1:])
    bitpos, gaps = find_gaps_bit(rbsp)
    print(f"SPS gaps flag before={gaps} at RBSP bit {bitpos} (byte {bitpos >> 3}, bit {7 - (bitpos & 7)})")
    if gaps != 1:
        raise SystemExit(f"expected gaps=1, got {gaps}; refusing")
    mut = bytearray(rbsp)
    mut[bitpos >> 3] ^= 1 << (7 - (bitpos & 7))
    assert (mut[bitpos >> 3] >> (7 - (bitpos & 7))) & 1 == 0
    ebsp = escape_rbsp(bytes(mut))
    start_code = buf[scb:nb]
    new_sps_nal = bytes([hdr]) + ebsp
    out = buf[:scb] + start_code + new_sps_nal + buf[end:]
    open(dst, "wb").write(out)
    print(f"wrote {dst}: SPS NAL {len(nal_raw)} -> {len(new_sps_nal)} bytes; total {len(buf)} -> {len(out)}")


if __name__ == "__main__":
    main()
