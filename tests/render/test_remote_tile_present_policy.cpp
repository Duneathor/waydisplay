#include "tile_render_policy.hpp"

#include <stdio.h>

using namespace waydisplay;
#define CHECK(x)                                                                                                                           \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(x))                                                                                                                          \
        {                                                                                                                                  \
            fprintf(stderr, "FAIL:%d: %s\n", __LINE__, #x);                                                                                \
            return 1;                                                                                                                      \
        }                                                                                                                                  \
    } while (0)

int main() {
    CHECK(client_interactive_wait_ns(100, 0, 109, 20, false, true) == 1);
    CHECK(client_interactive_wait_ns(100, 0, 110, 20, false, true) == 0);
    CHECK(client_interactive_wait_ns(100, 0, 110, 20, false, false) == 10);
    CHECK(client_charge_present(100, 110, 20, true) == 120);
    CHECK(client_interactive_wait_ns(120, 0, 120, 20, false, true) == 10);
    CHECK(client_interactive_wait_ns(120, 110, 120, 20, true, true) == 10);
    CHECK(client_charge_present(100, 180, 20, true) == 180);
    CHECK(client_charge_present(100, 122, 20, false) == 120);
    CHECK(client_charge_present(120, 142, 20, false) == 140);
    CHECK(client_charge_present(100, 131, 20, false) == 131);
    CHECK(client_charge_present(100, 110, 20, false) == 110);
    CHECK(client_charge_present(0, 25, 20, false) == 25);
    CHECK(client_frame_wait_ns(0, 50, 16) == 0);
    CHECK(client_frame_wait_ns(100, 110, 16) == 6);
    CHECK(client_frame_wait_ns(100, 116, 16) == 0);
    CHECK(client_frame_wait_ns(100, 150, 16) == 0);
    CHECK(client_frame_wait_ns(150, 151, 16) == 15);
    CHECK(client_frame_wait_ns(150, 140, 16) == 16);
    CHECK(client_remote_frame_wait_ns(100, 0, 101, 16, false) == 15);
    CHECK(client_remote_frame_wait_ns(100, 0, 101, 16, true) == 0);
    CHECK(client_remote_frame_wait_ns(101, 101, 102, 16, true) == 15);
    CHECK(client_remote_frame_wait_ns(110, 101, 117, 16, true) == 0);
    CHECK(client_remote_frame_wait_ns(110, 101, 117, 16, false) == 9);

    CHECK(client_present_wait_ms(0, 8, false) == 0);
    CHECK(client_present_wait_ms(1, 8, false) == 1);
    CHECK(client_present_wait_ms(2000000, 8, false) == 2);
    CHECK(client_present_wait_ms(2000001, 8, false) == 3);
    CHECK(client_present_wait_ms(16666666, 8, false) == 8);
    CHECK(client_present_wait_ms(0, 8, true) == 1);

    ClientTileWakeBatch wakes(50);
    CHECK(!wakes.take());
    wakes.request(10);
    CHECK(wakes.take()); // One packet, no waiting for another.
    CHECK(!wakes.take());
    wakes.request(100);
    wakes.request(149);
    CHECK(!wakes.take_if_due(149));
    CHECK(wakes.take_if_due(150)); // New work must not push the deadline out.
    CHECK(!wakes.take());
    CHECK(!wakes.take_if_due(151));
    wakes.request(155); // Renderer drained the queue mid-burst.
    CHECK(!wakes.take_if_due(156));
    CHECK(wakes.take());
    CHECK(!wakes.take());

    CHECK(client_tile_burst_wait_ns(1, 100, 100, 10, false) == 0);
    CHECK(client_tile_burst_wait_ns(2, 100, 101, 10, false) == 9);
    CHECK(client_tile_burst_wait_ns(90, 100, 109, 10, false) == 1);
    CHECK(client_tile_burst_wait_ns(90, 100, 110, 10, false) == 0);
    CHECK(client_tile_burst_wait_ns(90, 100, 120, 10, false) == 0);
    CHECK(client_tile_burst_wait_ns(2, 100, 101, 10, true) == 0);
    CHECK(client_tile_burst_wait_ns(2, 0, 101, 10, false) == 0);
    CHECK(client_tile_burst_wait_ns(2, 102, 101, 10, false) == 0);

    ClientRemoteTilePresentDecision decision = client_remote_tile_present_decide(false, false, false, false, 0);
    CHECK(!decision.remote_frame_dirty);
    CHECK(!decision.count_empty_remote_wakeup);

    decision = client_remote_tile_present_decide(true, false, false, false, 2);
    CHECK(decision.remote_frame_dirty);
    CHECK(!decision.count_empty_remote_wakeup);

    decision = client_remote_tile_present_decide(true, false, true, false, 0);
    CHECK(decision.remote_frame_dirty);
    CHECK(!decision.count_empty_remote_wakeup);

    decision = client_remote_tile_present_decide(true, false, false, true, 0);
    CHECK(decision.remote_frame_dirty);
    CHECK(!decision.count_empty_remote_wakeup);

    decision = client_remote_tile_present_decide(true, false, false, false, 0);
    CHECK(!decision.remote_frame_dirty);
    CHECK(decision.count_empty_remote_wakeup);

    puts("remote tile present policy: PASS");
    return 0;
}
