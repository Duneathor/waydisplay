#include "selection_sync.hpp"
#include "waydisplay/wd_protocol.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>

#define CHECK(expr)                                                                                                                        \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(expr))                                                                                                                       \
        {                                                                                                                                  \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #expr);                                                \
            std::exit(1);                                                                                                                  \
        }                                                                                                                                  \
    } while (0)

namespace {

using waydisplay::ClientSelectionKind;
using waydisplay::ClientSelectionSyncState;

struct RemoteUpdate {
    size_t              client = 0;
    ClientSelectionKind kind   = ClientSelectionKind::Clipboard;
    std::string         text;
};

struct HostUpdate {
    size_t              origin = 0;
    ClientSelectionKind kind   = ClientSelectionKind::Clipboard;
    std::string         text;
};

struct Topology {
    std::array<ClientSelectionSyncState, 2> clients;
    std::array<std::string, 2>              server_clipboards;
    std::array<std::string, 2>              server_primaries;
    std::string                             host_clipboard;
    std::string                             host_primary;
    std::deque<RemoteUpdate>                remote_updates;
    std::deque<HostUpdate>                  host_updates;
    std::array<uint32_t, 2>                 clipboard_tx{};
    std::array<uint32_t, 2>                 primary_tx{};
    uint32_t                                host_apply_count = 0;

    std::string& server_value(size_t client, ClientSelectionKind kind) {
        return kind == ClientSelectionKind::Primary ? server_primaries[client] : server_clipboards[client];
    }

    std::string& host_value(ClientSelectionKind kind) {
        return kind == ClientSelectionKind::Primary ? host_primary : host_clipboard;
    }

    uint32_t& tx_count(size_t client, ClientSelectionKind kind) {
        return kind == ClientSelectionKind::Primary ? primary_tx[client] : clipboard_tx[client];
    }

    void queue_server_update(size_t client, ClientSelectionKind kind, std::string text) {
        server_value(client, kind) = text;
        remote_updates.push_back(RemoteUpdate{client, kind, std::move(text)});
    }

    void apply_remote(const RemoteUpdate& update) {
        ClientSelectionSyncState& sync = clients[update.client];
        if (!waydisplay::client_selection_sync_should_apply(sync, update.kind, update.text))
        {
            return;
        }

        waydisplay::client_selection_sync_note_applied(sync, update.kind, update.text);
        host_value(update.kind) = update.text;
        host_apply_count++;
        host_updates.push_back(HostUpdate{update.client, update.kind, update.text});
    }

    void observe_host(const HostUpdate& update) {
        for (size_t client = 0; client < clients.size(); ++client)
        {
            ClientSelectionSyncState& sync = clients[client];
            if (!waydisplay::client_selection_sync_should_send(sync, update.kind, update.text, false))
            {
                continue;
            }

            waydisplay::client_selection_sync_note_sent(sync, update.kind, update.text);
            server_value(client, update.kind) = update.text;
            tx_count(client, update.kind)++;
            /* Model the remote server publishing the value it just accepted.
             * This is the echo that must converge instead of bouncing between
             * the two clients sharing one host clipboard. */
            remote_updates.push_back(RemoteUpdate{client, update.kind, update.text});
        }
    }

    void drain(size_t max_steps = 64) {
        size_t steps = 0;
        while ((!remote_updates.empty() || !host_updates.empty()) && steps++ < max_steps)
        {
            if (!remote_updates.empty())
            {
                RemoteUpdate update = std::move(remote_updates.front());
                remote_updates.pop_front();
                apply_remote(update);
            }
            else
            {
                HostUpdate update = std::move(host_updates.front());
                host_updates.pop_front();
                observe_host(update);
            }
        }
        CHECK(remote_updates.empty());
        CHECK(host_updates.empty());
    }
};

void test_server_a_update_converges_through_shared_host() {
    Topology topology;
    topology.queue_server_update(0, ClientSelectionKind::Clipboard, "from-server-a");
    topology.drain();

    CHECK(topology.host_clipboard == "from-server-a");
    CHECK(topology.server_clipboards[0] == "from-server-a");
    CHECK(topology.server_clipboards[1] == "from-server-a");
    CHECK(topology.clipboard_tx[0] == 0);
    CHECK(topology.clipboard_tx[1] == 1);
    CHECK(topology.host_apply_count == 1);
}

void test_bidirectional_updates_do_not_bounce() {
    Topology topology;
    topology.queue_server_update(0, ClientSelectionKind::Clipboard, "a1");
    topology.drain();
    topology.queue_server_update(1, ClientSelectionKind::Clipboard, "b1");
    topology.drain();

    CHECK(topology.host_clipboard == "b1");
    CHECK(topology.server_clipboards[0] == "b1");
    CHECK(topology.server_clipboards[1] == "b1");
    CHECK(topology.clipboard_tx[0] == 1);
    CHECK(topology.clipboard_tx[1] == 1);
}

void test_rapid_conflicting_updates_converge() {
    Topology topology;
    topology.queue_server_update(0, ClientSelectionKind::Clipboard, "a-first");
    topology.queue_server_update(1, ClientSelectionKind::Clipboard, "b-second");
    topology.drain();

    CHECK(topology.server_clipboards[0] == topology.host_clipboard);
    CHECK(topology.server_clipboards[1] == topology.host_clipboard);
    CHECK(topology.clipboard_tx[0] <= 2);
    CHECK(topology.clipboard_tx[1] <= 2);
}

void test_primary_is_independent() {
    Topology topology;
    topology.queue_server_update(0, ClientSelectionKind::Clipboard, "clipboard");
    topology.queue_server_update(1, ClientSelectionKind::Primary, "primary");
    topology.drain();

    CHECK(topology.host_clipboard == "clipboard");
    CHECK(topology.host_primary == "primary");
    CHECK(topology.server_clipboards[0] == "clipboard");
    CHECK(topology.server_clipboards[1] == "clipboard");
    CHECK(topology.server_primaries[0] == "primary");
    CHECK(topology.server_primaries[1] == "primary");
}

void test_maximum_selection_does_not_amplify() {
    Topology    topology;
    std::string maximum(WD_SELECTION_MAX_TEXT_BYTES, 'x');
    topology.queue_server_update(0, ClientSelectionKind::Clipboard, maximum);
    topology.drain();

    CHECK(topology.host_clipboard.size() == WD_SELECTION_MAX_TEXT_BYTES);
    CHECK(topology.server_clipboards[1] == maximum);
    CHECK(topology.clipboard_tx[0] == 0);
    CHECK(topology.clipboard_tx[1] == 1);
}

} // namespace

int main() {
    test_server_a_update_converges_through_shared_host();
    test_bidirectional_updates_do_not_bounce();
    test_rapid_conflicting_updates_converge();
    test_primary_is_independent();
    test_maximum_selection_does_not_amplify();
    return 0;
}
