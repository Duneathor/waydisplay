#include "wd_server_internal.h"

#include <drm_fourcc.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/render/gles2.h>
#include <wlr/render/pixman.h>
#include <wlr/render/vulkan.h>

const char* wd_wlroots_renderer_name(struct wlr_renderer* renderer) {
    if (!renderer)
    {
        return "none";
    }
    if (wlr_renderer_is_vk(renderer))
    {
        return "vulkan";
    }
    if (wlr_renderer_is_gles2(renderer))
    {
        return "gles2";
    }
    if (wlr_renderer_is_pixman(renderer))
    {
        return "pixman";
    }
    return "unknown";
}

static void output_handle_frame(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_server* server = wl_container_of(listener, server, output_frame);

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);

    if (server->scene_output)
    {
        wlr_scene_output_send_frame_done(server->scene_output, &ts);
    }
}

static void output_handle_destroy(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_server* server = wl_container_of(listener, server, output_destroy);

    server->output       = NULL;
    server->scene_output = NULL;
}

static bool prepare_headless_output(struct wd_server* server);

static bool try_renderer(struct wd_server* server, bool pixman) {
    /* A working GL context and allocator don't guarantee that GBM can
     * allocate the first swapchain. Commit the actual output before exposing
     * renderer globals or starting workers, and keep it on success. */
    server->renderer = pixman ? wlr_pixman_renderer_create() : wlr_renderer_autocreate(server->backend);
    if (!server->renderer)
    {
        return false;
    }
    server->allocator = wlr_allocator_autocreate(server->backend, server->renderer);
    return server->allocator && prepare_headless_output(server);
}

bool wd_wlroots_init_renderer(struct wd_server* server, bool* gpu_output_failed) {
    *gpu_output_failed = false;
    server->display = wl_display_create();
    if (!server->display)
    {
        return false;
    }

    server->event_loop = wl_display_get_event_loop(server->display);

    server->backend = wlr_headless_backend_create(server->event_loop);
    if (!server->backend || !wlr_backend_start(server->backend))
    {
        WD_LOG_ERROR("failed to start headless backend");
        return false;
    }

    const char* requested        = getenv("WLR_RENDERER");
    const bool  automatic        = !requested || requested[0] == '\0' || strcmp(requested, "auto") == 0;
    const bool  pixman_requested = !automatic && strcmp(requested, "pixman") == 0;

    bool ready = try_renderer(server, pixman_requested);
    if (!ready && automatic && (!server->renderer || !wlr_renderer_is_pixman(server->renderer)))
    {
        *gpu_output_failed = server->allocator != NULL;
        WD_LOG_WARN("automatic renderer %s failed to prepare %ux%u headless output; retrying with pixman",
                    wd_wlroots_renderer_name(server->renderer), server->display_width, server->display_height);
        /* The unpublished output owns its swapchain. Release it before
         * destroying the allocator and renderer that back its buffers. */
        if (server->output)
        {
            wlr_output_destroy(server->output);
            server->output = NULL;
        }
        if (server->allocator)
        {
            wlr_allocator_destroy(server->allocator);
            server->allocator = NULL;
        }
        if (server->renderer)
        {
            wlr_renderer_destroy(server->renderer);
            server->renderer = NULL;
        }
        ready = try_renderer(server, true);
    }

    if (!ready)
    {
        WD_LOG_ERROR("failed to initialize %ux%u headless output (requested=%s renderer=%s)",
                     server->display_width, server->display_height, automatic ? "auto" : requested,
                     wd_wlroots_renderer_name(server->renderer));
        return false;
    }

    WD_LOG_INFO("wlroots renderer: active=%s requested=%s", wd_wlroots_renderer_name(server->renderer), automatic ? "auto" : requested);

#if WAYDISPLAY_ENABLE_XWAYLAND
    /* Xwayland is lazy and may start (or restart) after initialization.
     * Keep this setting in the server environment for its entire lifetime. */
    if (server->enable_xwayland && wlr_renderer_is_pixman(server->renderer))
    {
        if (setenv("XWAYLAND_NO_GLAMOR", "1", 1) != 0)
        {
            WD_LOG_ERROR("failed to configure software Xwayland");
            return false;
        }
        WD_LOG_INFO("Xwayland: software rendering requested (XWAYLAND_NO_GLAMOR=1; runtime not yet verified)");
    }
#endif

    return true;
}

bool wd_wlroots_init(struct wd_server* server) {
    if (!wlr_renderer_init_wl_display(server->renderer, server->display))
    {
        WD_LOG_ERROR("failed to initialize renderer globals for Wayland display");
        return false;
    }

    server->compositor = wlr_compositor_create(server->display, 5, server->renderer);
    if (!server->compositor)
    {
        WD_LOG_ERROR("failed to create compositor global");
        return false;
    }

    if (!wlr_subcompositor_create(server->display))
    {
        WD_LOG_ERROR("failed to create wl_subcompositor global");
        return false;
    }

    server->viewporter = wlr_viewporter_create(server->display);
    if (!server->viewporter)
    {
        WD_LOG_ERROR("failed to create wp_viewporter global");
        return false;
    }

    server->output_layout = wlr_output_layout_create(server->display);
    if (!server->output_layout)
    {
        WD_LOG_ERROR("failed to create output layout");
        return false;
    }

    /*
     * xdg-output reports logical output name, description, position, and size.
     * Qt/Electron/toolkits often query this in addition to wl_output.
     */
    server->xdg_output_manager = wlr_xdg_output_manager_v1_create(server->display, server->output_layout);
    if (!server->xdg_output_manager)
    {
        WD_LOG_ERROR("failed to create xdg-output manager");
        return false;
    }

    server->fractional_scale_manager = wlr_fractional_scale_manager_v1_create(server->display, 1);
    if (!server->fractional_scale_manager)
    {
        WD_LOG_ERROR("failed to create fractional scale manager");
        return false;
    }

    /*
     * WayDisplay is not a normal hardware-output compositor: every frame needs
     * to become a readable framebuffer for tile hashing/compression/streaming.
     *
     * If wlroots scene direct scan-out is enabled, a single fullscreen client
     * can bypass compositing and state.buffer may be the client's own buffer.
     * Some of those buffers cannot be converted with wlr_texture_from_buffer(),
     * which causes repeated readback failures with fullscreen clients.
     */
    setenv("WLR_SCENE_DISABLE_DIRECT_SCANOUT", "1", 1);

    server->scene = wlr_scene_create();
    if (!server->scene)
    {
        return false;
    }

    /* Keep compositor-managed windows in an explicit layer. This prevents
     * raising a view from accidentally reordering future root-level scene
     * nodes such as drag icons, cursor overlays, or compositor UI. Popups stay
     * in their protocol parent's subtree so a view and its transient surfaces
     * move and stack as one unit. */
    server->scene_views = wlr_scene_tree_create(&server->scene->tree);
    if (!server->scene_views)
    {
        WD_LOG_ERROR("failed to create scene view layer");
        return false;
    }

    server->scene_layout = wlr_scene_attach_output_layout(server->scene, server->output_layout);
    if (!server->scene_layout)
    {
        WD_LOG_ERROR("failed to attach scene to output layout");
        return false;
    }

    server->xdg_shell = wlr_xdg_shell_create(server->display, 6);
    if (!server->xdg_shell)
    {
        return false;
    }

    if (!wd_xdg_activation_init(server))
    {
        return false;
    }

    if (!wd_xdg_foreign_init(server))
    {
        return false;
    }

    if (server->enable_xdg_dialog)
    {
        if (!wd_xdg_dialog_init(server))
        {
            return false;
        }
    }
    else
    {
        WD_LOG_INFO("xdg-dialog disabled by configuration");
    }

    if (!wd_xdg_toplevel_icon_init(server))
    {
        return false;
    }

    if (!wd_xdg_decoration_init(server))
    {
        return false;
    }

    server->seat = wlr_seat_create(server->display, "seat0");
    if (!server->seat)
    {
        return false;
    }

    wlr_seat_set_capabilities(server->seat, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);

    /*
     * Advertise pointer-gestures-unstable-v1 unconditionally. wlroots owns
     * the protocol resources and safely accepts swipe, pinch, and hold
     * subscriptions for wl_pointer objects. WayDisplay currently has no
     * remote gesture input messages, so the subscriptions remain idle until
     * a gesture source is added; an idle implementation is preferable to a
     * missing global because clients are required to tolerate no events.
     */
    server->pointer_gestures = wlr_pointer_gestures_v1_create(server->display);
    if (!server->pointer_gestures)
    {
        WD_LOG_ERROR("failed to create pointer gestures manager");
        return false;
    }
    WD_LOG_INFO("pointer gestures enabled (swipe, pinch, hold)");

    if (!wd_cursor_init(server))
    {
        return false;
    }

    if (!wd_keyboard_shortcuts_inhibit_init(server))
    {
        return false;
    }

    if (!wd_keyboard_init(server))
    {
        return false;
    }

    if (!wd_clipboard_init(server))
    {
        return false;
    }

#if WAYDISPLAY_ENABLE_XWAYLAND
    if (server->enable_xwayland && !wd_xwayland_init(server))
    {
        return false;
    }
#endif

    wd_scene_init_listeners(server);

    return true;
}

static bool prepare_headless_output(struct wd_server* server) {
    server->output = wlr_headless_add_output(server->backend, (int)server->display_width, (int)server->display_height);

    if (!server->output)
    {
        return false;
    }

    if (!wlr_output_init_render(server->output, server->allocator, server->renderer))
    {
        return false;
    }

    wlr_output_set_name(server->output, "WayDisplay-0");
    wlr_output_set_description(server->output, "WayDisplay headless remote output");

    struct wlr_output_state state;
    wlr_output_state_init(&state);

    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, (int)server->display_width, (int)server->display_height, (int)server->output_refresh_mhz);
    wlr_output_state_set_scale(&state, server->output_scale);
    wlr_output_state_set_render_format(&state, DRM_FORMAT_XRGB8888);

    bool ok = wlr_output_commit_state(server->output, &state);

    wlr_output_state_finish(&state);

    return ok;
}

bool wd_wlroots_publish_headless_output(struct wd_server* server) {
    /*
     * Important: clients need a wl_output global.
     * Without this, Qt and other clients may create placeholder screens.
     */
    wlr_output_create_global(server->output, server->display);

    /*
     * xdg-output is driven by wlr_output_layout. WayDisplay has one logical
     * output at compositor-space origin 0,0.
     */
    struct wlr_output_layout_output* layout_output = NULL;
    if (server->output_layout)
    {
        layout_output = wlr_output_layout_add(server->output_layout, server->output, 0, 0);
        if (!layout_output)
        {
            WD_LOG_ERROR("failed to add headless output to layout");
            return false;
        }
    }

    server->scene_output = wlr_scene_output_create(server->scene, server->output);

    if (!server->scene_output)
    {
        return false;
    }

    if (server->scene_layout && layout_output)
    {
        wlr_scene_output_layout_add_output(server->scene_layout, layout_output, server->scene_output);
    }

    server->output_frame.notify = output_handle_frame;
    wl_signal_add(&server->output->events.frame, &server->output_frame);

    server->output_destroy.notify = output_handle_destroy;
    wl_signal_add(&server->output->events.destroy, &server->output_destroy);

    WD_LOG_INFO("created headless output %ux%u refresh=%.3fHz", server->display_width, server->display_height,
                (double)server->output_refresh_mhz / 1000.0);

    return true;
}

bool wd_wlroots_resize_headless_output_to(struct wd_server* server, uint32_t width, uint32_t height) {
    if (!server || width == 0 || height == 0)
    {
        return false;
    }
    if (!server->output)
    {
        return true;
    }

    struct wlr_output_state state;
    wlr_output_state_init(&state);

    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, (int)width, (int)height, (int)server->output_refresh_mhz);
    wlr_output_state_set_scale(&state, server->output_scale);
    wlr_output_state_set_render_format(&state, DRM_FORMAT_XRGB8888);

    bool ok = wlr_output_commit_state(server->output, &state);

    wlr_output_state_finish(&state);

    if (!ok)
    {
        return false;
    }

    /*
     * The output is already present in the layout from creation. Re-adding it
     * during a live mode change is unnecessary and can duplicate wlroots
     * layout bookkeeping on some versions. The layout observes the output's
     * committed size; keep the scene-output origin pinned instead.
     */
    if (server->scene_output)
    {
        wlr_scene_output_set_position(server->scene_output, 0, 0);
    }

    WD_LOG_INFO("updated headless output mode to %ux%u refresh=%.3fHz", width, height, (double)server->output_refresh_mhz / 1000.0);

    return true;
}

bool wd_wlroots_resize_headless_output(struct wd_server* server) {
    if (!server)
    {
        return false;
    }
    return wd_wlroots_resize_headless_output_to(server, server->display_width, server->display_height);
}
