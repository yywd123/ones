"""ACPI RO snapshot目录与最小RSDP→root→FADT→DSDT解析器。

这是firmware_service的host实验切片，不访问物理地址，不提供Kernel object duplicate。
输入是已经交付给用户态的不可变snapshot；用户态后续可从view复制自己的工作表。
"""
from __future__ import annotations

from dataclasses import dataclass
from enum import Enum
import struct
from typing import Iterable


_U64_MAX = (1 << 64) - 1
_SDT_HEADER_SIZE = 36


class ResolveError(str, Enum):
    NOT_FOUND = "not_found"
    OUT_OF_RANGE = "out_of_range"
    WRONG_KIND = "wrong_kind"
    STALE_GENERATION = "stale_generation"
    INVALID_INPUT = "invalid_input"


class TableDirectoryError(ValueError):
    """输入不构成可验证的snapshot或ACPI最小闭包。"""

    def __init__(self, error: ResolveError, detail: str):
        super().__init__(f"{error.value}: {detail}")
        self.error = error
        self.detail = detail


@dataclass(frozen=True)
class TableRecord:
    signature: bytes
    orig_base: int
    length: int
    revision: int
    oem_id: bytes
    oem_table_id: bytes
    generation: int
    snapshot_offset: int
    kind: str

    def __post_init__(self) -> None:
        if len(self.signature) != 4:
            raise TableDirectoryError(ResolveError.INVALID_INPUT, "signature must be four bytes")
        if len(self.oem_id) != 6 or len(self.oem_table_id) != 8:
            raise TableDirectoryError(ResolveError.INVALID_INPUT, "invalid OEM identity width")
        for name, value in (("orig_base", self.orig_base), ("length", self.length),
                            ("generation", self.generation), ("snapshot_offset", self.snapshot_offset)):
            if value < 0:
                raise TableDirectoryError(ResolveError.INVALID_INPUT, f"{name} must be non-negative")
        if self.orig_base > _U64_MAX or self.length > _U64_MAX:
            raise TableDirectoryError(ResolveError.OUT_OF_RANGE, "address range exceeds u64")
        if self.orig_base + self.length > (1 << 64):
            raise TableDirectoryError(ResolveError.OUT_OF_RANGE, "address range overflows u64")
        if self.length == 0:
            raise TableDirectoryError(ResolveError.INVALID_INPUT, "table length must be non-zero")


@dataclass(frozen=True)
class TableView:
    record: TableRecord
    data: memoryview


class TableDirectory:
    """不可变snapshot目录；signature只是多值索引，不是唯一身份。"""

    def __init__(self, snapshot: bytes, records: Iterable[TableRecord], *,
                 max_records: int = 256, max_bytes: int = 4 * 1024 * 1024):
        if max_records <= 0 or max_bytes <= 0 or len(snapshot) > max_bytes:
            raise TableDirectoryError(ResolveError.OUT_OF_RANGE, "snapshot exceeds host experiment budget")
        self._snapshot = bytes(snapshot)
        bounded = []
        for record in records:
            if len(bounded) >= max_records:
                raise TableDirectoryError(ResolveError.OUT_OF_RANGE, "record count exceeds host experiment budget")
            bounded.append(record)
        self._records = tuple(bounded)
        self._by_base: dict[int, TableRecord] = {}
        self._by_signature: dict[bytes, list[TableRecord]] = {}
        occupied: list[tuple[int, int, TableRecord]] = []
        for record in self._records:
            if record.orig_base in self._by_base:
                raise TableDirectoryError(ResolveError.INVALID_INPUT,
                                          f"duplicate orig_base 0x{record.orig_base:x}")
            end = record.snapshot_offset + record.length
            if end > len(self._snapshot):
                raise TableDirectoryError(ResolveError.OUT_OF_RANGE,
                                          f"snapshot range for {record.signature!r} exceeds snapshot")
            self._by_base[record.orig_base] = record
            self._by_signature.setdefault(record.signature, []).append(record)
            occupied.append((record.snapshot_offset, end, record))
        occupied.sort(key=lambda item: item[0])
        for previous, current in zip(occupied, occupied[1:]):
            if current[0] < previous[1]:
                raise TableDirectoryError(ResolveError.INVALID_INPUT,
                                          f"overlapping snapshot ranges {previous[2].signature!r} and {current[2].signature!r}")
        physical = sorted(self._records, key=lambda record: record.orig_base)
        for previous, current in zip(physical, physical[1:]):
            if current.orig_base < previous.orig_base + previous.length:
                raise TableDirectoryError(ResolveError.INVALID_INPUT, "overlapping original table ranges")
        for record in self._records:
            data = self._snapshot[record.snapshot_offset:record.snapshot_offset + record.length]
            if record != make_record(data, orig_base=record.orig_base,
                                     generation=record.generation, kind=record.kind,
                                     snapshot_offset=record.snapshot_offset):
                raise TableDirectoryError(ResolveError.INVALID_INPUT, "metadata differs from table bytes")

    @property
    def records(self) -> tuple[TableRecord, ...]:
        return self._records

    @property
    def snapshot(self) -> bytes:
        return self._snapshot

    def by_signature(self, signature: bytes) -> tuple[TableRecord, ...]:
        return tuple(self._by_signature.get(signature, ()))

    def resolve(self, orig_base: int, requested_length: int, *,
                expected_kind: str | None = None,
                generation: int | None = None) -> TableView:
        if orig_base < 0 or requested_length < 0 or orig_base > _U64_MAX:
            raise TableDirectoryError(ResolveError.INVALID_INPUT, "invalid reference")
        if orig_base + requested_length > (1 << 64):
            raise TableDirectoryError(ResolveError.OUT_OF_RANGE, "reference overflows u64")
        record = self._by_base.get(orig_base)
        if record is None:
            record = next((item for item in self._records
                           if item.orig_base < orig_base < item.orig_base + item.length), None)
        if record is None:
            raise TableDirectoryError(ResolveError.NOT_FOUND,
                                      f"orig_base 0x{orig_base:x} is not registered")
        if generation is not None and generation != record.generation:
            raise TableDirectoryError(ResolveError.STALE_GENERATION,
                                      f"expected {generation}, got {record.generation}")
        if expected_kind is not None and expected_kind != record.kind:
            raise TableDirectoryError(ResolveError.WRONG_KIND,
                                      f"expected {expected_kind}, got {record.kind}")
        relative = orig_base - record.orig_base
        if requested_length > record.length - relative:
            raise TableDirectoryError(ResolveError.OUT_OF_RANGE,
                                      f"requested {requested_length}, table length {record.length}")
        start = record.snapshot_offset + relative
        return TableView(record, memoryview(self._snapshot)[start:start + requested_length])

    def copy_table(self, view: TableView) -> bytearray:
        """模拟userspace自建writable object并复制内容；不改变snapshot。"""
        if view.record not in self._records or view.data.obj is not self._snapshot:
            raise TableDirectoryError(ResolveError.INVALID_INPUT, "view is not from this directory")
        record = view.record
        original = self.resolve(record.orig_base, record.length,
                                expected_kind=record.kind, generation=record.generation)
        if len(view.data) != record.length or view.data != original.data:
            raise TableDirectoryError(ResolveError.OUT_OF_RANGE, "copy requires the complete registered table")
        if record.kind != "SDT":
            raise TableDirectoryError(ResolveError.WRONG_KIND, "only ordinary SDTs can become private working tables")
        _sdt_record(self, record.orig_base, record.generation)
        return bytearray(original.data)


def _checksum_ok(data: bytes) -> bool:
    return sum(data) & 0xff == 0


def _read_u32(data: bytes, offset: int) -> int:
    if offset + 4 > len(data):
        raise TableDirectoryError(ResolveError.OUT_OF_RANGE, f"u32 at {offset} exceeds table")
    return struct.unpack_from("<I", data, offset)[0]


def _read_u64(data: bytes, offset: int) -> int:
    if offset + 8 > len(data):
        raise TableDirectoryError(ResolveError.OUT_OF_RANGE, f"u64 at {offset} exceeds table")
    return struct.unpack_from("<Q", data, offset)[0]


def _sdt_record(directory: TableDirectory, address: int, generation: int) -> TableView:
    header = directory.resolve(address, _SDT_HEADER_SIZE, expected_kind="SDT", generation=generation)
    length = _read_u32(header.data.tobytes(), 4)
    if length < _SDT_HEADER_SIZE:
        raise TableDirectoryError(ResolveError.INVALID_INPUT, "SDT length is smaller than header")
    table = directory.resolve(address, length, expected_kind="SDT", generation=generation)
    if length != table.record.length:
        raise TableDirectoryError(ResolveError.INVALID_INPUT, "SDT length differs from registered extent")
    if not _checksum_ok(table.data.tobytes()):
        raise TableDirectoryError(ResolveError.INVALID_INPUT,
                                  f"bad checksum for {table.data[0:4].tobytes()!r}")
    return table


def discover_minimal_closure(directory: TableDirectory, *, generation: int) -> tuple[TableView, ...]:
    """解析RSDP→XSDT/RSDT→FADT→DSDT，返回按发现顺序的RO views。"""
    rsdps = [r for r in directory.records if r.kind == "RSDP"]
    if not rsdps:
        raise TableDirectoryError(ResolveError.NOT_FOUND, "RSDP record is missing")
    if len(rsdps) != 1:
        raise TableDirectoryError(ResolveError.INVALID_INPUT, "ambiguous RSDP records")
    rsdp_record = rsdps[0]
    rsdp_head = directory.resolve(rsdp_record.orig_base, 20, expected_kind="RSDP", generation=generation)
    rsdp = rsdp_head.data.tobytes()
    if rsdp[:8] != b"RSD PTR ":
        raise TableDirectoryError(ResolveError.INVALID_INPUT, "bad RSDP signature")
    if not _checksum_ok(rsdp):
        raise TableDirectoryError(ResolveError.INVALID_INPUT, "bad RSDP checksum")
    revision = rsdp[15]
    if revision >= 2:
        length = _read_u32(directory.resolve(rsdp_record.orig_base, 24,
                                             expected_kind="RSDP", generation=generation).data.tobytes(), 20)
        full_rsdp = directory.resolve(rsdp_record.orig_base, length,
                                      expected_kind="RSDP", generation=generation).data.tobytes()
        if length < 36 or length != rsdp_record.length or not _checksum_ok(full_rsdp):
            raise TableDirectoryError(ResolveError.INVALID_INPUT, "bad extended RSDP")
        root_address = _read_u64(full_rsdp, 24)
        root_kind = "XSDT"
        if root_address == 0:
            root_address = _read_u32(rsdp, 16)
            root_kind = "RSDT"
    else:
        root_address = _read_u32(rsdp, 16)
        root_kind = "RSDT"
    root = _sdt_record(directory, root_address, generation)
    if root.data[0:4].tobytes() != root_kind.encode():
        raise TableDirectoryError(ResolveError.WRONG_KIND,
                                  f"RSDP selects {root_kind}, found {root.data[0:4].tobytes()!r}")
    root_length = _read_u32(root.data.tobytes(), 4)
    entry_width = 8 if root_kind == "XSDT" else 4
    payload = root_length - _SDT_HEADER_SIZE
    if payload % entry_width:
        raise TableDirectoryError(ResolveError.INVALID_INPUT, "root entry payload is misaligned")
    fadt: TableView | None = None
    discovered = [directory.resolve(rsdp_record.orig_base, rsdp_record.length,
                                     expected_kind="RSDP", generation=generation), root]
    for index in range(payload // entry_width):
        offset = _SDT_HEADER_SIZE + index * entry_width
        address = (_read_u64(root.data.tobytes(), offset) if entry_width == 8
                   else _read_u32(root.data.tobytes(), offset))
        table = _sdt_record(directory, address, generation)
        if table.data[0:4].tobytes() == b"FACP":
            if fadt is not None:
                raise TableDirectoryError(ResolveError.INVALID_INPUT, "multiple FADTs in root")
            fadt = table
        if table.record not in [view.record for view in discovered]:
            discovered.append(table)
    if fadt is None:
        raise TableDirectoryError(ResolveError.NOT_FOUND, "FADT is missing from root")
    fadt_bytes = fadt.data.tobytes()
    dsdt_address = _read_u64(fadt_bytes, 140) if len(fadt_bytes) >= 148 else 0
    if not dsdt_address:
        dsdt_address = _read_u32(fadt_bytes, 40)
    if dsdt_address == 0:
        raise TableDirectoryError(ResolveError.NOT_FOUND, "FADT has no DSDT reference")
    dsdt = _sdt_record(directory, dsdt_address, generation)
    if dsdt.data[0:4].tobytes() != b"DSDT":
        raise TableDirectoryError(ResolveError.WRONG_KIND, "FADT DSDT reference is not a DSDT")
    if dsdt.record not in [view.record for view in discovered]:
        discovered.append(dsdt)
    return tuple(discovered)


def make_record(data: bytes, *, orig_base: int, generation: int, kind: str,
                snapshot_offset: int) -> TableRecord:
    if generation == 0:
        raise TableDirectoryError(ResolveError.INVALID_INPUT, "generation must be non-zero")
    if kind == "RSDP":
        if len(data) < 16:
            raise TableDirectoryError(ResolveError.INVALID_INPUT, "RSDP too short")
        return TableRecord(b"RSDP", orig_base, len(data), data[15], data[9:15], b"RSDP    ",
                           generation, snapshot_offset, kind)
    if kind != "SDT":
        raise TableDirectoryError(ResolveError.WRONG_KIND, "not an ordinary ACPI table reference")
    if len(data) < _SDT_HEADER_SIZE:
        raise TableDirectoryError(ResolveError.INVALID_INPUT, "SDT too short")
    return TableRecord(data[0:4], orig_base, len(data), data[8], data[10:16], data[16:24],
                       generation, snapshot_offset, kind)


def build_directory(entries: Iterable[tuple[int, str, bytes]], *, generation: int,
                    max_records: int = 256, max_bytes: int = 4 * 1024 * 1024) -> TableDirectory:
    """将实验输入按给定orig_base登记进一个连续RO snapshot。"""
    snapshot = bytearray()
    records: list[TableRecord] = []
    for orig_base, kind, data in entries:
        if len(records) >= max_records or len(data) > max_bytes - len(snapshot):
            raise TableDirectoryError(ResolveError.OUT_OF_RANGE, "builder exceeds host experiment budget")
        offset = len(snapshot)
        record = make_record(data, orig_base=orig_base, generation=generation,
                             kind=kind, snapshot_offset=offset)
        snapshot.extend(data)
        records.append(record)
    return TableDirectory(bytes(snapshot), records, max_records=max_records, max_bytes=max_bytes)
