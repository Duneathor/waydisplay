#include "wd_tile_work_snapshot.h"

#include <cstdlib>
#include <iostream>

namespace {

void require(bool condition, const char* message) {
    if (!condition)
    {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

void test_damage_square() {
    wd_tile_work_snapshot snapshot{};
    const uint16_t ids[] = {0, 1, 2, 3, 4, 13, 14, 15, 16, 17};
    for (uint16_t id : ids)
        require(wd_tile_work_snapshot_add(&snapshot, id, false, 1), "build odd-stride snapshot");
    uint16_t anchor = 0, side = 0;
    const auto square = [&] { return wd_tile_work_snapshot_damage_square(&snapshot, ids, 10, 13, &anchor, &side); };
    require(!square(), "clean region has no alternate");
    require(wd_tile_work_snapshot_add(&snapshot, 14, true, 2) && square() && anchor == 14 && side == 16, "one cell");
    require(wd_tile_work_snapshot_add(&snapshot, 0, true, 2) && square() && anchor == 0 && side == 32, "diagonal pair");
    require(wd_tile_work_snapshot_add(&snapshot, 2, true, 2) && square() && side == 64, "cross a 32-pixel boundary");
    require(wd_tile_work_snapshot_add(&snapshot, 4, true, 2) && !square(), "opposite halves require the parent");
    require(wd_tile_work_snapshot_damage_square(&snapshot, ids + 5, 5, 13, &anchor, &side) && anchor == 14 && side == 16,
            "ignore damage outside this candidate");
    require(!wd_tile_work_snapshot_damage_square(&snapshot, ids, 10, 0, &anchor, &side), "reject zero stride");
    const uint16_t missing[] = {0, 9};
    require(!wd_tile_work_snapshot_damage_square(&snapshot, missing, 2, 13, &anchor, &side), "missing cells cannot shrink coverage");
}

void test_lookup_and_selection() {
    wd_tile_work_snapshot snapshot{};
    require(wd_tile_work_snapshot_add(&snapshot, 17, false, 41), "add clean entry");
    require(wd_tile_work_snapshot_add(&snapshot, 18, true, 42), "add selected entry");

    bool     selected = false;
    uint64_t epoch    = 0;
    require(wd_tile_work_snapshot_lookup(&snapshot, 18, &selected, &epoch), "lookup selected entry");
    require(selected && epoch == 42, "selected entry retains state");
    require(!wd_tile_work_snapshot_lookup(&snapshot, 19, &selected, &epoch), "missing entry stays absent");

    const uint16_t child[] = {17, 18};
    require(wd_tile_work_snapshot_any_selected(&snapshot, child, 2), "child region sees selected tile");
    const uint16_t clean[] = {17};
    require(!wd_tile_work_snapshot_any_selected(&snapshot, clean, 1), "clean region stays clean");
}

void test_duplicate_updates_in_place() {
    wd_tile_work_snapshot snapshot{};
    require(wd_tile_work_snapshot_add(&snapshot, 9, false, 2), "add initial entry");
    require(wd_tile_work_snapshot_add(&snapshot, 9, true, 3), "update duplicate entry");
    require(snapshot.count == 1, "duplicate does not grow compact snapshot");

    bool     selected = false;
    uint64_t epoch    = 0;
    require(wd_tile_work_snapshot_lookup(&snapshot, 9, &selected, &epoch), "lookup updated entry");
    require(selected && epoch == 3, "duplicate updates selected flag and epoch");
}

void test_capacity_is_bounded() {
    wd_tile_work_snapshot snapshot{};
    for (uint16_t i = 0; i < WD_WIRE_TILE_MAX_BASE_TILES; ++i)
    {
        require(wd_tile_work_snapshot_add(&snapshot, i, (i % 3u) == 0u, (uint64_t)i + 1u), "fill compact snapshot");
    }
    require(snapshot.count == WD_WIRE_TILE_MAX_BASE_TILES, "snapshot reaches fixed wire-region capacity");
    require(!wd_tile_work_snapshot_add(&snapshot, WD_WIRE_TILE_MAX_BASE_TILES, true, 99), "snapshot rejects overflow");

    wd_tile_work_snapshot_reset(&snapshot);
    require(snapshot.count == 0, "reset makes snapshot reusable");
}

void test_unordered_regions() {
    wd_tile_work_snapshot snapshot{};
    require(wd_tile_work_snapshot_add(&snapshot, 30, false, 3), "add last tile");
    require(wd_tile_work_snapshot_add(&snapshot, 11, false, 1), "insert first tile");
    require(wd_tile_work_snapshot_add(&snapshot, 20, false, 2), "insert middle tile");
    require(wd_tile_work_snapshot_add(&snapshot, 20, true, 9), "update middle tile");
    require(snapshot.count == 3, "duplicate middle tile does not grow snapshot");

    uint64_t epochs[3]{};
    const uint16_t ids[] = {30, 11, 20};
    require(wd_tile_work_snapshot_copy_epochs(&snapshot, ids, 3, epochs), "copy reordered epochs");
    require(epochs[0] == 3 && epochs[1] == 1 && epochs[2] == 9, "epochs follow the caller's ID order");
    const uint16_t missing[] = {31, 20};
    require(!wd_tile_work_snapshot_copy_epochs(&snapshot, missing, 2, epochs), "missing epoch fails the region");
    require(wd_tile_work_snapshot_any_selected(&snapshot, missing, 2), "search resumes after a missing higher ID");
}

} // namespace

int main() {
    test_unordered_regions();
    test_damage_square();
    test_lookup_and_selection();
    test_duplicate_updates_in_place();
    test_capacity_is_bounded();
    return 0;
}
