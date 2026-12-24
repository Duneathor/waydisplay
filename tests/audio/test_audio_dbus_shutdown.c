#include "../test_check.h"
#include "wd_audio_capture.h"

#include <dbus/dbus.h>

static void discard_audio(void* userdata, const float* samples, uint32_t frames, uint8_t channels,
                          const struct wd_audio_capture_timing* timing) {
    (void)userdata;
    (void)samples;
    (void)frames;
    (void)channels;
    (void)timing;
}

int main(void) {
    /* Simulate a different library holding a connection until process exit.
     * CTest supplies a private session bus and a missing PipeWire remote. */
    DBusConnection* connection = dbus_bus_get_private(DBUS_BUS_SESSION, NULL);
    WD_TEST_CHECK(connection != NULL);
    struct wd_audio_capture* capture = NULL;
    WD_TEST_CHECK(!wd_audio_capture_create(&capture, 2, discard_audio, NULL));
    WD_TEST_CHECK(capture == NULL);
    wd_audio_capture_shutdown_process();

    WD_TEST_CHECK(dbus_connection_get_is_connected(connection));
    dbus_connection_close(connection);
    dbus_connection_unref(connection);
    return 0;
}
