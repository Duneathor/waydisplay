#define _GNU_SOURCE
#include "test_temp.h"
#include "waydisplay/wd_security.h"
#include "wd_security_credentials.h"
#include "wd_security_lite.h"
#include "wd_security_identity.h"
#include <fcntl.h>
#include "wd_security_storage.h"

#include <sys/socket.h>
#include <unistd.h>

static int provide(void* context, unsigned char* out, size_t capacity, size_t* length) {
    *length = strlen(context);
    WD_TEST_CHECK(*length <= capacity);
    memcpy(out, context, *length);
    return 0;
}

static void exchange(struct wd_security_lite* server, struct wd_security_lite* client, uint16_t client_type, bool valid) {
    int sockets[2];
    WD_TEST_CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
    const struct wd_input_channel_hello_payload hello = {.session_id = 3, .connection_token = 1234};
    struct wd_lite_exchange s = {0}, c = {0};
    WD_TEST_CHECK(wd_lite_step(server, &s, sockets[0], WD_MSG_INPUT_CHANNEL_HELLO, &hello, sizeof(hello)) == 0);
    WD_TEST_CHECK(wd_lite_step(client, &c, sockets[1], client_type, &hello, sizeof(hello)) == 0);
    WD_TEST_CHECK(wd_lite_step(server, &s, sockets[0], WD_MSG_INPUT_CHANNEL_HELLO, &hello, sizeof(hello)) == (valid ? 1 : -1));
    if (!valid)
        shutdown(sockets[0], SHUT_WR);
    WD_TEST_CHECK(wd_lite_step(client, &c, sockets[1], client_type, &hello, sizeof(hello)) == (valid ? 1 : -1));
    close(sockets[0]);
    close(sockets[1]);
    if (!valid)
        return;

    // Replay a previously accepted response in fragments against a fresh challenge.
    WD_TEST_CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
    struct wd_lite_exchange retry = {0};
    WD_TEST_CHECK(wd_lite_step(server, &retry, sockets[0], client_type, &hello, sizeof(hello)) == 0);
    WD_TEST_CHECK(memcmp(retry.challenge, s.challenge, sizeof(s.challenge)) != 0);
    WD_TEST_CHECK(write(sockets[1], c.response, 1) == 1);
    WD_TEST_CHECK(wd_lite_step(server, &retry, sockets[0], client_type, &hello, sizeof(hello)) == 0);
    WD_TEST_CHECK(write(sockets[1], c.response + 1, sizeof(c.response) - 1) == (ssize_t)sizeof(c.response) - 1);
    WD_TEST_CHECK(wd_lite_step(server, &retry, sockets[0], client_type, &hello, sizeof(hello)) == -1);
    close(sockets[0]);
    close(sockets[1]);

    // A replayed server confirmation cannot answer a new client nonce.
    WD_TEST_CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
    struct wd_lite_exchange fresh = {0};
    WD_TEST_CHECK(write(sockets[0], s.challenge, sizeof(s.challenge)) == sizeof(s.challenge));
    WD_TEST_CHECK(write(sockets[0], s.confirmation, sizeof(s.confirmation)) == sizeof(s.confirmation));
    WD_TEST_CHECK(wd_lite_step(client, &fresh, sockets[1], client_type, &hello, sizeof(hello)) == -1);
    close(sockets[0]);
    close(sockets[1]);
}

int main(void) {
    char path[PATH_MAX];
    wd_test_security_temp(path, sizeof(path), "wd-lite");
    WD_TEST_CHECK(setenv("XDG_CONFIG_HOME", path, 1) == 0);
    WD_TEST_CHECK(!wd_lite_server_create());
    int root = wd_security_storage_open(1);
    WD_TEST_CHECK(root >= 0);
    struct wd_security_backend* backend = NULL;
    WD_TEST_CHECK(wd_security_backend_create(&backend) == WD_SECURITY_BACKEND_OK);
    char password[] = "temporary test password";
    char wrong[] = "wrong";
    WD_TEST_CHECK(wd_security_credential_set(backend, root, (const unsigned char*)password, strlen(password)) == 0);
    struct wd_security_lite* server = wd_lite_server_create();
    struct wd_security_lite* client = wd_lite_client_create(provide, password);
    struct wd_security_lite* other = wd_lite_client_create(provide, wrong);
    WD_TEST_CHECK(server && client && other);
    exchange(server, other, WD_MSG_INPUT_CHANNEL_HELLO, false);
    exchange(server, client, WD_MSG_INPUT_CHANNEL_HELLO, true);
    exchange(server, client, WD_MSG_SELECTION_CHANNEL_HELLO, false);
    /* Reuse the same verifier after encrypted setup. Exercise the full-mode
     * password check and a fresh lite login without writing the password again. */
    WD_TEST_CHECK(wd_security_identity_init(root) == 0);
    struct wd_security_credential credential = {0};
    WD_TEST_CHECK(wd_security_credential_load(root, &credential) == 0);
    WD_TEST_CHECK(wd_security_credential_verify(backend, &credential, (const unsigned char*)password, strlen(password)) ==
                  WD_SECURITY_PASSWORD_MATCH);
    wd_security_credential_clear(&credential);
    wd_lite_destroy(server);
    wd_lite_destroy(client);
    server = wd_lite_server_create();
    client = wd_lite_client_create(provide, password);
    WD_TEST_CHECK(server && client);
    exchange(server, client, WD_MSG_INPUT_CHANNEL_HELLO, true);
    WD_TEST_CHECK(unlinkat(root, "identity/server-key.pem", 0) == 0);
    WD_TEST_CHECK(unlinkat(root, "identity/server-cert.pem", 0) == 0);
    WD_TEST_CHECK(unlinkat(root, "identity", AT_REMOVEDIR) == 0);
    wd_lite_destroy(other);
    wd_lite_destroy(client);
    wd_lite_destroy(server);
    wd_security_backend_destroy(backend);
    WD_TEST_CHECK(unlinkat(root, "credentials.conf", 0) == 0);
    close(root);
    WD_TEST_CHECK(chdir(path) == 0 && rmdir("waydisplay/security") == 0 && rmdir("waydisplay") == 0);
    WD_TEST_CHECK(chdir("/") == 0 && rmdir(path) == 0);
    return 0;
}
