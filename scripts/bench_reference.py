#!/usr/bin/env python3
"""Independent CPU reference rasterizer + pixel comparator for the benchmark scene.

The benchmark renders refs/MeshEmu/tests/ms_game.hlsl + ps_simple.hlsl (9x9 groups,
256x256 RGBA8). WARP on this Windows 10 build has no mesh shader support
(MeshShaderTier=0 / SM 6.2), so this script provides a deterministic mathematical
reference implementing the same shader math and D3D rasterization rules
(1/256-pixel vertex snapping at pixel centers, top-left-equivalent edge test).

Usage:
  python scripts/bench_reference.py --out <reference.rgba>
  python scripts/bench_reference.py --compare <reference.rgba> <test.rgba>

Output is a single JSON line. --compare exits 0 always if files are valid; the
caller decides pass/fail based on big_pixels (same >2/255 criterion as MeshEmu's
tests/compare.py) and coverage.
"""
from __future__ import annotations

import argparse
import json
import math
import struct
import sys
from pathlib import Path

W = 256
H = 256
GX = 9
GY = 9
FNV_OFFSET = 0xCBF29CE484222325
FNV_PRIME = 0x00000100000001B3


def f32(x: float) -> float:
    return struct.unpack("<f", struct.pack("<f", x))[0]


def frac(x: float) -> float:
    return x - math.floor(x)


def snap(v: float) -> int:
    """D3D11/12 rasterizer snaps vertices to 1/256 pixel (round half up)."""
    return int(math.floor(v * 256.0 + 0.5))


def fnv1a64(data: bytes) -> int:
    h = FNV_OFFSET
    for b in data:
        h ^= b
        h = (h * FNV_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


def build_triangles():
    xscale = f32(1.8 / 63.0)
    yscale = f32(-1.8 / 63.0)
    xoff = f32(-0.9)
    yoff = f32(0.9)
    tris = []
    for gy in range(GY):
        for gx in range(GX):
            verts = []
            for t in range(64):
                px = gx * 7 + (t % 8)
                py = gy * 7 + (t // 8)
                ndcx = f32(f32(f32(px) * xscale) + xoff)
                ndcy = f32(f32(f32(py) * yscale) + yoff)
                sx = f32(f32(ndcx * 0.5 + 0.5) * W)
                sy = f32(f32(f32(1.0 - (ndcy * 0.5 + 0.5)) * H))
                u = f32(px / 64.0)
                v = f32(py / 64.0)
                verts.append((snap(sx), snap(sy), u, v))
            num_tris = 90 if (gx & 1) else 98
            for t in range(num_tris):
                q = t // 2
                x = q % 7
                y = q // 7
                vb = y * 8 + x
                if t & 1:
                    idx = (vb + 1, vb + 9, vb + 8)
                else:
                    idx = (vb, vb + 1, vb + 8)
                tris.append((verts[idx[0]], verts[idx[1]], verts[idx[2]]))
    return tris


def edge(a, b, px: int, py: int) -> int:
    return (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0])


def render_reference() -> tuple[bytes, int, int]:
    buf = bytearray()
    buf.extend(b"\x00\x00\x00\xff" * (W * H))
    tris = build_triangles()
    for v0, v1, v2 in tris:
        xs = (v0[0], v1[0], v2[0])
        ys = (v0[1], v1[1], v2[1])
        minx = max(0, min(xs) >> 8)
        maxx = min(W - 1, max(xs) >> 8)
        miny = max(0, min(ys) >> 8)
        maxy = min(H - 1, max(ys) >> 8)
        area = edge(v0, v1, v2[0], v2[1])
        if area == 0:
            continue
        inv = 1.0 / area
        for py in range(miny, maxy + 1):
            cy = py * 256 + 128
            for px in range(minx, maxx + 1):
                cx = px * 256 + 128
                w0 = edge(v1, v2, cx, cy)
                w1 = edge(v2, v0, cx, cy)
                w2 = edge(v0, v1, cx, cy)
                if area > 0:
                    if w0 < 0 or w1 < 0 or w2 < 0:
                        continue
                else:
                    if w0 > 0 or w1 > 0 or w2 > 0:
                        continue
                b0 = w0 * inv
                b1 = w1 * inv
                b2 = w2 * inv
                u = v0[2] * b0 + v1[2] * b1 + v2[2] * b2
                v = v0[3] * b0 + v1[3] * b1 + v2[3] * b2
                r = frac(u * 4.0)
                g = frac(v * 4.0)
                b = 0.5
                i = (py * W + px) * 4
                buf[i] = int(r * 255.0 + 0.5)
                buf[i + 1] = int(g * 255.0 + 0.5)
                buf[i + 2] = int(b * 255.0 + 0.5)
                buf[i + 3] = 255
    data = bytes(buf)
    covered = 0
    for i in range(W * H):
        if data[4 * i : 4 * i + 4] != b"\x00\x00\x00\xff":
            covered += 1
    return data, covered, len(tris)


def compare_images(ref_path: Path, test_path: Path) -> dict:
    a = ref_path.read_bytes()
    b = test_path.read_bytes()
    expected = W * H * 4
    if len(a) != expected:
        raise SystemExit(f"ERROR: {ref_path} mide {len(a)} B, se esperaban {expected}")
    if len(b) != expected:
        raise SystemExit(f"ERROR: {test_path} mide {len(b)} B, se esperaban {expected}")
    diff = 0
    big = 0
    max_delta = 0
    cov_a = 0
    cov_b = 0
    for i in range(W * H):
        pa = a[4 * i : 4 * i + 4]
        pb = b[4 * i : 4 * i + 4]
        if pa != b"\x00\x00\x00\xff":
            cov_a += 1
        if pb != b"\x00\x00\x00\xff":
            cov_b += 1
        if pa != pb:
            diff += 1
            d = max(abs(pa[c] - pb[c]) for c in range(3))
            if d > max_delta:
                max_delta = d
            if d > 2:
                big += 1
    return {
        "reference": str(ref_path),
        "test": str(test_path),
        "pixels_total": W * H,
        "coverage_reference": cov_a,
        "coverage_test": cov_b,
        "differing_pixels": diff,
        "big_pixels_gt2": big,
        "max_channel_delta": max_delta,
        "identical": a == b,
        "reference_hash": f"0x{fnv1a64(a):016x}",
        "test_hash": f"0x{fnv1a64(b):016x}",
        "pass": big == 0 and cov_a == cov_b,
    }


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="CPU reference / compare for bench_harness")
    group = ap.add_mutually_exclusive_group(required=True)
    group.add_argument("--out", help="escribe la imagen de referencia RGBA")
    group.add_argument("--compare", nargs=2, metavar=("REF", "TEST"), help="compara dos imágenes")
    args = ap.parse_args(argv)

    if args.out:
        data, covered, ntris = render_reference()
        out = Path(args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(data)
        print(
            json.dumps(
                {
                    "out": str(out),
                    "pixels_total": W * H,
                    "covered_pixels": covered,
                    "triangles": ntris,
                    "pixel_hash": f"0x{fnv1a64(data):016x}",
                    "size_bytes": len(data),
                },
                sort_keys=True,
            )
        )
        return 0
    print(json.dumps(compare_images(Path(args.compare[0]), Path(args.compare[1])), sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
