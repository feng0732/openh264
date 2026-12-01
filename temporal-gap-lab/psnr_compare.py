#!/usr/bin/env python3 -I
"""Compare decoded YUV frames (I420, compact) with a reference YUV.

Usage: psnr_compare.py <cand.yuv> <ref.yuv> <width> <height> [map.json]
If map.json (filter keep map) is given, candidate frame k is compared against
reference frame map['kept'][k]['src_au'] (reference must be the FULL decode in
AU order). Otherwise candidate frame k vs reference frame k.
Prints per-frame Y PSNR and mean; also reports exact-identity count.
"""
import json
import sys


def read_frame(f, w, h):
    sz = w * h * 3 // 2
    b = f.read(sz)
    return b if len(b) == sz else None


def psnr_y(a, b, w, h):
    n = w * h
    sse = 0
    exact = True
    for i in range(n):
        d = a[i] - b[i]
        if d:
            exact = False
        sse += d * d
    if sse == 0:
        return float("inf"), True, 0.0
    mse = sse / n
    return 10.0 * __import__("math").log10(255.0 * 255.0 / mse), False, mse


def main():
    cand_p, ref_p, w, h = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
    map_p = sys.argv[5] if len(sys.argv) > 5 else None
    mapping = None
    if map_p:
        mapping = [m["src_au"] for m in json.load(open(map_p))["kept"]]
    fc = open(cand_p, "rb")
    fr = open(ref_p, "rb")
    ref_frames = []
    while True:
        fr_ = read_frame(fr, w, h)
        if fr_ is None:
            break
        ref_frames.append(fr_)
    fr.close()
    k = 0
    psnrs = []
    exact = 0
    while True:
        c = read_frame(fc, w, h)
        if c is None:
            break
        ridx = mapping[k] if mapping is not None else k
        r = ref_frames[ridx] if ridx < len(ref_frames) else None
        if r is None:
            print(f"frame {k}: no ref frame idx {ridx} (have {len(ref_frames)})")
        else:
            p, ex, _ = psnr_y(c[:w * h], r[:w * h], w, h)
            psnrs.append(p)
            exact += ex
            print(f"cand#{k} -> refAU#{ridx}: Y-PSNR={'IDENTICAL' if ex else f'{p:.2f} dB'}")
        k += 1
    fc.close()
    finite = [p for p in psnrs if p != float("inf")]
    mean = sum(finite) / len(finite) if finite else float("inf")
    print(f"frames={k} exact={exact} meanYPSNR(non-identical)={mean:.2f} dB")


if __name__ == "__main__":
    main()
