"""Pruebas v0.10.16: cache DXIL versionada `v11_cg14`, layout scratch compacto
48 MiB, paridad packed/`_np` (Rust v0.10.16 `016c662`) y validacion fail-closed
de `meta.bin` / CRC de bundles.
"""
from __future__ import annotations

import json
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
TESTS_DIR = Path(__file__).resolve().parent
for _p in (str(TOOLS_DIR), str(TESTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import analyze_meshes as am  # noqa: E402
import registry_schema as rs  # noqa: E402
from test_analyze_cache_root import (  # noqa: E402
    CODEGEN_DIR,
    V_AVAILABLE,
    V_INDEX_ONLY,
    V_NAN,
    V_PACKED_ATTR,
    build_bundle,
    compute_fallback_layout,
    prepare_case,
)


def _packed_flags() -> int:
    return V_AVAILABLE | V_NAN | V_PACKED_ATTR


class TestCompactScratchLayout(unittest.TestCase):
    def test_constants_compact_48mib(self):
        self.assertEqual(am.DXIL_CODEGEN_REV, "v11_cg14")
        self.assertEqual(am.dxil_cache_dir_name(), "v11_cg14")
        self.assertEqual(am.KSCRATCH_CAP, 48 << 20)
        self.assertEqual(am.KDRAW_ARGS_OFFSET, 48 << 20)
        self.assertEqual(am.KDRAW_ARGS_REGION_BYTES, 64 * 1024)
        self.assertEqual(am.KINDIRECT_COUNT_OFFSET, 0x0300FFF0)
        self.assertEqual(
            am.KINDIRECT_COUNT_OFFSET,
            am.KDRAW_ARGS_OFFSET + am.KDRAW_ARGS_REGION_BYTES - 16,
        )
        self.assertEqual(am.KTRASH_OFFSET, 0x03010000)
        self.assertEqual(
            am.KTRASH_OFFSET,
            am.KDRAW_ARGS_OFFSET + am.KDRAW_ARGS_REGION_BYTES,
        )
        self.assertEqual(am.KTRASH_REGION_BYTES, 1 << 20)
        self.assertEqual(am.KAS_HEADER_OFFSET, 0x03110000)
        self.assertEqual(am.KAS_WORKLIST_OFFSET, 0x03110100)
        self.assertEqual(am.KAS_PAYLOAD_POOL_OFFSET, 0x03510100)
        self.assertEqual(am.KAS_PAYLOAD_POOL_BYTES, 16 << 20)
        self.assertEqual(am.KSCRATCH_TOTAL, 0x04510100)
        self.assertEqual(am.KMAX_FAST_GROUPS, 3264)
        self.assertEqual(
            am.KEMU_VS_PARAMS_OFFSET,
            am.KDRAW_ARGS_OFFSET + am.KMAX_FAST_GROUPS * 20,
        )
        self.assertEqual(am.KEMU_VS_PARAMS_OFFSET, 0x0300FF00)
        self.assertLessEqual(am.KEMU_VS_PARAMS_OFFSET + 32, am.KINDIRECT_COUNT_OFFSET)
        self.assertLess(am.KINDIRECT_COUNT_OFFSET, am.KTRASH_OFFSET)
        self.assertLess(am.KTRASH_OFFSET, am.KAS_HEADER_OFFSET)
        self.assertLess(am.KAS_HEADER_OFFSET, am.KAS_WORKLIST_OFFSET)
        self.assertLess(am.KAS_WORKLIST_OFFSET, am.KAS_PAYLOAD_POOL_OFFSET)
        self.assertLess(am.KAS_PAYLOAD_POOL_OFFSET, am.KSCRATCH_TOTAL)

    def test_bundle_meta_uses_compact_layout_and_rejects_old_256mib(self):
        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out, base_entry = prepare_case(td)
            cache_root = root / "cache"
            lh = base_entry.identity.layout_hash
            _bdir, _crc = build_bundle(cache_root, base_entry)
            meta, _arts, _crc = am.load_bundle(cache_root, lh)
            self.assertEqual(meta.fast.draw_args_offset, 0x03000000)
            self.assertEqual(meta.fast.trash_offset, 0x03010000)
            self.assertEqual(meta.fallback.draw_args_offset, 0x03000000)
            self.assertEqual(meta.fallback.trash_offset, 0x03010000)
            # FAST legacy R32 con max_prims=126 y cap 48 MiB.
            self.assertEqual(
                (meta.fast.max_groups, meta.fast.idx_region),
                (33288, 50331648),
            )
            # FALLBACK con vertex_bytes=24 en el layout compacto de 48 MiB.
            self.assertEqual(
                (meta.fallback.max_groups, meta.fallback.idx_region),
                (16513, 24967680),
            )

        # Offsets del layout antiguo (256 MiB) se rechazan.
        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out, base_entry = prepare_case(td)
            cache_root = root / "cache"
            lh = base_entry.identity.layout_hash
            build_bundle(
                cache_root,
                base_entry,
                fast_overrides={"draw_args_offset": 256 << 20},
            )
            with self.assertRaises(am.BundleError):
                am.load_bundle(cache_root, lh)

        # Layout FALLBACK incoherente (max_groups viejo de 256 MiB) rechazado.
        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out, base_entry = prepare_case(td)
            cache_root = root / "cache"
            lh = base_entry.identity.layout_hash
            mg, _ir = compute_fallback_layout(64, 126, 24)
            build_bundle(
                cache_root,
                base_entry,
                fallback_overrides={"max_groups": mg + 1},
            )
            with self.assertRaises(am.BundleError):
                am.load_bundle(cache_root, lh)


class TestCacheRevisionAndDiscovery(unittest.TestCase):
    def test_dirs_revision_discovery_and_parity_truth_table(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self.assertEqual(am.dxil_cache_dir(root), root / "v11_cg14")
            self.assertEqual(
                am.bundle_dir_for_parity(root, 0x0123456789ABCDEF, True),
                root / "v11_cg14" / "0123456789abcdef",
            )
            self.assertEqual(
                am.bundle_dir_for_parity(root, 0x0123456789ABCDEF, False),
                root / "v11_cg14" / "0123456789abcdef_np",
            )
            self.assertEqual(
                am.bundle_dir_for(root, 0x0123456789ABCDEF, rs.KCONVERT_ABI_CURRENT),
                root / "v11_cg14" / "0123456789abcdef",
            )
            self.assertEqual(
                am.bundle_dir_for(
                    root, 0x0123456789ABCDEF, packed_attr=False
                ),
                root / "v11_cg14" / "0123456789abcdef_np",
            )

            base = root / "v11_cg14"
            (base / "0123456789abcdef").mkdir(parents=True)
            (base / "0123456789abcdef_np").mkdir()
            (base / "not-a-layout").mkdir()
            (base / "file.txt").write_text("x", encoding="ascii")
            old = root / "v11" / "aaaaaaaaaaaaaaaa"
            old.mkdir(parents=True)

            found = am.discover_bundles(root)
            self.assertEqual(
                [d.dir_name for d in found],
                ["0123456789abcdef", "0123456789abcdef_np", "not-a-layout"],
            )
            by_name = {d.dir_name: d for d in found}
            self.assertEqual(by_name["0123456789abcdef"].layout_hash, 0x0123456789ABCDEF)
            self.assertTrue(by_name["0123456789abcdef"].packed_attr)
            self.assertTrue(by_name["0123456789abcdef"].name_valid)
            self.assertEqual(
                by_name["0123456789abcdef_np"].layout_hash, 0x0123456789ABCDEF
            )
            self.assertFalse(by_name["0123456789abcdef_np"].packed_attr)
            self.assertTrue(by_name["0123456789abcdef_np"].name_valid)
            self.assertFalse(by_name["not-a-layout"].name_valid)
            self.assertEqual(by_name["not-a-layout"].layout_hash, 0)
            self.assertNotIn("aaaaaaaaaaaaaaaa", by_name)
            self.assertEqual(am.discover_bundles(root / "missing"), [])

        self.assertEqual(am.parse_layout_hash_dir_name("0123456789abcdef"), 0x0123456789ABCDEF)
        self.assertIsNone(am.parse_layout_hash_dir_name("0123456789abcde"))
        self.assertIsNone(am.parse_layout_hash_dir_name("0123456789abcdeg"))
        self.assertEqual(
            am.parse_bundle_dir_name("0123456789abcdef_np"),
            (0x0123456789ABCDEF, False),
        )
        self.assertEqual(
            am.parse_bundle_dir_name("0123456789abcdef"),
            (0x0123456789ABCDEF, True),
        )
        self.assertIsNone(am.parse_bundle_dir_name("bad_np"))

        # Tabla de verdad Rust `bundle_parity_compatible`.
        self.assertTrue(am.bundle_parity_compatible(True, True))
        self.assertTrue(am.bundle_parity_compatible(True, False))
        self.assertFalse(am.bundle_parity_compatible(False, True))
        self.assertTrue(am.bundle_parity_compatible(False, False))


class TestBundleParityResolution(unittest.TestCase):
    def test_canonical_packed_and_np_apply_and_preference(self):
        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out, entry = prepare_case(td)
            cache_root = root / "cache"
            lh = entry.identity.layout_hash
            packed_dir, packed_crc = build_bundle(
                cache_root,
                entry,
                fallback_flags=_packed_flags(),
            )
            self.assertEqual(packed_dir, cache_root / CODEGEN_DIR / f"{lh:016x}")
            meta, _arts, crc, bdir = am.load_bundle_with_dir(cache_root, lh)
            self.assertEqual(crc, packed_crc)
            self.assertEqual(bdir, packed_dir)
            self.assertEqual(meta.fallback.flags & V_PACKED_ATTR, V_PACKED_ATTR)
            res = am.apply_bundle_to_entry(entry, cache_root)
            self.assertTrue(res.ok, res.error)
            self.assertEqual(res.status, "valid")
            self.assertEqual(Path(res.bundle_dir), packed_dir)
            self.assertTrue(res.effective_packed)
            self.assertEqual(entry.name_artifact.artifact_crc32, packed_crc)

        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out, entry = prepare_case(td)
            cache_root = root / "cache"
            lh = entry.identity.layout_hash
            np_dir, np_crc = build_bundle(cache_root, entry)
            self.assertEqual(
                np_dir, cache_root / CODEGEN_DIR / f"{lh:016x}_np"
            )
            res = am.apply_bundle_to_entry(entry, cache_root)
            self.assertTrue(res.ok, res.error)
            self.assertEqual(Path(res.bundle_dir), np_dir)
            self.assertFalse(res.effective_packed)
            self.assertEqual(entry.name_artifact.artifact_crc32, np_crc)

            # Explicito req=false acepta el canonico _np.
            meta, _arts, crc, bdir = am.load_bundle_with_dir(
                cache_root, lh, packed_attr=False
            )
            self.assertEqual(crc, np_crc)
            self.assertEqual(bdir, np_dir)

        # Coexistencia: con ambos, la resolucion canonica prefiere <layout16> packed.
        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out, entry = prepare_case(td)
            cache_root = root / "cache"
            lh = entry.identity.layout_hash
            packed_dir, packed_crc = build_bundle(
                cache_root, entry, fallback_flags=_packed_flags()
            )
            np_dir, np_crc = build_bundle(cache_root, entry)
            self.assertNotEqual(packed_crc, np_crc)
            self.assertEqual(
                am.load_bundle_with_dir(cache_root, lh)[2], packed_crc
            )
            self.assertEqual(
                am.load_bundle_with_dir(cache_root, lh, packed_attr=True)[2],
                packed_crc,
            )
            self.assertEqual(
                am.load_bundle_with_dir(cache_root, lh, packed_attr=False)[2],
                np_crc,
            )
            res = am.apply_bundle_to_entry(entry, cache_root)
            self.assertTrue(res.ok, res.error)
            self.assertEqual(Path(res.bundle_dir), packed_dir)

    def test_legacy_layout16_nonpacked_resolution_and_req_false(self):
        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out, entry = prepare_case(td)
            cache_root = root / "cache"
            lh = entry.identity.layout_hash
            # Bundle no-packed en <layout16> (legacy, como LINE/no-compressible).
            legacy_dir, legacy_crc = build_bundle(
                cache_root, entry, dir_parity=True
            )
            self.assertEqual(
                legacy_dir, cache_root / CODEGEN_DIR / f"{lh:016x}"
            )
            self.assertFalse(
                am.load_bundle(cache_root, lh)[0].fallback.flags & V_PACKED_ATTR
            )
            res = am.apply_bundle_to_entry(entry, cache_root)
            self.assertTrue(res.ok, res.error)
            self.assertEqual(Path(res.bundle_dir), legacy_dir)
            self.assertFalse(res.effective_packed)
            self.assertEqual(entry.name_artifact.artifact_crc32, legacy_crc)

            # req=false solo resuelve el directorio canonico _np.
            with self.assertRaises(am.BundleMissing):
                am.load_bundle(cache_root, lh, packed_attr=False)
            fresh = prepare_case(root / "fresh")[4]
            self.assertEqual(fresh.identity.layout_hash, lh)
            res2 = am.apply_bundle_to_entry(
                fresh, cache_root, packed_attr=False
            )
            self.assertFalse(res2.ok)
            self.assertNotEqual(res2.status, "valid")
            self.assertEqual(res2.artifact_crc32, 0)
            self.assertEqual(fresh.name_artifact.artifact_crc32, 0)

        # Si coexisten legacy <layout16> no-packed y canonico _np, gana _np.
        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out, entry = prepare_case(td)
            cache_root = root / "cache"
            lh = entry.identity.layout_hash
            build_bundle(cache_root, entry, dir_parity=True)
            canon_dir, canon_crc = build_bundle(cache_root, entry)
            self.assertTrue(canon_dir.name.endswith("_np"))
            res = am.apply_bundle_to_entry(entry, cache_root)
            self.assertTrue(res.ok, res.error)
            self.assertEqual(Path(res.bundle_dir), canon_dir)
            self.assertEqual(entry.name_artifact.artifact_crc32, canon_crc)

    def test_packed_meta_in_np_dir_rejected_fail_closed(self):
        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out, entry = prepare_case(td)
            cache_root = root / "cache"
            lh = entry.identity.layout_hash
            bad_dir, bad_crc = build_bundle(
                cache_root,
                entry,
                fallback_flags=_packed_flags(),
                dir_parity=False,
            )
            self.assertTrue(bad_dir.name.endswith("_np"))
            self.assertNotEqual(bad_crc, 0)
            with self.assertRaises(am.BundleError):
                am.load_bundle(cache_root, lh)
            with self.assertRaises(am.BundleError):
                am.load_bundle(cache_root, lh, packed_attr=False)
            with self.assertRaises(am.BundleError):
                am.load_bundle_from_dir(bad_dir, lh, expected_packed=True)
            before = entry.classify.flags
            res = am.apply_bundle_to_entry(entry, cache_root)
            self.assertFalse(res.ok)
            self.assertEqual(res.status, "invalid")
            self.assertEqual(res.artifact_crc32, 0)
            self.assertEqual(entry.name_artifact.artifact_crc32, 0)
            self.assertEqual(entry.classify.flags, before)

            # Meta packed en <layout16> con req=false se rechaza (fail-closed).
            res_req_off = am.apply_bundle_to_entry(
                entry, cache_root, packed_attr=False
            )
            self.assertFalse(res_req_off.ok)
            self.assertEqual(entry.name_artifact.artifact_crc32, 0)

        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out, entry = prepare_case(td)
            cache_root = root / "cache"
            lh = entry.identity.layout_hash
            packed_dir, _crc = build_bundle(
                cache_root, entry, fallback_flags=_packed_flags()
            )
            with self.assertRaises(am.BundleError):
                am.load_bundle_from_dir(packed_dir, lh, expected_packed=False)
            res = am.apply_bundle_to_entry(entry, cache_root, packed_attr=False)
            self.assertFalse(res.ok)
            self.assertEqual(res.artifact_crc32, 0)
            self.assertEqual(entry.name_artifact.artifact_crc32, 0)


class TestBundleMetaAndCrcValidation(unittest.TestCase):
    def test_unknown_flags_rejected_with_valid_crc(self):
        cases = [
            {"fallback_flags": _packed_flags() | (1 << 10)},
            {"fallback_flags": V_AVAILABLE | V_NAN | (1 << 31)},
            {
                "fast_flags": V_AVAILABLE | V_INDEX_ONLY | (1 << 10),
            },
            {
                "fallback_flags": V_AVAILABLE | V_NAN | (1 << 5),
            },
        ]
        for kwargs in cases:
            with self.subTest(kwargs=kwargs), tempfile.TemporaryDirectory() as td:
                root, _assets, _logs, _out, entry = prepare_case(td)
                cache_root = root / "cache"
                lh = entry.identity.layout_hash
                build_bundle(cache_root, entry, **kwargs)
                with self.assertRaises(am.BundleError):
                    am.load_bundle(cache_root, lh)
                res = am.apply_bundle_to_entry(entry, cache_root)
                self.assertFalse(res.ok)
                self.assertEqual(res.status, "invalid")
                self.assertEqual(res.artifact_crc32, 0)
                self.assertEqual(entry.name_artifact.artifact_crc32, 0)

    def test_crc_tampering_and_full_bundle_crc_includes_fast_artifacts(self):
        # 1) CRC completo debe incluir fast_* aunque los CRC por artefacto sean validos.
        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out, entry = prepare_case(td)
            cache_root = root / "cache"
            lh = entry.identity.layout_hash
            bdir, good_crc = build_bundle(
                cache_root, entry, fallback_flags=_packed_flags()
            )
            meta = (bdir / "meta.bin").read_bytes()
            fb_cs = (bdir / "fallback_cs.dxil").read_bytes()
            fb_vs = (bdir / "fallback_vs.dxil").read_bytes()
            zeroed = bytearray(meta)
            zeroed[192:196] = b"\x00\x00\x00\x00"
            crc_without_fast = (
                zlib.crc32(bytes(zeroed) + fb_cs + fb_vs) & 0xFFFFFFFF
            )
            self.assertNotEqual(crc_without_fast, good_crc)
            patched = bytearray(meta)
            patched[192:196] = struct.pack("<I", crc_without_fast)
            (bdir / "meta.bin").write_bytes(bytes(patched))
            (bdir / "bundle.crc32").write_text(
                f"{crc_without_fast:08x}\n", encoding="ascii"
            )
            with self.assertRaises(am.BundleError) as ctx:
                am.load_bundle(cache_root, lh)
            self.assertIn("bundle_crc32", str(ctx.exception))

        # 2) Artefacto manipulado, meta.bundle_crc manipulado, bundle.crc32 manipulado.
        cases = ["tampered_fast", "tampered_fallback", "meta_crc", "crc_file"]
        for case in cases:
            with self.subTest(case=case), tempfile.TemporaryDirectory() as td:
                root, _assets, _logs, _out, entry = prepare_case(td)
                cache_root = root / "cache"
                lh = entry.identity.layout_hash
                bdir, _crc = build_bundle(
                    cache_root, entry, fallback_flags=_packed_flags()
                )
                if case == "tampered_fast":
                    p = bdir / "fast_cs.dxil"
                    data = bytearray(p.read_bytes())
                    data[0] ^= 0xFF
                    p.write_bytes(bytes(data))
                elif case == "tampered_fallback":
                    p = bdir / "fallback_vs.dxil"
                    data = bytearray(p.read_bytes())
                    data[-1] ^= 0x01
                    p.write_bytes(bytes(data))
                elif case == "meta_crc":
                    raw = bytearray((bdir / "meta.bin").read_bytes())
                    raw[192] ^= 0xFF
                    (bdir / "meta.bin").write_bytes(bytes(raw))
                else:
                    (bdir / "bundle.crc32").write_text(
                        "00000000\n", encoding="ascii"
                    )
                with self.assertRaises(am.BundleError):
                    am.load_bundle(cache_root, lh)
                res = am.apply_bundle_to_entry(entry, cache_root)
                self.assertFalse(res.ok)
                self.assertEqual(res.status, "invalid")
                self.assertEqual(res.artifact_crc32, 0)
                self.assertEqual(entry.name_artifact.artifact_crc32, 0)

    def test_cli_help_mentions_v11_cg14_and_parity(self):
        proc = subprocess.run(
            [sys.executable, str(TOOLS_DIR / "analyze_meshes.py"), "--help"],
            cwd=str(REPO_ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=120,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("v11_cg14", proc.stdout)
        self.assertIn("_np", proc.stdout)
        self.assertNotIn("v<convert_abi>", proc.stdout)

    def test_report_bundle_dir_is_resolved_canonical_dir(self):
        with tempfile.TemporaryDirectory() as td:
            root, assets, logs, _out, base_entry = prepare_case(td)
            cache_root = root / "cache"
            lh = base_entry.identity.layout_hash
            np_dir, _crc = build_bundle(cache_root, base_entry)
            out = root / "out"
            from test_analyze_cache_root import run_analyze

            proc = run_analyze(out, assets, logs, cache_root)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            g = rep["groups"][0]
            self.assertEqual(g["bundle"]["status"], "valid")
            self.assertEqual(Path(g["bundle"]["dir"]), np_dir)
            self.assertIn("v11_cg14", g["bundle"]["dir"])
            self.assertIn(CODEGEN_DIR, g["bundle"]["dir"])


if __name__ == "__main__":
    unittest.main()
