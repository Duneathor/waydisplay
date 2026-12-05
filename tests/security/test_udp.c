#include "../test_check.h"
#include "waydisplay/wd_config.h"
#include "wd_security_udp_internal.h"

#include <errno.h>
#include <string.h>

static void hex(const char* text, uint8_t* bytes, size_t length) {
    WD_TEST_CHECK(strlen(text) == length * 2u);
    for (size_t i = 0; i < length; ++i)
    {
        unsigned int value = 0;
        WD_TEST_CHECK(sscanf(text + 2u * i, "%2x", &value) == 1);
        bytes[i] = (uint8_t)value;
    }
}
static void zeros(const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        WD_TEST_CHECK(p[i] == 0);
}
static struct wd_security_udp* epoch(const struct wd_security_backend* backend, enum wd_security_udp_domain domain,
                                     enum wd_security_direction direction, enum wd_security_udp_operation op, uint32_t generation,
                                     uint64_t now) {
    uint8_t root[WD_SECURITY_SHA384_BYTES], sid[WD_SECURITY_SID_BYTES];
    for (size_t i = 0; i < sizeof(root); ++i)
        root[i] = (uint8_t)i;
    for (size_t i = 0; i < sizeof(sid); ++i)
        sid[i] = (uint8_t)(0xa0u + i);
    struct wd_security_udp_material m;
    WD_TEST_CHECK(!wd_security_kdf_udp(backend, root, sid, domain, direction, generation, &m));
    struct wd_security_udp* u = NULL;
    WD_TEST_CHECK(!wd_security_udp_epoch_new(&u, backend, NULL, &m, domain, direction, op, generation, now));
    wd_security_udp_material_clear(&m);
    return u;
}
static void vectors(const struct wd_security_backend* backend) {
    static const struct {
        enum wd_security_udp_domain domain;
        enum wd_security_direction  direction;
        enum wd_security_udp_class  cls;
        uint32_t                    epoch;
        const char*                 datagram;
    } cases[] = {
        {WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_MAIN_CHALLENGE, 0,
         "57440104000000000000000000000000189754032fc823dc8106b72a66d75a194abb2625e1c188bf2093af6840abf008"},
        {WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_CLIENT_TO_SERVER, WD_SECURITY_UDP_MAIN_RESPONSE, 0,
         "57440105000000000000000000000000ab6f1ce00f4712db858eede2c8dfe918a4ff7548a8943a5a1d86eefdc9ca75d4"},
        {WD_SECURITY_UDP_DOMAIN_MTU, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_MTU_CHALLENGE, 0,
         "57440106000000000000000000000000544de859c4f29892a3413c81d08dba15b93cecd553470977d16de9c9a386d635"},
        {WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_MAIN_CHALLENGE, 1,
         "574401040100000000000000000000001d5386efd284c56bc15276dc50167d585aa107aa10df22d496eadbfa45651cec"},
    };
    uint8_t token[WD_SECURITY_PATH_TOKEN_BYTES];
    for (size_t i = 0; i < sizeof(token); ++i)
        token[i] = (uint8_t)i;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        struct wd_security_udp*       tx = epoch(backend, cases[i].domain, cases[i].direction, WD_SECURITY_UDP_SEAL, cases[i].epoch, 100);
        struct wd_security_udp*       rx = epoch(backend, cases[i].domain, cases[i].direction, WD_SECURITY_UDP_OPEN, cases[i].epoch, 100);
        uint8_t                       wire[sizeof(token) + WD_SECURITY_UDP_OVERHEAD_BYTES], wanted[sizeof(wire)], out[sizeof(token)];
        size_t                        n = 0;
        struct wd_security_udp_packet packet;
        hex(cases[i].datagram, wanted, sizeof(wanted));
        WD_TEST_CHECK(!wd_security_udp_seal(tx, cases[i].cls, token, sizeof(token), wire, sizeof(wire), &n, 100));
        WD_TEST_CHECK(n == sizeof(wire) && !memcmp(wire, wanted, n));
        /* Test-only independent epoch for the same known-answer vector.
         * Splitting the body must not change GCM output or budget accounting. */
        struct wd_security_udp* split = epoch(backend, cases[i].domain, cases[i].direction, WD_SECURITY_UDP_SEAL, cases[i].epoch, 100);
        WD_TEST_CHECK(wd_security_udp_seal_parts(split, cases[i].cls, token, 5, wire + 1, 11, wire, sizeof(wire), &n, 100) == -EINVAL &&
                      !n);
        WD_TEST_CHECK(!wd_security_udp_seal_parts(split, cases[i].cls, token, 5, token + 5, 11, wire, sizeof(wire), &n, 100));
        WD_TEST_CHECK(n == sizeof(wire) && !memcmp(wire, wanted, n));
        struct wd_security_udp_usage split_usage;
        wd_security_udp_get_usage(split, &split_usage);
        WD_TEST_CHECK(split_usage.invocations == 1 && split_usage.bytes == 16 && split_usage.blocks == 3);
        wd_security_udp_destroy(split);
        /* Flip every byte independently; never publish plaintext from a failed open. */
        for (size_t j = 0; j < sizeof(wire); ++j)
        {
            memcpy(wire, wanted, sizeof(wire));
            wire[j] ^= 1u;
            memset(out, 0xa5, sizeof(out));
            int rc =
                wd_security_udp_open(rx, WD_SECURITY_UDP_CLASS_MASK(cases[i].cls), wire, sizeof(wire), out, sizeof(out), &n, &packet, 100);
            WD_TEST_CHECK(rc < 0 && n == 0 && packet.packet_class == 0);
            if (rc == -EBADMSG)
                zeros(out, sizeof(out));
        }
        /* Forged packets did not reserve a replay slot. */
        WD_TEST_CHECK(!wd_security_udp_open(rx, WD_SECURITY_UDP_CLASS_MASK(cases[i].cls), wanted, sizeof(wanted), out, sizeof(out), &n,
                                            &packet, 100));
        WD_TEST_CHECK(n == sizeof(token) && !memcmp(out, token, n) && packet.number == 0 && packet.epoch == cases[i].epoch);
        struct wd_security_udp_usage before, after;
        wd_security_udp_get_usage(rx, &before);
        WD_TEST_CHECK(wd_security_udp_open(rx, WD_SECURITY_UDP_CLASS_MASK(cases[i].cls), wanted, sizeof(wanted), out, sizeof(out), &n,
                                           &packet, 100) == -EALREADY &&
                      !n);
        wd_security_udp_get_usage(rx, &after);
        WD_TEST_CHECK(before.invocations == after.invocations && before.failed_opens == after.failed_opens);
        wd_security_udp_destroy(tx);
        wd_security_udp_destroy(rx);
    }
}
static void independent_packets(const struct wd_security_backend* backend) {
    struct wd_security_udp* tx =
        epoch(backend, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_SEAL, 0, 100);
    struct wd_security_udp* rx =
        epoch(backend, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_OPEN, 0, 100);
    uint8_t                       p[1400] = {0}, wires[5][sizeof(p) + WD_SECURITY_UDP_OVERHEAD_BYTES], out[sizeof(p)];
    size_t                        n;
    struct wd_security_udp_packet packet;
    struct wd_security_udp_usage  usage;
    const unsigned int allow = WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_TILE) | WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_THROUGHPUT);
    WD_TEST_CHECK(wd_security_udp_seal(tx, WD_SECURITY_UDP_TILE, p, sizeof(p), wires[0], sizeof(wires[0]) - 1u, &n, 100) == -ENOSPC &&
                  n == 0);
    WD_TEST_CHECK(wd_security_udp_seal(tx, WD_SECURITY_UDP_MTU, p, sizeof(p), wires[0], sizeof(wires[0]), &n, 100) == -EACCES);
    for (size_t i = 0; i < 5; ++i)
    {
        memcpy(wires[i] + WD_SECURITY_UDP_HEADER_WIRE_SIZE, p, sizeof(p));
        WD_TEST_CHECK(!wd_security_udp_seal(tx, i == 1 ? WD_SECURITY_UDP_THROUGHPUT : WD_SECURITY_UDP_TILE,
                                            wires[i] + WD_SECURITY_UDP_HEADER_WIRE_SIZE, sizeof(p), wires[i], sizeof(wires[i]), &n, 100));
        WD_TEST_CHECK(n == sizeof(wires[i]) && !wd_security_udp_peek(wires[i], n, &packet) && packet.number == i);
        if (i)
            WD_TEST_CHECK(memcmp(wires[i] + WD_SECURITY_UDP_HEADER_WIRE_SIZE, wires[i - 1] + WD_SECURITY_UDP_HEADER_WIRE_SIZE, sizeof(p)));
    }
    /* 1 and 3 cancelled/lost, 4 delivered before 2. No cipher resync. */
    const unsigned int order[] = {0, 4, 2};
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); ++i)
    {
        WD_TEST_CHECK(!wd_security_udp_open(rx, allow, wires[order[i]], sizeof(wires[0]), out, sizeof(out), &n, &packet, 101));
        WD_TEST_CHECK(n == sizeof(p) && packet.number == order[i]);
        zeros(out, n);
    }
    wd_security_udp_get_usage(tx, &usage);
    WD_TEST_CHECK(usage.invocations == 5 && usage.bytes == 5u * sizeof(p) && usage.blocks == 5u * (2u + (sizeof(p) + 15u) / 16u));
    wd_security_udp_get_usage(rx, &usage);
    WD_TEST_CHECK(usage.invocations == 3 && !usage.failed_opens);
    /* Cheap rejection does not consume an EVP invocation. */
    WD_TEST_CHECK(wd_security_udp_open(rx, WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_TILE), wires[1], sizeof(wires[1]), out, sizeof(out),
                                       &n, &packet, 101) == -EACCES);
    WD_TEST_CHECK(wd_security_udp_open(rx, allow, wires[1], sizeof(wires[1]), out, sizeof(out) - 1u, &n, &packet, 101) == -ENOSPC);
    WD_TEST_CHECK(wd_security_udp_open(rx, allow, wires[1], sizeof(wires[1]), wires[1] + 1, sizeof(p), &n, &packet, 101) == -EINVAL);
    wd_security_udp_get_usage(rx, &usage);
    WD_TEST_CHECK(usage.invocations == 3);
    /* Valid class substitution (same domain/direction) is covered by AAD. */
    wires[1][3] = WD_SECURITY_UDP_TILE;
    WD_TEST_CHECK(wd_security_udp_open(rx, allow, wires[1], sizeof(wires[1]), out, sizeof(out), &n, &packet, 101) == -EBADMSG && !n);
    zeros(out, sizeof(out));
    wires[1][3] = WD_SECURITY_UDP_THROUGHPUT;
    WD_TEST_CHECK(!wd_security_udp_open(rx, allow, wires[1], sizeof(wires[1]), wires[1] + WD_SECURITY_UDP_HEADER_WIRE_SIZE, sizeof(p), &n,
                                        &packet, 101));
    zeros(wires[1] + WD_SECURITY_UDP_HEADER_WIRE_SIZE, n);
    wd_security_udp_get_usage(rx, &usage);
    WD_TEST_CHECK(usage.invocations == 5 && usage.failed_opens == 1 && usage.bytes == 5u * sizeof(p));
    wires[3][10] = 0x40; /* 2^22 */
    WD_TEST_CHECK(wd_security_udp_peek(wires[3], sizeof(wires[3]), &packet) == -EPROTO);
    WD_TEST_CHECK(wd_security_udp_peek(wires[3], WD_SECURITY_UDP_OVERHEAD_BYTES, &packet) == -EPROTO);
    WD_TEST_CHECK(wd_security_udp_peek(wires[3], WD_SECURITY_UDP_DATAGRAM_WIRE_MAX + 1u, &packet) == -EPROTO);
    wd_security_udp_destroy(tx);
    wd_security_udp_destroy(rx);
}
static void max_datagram_and_age(const struct wd_security_backend* backend) {
    struct wd_security_udp* tx =
        epoch(backend, WD_SECURITY_UDP_DOMAIN_MTU, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_SEAL, 0, 100);
    struct wd_security_udp* rx =
        epoch(backend, WD_SECURITY_UDP_DOMAIN_MTU, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_OPEN, 0, 100);
    uint8_t* wire = malloc(WD_SECURITY_UDP_DATAGRAM_WIRE_MAX);
    WD_TEST_CHECK(wire);
    uint8_t* body = wire + WD_SECURITY_UDP_HEADER_WIRE_SIZE;
    memset(body, 0xff, WD_SECURITY_UDP_PLAINTEXT_WIRE_MAX);
    size_t                        n;
    struct wd_security_udp_packet packet;
    WD_TEST_CHECK(!wd_security_udp_seal(tx, WD_SECURITY_UDP_MTU, body, WD_SECURITY_UDP_PLAINTEXT_WIRE_MAX, wire,
                                        WD_SECURITY_UDP_DATAGRAM_WIRE_MAX, &n, 100));
    WD_TEST_CHECK(n == WD_SECURITY_UDP_DATAGRAM_WIRE_MAX);
    WD_TEST_CHECK(!wd_security_udp_open(rx, WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_MTU), wire, n, body,
                                        WD_SECURITY_UDP_PLAINTEXT_WIRE_MAX, &n, &packet, 100));
    WD_TEST_CHECK(n == WD_SECURITY_UDP_PLAINTEXT_WIRE_MAX);
    for (size_t i = 0; i < n; ++i)
        WD_TEST_CHECK(body[i] == 0xff);
    const uint64_t soft = 100u + (uint64_t)WD_SECURITY_UDP_REKEY_SOFT_AGE_SECONDS * 1000u;
    const uint64_t hard = 100u + (uint64_t)WD_SECURITY_UDP_REKEY_HARD_AGE_SECONDS * 1000u;
    WD_TEST_CHECK(wd_security_udp_budget(tx, soft - 1u) == WD_SECURITY_UDP_BUDGET_OK);
    WD_TEST_CHECK(wd_security_udp_budget(tx, soft) == WD_SECURITY_UDP_BUDGET_SOFT);
    WD_TEST_CHECK(wd_security_udp_budget(tx, hard) == WD_SECURITY_UDP_BUDGET_HARD);
    WD_TEST_CHECK(wd_security_udp_seal(tx, WD_SECURITY_UDP_MTU, body, 100, wire, WD_SECURITY_UDP_DATAGRAM_WIRE_MAX, &n, hard) ==
                  -EKEYEXPIRED);
    WD_TEST_CHECK(wd_security_udp_seal(tx, WD_SECURITY_UDP_MTU, body, 100, wire, WD_SECURITY_UDP_DATAGRAM_WIRE_MAX, &n, 100) == -EIO);
    free(wire);
    wd_security_udp_destroy(tx);
    wd_security_udp_destroy(rx);
}
static void budgets(const struct wd_security_backend* backend) {
    struct wd_security_udp_usage u = {.invocations = WD_SECURITY_UDP_REKEY_HARD_PACKETS - 1u};
    WD_TEST_CHECK(wd_security_udp_usage_fits(&u, 16));
    ++u.invocations;
    WD_TEST_CHECK(!wd_security_udp_usage_fits(&u, 16));
    u = (struct wd_security_udp_usage){.bytes = WD_SECURITY_UDP_REKEY_HARD_BYTES - 16u};
    WD_TEST_CHECK(wd_security_udp_usage_fits(&u, 16) && !wd_security_udp_usage_fits(&u, 17));
    u = (struct wd_security_udp_usage){.blocks = WD_SECURITY_UDP_REKEY_HARD_BLOCKS - 3u};
    WD_TEST_CHECK(wd_security_udp_usage_fits(&u, 16) && !wd_security_udp_usage_fits(&u, 17));
    u = (struct wd_security_udp_usage){.failed_opens = WD_SECURITY_UDP_REKEY_MAX_FAILED_OPENS};
    WD_TEST_CHECK(!wd_security_udp_usage_fits(&u, 16));
    struct wd_security_udp* rx =
        epoch(backend, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_OPEN, 0, 100);
    uint8_t                       wire[48], out[16];
    size_t                        n;
    struct wd_security_udp_packet packet;
    hex("57440104000000000000000000000000189754032fc823dc8106b72a66d75a194abb2625e1c188bf2093af6840abf008", wire, sizeof(wire));
    wire[47] ^= 1;
    for (uint64_t i = 0; i < WD_SECURITY_UDP_REKEY_MAX_FAILED_OPENS; ++i)
        WD_TEST_CHECK(wd_security_udp_open(rx, WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_MAIN_CHALLENGE), wire, sizeof(wire), out,
                                           sizeof(out), &n, &packet, 100) == -EBADMSG);
    wire[47] ^= 1;
    WD_TEST_CHECK(wd_security_udp_budget(rx, 100) == WD_SECURITY_UDP_BUDGET_HARD);
    WD_TEST_CHECK(wd_security_udp_open(rx, WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_MAIN_CHALLENGE), wire, sizeof(wire), out, sizeof(out),
                                       &n, &packet, 100) == -EKEYEXPIRED);
    wd_security_udp_get_usage(rx, &u);
    WD_TEST_CHECK(u.failed_opens == WD_SECURITY_UDP_REKEY_MAX_FAILED_OPENS && u.invocations == u.failed_opens);
    wd_security_udp_destroy(rx);
    /* Exercise the real send allocator at the soft threshold and hard cap.
     * Small challenge datagrams keep byte/block limits out of the way. */
    struct wd_security_udp* tx =
        epoch(backend, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_SEAL, 0, 100);
    uint8_t token[WD_SECURITY_PATH_TOKEN_BYTES] = {0};
    for (uint64_t i = 0; i < WD_SECURITY_UDP_REKEY_HARD_PACKETS; ++i)
    {
        WD_TEST_CHECK(!wd_security_udp_seal(tx, WD_SECURITY_UDP_MAIN_CHALLENGE, token, sizeof(token), wire, sizeof(wire), &n, 100));
        if (i + 1u == WD_SECURITY_UDP_REKEY_SOFT_PACKETS)
        {
            WD_TEST_CHECK(wd_security_udp_budget(tx, 100) == WD_SECURITY_UDP_BUDGET_SOFT);
        }
    }
    WD_TEST_CHECK(!wd_security_udp_peek(wire, n, &packet) && packet.number == WD_SECURITY_UDP_REKEY_HARD_PACKETS - 1u);
    WD_TEST_CHECK(wd_security_udp_budget(tx, 100) == WD_SECURITY_UDP_BUDGET_HARD);
    WD_TEST_CHECK(
        wd_security_udp_seal(tx, WD_SECURITY_UDP_MAIN_CHALLENGE, token, sizeof(token), wire, sizeof(wire), &n, 100) == -EKEYEXPIRED && !n);
    wd_security_udp_get_usage(tx, &u);
    WD_TEST_CHECK(u.invocations == WD_SECURITY_UDP_REKEY_HARD_PACKETS);
    wd_security_udp_destroy(tx);
}
static void replay(const struct wd_security_backend* backend) {
    struct wd_security_udp* tx =
        epoch(backend, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_SEAL, 0, 100);
    struct wd_security_udp* rx =
        epoch(backend, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_OPEN, 0, 100);
    const unsigned int            allow     = WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_MAIN_CHALLENGE);
    uint8_t                       token[16] = {0}, first[48], second[48], wire[48], out[16];
    size_t                        n;
    struct wd_security_udp_packet packet;
    struct wd_security_udp_usage  before, after;
    WD_TEST_CHECK(wd_security_udp_replay_capacity(tx) == 0);
    WD_TEST_CHECK(wd_security_udp_replay_grow(tx, UINT64_MAX) == -EINVAL);
    WD_TEST_CHECK(wd_security_udp_replay_capacity(rx) == WD_SECURITY_REPLAY_DEFAULT_PACKETS);
    WD_TEST_CHECK(!wd_security_udp_seal(tx, WD_SECURITY_UDP_MAIN_CHALLENGE, token, sizeof(token), first, sizeof(first), &n, 100));
    WD_TEST_CHECK(!wd_security_udp_seal(tx, WD_SECURITY_UDP_MAIN_CHALLENGE, token, sizeof(token), second, sizeof(second), &n, 100));
    WD_TEST_CHECK(!wd_security_udp_open(rx, allow, first, sizeof(first), out, sizeof(out), &n, &packet, 100));
    /* Forge a far-future but wire-admissible sequence. A failed tag cannot
     * advance the window, including on a previously initialized receiver. */
    memcpy(wire, second, sizeof(wire));
    wire[10] = 0x3f;
    WD_TEST_CHECK(wd_security_udp_open(rx, allow, wire, sizeof(wire), out, sizeof(out), &n, &packet, 100) == -EBADMSG && !n);
    zeros(out, sizeof(out));
    WD_TEST_CHECK(!wd_security_udp_open(rx, allow, second, sizeof(second), out, sizeof(out), &n, &packet, 100));
    for (size_t i = 2; i <= WD_SECURITY_REPLAY_DEFAULT_PACKETS + 1u; ++i)
        WD_TEST_CHECK(!wd_security_udp_seal(tx, WD_SECURITY_UDP_MAIN_CHALLENGE, token, sizeof(token), wire, sizeof(wire), &n, 100));
    WD_TEST_CHECK(!wd_security_udp_open(rx, allow, wire, sizeof(wire), out, sizeof(out), &n, &packet, 100));
    WD_TEST_CHECK(packet.number == WD_SECURITY_REPLAY_DEFAULT_PACKETS + 1u);
    wd_security_udp_get_usage(rx, &before);
    WD_TEST_CHECK(wd_security_udp_open(rx, allow, first, sizeof(first), out, sizeof(out), &n, &packet, 100) == -ERANGE && !n);
    WD_TEST_CHECK(!wd_security_udp_replay_grow(rx, UINT64_MAX));
    WD_TEST_CHECK(wd_security_udp_replay_capacity(rx) == WD_SECURITY_REPLAY_MAX_PACKETS);
    WD_TEST_CHECK(!wd_security_udp_replay_grow(rx, 0));
    WD_TEST_CHECK(wd_security_udp_replay_capacity(rx) == WD_SECURITY_REPLAY_MAX_PACKETS);
    WD_TEST_CHECK(wd_security_udp_open(rx, allow, second, sizeof(second), out, sizeof(out), &n, &packet, 100) == -ERANGE && !n);
    WD_TEST_CHECK(wd_security_udp_open(rx, allow, wire, sizeof(wire), out, sizeof(out), &n, &packet, 100) == -EALREADY && !n);
    wd_security_udp_get_usage(rx, &after);
    WD_TEST_CHECK(before.invocations == after.invocations && before.failed_opens == after.failed_opens);
    struct wd_security_udp_metrics metrics;
    wd_security_udp_get_metrics(rx, &metrics);
    WD_TEST_CHECK(metrics.packets == 3 && metrics.plaintext_bytes == 3u * sizeof(token) && metrics.wire_bytes == 3u * sizeof(wire));
    WD_TEST_CHECK(metrics.bad_tags == 1 && metrics.too_old_drops == 2 && metrics.duplicate_drops == 1);
    wd_security_udp_get_metrics(tx, &metrics);
    WD_TEST_CHECK(metrics.packets == WD_SECURITY_REPLAY_DEFAULT_PACKETS + 2u);
    wd_security_udp_destroy(tx);
    wd_security_udp_destroy(rx);
}
int main(void) {
    struct wd_security_backend* backend = NULL;
    WD_TEST_CHECK(wd_security_backend_create(&backend) == WD_SECURITY_BACKEND_OK);
    vectors(backend);
    independent_packets(backend);
    max_datagram_and_age(backend);
    replay(backend);
    budgets(backend);
    wd_security_backend_destroy(backend);
    return 0;
}
