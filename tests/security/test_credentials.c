#define _GNU_SOURCE
#include "test_temp.h"
#include "waydisplay/wd_security.h"
#include "wd_password_input.h"
#include "wd_security_credentials.h"
#include "wd_security_storage.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Independent libargon2 argon2id_hash_raw(3,32,4,"password",8,
 * "0123456789abcdef",16,...,32), Argon2 v1.3, no secret or AD. */
#define SALT   "MDEyMzQ1Njc4OWFiY2RlZg"
#define HASH   "bZslpK/t+pHLC4TfFirzMeIMiyNjHAO/7JJGrU2I8uE"
#define SUFFIX "$" SALT "$" HASH
#define VECTOR "$argon2id$v=19$m=32,t=3,p=4" SUFFIX

static void bad(const char* text) {
    struct wd_security_credential c;
    memset(&c, 0xaa, sizeof(c));
    WD_TEST_CHECK(wd_security_credential_parse((const unsigned char*)text, strlen(text), &c) < 0);
    const struct wd_security_credential zero = {0};
    WD_TEST_CHECK(memcmp(&c, &zero, sizeof(c)) == 0);
}

static void parser_tests(struct wd_security_backend* backend) {
    struct wd_security_credential c;
    WD_TEST_CHECK(wd_security_credential_parse((const unsigned char*)VECTOR, sizeof(VECTOR) - 1, &c) == 0);
    WD_TEST_CHECK(c.memory_kib == 32 && c.iterations == 3 && c.lanes == 4);
    WD_TEST_CHECK(wd_security_credential_verify(backend, &c, (const unsigned char*)"password", 8) == WD_SECURITY_PASSWORD_MATCH);
    WD_TEST_CHECK(wd_security_credential_verify(backend, &c, (const unsigned char*)"Password", 8) == WD_SECURITY_PASSWORD_MISMATCH);
    WD_TEST_CHECK(wd_security_credential_verify(backend, &c, (const unsigned char*)"pass\0word", 9) == WD_SECURITY_PASSWORD_ERROR);
    WD_TEST_CHECK(wd_security_credential_verify(backend, &c, (const unsigned char*)"", 0) == WD_SECURITY_PASSWORD_ERROR);
    c.memory_kib = UINT32_MAX;
    WD_TEST_CHECK(wd_security_credential_verify(backend, &c, (const unsigned char*)"password", 8) == WD_SECURITY_PASSWORD_ERROR);
    WD_TEST_CHECK(wd_security_credential_parse((const unsigned char*)VECTOR "\n", sizeof(VECTOR), &c) == 0);
    wd_security_credential_clear(&c);
    bad("");
    bad(VECTOR "\n\n");
    bad(VECTOR "\r\n");
    bad(VECTOR " ");
    bad(VECTOR "=");
    bad("$argon2i$v=19$m=32,t=3,p=4" SUFFIX);
    bad("$argon2id$v=16$m=32,t=3,p=4" SUFFIX);
    bad("$argon2id$v=19$m=032,t=3,p=4" SUFFIX);
    bad("$argon2id$v=19$m=0,t=3,p=4" SUFFIX);
    bad("$argon2id$v=19$m=31,t=3,p=4" SUFFIX);
    bad("$argon2id$v=19$m=262145,t=3,p=4" SUFFIX);
    bad("$argon2id$v=19$m=42949672960,t=3,p=4" SUFFIX);
    bad("$argon2id$v=19$m=32,t=11,p=4" SUFFIX);
    bad("$argon2id$v=19$m=256,t=3,p=17" SUFFIX);
    bad("$argon2id$v=19$m=32,t=0,p=4" SUFFIX);
    bad("$argon2id$v=19$m=32,t=3,p=0" SUFFIX);
    bad("$argon2id$v=19$m=32,p=4,t=3" SUFFIX);
    bad("$argon2id$v=19$m=32,t=3,p=4$MDEyMzQ1Njc4OWFiY2RlZh$" HASH);
    bad("$argon2id$v=19$m=32,t=3,p=4$" SALT "$bZslpK/t+pHLC4TfFirzMeIMiyNjHAO/7JJGrU2I8uF");
    bad("$argon2id$v=19$m=32,t=3,p=4$" SALT "=$" HASH);
    unsigned char embedded[] = VECTOR;
    embedded[10]             = 0;
    WD_TEST_CHECK(wd_security_credential_parse(embedded, sizeof(embedded) - 1, &c) < 0);
}

static void storage_tests(struct wd_security_backend* backend) {
    char path[PATH_MAX];
    wd_test_security_temp(path, sizeof(path), "wd-credentials");
    int root = wd_security_storage_open_path(path, 0);
    WD_TEST_CHECK(root >= 0);
    struct wd_security_credential first, second;
    WD_TEST_CHECK(wd_security_credential_load(root, &first) < 0 && errno == ENOENT);
    const unsigned char password[]    = " password with spaces \xc3\xa9 ";
    const unsigned char replacement[] = "replacement";
    WD_TEST_CHECK(wd_security_credential_set(backend, root, password, sizeof(password) - 1) == 0);
    WD_TEST_CHECK(wd_security_credential_load(root, &first) == 0);
    WD_TEST_CHECK(first.memory_kib == WD_SECURITY_ARGON2_MEMORY_KIB && first.iterations == WD_SECURITY_ARGON2_ITERATIONS &&
                  first.lanes == WD_SECURITY_ARGON2_PARALLELISM);
    WD_TEST_CHECK(wd_security_credential_verify(backend, &first, password, sizeof(password) - 1) == WD_SECURITY_PASSWORD_MATCH);
    WD_TEST_CHECK(wd_security_credential_set(backend, root, password, sizeof(password) - 1) == 0);
    WD_TEST_CHECK(wd_security_credential_load(root, &second) == 0);
    WD_TEST_CHECK(memcmp(first.salt, second.salt, sizeof(first.salt)) != 0);
    WD_TEST_CHECK(memcmp(first.digest, second.digest, sizeof(first.digest)) != 0);
    WD_TEST_CHECK(wd_security_credential_set(backend, root, replacement, sizeof(replacement) - 1) == 0);
    WD_TEST_CHECK(wd_security_credential_load(root, &second) == 0);
    WD_TEST_CHECK(wd_security_credential_verify(backend, &second, password, sizeof(password) - 1) == WD_SECURITY_PASSWORD_MISMATCH);
    WD_TEST_CHECK(wd_security_credential_verify(backend, &second, replacement, sizeof(replacement) - 1) == WD_SECURITY_PASSWORD_MATCH);
    WD_TEST_CHECK(fchmodat(root, "credentials.conf", 0644, 0) == 0);
    WD_TEST_CHECK(wd_security_credential_set(backend, root, password, sizeof(password) - 1) < 0);
    WD_TEST_CHECK(fchmodat(root, "credentials.conf", 0600, 0) == 0);
    WD_TEST_CHECK(linkat(root, "credentials.conf", root, "hard", 0) == 0);
    WD_TEST_CHECK(wd_security_credential_load(root, &first) < 0);
    WD_TEST_CHECK(unlinkat(root, "hard", 0) == 0);
    WD_TEST_CHECK(renameat(root, "credentials.conf", root, "saved") == 0);
    WD_TEST_CHECK(symlinkat("saved", root, "credentials.conf") == 0);
    WD_TEST_CHECK(wd_security_credential_set(backend, root, password, sizeof(password) - 1) < 0);
    WD_TEST_CHECK(unlinkat(root, "credentials.conf", 0) == 0);
    WD_TEST_CHECK(wd_security_storage_write(root, "credentials.conf", "bad", 3, 0) == 0);
    WD_TEST_CHECK(wd_security_credential_set(backend, root, password, sizeof(password) - 1) < 0);
    unsigned char text[4];
    size_t        length = 0;
    WD_TEST_CHECK(wd_security_storage_read(root, "credentials.conf", text, sizeof(text), &length) == 0 && length == 3 &&
                  !memcmp(text, "bad", 3));
    WD_TEST_CHECK(unlinkat(root, "credentials.conf", 0) == 0);
    WD_TEST_CHECK(unlinkat(root, "saved", 0) == 0);
    wd_security_credential_clear(&first);
    wd_security_credential_clear(&second);
    close(root);
    WD_TEST_CHECK(rmdir(path) == 0);
}

static void input_case(const unsigned char* bytes, size_t count, int valid) {
    int fds[2];
    WD_TEST_CHECK(pipe(fds) == 0);
    WD_TEST_CHECK(write(fds[1], bytes, count) == (ssize_t)count);
    close(fds[1]);
    unsigned char out[WD_SECURITY_PASSWORD_MAX_BYTES + 1u];
    size_t        length = 0;
    WD_TEST_CHECK((wd_password_input(fds[0], out, &length) == 0) == valid);
    if (valid)
        WD_TEST_CHECK(length == count && !memcmp(out, bytes, count));
    else
    {
        unsigned char zero[sizeof(out)] = {0};
        WD_TEST_CHECK(length == 0 && !memcmp(out, zero, sizeof(out)));
    }
    OPENSSL_cleanse(out, sizeof(out));
    close(fds[0]);
}

int main(void) {
    struct wd_security_backend* backend = NULL;
    WD_TEST_CHECK(wd_security_backend_create(&backend) == WD_SECURITY_BACKEND_OK);
    parser_tests(backend);
    storage_tests(backend);
    input_case((const unsigned char*)"  line\n", 7, 1);
    input_case((const unsigned char*)"", 0, 0);
    input_case((const unsigned char*)"a\0b", 3, 0);
    unsigned char large[WD_SECURITY_PASSWORD_MAX_BYTES + 1u];
    memset(large, 'x', sizeof(large));
    input_case(large, sizeof(large) - 1, 1);
    input_case(large, sizeof(large), 0);
    wd_security_backend_destroy(backend);
    return 0;
}
