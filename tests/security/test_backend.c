#include "../test_check.h"
#include "waydisplay/wd_protocol.h"
#include "waydisplay/wd_security.h"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <stddef.h>

int main(void) {
    struct wd_security_backend* first  = NULL;
    struct wd_security_backend* second = NULL;
    WD_TEST_CHECK(wd_security_backend_create(NULL) == WD_SECURITY_BACKEND_INVALID_ARGUMENT);
    wd_security_backend_destroy(NULL);

    enum wd_security_backend_result result = wd_security_backend_create(&first);
    if (result != WD_SECURITY_BACKEND_OK)
    {
        fprintf(stderr, "%s\n", wd_security_backend_result_string(result));
        ERR_print_errors_fp(stderr);
    }
    WD_TEST_CHECK(result == WD_SECURITY_BACKEND_OK && first != NULL);
    WD_TEST_CHECK(wd_security_backend_create(&second) == WD_SECURITY_BACKEND_OK && second != NULL);
    WD_TEST_CHECK(first != second);
    wd_security_backend_destroy(first);
    wd_security_backend_destroy(second);

    /* Test process only: forbid every actual provider. Backend creation must
     * fail, not override the policy or return a partially initialized object. */
    first = NULL;
    WD_TEST_CHECK(EVP_set_default_properties(NULL, "provider=waydisplay_missing") == 1);
    WD_TEST_CHECK(wd_security_backend_create(&first) == WD_SECURITY_BACKEND_ALGORITHM_UNAVAILABLE);
    WD_TEST_CHECK(first == NULL);
    WD_TEST_CHECK(EVP_CIPHER_fetch(NULL, "AES-256-GCM", NULL) == NULL);
    ERR_clear_error();
    WD_TEST_CHECK(EVP_set_default_properties(NULL, "") == 1);
    WD_TEST_CHECK(wd_security_backend_create(&first) == WD_SECURITY_BACKEND_OK && first != NULL);
    wd_security_backend_destroy(first);
    return 0;
}
