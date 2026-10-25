/* 真实root设备目录窄证人：只读catalog/view，校验 COM2 locator；不claim、不触碰硬件作用。 */
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/capability.h>

static long invoke(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                   uint64_t d, uint64_t e, uint64_t f) {
    register uint64_t fourth asm("r10") = d;
    register uint64_t fifth asm("r8") = e;
    register uint64_t sixth asm("r9") = f;
    asm volatile("int $0x80" : "+a"(number) : "D"(a), "S"(b), "d"(c),
                 "r"(fourth), "r"(fifth), "r"(sixth) : "rcx", "r11", "memory");
    return (long)number;
}

static __attribute__((noreturn)) void finish(uint64_t status) {
    invoke(SYSCALL_PROCESS_EXIT, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}

void ones_init(void) {
    long catalog = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CATALOG_OPEN, 0, 0, 0, 0, 0, 0);
    if (catalog < 0) finish(101);
    long scan = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CATALOG_SCAN, catalog, 0, 0, 0, 0, 0);
    if (scan < 0) finish(102);
    unsigned bochs = 0;
    unsigned views = 0;
    unsigned com2_seen = 0;
    for (;;) {
        zero_experimental_device_scan_next_descriptor_t next = {
            .size = sizeof(next), .epoch = ZERO_EXPERIMENTAL_DEVICE_ABI_EPOCH,
        };
        long status = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_SCAN_NEXT, scan,
            (uint64_t)&next, 0, 0, 0, 0);
        if (status == ZERO_EXPERIMENTAL_DEVICE_SCAN_END) break;
        if (status != ZERO_EXPERIMENTAL_DEVICE_SCAN_ITEM || next.view_handle == 0)
            finish(103);
        ++views;
        unsigned class_match = 0;
        unsigned have_summary = 0;
        unsigned resource_records = 0;
        unsigned locator_records = 0;
        zero_experimental_device_locator_record_t view_locator = {0};
        uint64_t pio_detail_key = 0;
        unsigned have_pio_detail = 0;
        struct {
            uint64_t key;
            uint64_t length;
            uint16_t type;
        } resources[16] = {0};
        zero_experimental_device_identity_t view_identity = {0};
        uint64_t view_generation = 0;
        uint16_t expected_resources = 0;
        uint32_t cursor = 0;
        for (;;) {
            alignas(8) unsigned char record[ZERO_EXPERIMENTAL_DEVICE_DISCOVERY_RECORD_SPAN_MAX];
            long bytes = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_VIEW_DESCRIBE,
                next.view_handle, cursor, (uint64_t)record, sizeof(record), 0, 0);
            if (bytes == 0) break;
            if (bytes < (long)sizeof(zero_experimental_device_record_header_t)
                || (bytes & 7) || (uint32_t)bytes > sizeof(record)) finish(104);
            zero_experimental_device_record_header_t *header =
                (zero_experimental_device_record_header_t *)record;
            if (header->size == 0 || header->size > (uint32_t)bytes
                || ((header->size + 7U) & ~7U) != (uint32_t)bytes) finish(105);
            if (header->type == ZERO_EXPERIMENTAL_DEVICE_RECORD_DEVICE_SUMMARY
                && bytes >= (long)sizeof(zero_experimental_device_summary_record_t)) {
                zero_experimental_device_summary_record_t *summary =
                    (zero_experimental_device_summary_record_t *)record;
                if (have_summary || summary->header.size != sizeof(*summary)
                    || summary->generation == 0) finish(109);
                have_summary = 1;
                view_identity = summary->identity;
                view_generation = summary->generation;
                expected_resources = summary->resource_count;
                if (summary->class_identity.low == ZERO_EXPERIMENTAL_DEVICE_CLASS_QEMU_BOCHS_VGA_LOW
                    && summary->class_identity.high == ZERO_EXPERIMENTAL_DEVICE_CLASS_QEMU_BOCHS_VGA_HIGH)
                    class_match = 1;
            } else if (header->type == ZERO_EXPERIMENTAL_DEVICE_RECORD_VIEW_RESOURCE
                && bytes >= (long)sizeof(zero_experimental_device_view_resource_record_t)) {
                zero_experimental_device_view_resource_record_t *resource =
                    (zero_experimental_device_view_resource_record_t *)record;
                if (resource->header.size != sizeof(*resource) || !have_summary
                    || resource_records >= 16
                    || resource->owning_generation != view_generation
                    || resource->owning_identity.low != view_identity.low
                    || resource->owning_identity.high != view_identity.high)
                    finish(110);
                resources[resource_records].key = resource->resource_key;
                resources[resource_records].length = resource->logical_length;
                resources[resource_records].type = resource->resource_type;
                ++resource_records;
            } else if (header->type == ZERO_EXPERIMENTAL_DEVICE_RECORD_DEVICE_LOCATOR
                && bytes >= (long)sizeof(zero_experimental_device_locator_record_t)) {
                zero_experimental_device_locator_record_t *locator =
                    (zero_experimental_device_locator_record_t *)record;
                if (locator->header.size != sizeof(*locator) || locator_records != 0)
                    finish(113);
                view_locator = *locator;
                ++locator_records;
            } else if (header->type == ZERO_EXPERIMENTAL_DEVICE_RECORD_PIO_DETAIL
                && bytes >= (long)sizeof(zero_experimental_device_pio_detail_record_t)) {
                zero_experimental_device_pio_detail_record_t *detail =
                    (zero_experimental_device_pio_detail_record_t *)record;
                if (detail->header.size != sizeof(*detail)) finish(114);
                if (detail->base == 0x2f8 && detail->length == 8) {
                    if (have_pio_detail) finish(114);
                    pio_detail_key = detail->resource_key;
                    have_pio_detail = 1;
                }
            }
            cursor += (uint32_t)bytes;
        }
        if (!have_summary) finish(111);
        if (resource_records != expected_resources) finish(112);
        if (locator_records != 1) finish(115);
        int is_com2 = view_locator.kind == ZERO_EXPERIMENTAL_DEVICE_LOCATOR_KIND_LEGACY_IO
            && view_locator.legacy_base == 0x2f8 && view_locator.legacy_length == 8;
        if (is_com2) {
            if (com2_seen) finish(116);
            com2_seen = 1;
            if (view_locator.evidence
                    != ZERO_EXPERIMENTAL_DEVICE_LOCATOR_EVIDENCE_PROVIDER_ATTESTED)
                finish(117);
            if (!have_pio_detail) finish(118);
            unsigned pio_match = 0;
            for (unsigned i = 0; i < resource_records; i++)
                if (resources[i].key == pio_detail_key
                    && resources[i].type == ZERO_EXPERIMENTAL_DEVICE_RESOURCE_PIO
                    && resources[i].length == 8)
                    pio_match = 1;
            if (!pio_match) finish(119);
        }
        if (class_match) ++bochs;
        if (invoke(SYSCALL_CAP_CLOSE, next.view_handle, 0, 0, 0, 0, 0)) finish(106);
    }
    if (invoke(SYSCALL_CAP_CLOSE, scan, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, catalog, 0, 0, 0, 0, 0)) finish(107);
    if (views == 0 || bochs > 1) finish(108);
#ifdef ONES_BAD_EXPECTATION
    if (com2_seen) finish(120);
#else
    if (!com2_seen) finish(120);
#endif
    invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
