#include "entry.h"

#include <stddef.h>

static int facts_valid(const ones_entry_facts_t *facts)
{
    if (!facts || facts->class_low == 0 || facts->class_high == 0)
        return 0;
    if (facts->generation == 0 || facts->enumerator == 0)
        return 0;
    if (facts->source != ONES_ENTRY_SOURCE_ACPI
            && facts->source != ONES_ENTRY_SOURCE_PCI
            && facts->source != ONES_ENTRY_SOURCE_BUS)
        return 0;
    if (facts->range_count > ONES_ENTRY_MAX_RANGES)
        return 0;
    for (uint32_t i = 0; i < facts->range_count; i++) {
        const ones_entry_range_t *range = &facts->ranges[i];
        if (range->kind != ONES_ENTRY_RANGE_PIO
                && range->kind != ONES_ENTRY_RANGE_MMIO
                && range->kind != ONES_ENTRY_RANGE_IRQ)
            return 0;
        if (range->length == 0)
            return 0;
    }
    return 1;
}

static int same_device(const ones_entry_facts_t *a, const ones_entry_facts_t *b)
{
    return a->source == b->source && a->locator == b->locator;
}

void ones_entry_table_init(ones_entry_t *entries, uint32_t count)
{
    if (!entries)
        return;
    for (uint32_t i = 0; i < count; i++) {
        entries[i].state = ONES_ENTRY_STATE_FREE;
        entries[i].reserved = 0;
        entries[i].facts.generation = 0;
        entries[i].binding.driver = 0;
    }
}

int ones_entry_publish(ones_entry_t *entries, uint32_t count,
        const ones_entry_facts_t *facts, uint32_t *out_index,
        int *out_binding_lost)
{
    if (!entries || !facts || !facts_valid(facts))
        return ONES_ENTRY_EINVAL;
    if (out_binding_lost)
        *out_binding_lost = 0;

    uint32_t slot = count;
    for (uint32_t i = 0; i < count; i++) {
        if (entries[i].state == ONES_ENTRY_STATE_FREE) {
            if (slot == count)
                slot = i;
            continue;
        }
        if (!same_device(&entries[i].facts, facts))
            continue;
        /* 同一台设备：代际必须递增，否则是过期提交。 */
        if (facts->generation <= entries[i].facts.generation)
            return ONES_ENTRY_ESTALE;
        if (entries[i].state == ONES_ENTRY_STATE_BOUND) {
            entries[i].binding.driver = 0;
            entries[i].binding.session = 0;
            entries[i].binding.capabilities = 0;
            entries[i].binding.seen_generation = 0;
            if (out_binding_lost)
                *out_binding_lost = 1;
        }
        entries[i].facts = *facts;
        entries[i].state = ONES_ENTRY_STATE_DISCOVERED;
        if (out_index)
            *out_index = i;
        return ONES_ENTRY_OK;
    }
    if (slot == count)
        return ONES_ENTRY_ENOENT; /* 表满：调用者要么扩容，要么先撤旧项。 */
    entries[slot].facts = *facts;
    entries[slot].binding = (ones_entry_binding_t){0};
    entries[slot].state = ONES_ENTRY_STATE_DISCOVERED;
    if (out_index)
        *out_index = slot;
    return ONES_ENTRY_OK;
}

int ones_entry_bind(ones_entry_t *entries, uint32_t count, uint32_t index,
        uint64_t driver, uint64_t session, uint32_t capabilities,
        uint64_t seen_generation)
{
    if (!entries || index >= count || driver == 0 || session == 0)
        return ONES_ENTRY_EINVAL;
    ones_entry_t *entry = &entries[index];
    if (entry->state == ONES_ENTRY_STATE_FREE || entry->state == ONES_ENTRY_STATE_DEAD)
        return ONES_ENTRY_ENOENT;
    if (entry->state == ONES_ENTRY_STATE_BOUND)
        return ONES_ENTRY_EBUSY;
    if (seen_generation != entry->facts.generation)
        return ONES_ENTRY_ESTALE;
    entry->binding.driver = driver;
    entry->binding.session = session;
    entry->binding.capabilities = capabilities;
    entry->binding.state = ONES_ENTRY_BINDING_STATE_READY;
    entry->binding.seen_generation = seen_generation;
    entry->state = ONES_ENTRY_STATE_BOUND;
    return ONES_ENTRY_OK;
}

int ones_entry_unbind(ones_entry_t *entries, uint32_t count, uint32_t index,
        uint64_t session)
{
    if (!entries || index >= count)
        return ONES_ENTRY_EINVAL;
    ones_entry_t *entry = &entries[index];
    if (entry->state != ONES_ENTRY_STATE_BOUND)
        return ONES_ENTRY_ENOENT;
    if (session == 0 || entry->binding.session != session)
        return ONES_ENTRY_EPERM;
    entry->binding = (ones_entry_binding_t){0};
    entry->state = ONES_ENTRY_STATE_DISCOVERED;
    return ONES_ENTRY_OK;
}

int ones_entry_retire(ones_entry_t *entries, uint32_t count, uint32_t index,
        uint64_t generation)
{
    if (!entries || index >= count || generation == 0)
        return ONES_ENTRY_EINVAL;
    ones_entry_t *entry = &entries[index];
    if (entry->state == ONES_ENTRY_STATE_FREE)
        return ONES_ENTRY_ENOENT;
    /* 撤的是你看到的那一代；代际不符说明设备已经被重新发现了。 */
    if (generation != entry->facts.generation)
        return ONES_ENTRY_ESTALE;
    entry->binding = (ones_entry_binding_t){0};
    entry->state = ONES_ENTRY_STATE_DEAD;
    return ONES_ENTRY_OK;
}

int ones_entry_find_unbound(const ones_entry_t *entries, uint32_t count,
        uint64_t class_low, uint64_t class_high, uint32_t *out_index)
{
    if (!entries || !out_index || class_low == 0 || class_high == 0)
        return ONES_ENTRY_EINVAL;
    for (uint32_t i = 0; i < count; i++) {
        if (entries[i].state != ONES_ENTRY_STATE_DISCOVERED)
            continue;
        if (entries[i].facts.class_low != class_low
                || entries[i].facts.class_high != class_high)
            continue;
        *out_index = i;
        return ONES_ENTRY_OK;
    }
    return ONES_ENTRY_ENOENT;
}
