#include "wd_tile_work_snapshot.h"

#include <string.h>

void wd_tile_work_snapshot_reset(struct wd_tile_work_snapshot* snapshot) {
    if (snapshot)
    {
        snapshot->count = 0;
    }
}

bool wd_tile_work_snapshot_add(struct wd_tile_work_snapshot* snapshot, uint16_t base_tile_id, bool selected, uint64_t dirty_epoch) {
    if (!snapshot || snapshot->count >= WD_WIRE_TILE_MAX_BASE_TILES)
    {
        return false;
    }

    /* The frame worker visits base tiles in row order. Append in constant
     * time in that case, but keep the index sorted for arbitrary callers. */
    uint16_t pos = snapshot->count;
    while (pos && snapshot->entries[pos - 1].base_tile_id > base_tile_id)
    {
        --pos;
    }
    if (pos && snapshot->entries[pos - 1].base_tile_id == base_tile_id)
    {
        --pos;
    }
    else
    {
        if (pos < snapshot->count)
        {
            memmove(snapshot->entries + pos + 1, snapshot->entries + pos, (snapshot->count - pos) * sizeof(snapshot->entries[0]));
        }
        ++snapshot->count;
    }
    struct wd_tile_work_snapshot_entry* entry = &snapshot->entries[pos];
    entry->base_tile_id                       = base_tile_id;
    entry->selected                           = selected;
    entry->dirty_epoch                        = dirty_epoch;
    return true;
}

/* Reuse the position for consecutive IDs in the same region. Reset for
 * out-of-order queries and keep duplicate queries on the same entry. */
static const struct wd_tile_work_snapshot_entry* find_entry(const struct wd_tile_work_snapshot* snapshot, uint16_t id, uint16_t* pos) {
    if (*pos && snapshot->entries[*pos - 1].base_tile_id >= id)
    {
        *pos = 0;
    }
    while (*pos < snapshot->count && snapshot->entries[*pos].base_tile_id < id)
    {
        ++*pos;
    }
    return *pos < snapshot->count && snapshot->entries[*pos].base_tile_id == id ? &snapshot->entries[*pos] : NULL;
}

bool wd_tile_work_snapshot_lookup(const struct wd_tile_work_snapshot* snapshot, uint16_t base_tile_id, bool* out_selected,
                                  uint64_t* out_dirty_epoch) {
    uint16_t pos = 0;
    const struct wd_tile_work_snapshot_entry* entry = snapshot ? find_entry(snapshot, base_tile_id, &pos) : NULL;
    if (!entry)
    {
        return false;
    }
    if (out_selected)
    {
        *out_selected = entry->selected;
    }
    if (out_dirty_epoch)
    {
        *out_dirty_epoch = entry->dirty_epoch;
    }
    return true;
}

bool wd_tile_work_snapshot_copy_epochs(const struct wd_tile_work_snapshot* snapshot, const uint16_t* ids, uint16_t count,
                                        uint64_t* epochs) {
    if (!snapshot || !ids || !epochs || count > snapshot->count)
    {
        return false;
    }
    uint16_t pos = 0;
    for (uint16_t i = 0; i < count; ++i)
    {
        const struct wd_tile_work_snapshot_entry* entry = find_entry(snapshot, ids[i], &pos);
        if (!entry)
        {
            return false;
        }
        epochs[i] = entry->dirty_epoch;
    }
    return true;
}

bool wd_tile_work_snapshot_any_selected(const struct wd_tile_work_snapshot* snapshot, const uint16_t* base_tile_ids, uint16_t count) {
    if (!snapshot || !base_tile_ids)
    {
        return false;
    }
    uint16_t pos = 0;
    for (uint16_t i = 0; i < count; ++i)
    {
        const struct wd_tile_work_snapshot_entry* entry = find_entry(snapshot, base_tile_ids[i], &pos);
        if (entry && entry->selected)
        {
            return true;
        }
    }
    return false;
}

bool wd_tile_work_snapshot_damage_square(const struct wd_tile_work_snapshot* snapshot, const uint16_t* ids, uint16_t count,
                                          uint16_t tiles_x, uint16_t* anchor, uint16_t* side) {
    if (!snapshot || !ids || !count || count > snapshot->count || !tiles_x || !anchor || !side)
        return false;

    uint16_t pos = 0;
    uint16_t first = 0;
    bool found = false;
    unsigned span = 0;
    for (uint16_t i = 0; i < count; ++i)
    {
        const struct wd_tile_work_snapshot_entry* entry = find_entry(snapshot, ids[i], &pos);
        if (!entry)
            return false;
        if (!entry->selected)
            continue;
        if (!found)
        {
            first = ids[i];
            found = true;
            continue;
        }
        /* A differing high bit crosses an aligned square boundary. */
        span |= (first % tiles_x) ^ (ids[i] % tiles_x);
        span |= (first / tiles_x) ^ (ids[i] / tiles_x);
        if (span >= WD_TILE_SIZE_MEDIUM_WIDTH / WD_BASE_TILE_WIDTH)
            return false;
    }
    if (!found)
        return false;

    *anchor = first;
    *side = span == 0 ? WD_BASE_TILE_WIDTH : (span < WD_TILE_SIZE_SMALL_WIDTH / WD_BASE_TILE_WIDTH ?
                                             WD_TILE_SIZE_SMALL_WIDTH : WD_TILE_SIZE_MEDIUM_WIDTH);
    return true;
}
