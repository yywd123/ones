"""ONS-007-A1.1/A1.2 host证人：只在RO snapshot中解析表引用。"""
from pathlib import Path
from dataclasses import replace
import struct
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "services/firmware_service/src"))

from table_directory import (  # noqa: E402
    ResolveError,
    TableDirectoryError,
    TableDirectory,
    TableView,
    build_directory,
    discover_minimal_closure,
)


def rsdp(xsdt: int, *, revision: int = 2) -> bytes:
    data = bytearray(36 if revision >= 2 else 20)
    data[:8] = b"RSD PTR "
    data[9:15] = b"PYTEST"
    data[15] = revision
    struct.pack_into("<I", data, 16, 0)
    if revision >= 2:
        struct.pack_into("<I", data, 20, 36)
        struct.pack_into("<Q", data, 24, xsdt)
        data[8] = (-sum(data[:20])) & 0xff
        data[32] = (-sum(data)) & 0xff
    else:
        data[8] = (-sum(data)) & 0xff
    return bytes(data)


def sdt(signature: bytes, payload: bytes) -> bytes:
    data = bytearray(36 + len(payload))
    data[:4] = signature
    struct.pack_into("<I", data, 4, len(data))
    data[8] = 2
    data[10:16] = b"PYTEST"
    data[16:24] = b"ONES    "
    data[36:] = payload
    data[9] = (-sum(data)) & 0xff
    return bytes(data)


def fadt(dsdt: int) -> bytes:
    data = bytearray(148)
    data[:4] = b"FACP"
    struct.pack_into("<I", data, 4, len(data))
    data[8] = 6
    data[10:16] = b"PYTEST"
    data[16:24] = b"ONES    "
    struct.pack_into("<I", data, 40, dsdt)
    struct.pack_into("<Q", data, 140, dsdt)
    data[9] = (-sum(data)) & 0xff
    return bytes(data)


def fixture(*, generation: int = 7):
    rsdp_base, root_base, fadt_base, dsdt_base = (0x1000, 0x2000, 0x3000, 0x4000)
    dsdt = sdt(b"DSDT", b"AML")
    fadt_bytes = fadt(dsdt_base)
    root = sdt(b"XSDT", struct.pack("<Q", fadt_base))
    entries = [(rsdp_base, "RSDP", rsdp(root_base)),
               (root_base, "SDT", root), (fadt_base, "SDT", fadt_bytes),
               (dsdt_base, "SDT", dsdt)]
    return build_directory(entries, generation=generation), (rsdp_base, root_base, fadt_base, dsdt_base)


class FirmwareTableDirectoryTests(unittest.TestCase):
    def test_minimal_closure_and_private_copy(self):
        directory, addresses = fixture()
        views = discover_minimal_closure(directory, generation=7)
        self.assertEqual([view.record.signature for view in views],
                         [b"RSDP", b"XSDT", b"FACP", b"DSDT"])
        dsdt = views[-1]
        private = directory.copy_table(dsdt)
        private[38] ^= 0x7f
        self.assertNotEqual(private, dsdt.data.tobytes())
        self.assertEqual(directory.resolve(addresses[-1], dsdt.record.length,
                                            expected_kind="SDT", generation=7).data.tobytes(),
                         dsdt.data.tobytes())

    def test_unregistered_reference_is_not_physical_fallback(self):
        directory, _ = fixture()
        with self.assertRaises(TableDirectoryError) as caught:
            directory.resolve(0xdead000, 36, expected_kind="SDT", generation=7)
        self.assertEqual(caught.exception.error, ResolveError.NOT_FOUND)

    def test_range_kind_and_generation_fail_closed(self):
        directory, addresses = fixture()
        cases = ((lambda: directory.resolve(addresses[1], 10_000, expected_kind="SDT", generation=7),
                  ResolveError.OUT_OF_RANGE),
                 (lambda: directory.resolve(addresses[1], 36, expected_kind="RSDP", generation=7),
                  ResolveError.WRONG_KIND),
                 (lambda: directory.resolve(addresses[1], 36, expected_kind="SDT", generation=8),
                  ResolveError.STALE_GENERATION))
        for action, expected in cases:
            with self.subTest(expected=expected):
                with self.assertRaises(TableDirectoryError) as caught:
                    action()
                self.assertEqual(caught.exception.error, expected)

    def test_bad_reference_and_checksum_are_rejected(self):
        directory, addresses = fixture()
        bad = bytearray(directory.resolve(addresses[1], directory.by_signature(b"XSDT")[0].length,
                                           expected_kind="SDT", generation=7).data)
        bad[24] ^= 1
        entries = [(addresses[0], "RSDP", directory.resolve(addresses[0], 36,
                     expected_kind="RSDP", generation=7).data.tobytes()),
                   (addresses[1], "SDT", bytes(bad)),
                   (addresses[2], "SDT", directory.resolve(addresses[2], 148,
                     expected_kind="SDT", generation=7).data.tobytes()),
                   (addresses[3], "SDT", directory.resolve(addresses[3], 39,
                     expected_kind="SDT", generation=7).data.tobytes())]
        broken = build_directory(entries, generation=7)
        with self.assertRaises(TableDirectoryError) as caught:
            discover_minimal_closure(broken, generation=7)
        self.assertEqual(caught.exception.error, ResolveError.INVALID_INPUT)

    def test_duplicate_orig_base_is_rejected(self):
        directory, _ = fixture()
        records = list(directory.records)
        with self.assertRaises(TableDirectoryError) as caught:
            TableDirectory(directory.snapshot, records + [records[0]])
        self.assertEqual(caught.exception.error, ResolveError.INVALID_INPUT)

    def test_original_overlap_and_metadata_mismatch(self):
        directory, _ = fixture()
        for replacement in (replace(directory.records[1], orig_base=0x1001),
                            replace(directory.records[1], signature=b"FACP"),
                            replace(directory.records[1], snapshot_offset=len(directory.snapshot))):
            with self.subTest(record=replacement):
                with self.assertRaises(TableDirectoryError):
                    TableDirectory(directory.snapshot, (directory.records[0], replacement,
                                                         *directory.records[2:]))

    def test_multiple_ssdt_instances_and_hardware_kind_rejection(self):
        table = sdt(b"SSDT", b"")
        directory = build_directory([(0x1000, "SDT", table), (0x2000, "SDT", table)], generation=7)
        self.assertEqual(len(directory.by_signature(b"SSDT")), 2)
        with self.assertRaises(TableDirectoryError) as caught:
            directory.resolve(0x1000, 36, expected_kind="GAS", generation=7)
        self.assertEqual(caught.exception.error, ResolveError.WRONG_KIND)

    def test_ro_source_and_complete_copy_only(self):
        directory, addresses = fixture()
        full = directory.resolve(addresses[3], 39, expected_kind="SDT", generation=7)
        with self.assertRaises(TypeError):
            full.data[38] = 0
        for view in (directory.resolve(addresses[3], 36, expected_kind="SDT", generation=7),
                     TableView(full.record, memoryview(bytes(bytearray(full.data))))):
            with self.subTest(view=view):
                with self.assertRaises(TableDirectoryError):
                    directory.copy_table(view)

    def test_overflow_and_missing_indirect_table(self):
        directory, _ = fixture()
        with self.assertRaises(TableDirectoryError) as caught:
            directory.resolve((1 << 64) - 1, 2, expected_kind="SDT", generation=7)
        self.assertEqual(caught.exception.error, ResolveError.OUT_OF_RANGE)
        missing = TableDirectory(directory.snapshot, directory.records[:-1])
        with self.assertRaises(TableDirectoryError) as caught:
            discover_minimal_closure(missing, generation=7)
        self.assertEqual(caught.exception.error, ResolveError.NOT_FOUND)

    def test_rsdt_and_legacy_dsdt_reference(self):
        for revision in (0, 2):
            with self.subTest(revision=revision):
                rsdp_bytes = bytearray(rsdp(0, revision=revision))
                struct.pack_into("<I", rsdp_bytes, 16, 0x2000)
                rsdp_bytes[8] = 0
                rsdp_bytes[8] = (-sum(rsdp_bytes[:20])) & 0xff
                if revision >= 2:
                    rsdp_bytes[32] = 0
                    rsdp_bytes[32] = (-sum(rsdp_bytes)) & 0xff
                legacy_fadt = bytearray(fadt(0x4000))
                struct.pack_into("<Q", legacy_fadt, 140, 0)
                legacy_fadt[9] = 0
                legacy_fadt[9] = (-sum(legacy_fadt)) & 0xff
                directory = build_directory([(0x1000, "RSDP", bytes(rsdp_bytes)),
                    (0x2000, "SDT", sdt(b"RSDT", struct.pack("<I", 0x3000))),
                    (0x3000, "SDT", bytes(legacy_fadt)),
                    (0x4000, "SDT", sdt(b"DSDT", b""))], generation=7)
                self.assertEqual([v.record.signature for v in discover_minimal_closure(directory, generation=7)],
                                 [b"RSDP", b"RSDT", b"FACP", b"DSDT"])

    def test_subrange_and_configurable_budgets(self):
        directory, addresses = fixture()
        self.assertEqual(directory.resolve(addresses[3] + 36, 3,
                                            expected_kind="SDT", generation=7).data.tobytes(), b"AML")
        with self.assertRaises(TableDirectoryError) as caught:
            directory.resolve(addresses[3] + 38, 2, expected_kind="SDT", generation=7)
        self.assertEqual(caught.exception.error, ResolveError.OUT_OF_RANGE)
        for limits in ({"max_records": 3}, {"max_bytes": len(directory.snapshot) - 1}):
            with self.subTest(limits=limits):
                with self.assertRaises(TableDirectoryError) as caught:
                    TableDirectory(directory.snapshot, directory.records, **limits)
                self.assertEqual(caught.exception.error, ResolveError.OUT_OF_RANGE)

    def test_recomputed_checksum_reference_mutation_is_not_found(self):
        directory, addresses = fixture()
        entries = [(r.orig_base, r.kind, directory.resolve(r.orig_base, r.length,
                    expected_kind=r.kind, generation=7).data.tobytes()) for r in directory.records]
        bad = bytearray(entries[1][2])
        struct.pack_into("<Q", bad, 36, 0xdead000)
        bad[9] = 0
        bad[9] = (-sum(bad)) & 0xff
        entries[1] = (addresses[1], "SDT", bytes(bad))
        with self.assertRaises(TableDirectoryError) as caught:
            discover_minimal_closure(build_directory(entries, generation=7), generation=7)
        self.assertEqual(caught.exception.error, ResolveError.NOT_FOUND)


    def test_builder_stops_at_budget_and_malformed_input_is_typed(self):
        consumed = []
        def entries():
            for index in range(4):
                consumed.append(index)
                yield (0x1000 + index * 0x1000, "SDT", sdt(b"SSDT", b""))
        with self.assertRaises(TableDirectoryError) as caught:
            build_directory(entries(), generation=7, max_records=1)
        self.assertEqual(caught.exception.error, ResolveError.OUT_OF_RANGE)
        self.assertEqual(consumed, [0, 1])
        for entry, generation, expected in (
                ((0x1000, "SDT", b"bad"), 7, ResolveError.INVALID_INPUT),
                ((0x1000, "RSDP", b"bad"), 7, ResolveError.INVALID_INPUT),
                ((-1, "SDT", sdt(b"SSDT", b"")), 7, ResolveError.INVALID_INPUT),
                ((0x1000, "SDT", sdt(b"SSDT", b"")), 0, ResolveError.INVALID_INPUT),
                (((1 << 64) - 1, "SDT", sdt(b"SSDT", b"")), 7, ResolveError.OUT_OF_RANGE)):
            with self.subTest(entry=entry, generation=generation):
                with self.assertRaises(TableDirectoryError) as caught:
                    build_directory([entry], generation=generation)
                self.assertEqual(caught.exception.error, expected)

    def test_mutable_source_and_two_private_copies_are_isolated(self):
        directory, addresses = fixture()
        mutable = bytearray(directory.snapshot)
        directory = TableDirectory(mutable, directory.records)
        before = directory.snapshot
        mutable[:] = bytes(len(mutable))
        view = directory.resolve(addresses[3], 39, expected_kind="SDT", generation=7)
        first, second = directory.copy_table(view), directory.copy_table(view)
        first[4:8] = (3).to_bytes(4, "little")
        self.assertEqual(second, view.data)
        self.assertEqual(directory.snapshot, before)


if __name__ == "__main__":
    unittest.main()
