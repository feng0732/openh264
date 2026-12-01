#!/usr/bin/env python3 -I
"""Minimal Annex-B / H.264 metadata analyzer for the temporal-gap study.

Extracts per access-unit: NAL types, nal_ref_idc, slice type, frame_num,
SPS gaps flag / max_num_ref_frames / log2_max_frame_num, and the primary
reference frame_num recovered from ref_pic_list_reordering (idc=0).

Pure stdlib. Usage: bsanalyze.py <file.264> [--json out.json]
"""
import json
import sys


class BitReader:
    def __init__(self, data):
        self.d = data
        self.pos = 0  # bit position

    def bit(self):
        byte = self.d[self.pos >> 3]
        b = (byte >> (7 - (self.pos & 7))) & 1
        self.pos += 1
        return b

    def bits(self, n):
        v = 0
        for _ in range(n):
            v = (v << 1) | self.bit()
        return v

    def ue(self):
        z = 0
        while self.bit() == 0:
            z += 1
            if z > 32:
                raise ValueError("ue too long")
        suffix = self.bits(z) if z else 0
        return (1 << z) - 1 + suffix

    def se(self):
        v = self.ue()
        return (v + 1) // 2 if v & 1 else -(v // 2)


def find_start_codes(buf):
    """Return list of (sc_begin, sc_len, nal_begin). sc_begin is the first 0x00."""
    codes = []
    i = 0
    n = len(buf)
    while i < n - 3:
        if buf[i] == 0 and buf[i + 1] == 0:
            if buf[i + 2] == 1:
                codes.append((i, 3, i + 3))
                i += 3
                continue
            if buf[i + 2] == 0 and i + 3 < n and buf[i + 3] == 1:
                codes.append((i, 4, i + 4))
                i += 4
                continue
        i += 1
    return codes


def split_nals(buf):
    """Return list of (nal_header_byte, rbsp_payload_bytes, raw_nal_bytes)."""
    codes = find_start_codes(buf)
    nals = []
    for idx, (sc_begin, sc_len, nal_begin) in enumerate(codes):
        end = codes[idx + 1][0] if idx + 1 < len(codes) else len(buf)
        raw = buf[nal_begin:end]
        if not raw:
            continue
        hdr = raw[0]
        rbsp = unescape(raw[1:])
        nals.append((hdr, rbsp, raw))
    return nals


def unescape(payload):
    out = bytearray()
    i = 0
    while i < len(payload):
        if i + 2 < len(payload) and payload[i] == 0 and payload[i + 1] == 0 and payload[i + 2] == 3:
            out.append(0)
            out.append(0)
            i += 3
        else:
            out.append(payload[i])
            i += 1
    return bytes(out)


NAL_TYPE = {1: "P/B slice", 5: "IDR", 6: "SEI", 7: "SPS", 8: "PPS", 9: "AUD"}
SLICE_TYPE = {0: "P", 1: "B", 2: "I", 3: "SP", 4: "SI",
              5: "P", 6: "B", 7: "I", 8: "SP", 9: "SI"}

# OpenH264 g_kuiTemporalIdListTable, indexed by log2(gop)=tl-1
TID_TABLE = {
    1: [0],                      # gop 1 (tl=1) -- index 0
    2: [0, 1, 0],                # gop 2 (tl=2)
    4: [0, 2, 1, 2, 0],         # gop 4 (tl=3)
    8: [0, 3, 2, 3, 1, 3, 2, 3, 0],  # gop 8 (tl=4)
}


def parse_sps(rbsp):
    br = BitReader(rbsp)
    profile = br.bits(8)
    br.bits(8)  # constraints + reserved
    level = br.bits(8)
    sps_id = br.ue()
    if profile in (100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135):
        chroma = br.ue()
        if chroma == 3:
            br.bit()
        br.ue()  # bit_depth_luma
        br.ue()  # bit_depth_chroma
        br.bit()  # qpprime
        if br.bit():  # scaling matrix present
            for _ in range(8 if chroma != 1 else 2):
                if br.bit():  # seq_scaling_list_present
                    size = 16 if _ < 4 else 64
                    last = 8
                    nxt = 8
                    for _k in range(size):
                        if nxt != 0:
                            delta = br.se()
                            nxt = (last + delta + 256) % 256
                        if nxt != 0:
                            last = nxt
    log2fn_minus4 = br.ue()
    log2fn = 4 + log2fn_minus4
    poc_type = br.ue()
    log2poc = None
    if poc_type == 0:
        log2poc = 4 + br.ue()
    elif poc_type == 1:
        br.bit()
        br.se()
        br.se()
        n = br.ue()
        for _ in range(n):
            br.se()
    max_ref = br.ue()
    gaps_allowed = br.bit()
    mb_w_m1 = br.ue()
    mb_h_m1 = br.ue()
    return {
        "profile_idc": profile, "level_idc": level, "sps_id": sps_id,
        "log2_max_frame_num": log2fn, "max_frame_num": 1 << log2fn,
        "poc_type": poc_type, "log2_max_poc_lsb": log2poc,
        "max_num_ref_frames": max_ref, "gaps_in_frame_num_allowed": bool(gaps_allowed),
        "mb_width": mb_w_m1 + 1, "mb_height": mb_h_m1 + 1,
    }


def parse_pps(rbsp):
    br = BitReader(rbsp)
    pps_id = br.ue()
    sps_id = br.ue()
    # The fields up to num_ref_idx_l0_default_active_minus1:
    # entropy_coding_mode_flag(1), bottom_field_pic_order_in_frame_present_flag(1),
    # num_slice_groups_minus1 ue, then if >0 ... (not in our streams)
    entropy = br.bit()
    bottom_poc = br.bit()
    num_slice_groups_m1 = br.ue()
    if num_slice_groups_m1 > 0:
        # num_slice_group_map_type ue; skip map data conservatively is complex;
        # our config uses single slice group, so this won't happen.
        return {"pps_id": pps_id, "sps_id": sps_id, "entropy": entropy,
                "num_ref_idx_l0_default_minus1": None}
    num_ref_l0_default_m1 = br.ue()
    num_ref_l1_default_m1 = br.ue()
    return {"pps_id": pps_id, "sps_id": sps_id, "entropy_coding": bool(entropy),
            "num_ref_l0_default_minus1": num_ref_l0_default_m1}


def parse_slice(rbsp, sps):
    br = BitReader(rbsp)
    first_mb = br.ue()
    st = br.ue()
    slice_type = SLICE_TYPE.get(st, st)
    pps_id = br.ue()
    fn = br.bits(sps["log2_max_frame_num"])
    is_idr = False
    # caller knows NAL type; but idr_pic_id follows only for IDR
    return first_mb, slice_type, pps_id, fn, br


def parse_reorder(br, sps, is_idr, slice_type):
    """Parse from after frame_num (+idr_pic_id/poc/etc.) to extract first L0 reorder target."""
    # This helper is called after the caller has consumed the common prefix.
    # Handle IDR pic id and POC type 2 (our stream) / 0.
    if is_idr:
        br.ue()  # idr_pic_id
    if sps["poc_type"] == 0:
        br.bits(sps["log2_max_poc_lsb"])
        # pps bottom_poc flag unknown here; our PPS has it 0 (default). Fine for lab.
    elif sps["poc_type"] == 1:
        # delta poc present unless always-zero; lab uses type 2
        pass
    # redundant_pic_cnt present flag comes from PPS; our PPS writes 0 -> skip assumption
    if slice_type in ("P", "B"):
        override = br.bit()
        if override:
            br.ue()  # num_ref_idx_l0_active_minus1
            if slice_type == "B":
                br.ue()
    # ref_pic_list_reordering()
    flag_l0 = br.bit()
    target_fn = None
    reorder_ops = []
    if flag_l0:
        pred = None
        while True:
            idc = br.ue()
            reorder_ops.append(idc)
            if idc == 3:
                break
            if idc == 0 or idc == 1:
                diff_m1 = br.ue()
                if idc == 0 and target_fn is None:
                    target_fn = (None, diff_m1)
            elif idc == 2:
                br.ue()  # long_term_pic_num
    return flag_l0, reorder_ops, target_fn


def parse_marking(br, is_idr, nri):
    """Parse dec_ref_pic_marking() after the reorder syntax (only for ref NALs)."""
    out = {}
    if nri == 0:
        return out
    if is_idr:
        out["no_output_prior"] = br.bit()
        out["long_term_ref_flag"] = br.bit()
        return out
    adaptive = br.bit()
    out["adaptive_marking"] = bool(adaptive)
    ops = []
    if adaptive:
        while True:
            mmco = br.ue()
            op = {"mmco": mmco}
            if mmco in (1, 3):
                op["diff_pic_num_minus1"] = br.ue()
            if mmco == 2:
                op["long_term_pic_num"] = br.ue()
            if mmco in (3, 6):
                op["long_term_frame_idx"] = br.ue()
            if mmco == 4:
                op["max_long_term_frame_idx_plus1"] = br.ue()
            ops.append(op)
            if mmco == 0:
                break
    out["mmco_ops"] = ops
    return out


def analyze(path):
    buf = open(path, "rb").read()
    nals = split_nals(buf)
    sps = None
    pps = None
    frames = []
    au = []
    au_index = 0

    def flush_au(nal_list):
        nonlocal au_index, sps, pps
        if not nal_list:
            return
        rec = {"au": au_index, "nals": []}
        vcl = None
        for hdr, rbsp, raw in nal_list:
            t = hdr & 0x1F
            nri = (hdr >> 5) & 0x3
            nrec = {"type": t, "name": NAL_TYPE.get(t, f"type{t}"), "nri": nri,
                    "len": len(raw)}
            if t == 7:
                sps = parse_sps(rbsp)
                nrec["sps"] = sps
            elif t == 8:
                pps = parse_pps(rbsp)
                nrec["pps"] = pps
            elif t in (1, 5):
                first_mb, stype, pps_id, fn, br = parse_slice(rbsp, sps or {"log2_max_frame_num": 15})
                is_idr = (t == 5)
                extra = {"first_mb": first_mb, "slice_type": stype, "pps_id": pps_id,
                         "frame_num": fn, "is_idr": is_idr}
                try:
                    if is_idr:
                        br.ue()  # idr_pic_id
                        extra["marking"] = parse_marking(br, True, nri)
                    else:
                        flag, ops, tgt = parse_reorder(br, sps or {"log2_max_frame_num": 15,
                                      "poc_type": 2, "log2_max_poc_lsb": 16}, is_idr, stype)
                        extra["reorder_flag_l0"] = flag
                        extra["reorder_ops"] = ops
                        if tgt is not None:
                            _, diff_m1 = tgt
                            maxfn = 1 << (sps or {"log2_max_frame_num": 15})["log2_max_frame_num"]
                            extra["reorder_abs_diff_minus1"] = diff_m1
                            extra["primary_ref_frame_num"] = (fn - (diff_m1 + 1)) & (maxfn - 1)
                        extra["marking"] = parse_marking(br, False, nri)
                except Exception as e:
                    extra["parse_error"] = str(e)
                nrec.update(extra)
                vcl = nrec
            rec["nals"].append(nrec)
        if vcl is not None:
            rec["frame"] = {k: vcl[k] for k in ("slice_type", "frame_num", "is_idr", "nri") if k in vcl}
            if "primary_ref_frame_num" in vcl:
                rec["frame"]["primary_ref_frame_num"] = vcl["primary_ref_frame_num"]
                rec["frame"]["reorder_abs_diff_minus1"] = vcl["reorder_abs_diff_minus1"]
            # predicted temporal id from coding order (VCL AU ordinal among VCL frames)
            frames.append(rec)
            au_index += 1

    for nal in nals:
        t = nal[0] & 0x1F
        # AU boundary: a new VCL NAL starts a new AU (our stream has one VCL per AU);
        # parameter sets precede the first VCL of an AU.
        if t in (1, 5):
            if au:
                flush_au(au)
            au = [nal]
        elif t in (7, 8, 6, 9):
            au.append(nal)
        else:
            au.append(nal)
    if au:
        flush_au(au)

    # assign predicted TID using the 4-layer table over VCL frame ordinal
    tid_seq = [0, 3, 2, 3, 1, 3, 2, 3]  # gop=8, indices mod 8 (g_kuiTemporalIdListTable[3])
    for idx, rec in enumerate(frames):
        f = rec["frame"]
        f["tid_pred"] = tid_seq[idx & 7]
        # NRI-implied tid under OpenH264 mapping for tl=4, stages=3
        nri = f.get("nri")
        if f.get("is_idr") or f.get("slice_type") == "I":
            f["tid_nri"] = 0
        elif nri == 0:
            f["tid_nri"] = 3
        elif nri == 1:
            f["tid_nri"] = 2
        elif nri == 2:
            f["tid_nri"] = 1
        elif nri == 3:
            f["tid_nri"] = 0
    return sps, pps, frames


def main():
    path = sys.argv[1]
    sps, pps, frames = analyze(path)
    print(f"== {path}")
    print(f"SPS: {json.dumps(sps)}")
    print(f"PPS: {json.dumps(pps)}")
    print(f"VCL frames: {len(frames)}")
    hdr = f"{'#':>3} {'type':>4} {'nri':>3} {'Tid':>3} {'fn':>5} {'refFn':>5} {'diff':>4}  slice"
    print(hdr)
    for rec in frames:
        f = rec["frame"]
        print(f"{rec['au']:>3} {str(f.get('slice_type')):>4} {f.get('nri', -1):>3} "
              f"{f.get('tid_pred', '-')!s:>3} {f.get('frame_num', -1):>5} "
              f"{f.get('primary_ref_frame_num', '-')!s:>5} "
              f"{f.get('reorder_abs_diff_minus1', '-')!s:>4}  "
              f"{'IDR' if f.get('is_idr') else ''}")
    if "--json" in sys.argv:
        out = sys.argv[sys.argv.index("--json") + 1]
        with open(out, "w") as fh:
            json.dump({"sps": sps, "pps": pps, "frames": frames}, fh, indent=1)
        print(f"wrote {out}")


if __name__ == "__main__":
    main()
