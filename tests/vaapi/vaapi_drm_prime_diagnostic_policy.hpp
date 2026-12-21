#pragma once

namespace waydisplay::test::vaapi_drm {

enum class DiagnosticOutcome {
    skip,
    fail,
    pass,
};

struct DiagnosticProgress {
    bool opened_vaapi  = false;
    bool created_bo    = false;
    bool imported      = false;
    bool vpp_converted = false;
};

constexpr DiagnosticOutcome classify_import_diagnostic(const DiagnosticProgress& progress) {
    if (!progress.opened_vaapi || !progress.created_bo)
        return DiagnosticOutcome::skip;
    return progress.imported ? DiagnosticOutcome::pass : DiagnosticOutcome::fail;
}

constexpr DiagnosticOutcome classify_vpp_diagnostic(const DiagnosticProgress& progress) {
    if (!progress.opened_vaapi || !progress.created_bo)
        return DiagnosticOutcome::skip;
    if (!progress.imported)
        return DiagnosticOutcome::fail;
    return progress.vpp_converted ? DiagnosticOutcome::pass : DiagnosticOutcome::fail;
}

} // namespace waydisplay::test::vaapi_drm
