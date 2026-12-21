#include "../test_check.h"
#include "vaapi_drm_prime_diagnostic_policy.hpp"

using namespace waydisplay::test::vaapi_drm;

int main() {
    DiagnosticProgress progress{};

    WD_TEST_CHECK(classify_import_diagnostic(progress) == DiagnosticOutcome::skip);
    WD_TEST_CHECK(classify_vpp_diagnostic(progress) == DiagnosticOutcome::skip);

    progress.opened_vaapi = true;
    WD_TEST_CHECK(classify_import_diagnostic(progress) == DiagnosticOutcome::skip);
    WD_TEST_CHECK(classify_vpp_diagnostic(progress) == DiagnosticOutcome::skip);

    progress.created_bo = true;
    WD_TEST_CHECK(classify_import_diagnostic(progress) == DiagnosticOutcome::fail);
    WD_TEST_CHECK(classify_vpp_diagnostic(progress) == DiagnosticOutcome::fail);

    progress.imported = true;
    WD_TEST_CHECK(classify_import_diagnostic(progress) == DiagnosticOutcome::pass);
    WD_TEST_CHECK(classify_vpp_diagnostic(progress) == DiagnosticOutcome::fail);

    progress.vpp_converted = true;
    WD_TEST_CHECK(classify_vpp_diagnostic(progress) == DiagnosticOutcome::pass);

    return 0;
}
