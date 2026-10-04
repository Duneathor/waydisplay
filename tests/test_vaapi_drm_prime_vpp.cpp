#include "vaapi_drm_prime_test_common.hpp"
#include "vaapi_drm_prime_diagnostic_policy.hpp"

#include <cstdio>
#include <string>

using namespace waydisplay::test::vaapi_drm;

int main() {
#if !defined(__linux__)
    return 77;
#else
    DiagnosticProgress progress{};
    const uint32_t usages[] = {
        GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR,
        GBM_BO_USE_RENDERING,
    };

    for (unsigned index = 128; index < 192; ++index)
    {
        Node node;
        const std::string path = "/dev/dri/renderD" + std::to_string(index);
        if (!open_node(path, node))
            continue;
        progress.opened_vaapi = true;

        for (uint32_t usage : usages)
        {
            Buffer buffer;
            if (!create_buffer(node, usage, buffer))
                continue;
            progress.created_bo = true;
            print_buffer(node, buffer);

            ImportResult imported = import_any(node, buffer);
            if (imported.surface == VA_INVALID_SURFACE)
            {
                print_import_failure(imported);
                continue;
            }
            progress.imported = true;
            std::fprintf(stderr, "  import: method=%s success\n", imported.method);

            VppResult vpp{};
            const bool converted = run_vpp(node, imported.surface, vpp);
            (void)vaDestroySurfaces(node.display, &imported.surface, 1);
            if (converted)
            {
                progress.vpp_converted = true;
                std::fprintf(stderr, "PASS: imported RGB dma-buf -> NV12 VPP node=%s method=%s\n",
                             node.path.c_str(), imported.method);
                return 0;
            }
            print_vpp_failure(vpp);
        }
    }

    switch (classify_vpp_diagnostic(progress))
    {
    case DiagnosticOutcome::skip:
        if (!progress.opened_vaapi)
            std::fprintf(stderr, "SKIP: no DRM render node initialized as a VAAPI display\n");
        else
            std::fprintf(stderr, "SKIP: no single-plane GBM XRGB8888 dma-buf could be exported\n");
        return 77;
    case DiagnosticOutcome::fail:
        if (!progress.imported)
            std::fprintf(stderr, "FAIL: GBM dma-bufs were exported but neither PRIME_2 nor legacy PRIME import reached VPP\n");
        else
            std::fprintf(stderr, "FAIL: VAAPI dma-buf import succeeded, but RGB -> NV12 VPP failed on every candidate\n");
        return 1;
    case DiagnosticOutcome::pass:
        break;
    }

    std::fprintf(stderr, "FAIL: inconsistent DRM PRIME VPP diagnostic state\n");
    return 1;
#endif
}
