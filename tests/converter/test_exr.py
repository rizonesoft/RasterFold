#!/usr/bin/env python3
"""Differential, independent-oracle, malformed, and mutation tests for OpenEXR (D10 T02 s10).

Uses the batched CLI mode of rfc_test_exr so isolated Windows x64 runs execute
all bidirectional oracle, malformed, and 32-seed mutation cases in a single
isolated process launch.
"""
from __future__ import annotations

import base64
import importlib.util
import json
import os
import random
import struct
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def _load_ref():
    path = ROOT / "tests" / "converter" / "reference.py"
    spec = importlib.util.spec_from_file_location("rf_exr_ref", path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


ref = _load_ref()


def _win_path(p: Path) -> str:
    s = str(p.resolve())
    if os.name == "nt":
        return s
    res = ref.run_process_tree(["wslpath", "-w", s], cwd=str(ROOT), timeout=10.0, capture_output=True)
    if res.returncode != 0:
        raise RuntimeError(f"wslpath failed for {s}: {res.stderr}")
    return res.stdout.strip()


def _run_batch_target(exe: Path, is_windows: bool, manifest: Path, results: Path) -> None:
    if is_windows and os.name != "nt":
        out_log = manifest.parent / "win_batch.stdout"
        err_log = manifest.parent / "win_batch.stderr"
        payload_b64 = base64.b64encode(
            json.dumps({
                "exe": _win_path(exe),
                "manifest": _win_path(manifest),
                "results": _win_path(results),
                "out": _win_path(out_log),
                "err": _win_path(err_log),
                "timeout_ms": 110000,
            }).encode("utf-8")
        ).decode("ascii")
        # Pass paths as Base64-encoded UTF-8 JSON (no string interpolation)
        # under C:\Windows\System32-only PATH so no toolchain DLLs leak in,
        # with a Windows-side WaitForExit + taskkill /F /T bound so a hung
        # native child cannot outlive the test if killed from WSL.
        ps = (
            "$ErrorActionPreference = 'Stop';"
            "$env:PATH = 'C:\\Windows\\System32';"
            f"$p = [System.Text.Encoding]::UTF8.GetString([System.Convert]::FromBase64String('{payload_b64}')) | ConvertFrom-Json;"
            "$proc = Start-Process -FilePath $p.exe -ArgumentList @('batch', $p.manifest, $p.results) "
            "-NoNewWindow -PassThru -RedirectStandardOutput $p.out -RedirectStandardError $p.err;"
            "$timedOut = $false;"
            "try {"
            "  if (-not $proc.WaitForExit([int]$p.timeout_ms)) {"
            "    $timedOut = $true;"
            "    & 'C:\\Windows\\System32\\taskkill.exe' /F /T /PID $proc.Id | Out-Null;"
            "    $proc.WaitForExit(5000) | Out-Null;"
            "  }"
            "} finally {"
            "  if (-not $proc.HasExited) {"
            "    & 'C:\\Windows\\System32\\taskkill.exe' /F /T /PID $proc.Id | Out-Null;"
            "    $proc.WaitForExit(5000) | Out-Null;"
            "  }"
            "}"
            "if ($timedOut) { [Console]::Error.WriteLine('windows batch timed out'); exit 124 }"
            "exit $proc.ExitCode"
        )
        enc = base64.b64encode(ps.encode("utf-16-le")).decode("ascii")
        r = ref.run_process_tree(
            ["powershell.exe", "-NoProfile", "-NonInteractive", "-EncodedCommand", enc],
            cwd=str(ROOT),
            timeout=125.0,
            capture_output=True,
        )
        if r.returncode != 0:
            w_out = out_log.read_text(encoding="utf-8", errors="replace") if out_log.exists() else ""
            w_err = err_log.read_text(encoding="utf-8", errors="replace") if err_log.exists() else ""
            raise AssertionError(
                f"batch failed (rc={r.returncode}) on {exe}:\n"
                f"ps_stdout={r.stdout}\nps_stderr={r.stderr}\n"
                f"exe_stdout={w_out}\nexe_stderr={w_err}"
            )
        return
    else:
        r = ref.run_process_tree(
            [str(exe), "batch", str(manifest), str(results)],
            cwd=str(ROOT),
            timeout=120.0,
            capture_output=True,
        )
    if r.returncode != 0:
        raise AssertionError(
            f"batch failed (rc={r.returncode}) on {exe}:\nstdout={r.stdout}\nstderr={r.stderr}"
        )


def _targets() -> list[tuple[str, Path, bool]]:
    out: list[tuple[str, Path, bool]] = []
    host_exe = os.environ.get("RFC_HOST_EXR_EXE", "").strip()
    if host_exe:
        out.append(("linux-x64", Path(host_exe), False))
    win_exe = os.environ.get("RFC_WIN_EXR_EXE", "").strip()
    if win_exe:
        out.append(("windows-x64", Path(win_exe), True))
    if os.environ.get("RFC_REQUIRE_WIN_EXR", "") == "1" and not win_exe:
        raise AssertionError("RFC_REQUIRE_WIN_EXR=1 but RFC_WIN_EXR_EXE is unset")
    return out


class TestOpenEXR(unittest.TestCase):
    def test_provenance_honesty(self) -> None:
        by_name = ref.validate_provenance_table()
        row = by_name["openexr"]
        self.assertEqual(row["coverage_state"], "executable-in-d10-t02-s10")
        self.assertEqual(row["reference_decoder_kind"], "independent-pure-python")
        self.assertTrue(row["claims_independent_decoder"])
        self.assertFalse(row["shares_c_library_with_converter"])

    def test_pure_python_zip_oracle_self_check(self) -> None:
        # Compressible multi-chunk height=37 (2 full 16-line chunks + 5-line partial)
        w, h = 19, 37
        words = []
        for y in range(h):
            for x in range(w):
                if y == 0 and x == 0:
                    words.extend([0x0000, 0x8000, 0x7E01, 0x0000])
                elif y == 0 and x == 1:
                    words.extend([0x4900, 0x3800, 0x5640, 0x8000])
                else:
                    # Smooth repeating pattern so ZIP shrinks every chunk
                    words.extend([0x3C00, 0x3800, 0x3400, 0x3C00])
        raw = b"".join(struct.pack("<H", v) for v in words)
        icc = b"\x00\x00\x00\x18rfexr-oracle-icc-payload"
        exr_zip = ref.encode_openexr_ex(
            w, h, ("R", "G", "B", "A"), 1, raw,
            compression=3,
            data_window=(-5, -2, -5 + w - 1, -2 + h - 1),
            display_window=(0, 0, w - 1, h - 1),
            icc_profile=icc,
        )
        dec = ref.decode_openexr_ex(exr_zip)
        self.assertEqual(dec["compression"], 3)
        self.assertEqual(dec["channels"], ("A", "B", "G", "R"))
        self.assertEqual(dec["p_linear"], {"A": 1, "B": 0, "G": 0, "R": 0})
        self.assertEqual(dec["data_window"], (-5, -2, -5 + w - 1, -2 + h - 1))
        self.assertEqual(dec["display_window"], (0, 0, w - 1, h - 1))
        self.assertEqual(dec["icc_type"], "iccProfile")
        self.assertEqual(dec["icc_profile"], icc)
        self.assertEqual(dec["canonical_pixels"], raw)
        self.assertEqual(dec["compressed_chunks"], 3)
        self.assertEqual(dec["raw_chunks"], 0)

        # Missing required attributes (pixelAspectRatio, screenWindowCenter,
        # screenWindowWidth) MUST be rejected by the independent oracle.
        for missing_attr in (b"pixelAspectRatio\x00", b"screenWindowCenter\x00", b"screenWindowWidth\x00"):
            idx = exr_zip.find(missing_attr)
            self.assertGreater(idx, 8)
            mut = bytearray(exr_zip)
            mut[idx] = ord("X")  # rename required attribute so it is absent
            with self.assertRaises(ValueError):
                ref.decode_openexr_ex(bytes(mut))

        # Incompressible chunk -> raw stored ZIP chunk (packed == unpacked)
        rng = random.Random(20261123)
        inc_raw = bytes(rng.getrandbits(8) for _ in range(4 * 4 * 3 * 4))
        exr_raw = ref.encode_openexr_ex(4, 4, ("R", "G", "B"), 2, inc_raw, compression=3)
        dec_raw = ref.decode_openexr_ex(exr_raw)
        self.assertEqual(dec_raw["raw_chunks"], 1)
        self.assertEqual(dec_raw["compressed_chunks"], 0)
        self.assertEqual(dec_raw["canonical_pixels"], inc_raw)

    def test_differential_malformed_and_mutations_all_targets(self) -> None:
        targets = _targets()
        self.assertTrue(targets, "at least one test target executable must be provided")

        for tname, exe, is_win in targets:
            with self.subTest(target=tname), tempfile.TemporaryDirectory(prefix=f"rfc_exr_{tname}_") as td_s:
                td = Path(td_s)

                def pstr(p: Path) -> str:
                    return _win_path(p) if (is_win and os.name != "nt") else str(p)

                manifest_lines: list[str] = []

                # --- 1. Adapter encode -> independent pure-Python ZIP oracle decode ---
                # Case A: Compressible multi-chunk RGBA_HALF height=37 + offset/overscan + ICC + edge floats
                w_a, h_a = 19, 37
                words_a = []
                for y in range(h_a):
                    for x in range(w_a):
                        if y == 0 and x == 0:
                            words_a.extend([0x4900, 0x3800, 0x5640, 0x0000])  # emissive A=+0.0
                        elif y == 0 and x == 1:
                            words_a.extend([0x4200, 0x8000, 0x7E01, 0x8000])  # emissive A=-0.0 + NaN
                        elif y == 0 and x == 2:
                            words_a.extend([0x0001, 0x8001, 0x7C00, 0xFC00])  # subnormals + Inf
                        else:
                            words_a.extend([0x3C00, 0x3800, 0x3400, 0x3C00])
                raw_a = b"".join(struct.pack("<H", v) for v in words_a)
                icc_a = b"\x00\x00\x00\x20rfexr-zip-icc-test-profile-v1!!"
                (td / "in_a.raw").write_bytes(raw_a)
                (td / "in_a.icc").write_bytes(icc_a)
                manifest_lines.append(
                    f"ENC\tenc_zip_comp\trgba-half\t{w_a}\t{h_a}\t{pstr(td / 'in_a.raw')}\t"
                    f"{pstr(td / 'out_a.exr')}\tpreserve\t{pstr(td / 'in_a.icc')}\t-7,-3,11,33:0,0,18,36"
                )

                # Case B: Incompressible RGB_FLOAT -> forces raw-stored ZIP chunk (packed == unpacked)
                rng = random.Random(424242)
                w_b, h_b = 5, 3
                raw_b = bytearray(rng.getrandbits(8) for _ in range(w_b * h_b * 3 * 4))
                # Inject exact -0.0f, +Inf, distinct NaN payloads
                struct.pack_into("<III", raw_b, 0, 0x80000000, 0x7F800000, 0x7FC01234)
                raw_b_bytes = bytes(raw_b)
                (td / "in_b.raw").write_bytes(raw_b_bytes)
                manifest_lines.append(
                    f"ENC\tenc_zip_raw\trgb-float\t{w_b}\t{h_b}\t{pstr(td / 'in_b.raw')}\t"
                    f"{pstr(td / 'out_b.exr')}\tpreserve\t-\t-"
                )

                # Case C: RGBA_FLOAT with strip policy (drops ICC, keeps non-canonical windows!)
                w_c, h_c = 7, 5
                words_c = []
                for i in range(w_c * h_c):
                    words_c.extend([0x80000000 if i == 0 else 0x3F800000, 0x00000001, 0xFFC00077, 0x00000000 if i == 0 else 0x3F800000])
                raw_c = b"".join(struct.pack("<I", v) for v in words_c)
                (td / "in_c.raw").write_bytes(raw_c)
                manifest_lines.append(
                    f"ENC\tenc_strip_win\trgba-float\t{w_c}\t{h_c}\t{pstr(td / 'in_c.raw')}\t"
                    f"{pstr(td / 'out_c.exr')}\tstrip\t{pstr(td / 'in_a.icc')}\t-2,-4,4,0:0,0,9,9"
                )

                # --- 2. Independent pure-Python oracle encode -> adapter decode ---
                py_none = ref.encode_openexr_ex(
                    w_b, h_b, ("R", "G", "B"), 2, raw_b_bytes,
                    compression=0,
                    data_window=(3, 5, 3 + w_b - 1, 5 + h_b - 1),
                    display_window=(0, 0, 15, 15),
                    icc_profile=icc_a,
                )
                (td / "py_none.exr").write_bytes(py_none)
                manifest_lines.append(
                    f"DEC\tdec_py_none\t{pstr(td / 'py_none.exr')}\t{pstr(td / 'dec_none.raw')}\t"
                    f"preserve\t{pstr(td / 'dec_none.icc')}"
                )

                py_zip = ref.encode_openexr_ex(
                    w_a, h_a, ("R", "G", "B", "A"), 1, raw_a,
                    compression=3,
                    data_window=(-7, -3, -7 + w_a - 1, -3 + h_a - 1),
                    display_window=(0, 0, w_a - 1, h_a - 1),
                    icc_profile=icc_a,
                )
                (td / "py_zip.exr").write_bytes(py_zip)
                manifest_lines.append(
                    f"DEC\tdec_py_zip\t{pstr(td / 'py_zip.exr')}\t{pstr(td / 'dec_zip.raw')}\t"
                    f"preserve\t{pstr(td / 'dec_zip.icc')}"
                )

                # --- 3. Tier-1 malformed & non-default attribute refusals ---
                nondef_par = ref.encode_openexr_ex(
                    4, 4, ("R", "G", "B"), 1, b"\x00\x3c" * (4 * 4 * 3),
                    compression=3, pixel_aspect_ratio=1.5,
                )
                (td / "bad_par.exr").write_bytes(nondef_par)
                manifest_lines.append(
                    f"DEC_TIER1\ttier1_par\t{pstr(td / 'bad_par.exr')}\tpreserve\t1024\t1024\t65536"
                )
                manifest_lines.append(
                    f"DEC\tstrip_par\t{pstr(td / 'bad_par.exr')}\t{pstr(td / 'strip_par.raw')}\tstrip\t-"
                )

                nondef_swc = ref.encode_openexr_ex(
                    4, 4, ("R", "G", "B"), 1, b"\x00\x3c" * (4 * 4 * 3),
                    compression=3, screen_window_center=(0.25, -0.5),
                )
                (td / "bad_swc.exr").write_bytes(nondef_swc)
                manifest_lines.append(
                    f"DEC_TIER1\ttier1_swc\t{pstr(td / 'bad_swc.exr')}\tpreserve\t1024\t1024\t65536"
                )

                trunc_hdr = py_zip[:36]
                (td / "trunc_hdr.exr").write_bytes(trunc_hdr)
                manifest_lines.append(
                    f"DEC_TIER1\ttier1_trunc\t{pstr(td / 'trunc_hdr.exr')}\tpreserve\t1024\t1024\t65536"
                )

                # --- 4. 32 seeded mutations (header, offset table, chunk bytes, truncation) ---
                mut_rng = random.Random(2026112301)
                seeds = [py_none, py_zip]
                for mi in range(32):
                    base = bytearray(seeds[mi % len(seeds)])
                    mode = mi % 4
                    if mode == 0:
                        cut = mut_rng.randint(1, max(1, len(base) - 1))
                        mut = bytes(base[:cut])
                    elif mode == 1:
                        for _ in range(mut_rng.randint(1, 6)):
                            pos = mut_rng.randint(0, len(base) - 1)
                            base[pos] ^= mut_rng.randint(1, 255)
                        mut = bytes(base)
                    elif mode == 2:
                        # Flip bytes inside header/offset table area
                        pos = mut_rng.randint(4, min(len(base) - 1, 180))
                        base[pos] = mut_rng.randint(0, 255)
                        mut = bytes(base)
                    else:
                        # Append trailing garbage or flip chunk tail
                        base[-mut_rng.randint(1, min(16, len(base)))] ^= 0xFF
                        mut = bytes(base) + bytes(mut_rng.getrandbits(8) for _ in range(7))
                    mp = td / f"mut_{mi:02d}.exr"
                    mp.write_bytes(mut)
                    manifest_lines.append(f"MUT\tmut_{mi:02d}\t{pstr(mp)}")

                manifest = td / "manifest.txt"
                results = td / "results.txt"
                manifest.write_text("\n".join(manifest_lines) + "\n", encoding="utf-8")

                _run_batch_target(exe, is_win, manifest, results)

                res_map: dict[str, list[str]] = {}
                for line in results.read_text(encoding="utf-8").splitlines():
                    parts = line.split("\t")
                    if parts:
                        res_map[parts[0]] = parts

                # Verify Case A: adapter ZIP encode decoded by independent pure-Python oracle
                self.assertEqual(res_map["enc_zip_comp"][1], "ok")
                self.assertEqual(res_map["enc_zip_comp"][2], "live_budget=0")
                self.assertEqual(res_map["enc_zip_comp"][3], "live_alloc=0")
                dec_a = ref.decode_openexr_ex((td / "out_a.exr").read_bytes())
                self.assertEqual(dec_a["compression"], 3)
                self.assertEqual(dec_a["channels"], ("A", "B", "G", "R"))
                self.assertEqual(dec_a["width"], w_a)
                self.assertEqual(dec_a["height"], h_a)
                self.assertEqual(dec_a["data_window"], (-7, -3, 11, 33))
                self.assertEqual(dec_a["display_window"], (0, 0, 18, 36))
                self.assertEqual(dec_a["icc_type"], "iccProfile")
                self.assertEqual(dec_a["icc_profile"], icc_a)
                self.assertEqual(dec_a["canonical_pixels"], raw_a)
                self.assertGreaterEqual(dec_a["compressed_chunks"], 2)
                self.assertEqual(dec_a["compressed_chunks"] + dec_a["raw_chunks"], 3)

                # Verify Case B: incompressible RGB_FLOAT -> raw-stored ZIP chunk!
                self.assertEqual(res_map["enc_zip_raw"][1], "ok")
                dec_b = ref.decode_openexr_ex((td / "out_b.exr").read_bytes())
                self.assertEqual(dec_b["compression"], 3)
                self.assertEqual(dec_b["channels"], ("B", "G", "R"))
                self.assertEqual(dec_b["raw_chunks"], 1)
                self.assertEqual(dec_b["compressed_chunks"], 0)
                self.assertEqual(dec_b["canonical_pixels"], raw_b_bytes)

                # Verify Case C: strip drops ICC, keeps non-canonical windows!
                self.assertEqual(res_map["enc_strip_win"][1], "ok")
                dec_c = ref.decode_openexr_ex((td / "out_c.exr").read_bytes())
                self.assertIsNone(dec_c["icc_profile"])
                self.assertEqual(dec_c["data_window"], (-2, -4, 4, 0))
                self.assertEqual(dec_c["display_window"], (0, 0, 9, 9))
                self.assertEqual(dec_c["canonical_pixels"], raw_c)

                # Verify Oracle -> Adapter decodes (NONE and ZIP)
                self.assertEqual(res_map["dec_py_none"][1], "ok")
                self.assertEqual(res_map["dec_py_none"][2], "rgb-float")
                self.assertEqual(res_map["dec_py_none"][5], "3,5,7,7:0,0,15,15")
                self.assertEqual((td / "dec_none.raw").read_bytes(), raw_b_bytes)
                self.assertEqual((td / "dec_none.icc").read_bytes(), icc_a)

                self.assertEqual(res_map["dec_py_zip"][1], "ok")
                self.assertEqual(res_map["dec_py_zip"][2], "rgba-half")
                self.assertEqual(res_map["dec_py_zip"][5], "-7,-3,11,33:0,0,18,36")
                self.assertEqual((td / "dec_zip.raw").read_bytes(), raw_a)
                self.assertEqual((td / "dec_zip.icc").read_bytes(), icc_a)

                # Verify Tier-1 refusals (alloc_calls=0, live_budget=0) + strip pass
                for tid, want in (("tier1_par", "metadata-policy"),
                                  ("tier1_swc", "metadata-policy"),
                                  ("tier1_trunc", "invalid-argument")):
                    self.assertEqual(res_map[tid][1], want)
                    self.assertEqual(res_map[tid][2], "alloc_calls=0")
                    self.assertEqual(res_map[tid][3], "live_budget=0")
                    self.assertEqual(res_map[tid][4], "live_alloc=0")
                self.assertEqual(res_map["strip_par"][1], "ok")

                # Verify all 32 mutations completed cleanly with zero leaks
                for mi in range(32):
                    key = f"mut_{mi:02d}"
                    self.assertIn(key, res_map)
                    self.assertEqual(res_map[key][3], "live_budget=0")
                    self.assertEqual(res_map[key][4], "live_alloc=0")

                print(
                    f"exr-coverage: target={tname} "
                    f"independent-pure-python-none-and-zip(enc=3,dec=2,compressed_chunks={dec_a['compressed_chunks']},raw_chunks={dec_b['raw_chunks']}) "
                    f"tier1=3 mutations=32 PASS",
                    flush=True,
                )


if __name__ == "__main__":
    unittest.main(verbosity=2)
