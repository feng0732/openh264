#!/usr/bin/env python3
"""Generate a deterministic 320x240 I420 (YUV420 planar) sequence with real motion.

Content:
  - static rich-textured background (deterministic gradient + checker + fine bars)
  - a bright 72x48 rectangle translating across the frame (motion = inter residual)
  - a slow moving vertical gradient band
All arithmetic is deterministic; no external data.
"""
import sys
import struct

W, H, N = 320, 240, 96


def clamp(v, lo=0, hi=255):
    return lo if v < lo else (hi if v > hi else v)


def frame(t):
    y = bytearray(W * H)
    # static background: horizontal + vertical gradients and a checker texture
    for j in range(H):
        for i in range(W):
            bg = 40 + (i * 60 // W) + (j * 30 // H)
            if ((i // 16) + (j // 16)) & 1:
                bg += 18
            if (i % 8 == 0) or (j % 8 == 0):
                bg -= 12
            y[j * W + i] = clamp(bg)

    # moving vertical band (slow), width 24
    bx = (t * 3) % (W + 80) - 40
    for j in range(H):
        for i in range(max(0, bx), min(W, bx + 24)):
            y[j * W + i] = clamp(y[j * W + i] + 40 - abs(i - bx - 12))

    # moving bright rectangle 72x48 with a darker core and edge highlight
    rx = 20 + (t * 2) % (W - 112)          # moves right, wraps
    ry = 70 + int(30 * (0.5 + 0.5 * ((t % 48) / 48.0) * 2 - 1))  # gentle vertical bob
    rw, rh = 72, 48
    for j in range(max(0, ry), min(H, ry + rh)):
        for i in range(max(0, rx), min(W, rx + rw)):
            dx, dy = i - rx, j - ry
            val = 200
            if 8 <= dx < rw - 8 and 8 <= dy < rh - 8:
                val = 150 + ((dx + dy + t) % 32)
            if dx < 3 or dy < 3 or dx >= rw - 3 or dy >= rh - 3:
                val = 245
            y[j * W + i] = clamp(val)

    # chroma: simple constant-ish planes with a moving color block following rect
    u = bytearray((W // 2) * (H // 2))
    v = bytearray((W // 2) * (H // 2))
    for j in range(H // 2):
        for i in range(W // 2):
            u[j * (W // 2) + i] = 128 + 18 * ((i // 8 + j // 8) & 1) - 9
            v[j * (W // 2) + i] = 128 - 14 * ((i // 8) & 1) + 7 * (j // 8 & 1)
    # tint the rect region in chroma (nearest 2x2 sampling)
    for j in range(max(0, ry // 2), min(H // 2, (ry + rh) // 2)):
        for i in range(max(0, rx // 2), min(W // 2, (rx + rw) // 2)):
            u[j * (W // 2) + i] = 200
            v[j * (W // 2) + i] = 90

    return bytes(y) + bytes(u) + bytes(v)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "motion.yuv"
    with open(out, "wb") as f:
        for t in range(N):
            f.write(frame(t))
    print(f"wrote {N} frames {W}x{H} I420 -> {out} ({N * W * H * 3 // 2} bytes)")


if __name__ == "__main__":
    main()
