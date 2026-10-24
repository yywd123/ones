#!/usr/bin/env python3
"""显式复用host产物注入错误结果；不进入无外部依赖的默认单测。"""
import ctypes
import hashlib
from pathlib import Path
import sys
import unittest
import verify_firmware_bootstrap as bootstrap

ARTIFACTS = Path(sys.argv.pop(1)).resolve()


class OracleTests(unittest.TestCase):
    def test_checksum_repaired_control_loads_modified_dsdt(self):
        dsdt = (ARTIFACTS / "namespace.aml").read_bytes()
        library = ctypes.CDLL(str(ARTIFACTS / "libbootstrap.so"))
        result = bootstrap.exercise(library, dsdt, mode="checksum-repaired")
        self.assertEqual(result.get("private_dsdt_before_revision"),
                         int.from_bytes(dsdt[24:28], "little") ^ 1)
        self.assertTrue(result["passed"])

    def test_independent_snapshot_digest_is_recorded(self):
        dsdt = (ARTIFACTS / "namespace.aml").read_bytes()
        library = ctypes.CDLL(str(ARTIFACTS / "libbootstrap.so"))
        result = bootstrap.exercise(library, dsdt, mode="normal")
        expected = hashlib.sha256(b"".join(e[2] for e in bootstrap.fixtures(dsdt))).hexdigest()
        self.assertEqual(result.get("snapshot_before_sha256"), expected)
        self.assertEqual(result.get("snapshot_after_sha256"), expected)

    def test_wrong_hwrd_status_is_rejected(self):
        library = ctypes.CDLL(str(ARTIFACTS / "libbootstrap.so"))
        real = library.ones_host_eval
        real.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_uint64)]
        real.restype = ctypes.c_int

        def wrong_status(path, value):
            status = real(path, value)
            return 10 if path == b"\\HWRD" else status

        setattr(library, "ones_host_eval", wrong_status)
        result = bootstrap.exercise(library, (ARTIFACTS / "namespace.aml").read_bytes(), mode="normal")
        self.assertFalse(result["passed"], "INTERNAL_ERROR was accepted as mapping failure")


if __name__ == "__main__":
    unittest.main()
