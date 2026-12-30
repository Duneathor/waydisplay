#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "wd_server_internal.h"
#include "wd_xwayland_lifecycle.h"
#include "wd_xwayland_log.h"
#include "wd_xwayland_policy.h"

#if WAYDISPLAY_ENABLE_XWAYLAND

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/xwayland/server.h>

enum wd_xwayland_decoration_part {
    WD_XWAYLAND_DECORATION_NONE = 0,
    WD_XWAYLAND_DECORATION_TITLEBAR,
    WD_XWAYLAND_DECORATION_MINIMIZE,
    WD_XWAYLAND_DECORATION_MAXIMIZE,
    WD_XWAYLAND_DECORATION_CLOSE,
};

static const float titlebar_color[4] = {WD_XWAYLAND_TITLEBAR_COLOR_R, WD_XWAYLAND_TITLEBAR_COLOR_G, WD_XWAYLAND_TITLEBAR_COLOR_B, 1.0f};
static const float close_color[4]    = {WD_XWAYLAND_CLOSE_COLOR_R, WD_XWAYLAND_CLOSE_COLOR_G, WD_XWAYLAND_CLOSE_COLOR_B, 1.0f};
static const float maximize_color[4] = {WD_XWAYLAND_MAXIMIZE_COLOR_R, WD_XWAYLAND_MAXIMIZE_COLOR_G, WD_XWAYLAND_MAXIMIZE_COLOR_B, 1.0f};
static const float minimize_color[4] = {WD_XWAYLAND_MINIMIZE_COLOR_R, WD_XWAYLAND_MINIMIZE_COLOR_G, WD_XWAYLAND_MINIMIZE_COLOR_B, 1.0f};

static bool listener_is_linked(struct wl_listener* listener) {
    return listener && listener->link.prev && listener->link.next && listener->link.prev != &listener->link &&
           listener->link.next != &listener->link;
}

static void remove_listener_if_linked(struct wl_listener* listener) {
    if (!listener)
    {
        return;
    }

    if (listener_is_linked(listener))
    {
        wl_list_remove(&listener->link);
    }

    wl_list_init(&listener->link);
}

static char* dup_or_empty(const char* text) {
    if (!text)
    {
        text = "";
    }

    char* copy = strdup(text);
    return copy ? copy : strdup("");
}

static uint16_t sane_width(uint16_t width) {
    return wd_xwayland_valid_dimension(width, WD_XWAYLAND_DEFAULT_WIDTH);
}

static uint16_t sane_height(uint16_t height) {
    return wd_xwayland_valid_dimension(height, WD_XWAYLAND_DEFAULT_HEIGHT);
}

static bool xwayland_view_is_managed(struct wd_view* view) {
    return view && view->xwayland_surface && !view->xwayland_surface->override_redirect;
}

static uint16_t xwayland_configure_width(struct wd_view* view, uint16_t width) {
    if (xwayland_view_is_managed(view))
    {
        return sane_width(width);
    }

    return width > 0 ? width : 1;
}

static uint16_t xwayland_configure_height(struct wd_view* view, uint16_t height) {
    if (xwayland_view_is_managed(view))
    {
        return sane_height(height);
    }

    return height > 0 ? height : 1;
}

static uint16_t xwayland_content_width(struct wd_view* view) {
    if (!view || !view->xwayland_surface)
    {
        return WD_XWAYLAND_DEFAULT_WIDTH;
    }

    return xwayland_configure_width(view, view->xwayland_surface->width);
}

bool wd_xwayland_view_has_decoration(struct wd_view* view) {
    return wd_xwayland_needs_decoration(xwayland_view_is_managed(view), view && view->xwayland_had_map_request,
                                        view && view->xwayland_surface && (view->fullscreen || view->xwayland_surface->fullscreen));
}

static void xwayland_decoration_set_node_data(struct wlr_scene_rect* rect, struct wd_view* view) {
    if (rect)
    {
        rect->node.data = view;
    }
}

void wd_xwayland_view_update_scene_position(struct wd_view* view) {
    if (!view || !view->scene_tree)
    {
        return;
    }

    wlr_scene_node_set_position(&view->scene_tree->node, view->x, view->y);
}

static void xwayland_view_create_decoration(struct wd_view* view) {
    if (!view->scene_tree || !xwayland_view_is_managed(view) || !view->xwayland_had_map_request || view->xwayland_titlebar_rect)
    {
        return;
    }
    view->xwayland_titlebar_rect =
        wlr_scene_rect_create(view->scene_tree, xwayland_content_width(view), WD_XWAYLAND_TITLEBAR_HEIGHT, titlebar_color);
    xwayland_decoration_set_node_data(view->xwayland_titlebar_rect, view);

    view->xwayland_minimize_rect =
        wlr_scene_rect_create(view->scene_tree, WD_XWAYLAND_BUTTON_SIZE, WD_XWAYLAND_BUTTON_SIZE, minimize_color);
    xwayland_decoration_set_node_data(view->xwayland_minimize_rect, view);

    view->xwayland_maximize_rect =
        wlr_scene_rect_create(view->scene_tree, WD_XWAYLAND_BUTTON_SIZE, WD_XWAYLAND_BUTTON_SIZE, maximize_color);
    xwayland_decoration_set_node_data(view->xwayland_maximize_rect, view);

    view->xwayland_close_rect = wlr_scene_rect_create(view->scene_tree, WD_XWAYLAND_BUTTON_SIZE, WD_XWAYLAND_BUTTON_SIZE, close_color);
    xwayland_decoration_set_node_data(view->xwayland_close_rect, view);
}

static void xwayland_view_update_decoration(struct wd_view* view) {
    if (!view || !view->xwayland_surface || !view->scene_tree)
    {
        return;
    }

    /* map_request may arrive after association/scene creation. Creating
     * nodes invalidates an otherwise identical cached layout. */
    const bool had_titlebar = view->xwayland_titlebar_rect != NULL;
    xwayland_view_create_decoration(view);
    if (!had_titlebar && view->xwayland_titlebar_rect)
    {
        view->xwayland_decoration_layout_valid = false;
    }
    const bool     decorated = wd_xwayland_view_has_decoration(view);
    const uint16_t width     = xwayland_content_width(view);
    if (!wd_xwayland_decoration_layout_changed(view->xwayland_decoration_layout_valid, view->xwayland_decoration_cached_width,
                                               view->xwayland_decoration_cached_visible, width, decorated))
    {
#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
        if (view->server)
        {
            view->server->compositor_capture.x11_decoration_layout_reused++;
        }
#endif
        return;
    }
    view->xwayland_decoration_layout_valid   = true;
    view->xwayland_decoration_cached_width   = width;
    view->xwayland_decoration_cached_visible = decorated;
#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
    if (view->server)
    {
        view->server->compositor_capture.x11_decoration_layout_updates++;
    }
#endif
    if (view->xwayland_titlebar_rect)
    {
        wlr_scene_node_set_enabled(&view->xwayland_titlebar_rect->node, decorated);
    }
    if (view->xwayland_close_rect)
    {
        wlr_scene_node_set_enabled(&view->xwayland_close_rect->node, decorated);
    }
    if (view->xwayland_maximize_rect)
    {
        wlr_scene_node_set_enabled(&view->xwayland_maximize_rect->node, decorated);
    }
    if (view->xwayland_minimize_rect)
    {
        wlr_scene_node_set_enabled(&view->xwayland_minimize_rect->node, decorated);
    }

    if (!decorated)
    {
        if (view->xwayland_surface_tree)
        {
            wlr_scene_node_set_position(&view->xwayland_surface_tree->node, 0, 0);
        }
        return;
    }

    if (!view->xwayland_titlebar_rect)
    {
        return;
    }

    wlr_scene_rect_set_size(view->xwayland_titlebar_rect, width, WD_XWAYLAND_TITLEBAR_HEIGHT);

    uint16_t button_y   = (uint16_t)((WD_XWAYLAND_TITLEBAR_HEIGHT - WD_XWAYLAND_BUTTON_SIZE) / 2u);
    uint16_t close_x    = width > WD_XWAYLAND_BUTTON_MARGIN + WD_XWAYLAND_BUTTON_SIZE
                              ? (uint16_t)(width - WD_XWAYLAND_BUTTON_MARGIN - WD_XWAYLAND_BUTTON_SIZE)
                              : 0u;
    uint16_t maximize_x = close_x > WD_XWAYLAND_BUTTON_GAP + WD_XWAYLAND_BUTTON_SIZE
                              ? (uint16_t)(close_x - WD_XWAYLAND_BUTTON_GAP - WD_XWAYLAND_BUTTON_SIZE)
                              : 0u;
    uint16_t minimize_x = maximize_x > WD_XWAYLAND_BUTTON_GAP + WD_XWAYLAND_BUTTON_SIZE
                              ? (uint16_t)(maximize_x - WD_XWAYLAND_BUTTON_GAP - WD_XWAYLAND_BUTTON_SIZE)
                              : 0u;

    if (view->xwayland_close_rect)
    {
        wlr_scene_rect_set_size(view->xwayland_close_rect, WD_XWAYLAND_BUTTON_SIZE, WD_XWAYLAND_BUTTON_SIZE);
        wlr_scene_node_set_position(&view->xwayland_close_rect->node, close_x, button_y);
    }

    if (view->xwayland_maximize_rect)
    {
        wlr_scene_rect_set_size(view->xwayland_maximize_rect, WD_XWAYLAND_BUTTON_SIZE, WD_XWAYLAND_BUTTON_SIZE);
        wlr_scene_node_set_position(&view->xwayland_maximize_rect->node, maximize_x, button_y);
    }

    if (view->xwayland_minimize_rect)
    {
        wlr_scene_rect_set_size(view->xwayland_minimize_rect, WD_XWAYLAND_BUTTON_SIZE, WD_XWAYLAND_BUTTON_SIZE);
        wlr_scene_node_set_position(&view->xwayland_minimize_rect->node, minimize_x, button_y);
    }

    if (view->xwayland_surface_tree)
    {
        wlr_scene_node_set_position(&view->xwayland_surface_tree->node, 0, WD_XWAYLAND_TITLEBAR_HEIGHT);
    }
}

static enum wd_xwayland_decoration_part xwayland_decoration_part_at(struct wd_view* view, double sx, double sy) {
    if (!wd_xwayland_view_has_decoration(view) || sx < 0.0 || sy < 0.0 || sy >= (double)WD_XWAYLAND_TITLEBAR_HEIGHT)
    {
        return WD_XWAYLAND_DECORATION_NONE;
    }

    double width      = (double)xwayland_content_width(view);
    double button_y   = (double)((WD_XWAYLAND_TITLEBAR_HEIGHT - WD_XWAYLAND_BUTTON_SIZE) / 2u);
    double close_x    = width - WD_XWAYLAND_BUTTON_MARGIN - WD_XWAYLAND_BUTTON_SIZE;
    double maximize_x = close_x - WD_XWAYLAND_BUTTON_GAP - WD_XWAYLAND_BUTTON_SIZE;
    double minimize_x = maximize_x - WD_XWAYLAND_BUTTON_GAP - WD_XWAYLAND_BUTTON_SIZE;

    if (sy >= button_y && sy < button_y + WD_XWAYLAND_BUTTON_SIZE)
    {
        if (sx >= close_x && sx < close_x + WD_XWAYLAND_BUTTON_SIZE)
        {
            return WD_XWAYLAND_DECORATION_CLOSE;
        }
        if (sx >= maximize_x && sx < maximize_x + WD_XWAYLAND_BUTTON_SIZE)
        {
            return WD_XWAYLAND_DECORATION_MAXIMIZE;
        }
        if (sx >= minimize_x && sx < minimize_x + WD_XWAYLAND_BUTTON_SIZE)
        {
            return WD_XWAYLAND_DECORATION_MINIMIZE;
        }
    }

    if (sx < width)
    {
        return WD_XWAYLAND_DECORATION_TITLEBAR;
    }

    return WD_XWAYLAND_DECORATION_NONE;
}

static void xwayland_view_update_metadata(struct wd_view* view) {
    if (!view || !view->xwayland_surface)
    {
        return;
    }

    view->task_dirty = view->server->taskbar.dirty = true;
    char* title  = dup_or_empty(view->xwayland_surface->title);
    char* app_id = dup_or_empty(view->xwayland_surface->class);

    if (title)
    {
        free(view->title);
        view->title = title;
    }

    if (app_id)
    {
        free(view->app_id);
        view->app_id = app_id;
    }
}

static void task_title_changed(struct wl_listener* listener, void* data) {
    (void)data;
    struct wd_view* view = wl_container_of(listener, view, set_title);
    xwayland_view_update_metadata(view);
}

static void task_class_changed(struct wl_listener* listener, void* data) {
    (void)data;
    struct wd_view* view = wl_container_of(listener, view, set_app_id);
    xwayland_view_update_metadata(view);
}

static void xwayland_view_clear_focus_and_grabs(struct wd_view* view) {
    if (!view || !view->server)
    {
        return;
    }

    struct wd_server* server = view->server;

    if (server->focused_view == view)
    {
        server->taskbar.dirty   = true;
        server->focused_view    = NULL;
        server->focused_surface = NULL;
        wd_keyboard_shortcuts_inhibit_refresh(server);

        if (server->seat)
        {
            wlr_seat_pointer_notify_clear_focus(server->seat);
            wlr_seat_keyboard_notify_clear_focus(server->seat);
        }
    }

    wd_pointer_clear_button_grab_for_view(server, view);

    if (server->move_grab.view == view)
    {
        wd_pointer_end_move(server);
    }

    if (server->resize_grab.view == view)
    {
        wd_pointer_end_resize(server);
    }
}

/* Log the X11 resource ID, not just the wlroots/view pointer: the XCB BadWindow
 * diagnostic reports this same ID in decimal. Log before issuing configure. */
static void xwayland_log_configure(struct wd_view* view, const char* reason, int x, int y, uint32_t width, uint32_t height) {
    WD_LOG_DEBUG("Xwayland configure reason=%s window=0x%08x (%u) view=%p "
                 "geom=%ux%u+%d+%d mapped=%d associated=%d",
                 reason, (unsigned)view->xwayland_surface->window_id, (unsigned)view->xwayland_surface->window_id, (void*)view,
                 (unsigned)width, (unsigned)height, x, y, view->mapped ? 1 : 0, view->xwayland_surface->surface ? 1 : 0);
}

static void xwayland_view_configure_current_geometry(struct wd_view* view) {
    if (!view || !view->xwayland_surface)
    {
        return;
    }

    struct wlr_xwayland_surface* xsurface = view->xwayland_surface;
    uint16_t                     width    = xwayland_configure_width(view, xsurface->width);
    uint16_t                     height   = xwayland_configure_height(view, xsurface->height);

    xwayland_log_configure(view, "current_geometry", view->x, view->y, width, height);
    wlr_xwayland_surface_configure(xsurface, view->x, view->y, width, height);
    xwayland_view_update_decoration(view);
}

void wd_xwayland_view_configure_position(struct wd_view* view) {
    if (!view || !view->xwayland_surface)
    {
        return;
    }

    struct wlr_xwayland_surface* xsurface = view->xwayland_surface;
    const uint16_t               width    = xwayland_configure_width(view, xsurface->width);
    const uint16_t               height   = xwayland_configure_height(view, xsurface->height);
    xwayland_log_configure(view, "interactive_move", view->x, view->y, width, height);
    wlr_xwayland_surface_configure(xsurface, view->x, view->y, width, height);
}

static void xwayland_view_save_geometry(struct wd_view* view) {
    if (!view || !view->xwayland_surface)
    {
        return;
    }

    struct wlr_xwayland_surface* xsurface = view->xwayland_surface;

    view->saved_x              = view->x;
    view->saved_y              = view->y;
    view->saved_width          = sane_width(xsurface->width);
    view->saved_height         = sane_height(xsurface->height);
    view->saved_geometry_valid = true;
}

static void xwayland_view_restore_saved_geometry(struct wd_view* view) {
    if (!view || !view->xwayland_surface || !view->saved_geometry_valid || view->saved_width == 0 || view->saved_height == 0)
    {
        return;
    }

    view->x = view->saved_x;
    view->y = view->saved_y;
    wd_scene_set_view_position(view);

    xwayland_log_configure(view, "restore_geometry", view->x, view->y, (uint16_t)view->saved_width, (uint16_t)view->saved_height);
    wlr_xwayland_surface_configure(view->xwayland_surface, view->x, view->y, (uint16_t)view->saved_width, (uint16_t)view->saved_height);
    xwayland_view_update_decoration(view);
}

static uint16_t xwayland_view_display_width(struct wd_view* view) {
    double scale = view && view->server ? view->server->output_scale : 1.0;
    if (scale <= 0.0)
    {
        scale = 1.0;
    }

    return sane_width((uint16_t)((double)view->server->display_width / scale));
}

static uint16_t xwayland_view_display_height(struct wd_view* view) {
    double scale = view && view->server ? view->server->output_scale : 1.0;
    if (scale <= 0.0)
    {
        scale = 1.0;
    }

    uint16_t display_height = sane_height((uint16_t)((double)view->server->display_height / scale));
    if (!view->fullscreen)
    {
        display_height = (uint16_t)wd_taskbar_work_height(view->server, display_height);
    }
    return wd_xwayland_content_height(display_height, wd_xwayland_view_has_decoration(view), WD_XWAYLAND_TITLEBAR_HEIGHT);
}

static void xwayland_mark_scene_dirty(struct wd_view* view) {
    if (!view || !view->server)
    {
        return;
    }

    /*
     * Keep lifecycle events conservative: map/unmap/associate/dissociate can
     * create or remove scene nodes and can therefore affect arbitrary output
     * areas.
     */
    wd_server_mark_scene_dirty(view->server);
}

static void xwayland_mark_configure_dirty(struct wd_view* view, int old_x, int old_y) {
    if (!view || !view->server)
    {
        return;
    }

    wd_server_mark_view_move_dirty(view, old_x, old_y);
}

/* Resolve parent via the live view list, not a parent's possibly stale .data.
 * X11 clients (including Wine) can tear down windows in either protocol order. */
static void xwayland_view_sync_parent(struct wd_view* view) {
    if (!view || !view->server || !view->xwayland_surface)
    {
        return;
    }

    view->parent                           = NULL;
    struct wlr_xwayland_surface* requested = view->xwayland_surface->parent;
    if (!requested)
    {
        return;
    }

    struct wd_view* candidate;
    wl_list_for_each(candidate, &view->server->views, link) {
        if (candidate != view && candidate->xwayland_surface == requested)
        {
            view->parent = candidate;
            return;
        }
    }
}

static void xwayland_view_mark_mapped(struct wd_view* view, bool focus) {
    if (!view || !view->xwayland_surface || !view->server)
    {
        return;
    }

    if (!view->xwayland_surface->surface || !view->xwayland_surface->surface->mapped)
    {
        return; /* X11 map_request is not the Wayland buffer map event. */
    }

    xwayland_view_sync_parent(view);
    xwayland_view_update_metadata(view);

    view->x = view->xwayland_surface->x;
    view->y = view->xwayland_surface->y;
#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
    if (!view->mapped)
    {
        ++view->server->compositor_capture.x11_maps;
    }
#endif
    view->mapped    = true;
    view->server->taskbar.dirty = true;
    view->minimized = false;

    wd_scene_set_view_position(view);
    xwayland_view_update_decoration(view);

    if (view->scene_tree)
    {
        wlr_scene_node_set_enabled(&view->scene_tree->node, true);
        if (xwayland_view_is_managed(view) && view->parent && view->parent->mapped && !view->parent->minimized)
        {
            wd_scene_raise_view(view->parent);
        }
        if (focus && xwayland_view_is_managed(view))
        {
            wd_scene_focus_view(view);
        }
        else
        {
            wd_scene_raise_view(view);
        }
    }

    xwayland_mark_scene_dirty(view);
}

static void handle_xwayland_ready(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_server* server = wl_container_of(listener, server, xwayland_ready);

    if (!server || !server->xwayland)
    {
        return;
    }

    if (server->seat)
    {
        wlr_xwayland_set_seat(server->xwayland, server->seat);
    }

    if (server->xwayland->display_name)
    {
        setenv("DISPLAY", server->xwayland->display_name, 1);
        WD_LOG_INFO("Xwayland ready on DISPLAY=%s", server->xwayland->display_name);
    }
    else
    {
        WD_LOG_INFO("Xwayland ready");
    }

    /* This runs on each ready event, including restarts. The environment
     * expresses a launch policy; it does not report the X server's backend. */
    const char* no_glamor = getenv("XWAYLAND_NO_GLAMOR");
    WD_LOG_INFO("Xwayland ready: XWAYLAND_NO_GLAMOR=%s (requested policy, not observed acceleration)", no_glamor ? no_glamor : "unset");
}

static void handle_xwayland_surface_commit(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_view* view = wl_container_of(listener, view, xwayland_commit);

    if (view && view->server)
    {
#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
        if (view->mapped && view->xwayland_surface && view->xwayland_surface->surface)
        {
            struct wlr_surface* surface = view->xwayland_surface->surface;
            wd_compositor_capture_x11_surface_commit(&view->server->compositor_capture, surface->current.width, surface->current.height);
        }
#endif
        xwayland_view_update_decoration(view);
        /* The wlroots scene tracks surface and decoration damage in output coordinates. */
    }
}

static void handle_xwayland_surface_map(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_view* view = wl_container_of(listener, view, xwayland_map);
    if (!view || !view->xwayland_surface || !view->server)
    {
        return;
    }

    WD_LOG_DEBUG("Xwayland lifecycle event=surface_map window=0x%08x (%u) view=%p "
                 "geom=%dx%d+%d+%d title=%s class=%s",
                 (unsigned)view->xwayland_surface->window_id, (unsigned)view->xwayland_surface->window_id, (void*)view,
                 (int)view->xwayland_surface->width, (int)view->xwayland_surface->height, (int)view->xwayland_surface->x,
                 (int)view->xwayland_surface->y, view->title ? view->title : "", view->app_id ? view->app_id : "");
    xwayland_view_mark_mapped(view, true);
}

static void handle_xwayland_surface_unmap(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_view* view = wl_container_of(listener, view, xwayland_unmap);
    if (!view)
    {
        return;
    }

    WD_LOG_DEBUG("Xwayland lifecycle event=surface_unmap window=0x%08x (%u) view=%p mapped=%d",
                 view->xwayland_surface ? (unsigned)view->xwayland_surface->window_id : 0u,
                 view->xwayland_surface ? (unsigned)view->xwayland_surface->window_id : 0u, (void*)view, view->mapped ? 1 : 0);
    bool was_focused = view->server && view->server->focused_view == view;
#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
    if (view->server && view->mapped)
    {
        ++view->server->compositor_capture.x11_unmaps;
    }
#endif

    view->mapped    = false;
    view->server->taskbar.dirty = true;
    view->activated = false;
    if (view->scene_tree)
    {
        wlr_scene_node_set_enabled(&view->scene_tree->node, false);
    }
    xwayland_view_clear_focus_and_grabs(view);
    if (was_focused)
    {
        wd_scene_focus_topmost(view->server, view);
    }

    if (view->server)
    {
        xwayland_mark_scene_dirty(view);
    }
}

static void xwayland_view_disassociate(struct wd_view* view) {
    if (!view)
    {
        return;
    }

    WD_LOG_DEBUG("Xwayland lifecycle event=dissociate window=0x%08x (%u) view=%p mapped=%d",
                 view->xwayland_surface ? (unsigned)view->xwayland_surface->window_id : 0u,
                 view->xwayland_surface ? (unsigned)view->xwayland_surface->window_id : 0u, (void*)view, view->mapped ? 1 : 0);
    remove_listener_if_linked(&view->xwayland_map);
    remove_listener_if_linked(&view->xwayland_unmap);
    remove_listener_if_linked(&view->xwayland_commit);

    if (view->scene_tree)
    {
        view->scene_tree->node.data = NULL;
        wlr_scene_node_destroy(&view->scene_tree->node);
        view->scene_tree                       = NULL;
        view->xwayland_surface_tree            = NULL;
        view->xwayland_titlebar_rect           = NULL;
        view->xwayland_close_rect              = NULL;
        view->xwayland_maximize_rect           = NULL;
        view->xwayland_minimize_rect           = NULL;
        view->xwayland_decoration_layout_valid = false;
    }

    bool was_focused = view->server && view->server->focused_view == view;

    view->mapped    = false;
    view->server->taskbar.dirty = true;
    view->activated = false;
    xwayland_view_clear_focus_and_grabs(view);
    if (was_focused)
    {
        wd_scene_focus_topmost(view->server, view);
    }

    if (view->server)
    {
        xwayland_mark_scene_dirty(view);
    }
}

static void xwayland_view_attach_surface_listeners(struct wd_view* view) {
    if (!view || !view->xwayland_surface || !view->xwayland_surface->surface)
    {
        return;
    }

    struct wlr_surface* surface = view->xwayland_surface->surface;

    if (!listener_is_linked(&view->xwayland_map))
    {
        view->xwayland_map.notify = handle_xwayland_surface_map;
        wl_signal_add(&surface->events.map, &view->xwayland_map);
    }

    if (!listener_is_linked(&view->xwayland_unmap))
    {
        view->xwayland_unmap.notify = handle_xwayland_surface_unmap;
        wl_signal_add(&surface->events.unmap, &view->xwayland_unmap);
    }

    if (!listener_is_linked(&view->xwayland_commit))
    {
        view->xwayland_commit.notify = handle_xwayland_surface_commit;
        wl_signal_add(&surface->events.commit, &view->xwayland_commit);
    }
}

static void xwayland_view_associate(struct wd_view* view) {
    if (!view || !view->server || !view->server->scene || !view->xwayland_surface || !view->xwayland_surface->surface)
    {
        return;
    }

    WD_LOG_DEBUG("Xwayland lifecycle event=associate window=0x%08x (%u) view=%p mapped=%d", (unsigned)view->xwayland_surface->window_id,
                 (unsigned)view->xwayland_surface->window_id, (void*)view, view->mapped ? 1 : 0);
    if (!view->scene_tree)
    {
        view->scene_tree = wlr_scene_tree_create(view->server->scene_views);
        if (view->scene_tree)
        {
            view->scene_tree->node.data = view;

            view->xwayland_surface_tree = wlr_scene_subsurface_tree_create(view->scene_tree, view->xwayland_surface->surface);
            if (view->xwayland_surface_tree)
            {
                view->xwayland_surface_tree->node.data = view;
            }

            wd_scene_set_view_position(view);
            xwayland_view_update_decoration(view);
            wlr_scene_node_set_enabled(&view->scene_tree->node,
                                       wd_xwayland_should_show(true, view->xwayland_surface->surface->mapped, view->minimized));
        }
    }
    xwayland_view_attach_surface_listeners(view);

    /*
     * Depending on wlroots/Xwayland event ordering, the wlr_surface map event
     * can already have fired by the time the Xwayland associate event gives us
     * a usable wlr_surface pointer.  In that case our map listener will never
     * run, so promote the associated surface into WayDisplay's mapped/focused
     * view state here as well.
     */
    if (view->xwayland_surface->surface->mapped)
    {
        xwayland_view_mark_mapped(view, true);
    }
    else
    {
        xwayland_mark_scene_dirty(view);
    }

    WD_LOG_DEBUG("Xwayland associated view=%p scene_tree=%p mapped=%d managed=%d override_redirect=%d parent=%p", (void*)view,
                 (void*)view->scene_tree, view->mapped ? 1 : 0, xwayland_view_is_managed(view) ? 1 : 0,
                 view->xwayland_surface->override_redirect ? 1 : 0, (void*)view->xwayland_surface->parent);
}

static void handle_xwayland_associate(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_view* view = wl_container_of(listener, view, xwayland_associate);
    xwayland_view_associate(view);
}

static void handle_xwayland_dissociate(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_view* view = wl_container_of(listener, view, xwayland_dissociate);
    xwayland_view_disassociate(view);
}

static void handle_xwayland_map_request(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_view* view = wl_container_of(listener, view, xwayland_map_request);
    if (!view || !view->xwayland_surface)
    {
        return;
    }

    WD_LOG_DEBUG("Xwayland lifecycle event=map_request window=0x%08x (%u) view=%p "
                 "geom=%dx%d+%d+%d associated=%d",
                 (unsigned)view->xwayland_surface->window_id, (unsigned)view->xwayland_surface->window_id, (void*)view,
                 (int)view->xwayland_surface->width, (int)view->xwayland_surface->height, (int)view->xwayland_surface->x,
                 (int)view->xwayland_surface->y, view->xwayland_surface->surface ? 1 : 0);
    view->xwayland_had_map_request = true;

    xwayland_view_configure_current_geometry(view);
    if (view->xwayland_surface->surface && view->xwayland_surface->surface->mapped)
    {
        xwayland_view_mark_mapped(view, view->scene_tree != NULL);
    }

    WD_LOG_DEBUG("Xwayland lifecycle event=map_request_done window=0x%08x (%u) view=%p "
                 "requested=%dx%d+%d+%d configured=%ux%u pending_associate=%d",
                 (unsigned)view->xwayland_surface->window_id, (unsigned)view->xwayland_surface->window_id, (void*)view,
                 (int)view->xwayland_surface->width, (int)view->xwayland_surface->height, (int)view->xwayland_surface->x,
                 (int)view->xwayland_surface->y, (unsigned)xwayland_configure_width(view, view->xwayland_surface->width),
                 (unsigned)xwayland_configure_height(view, view->xwayland_surface->height), view->scene_tree ? 0 : 1);
}

static void xwayland_view_apply_special_state(struct wd_view* view, bool maximized, bool fullscreen) {
    if (!view || !view->xwayland_surface || !view->server)
    {
        return;
    }

    struct wlr_xwayland_surface* xsurface    = view->xwayland_surface;
    const bool                   was_special = view->maximized || view->fullscreen;
    const bool                   is_special  = maximized || fullscreen;

    if (is_special && !was_special)
    {
        xwayland_view_save_geometry(view);
    }

    /* Decoration visibility affects the X11 content height, so publish the
     * target state before deriving the output-sized configure. */
    view->maximized   = maximized;
    view->fullscreen  = fullscreen;
    view->server->taskbar.dirty = true;
    view->minimized   = false;
    view->tiled_edges = 0;

    if (is_special)
    {
        view->x = 0;
        view->y = 0;
        wd_scene_set_view_position(view);
        xwayland_log_configure(view, fullscreen ? "fullscreen" : "maximize", view->x, view->y, xwayland_view_display_width(view),
                               xwayland_view_display_height(view));
        wlr_xwayland_surface_configure(xsurface, view->x, view->y, xwayland_view_display_width(view), xwayland_view_display_height(view));
        xwayland_view_update_decoration(view);
    }
    else if (was_special)
    {
        xwayland_view_restore_saved_geometry(view);
        view->saved_geometry_valid = false;
    }

    wlr_xwayland_surface_set_maximized(xsurface, maximized, maximized);
    wlr_xwayland_surface_set_fullscreen(xsurface, fullscreen);
    wd_scene_focus_view(view);
    xwayland_mark_scene_dirty(view);
}

static void xwayland_view_set_maximized(struct wd_view* view, bool maximize) {
    xwayland_view_apply_special_state(view, maximize, view ? view->fullscreen : false);
}

void wd_xwayland_handle_output_resize(struct wd_server* server) {
    if (!server)
    {
        return;
    }

    struct wd_view* view;
    wl_list_for_each(view, &server->views, link) {
        if (!view || !view->xwayland_surface || !view->mapped)
        {
            continue;
        }

        if (view->maximized || view->fullscreen)
        {
            view->x = 0;
            view->y = 0;
            wd_scene_set_view_position(view);
            xwayland_log_configure(view, "output_resize", view->x, view->y, xwayland_view_display_width(view),
                                   xwayland_view_display_height(view));
            wlr_xwayland_surface_configure(view->xwayland_surface, view->x, view->y, xwayland_view_display_width(view),
                                           xwayland_view_display_height(view));
            xwayland_view_update_decoration(view);
            xwayland_mark_scene_dirty(view);
        }
    }
}

static void handle_xwayland_request_maximize(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_view* view = wl_container_of(listener, view, xwayland_request_maximize);
    if (!view || !view->xwayland_surface)
    {
        return;
    }

    const bool maximize = view->xwayland_surface->maximized_horz && view->xwayland_surface->maximized_vert;
    xwayland_view_apply_special_state(view, maximize, view->fullscreen);
}

static void handle_xwayland_request_fullscreen(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_view* view = wl_container_of(listener, view, xwayland_request_fullscreen);
    if (!view || !view->xwayland_surface)
    {
        return;
    }

    xwayland_view_apply_special_state(view, view->maximized, view->xwayland_surface->fullscreen);
}

void wd_xwayland_set_minimized(struct wd_view* view, bool minimize) {
    if (!view || !view->xwayland_surface || !view->server)
    {
        return;
    }

    view->server->taskbar.dirty = true;
    view->minimized = minimize;
    wlr_xwayland_surface_set_minimized(view->xwayland_surface, minimize);
    if (view->scene_tree)
    {
        const bool associated     = view->xwayland_surface->surface != NULL;
        const bool surface_mapped = associated && view->xwayland_surface->surface->mapped;
        wlr_scene_node_set_enabled(&view->scene_tree->node, wd_xwayland_should_show(associated, view->mapped && surface_mapped, minimize));
    }

    if (minimize && view->server->focused_view == view)
    {
        xwayland_view_clear_focus_and_grabs(view);
        wd_scene_focus_topmost(view->server, view);
    }
    else if (!minimize)
    {
        wd_scene_focus_view(view);
    }

    xwayland_mark_scene_dirty(view);
}

static void handle_xwayland_request_minimize(struct wl_listener* listener, void* data) {
    struct wd_view*                     view  = wl_container_of(listener, view, xwayland_request_minimize);
    struct wlr_xwayland_minimize_event* event = data;

    if (!view || !view->xwayland_surface || !view->server)
    {
        return;
    }

    const bool minimize = event ? event->minimize : view->xwayland_surface->minimized;
    wd_xwayland_set_minimized(view, minimize);
}

static void handle_xwayland_request_close(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_view* view = wl_container_of(listener, view, xwayland_request_close);
    if (!view || !view->xwayland_surface)
    {
        return;
    }

    wlr_xwayland_surface_close(view->xwayland_surface);
}

static void handle_xwayland_request_move(struct wl_listener* listener, void* data) {
    (void)data;
    struct wd_view* view = wl_container_of(listener, view, xwayland_request_move);
    if (!view || !view->mapped || view->maximized || view->fullscreen)
    {
        return;
    }

    wd_scene_focus_view(view);
    wd_pointer_begin_move(view->server, view);
}

static void handle_xwayland_request_resize(struct wl_listener* listener, void* data) {
    struct wd_view*                   view  = wl_container_of(listener, view, xwayland_request_resize);
    struct wlr_xwayland_resize_event* event = data;
    if (!view || !view->mapped || !event || event->edges == WLR_EDGE_NONE || view->maximized || view->fullscreen)
    {
        return;
    }

    wd_scene_focus_view(view);
    wd_pointer_begin_resize(view->server, view, event->edges);
}

/* Override-redirect windows bypass the X11 window manager when configuring
 * themselves. ConfigureNotify (set_geometry), not request_configure, is their
 * authoritative position. Keep rendering and pointer hit testing in sync. */
static void handle_xwayland_set_geometry(struct wl_listener* listener, void* data) {
    (void)data;
    struct wd_view* view = wl_container_of(listener, view, xwayland_set_geometry);
    if (!view->xwayland_surface || xwayland_view_is_managed(view))
    {
        return;
    }

    view->x = view->xwayland_surface->x;
    view->y = view->xwayland_surface->y;
    wd_scene_set_view_position(view);
    if (view->mapped)
    {
        /* The old dimensions may no longer be available. Invalidate both
         * the previous popup footprint and its new one conservatively. */
        xwayland_mark_scene_dirty(view);
    }
}

static void handle_xwayland_request_configure(struct wl_listener* listener, void* data) {
    struct wd_view*                              view  = wl_container_of(listener, view, xwayland_request_configure);
    struct wlr_xwayland_surface_configure_event* event = data;

    if (!view || !view->xwayland_surface || !event)
    {
        return;
    }

#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
    if (view->server)
    {
        ++view->server->compositor_capture.x11_configures;
    }
#endif
    int old_x = view->x;
    int old_y = view->y;

    int      target_x = event->x;
    int      target_y = event->y;
    uint16_t width    = xwayland_configure_width(view, event->width);
    uint16_t height   = xwayland_configure_height(view, event->height);

    /* Managed X11 windows can issue stale configure requests during display
     * mode changes. Keep fullscreen/maximized content in the output geometry. */
    if (xwayland_view_is_managed(view) && (view->fullscreen || view->maximized))
    {
        target_x = 0;
        target_y = 0;
        width    = xwayland_view_display_width(view);
        height   = xwayland_view_display_height(view);
    }
    WD_LOG_DEBUG("Xwayland lifecycle event=request_configure window=0x%08x (%u) view=%p "
                 "requested=%ux%u+%d+%d fullscreen=%d maximized=%d",
                 (unsigned)view->xwayland_surface->window_id, (unsigned)view->xwayland_surface->window_id, (void*)view,
                 (unsigned)event->width, (unsigned)event->height, event->x, event->y, view->fullscreen ? 1 : 0, view->maximized ? 1 : 0);
    view->x = target_x;
    view->y = target_y;

    xwayland_log_configure(view, "request_configure", target_x, target_y, width, height);
    wlr_xwayland_surface_configure(view->xwayland_surface, target_x, target_y, width, height);
    wd_scene_set_view_position(view);
    xwayland_view_update_decoration(view);

    if (view->server)
    {
        xwayland_mark_configure_dirty(view, old_x, old_y);
    }
}

static void handle_xwayland_surface_destroy(struct wl_listener* listener, void* data) {
    (void)data;

    struct wd_view* view = wl_container_of(listener, view, xwayland_destroy);
    if (!view)
    {
        return;
    }

    const uint32_t window_id = view->xwayland_surface ? view->xwayland_surface->window_id : 0u;
    WD_LOG_DEBUG("Xwayland lifecycle event=destroy window=0x%08x (%u) view=%p "
                 "mapped=%d associated=%d scene_tree=%p",
                 (unsigned)window_id, (unsigned)window_id, (void*)view, view->mapped ? 1 : 0,
                 view->xwayland_surface && view->xwayland_surface->surface ? 1 : 0, (void*)view->scene_tree);
    struct wd_server* server      = view->server;
    bool              was_focused = server && server->focused_view == view;

    if (view->xwayland_surface && view->xwayland_surface->data == view)
    {
        view->xwayland_surface->data = NULL;
    }

    xwayland_view_clear_focus_and_grabs(view);

    remove_listener_if_linked(&view->xwayland_destroy);
    remove_listener_if_linked(&view->xwayland_associate);
    remove_listener_if_linked(&view->xwayland_dissociate);
    remove_listener_if_linked(&view->xwayland_map);
    remove_listener_if_linked(&view->xwayland_unmap);
    remove_listener_if_linked(&view->xwayland_commit);
    remove_listener_if_linked(&view->xwayland_map_request);
    remove_listener_if_linked(&view->xwayland_request_configure);
    remove_listener_if_linked(&view->xwayland_set_geometry);
    remove_listener_if_linked(&view->xwayland_request_move);
    remove_listener_if_linked(&view->xwayland_request_resize);
    remove_listener_if_linked(&view->xwayland_request_maximize);
    remove_listener_if_linked(&view->xwayland_request_fullscreen);
    remove_listener_if_linked(&view->xwayland_request_minimize);
    remove_listener_if_linked(&view->xwayland_request_close);
    remove_listener_if_linked(&view->set_app_id);
    remove_listener_if_linked(&view->set_title);

    if (server)
    {
        struct wd_view* child;
        wl_list_for_each(child, &server->views, link) {
            if (child->parent == view)
            {
                child->parent = NULL;
            }
        }
    }

    wd_taskbar_remove(view);
    if (view->link.prev && view->link.next)
    {
        wl_list_remove(&view->link);
        wl_list_init(&view->link);
    }

    if (was_focused)
    {
        wd_scene_focus_topmost(server, view);
    }

    if (view->scene_tree)
    {
        view->scene_tree->node.data = NULL;
        wlr_scene_node_destroy(&view->scene_tree->node);
        view->scene_tree                       = NULL;
        view->xwayland_surface_tree            = NULL;
        view->xwayland_titlebar_rect           = NULL;
        view->xwayland_close_rect              = NULL;
        view->xwayland_maximize_rect           = NULL;
        view->xwayland_minimize_rect           = NULL;
        view->xwayland_decoration_layout_valid = false;
    }

    WD_LOG_DEBUG("Xwayland lifecycle event=destroy_done window=0x%08x (%u) view=%p", (unsigned)window_id, (unsigned)window_id, (void*)view);
    free(view->app_id);
    free(view->title);
    free(view);

    if (server)
    {
        wd_server_mark_scene_dirty(server);
    }
}

static void handle_new_xwayland_surface(struct wl_listener* listener, void* data) {
    struct wd_server*            server   = wl_container_of(listener, server, new_xwayland_surface);
    struct wlr_xwayland_surface* xsurface = data;

    if (!server || !xsurface || !server->scene)
    {
        return;
    }

    struct wd_view* view = calloc(1, sizeof(*view));
    if (!view)
    {
        return;
    }

    wl_list_init(&view->link);
    wl_list_init(&view->xwayland_destroy.link);
    wl_list_init(&view->xwayland_associate.link);
    wl_list_init(&view->xwayland_dissociate.link);
    wl_list_init(&view->xwayland_map.link);
    wl_list_init(&view->xwayland_unmap.link);
    wl_list_init(&view->xwayland_commit.link);
    wl_list_init(&view->xwayland_map_request.link);
    wl_list_init(&view->xwayland_request_configure.link);
    wl_list_init(&view->xwayland_set_geometry.link);
    wl_list_init(&view->xwayland_request_move.link);
    wl_list_init(&view->xwayland_request_resize.link);
    wl_list_init(&view->xwayland_request_maximize.link);
    wl_list_init(&view->xwayland_request_fullscreen.link);
    wl_list_init(&view->xwayland_request_minimize.link);
    wl_list_init(&view->xwayland_request_close.link);

    view->server           = server;
    view->xwayland_surface = xsurface;
    xsurface->data         = view;
    view->set_title.notify  = task_title_changed;
    view->set_app_id.notify = task_class_changed;
    wl_signal_add(&xsurface->events.set_title, &view->set_title);
    wl_signal_add(&xsurface->events.set_class, &view->set_app_id);
    view->x                = xsurface->x;
    view->y                = xsurface->y;
    view->positioned       = true;

    xwayland_view_update_metadata(view);

    wl_list_insert(server->views.prev, &view->link);
    wl_list_insert(server->taskbar.tasks.prev, &view->task_link);

    WD_LOG_DEBUG("Xwayland lifecycle event=new_surface window=0x%08x (%u) view=%p "
                 "geom=%dx%d+%d+%d associated=%d",
                 (unsigned)xsurface->window_id, (unsigned)xsurface->window_id, (void*)view, (int)xsurface->width, (int)xsurface->height,
                 (int)xsurface->x, (int)xsurface->y, xsurface->surface ? 1 : 0);

    view->xwayland_destroy.notify = handle_xwayland_surface_destroy;
    wl_signal_add(&xsurface->events.destroy, &view->xwayland_destroy);

    view->xwayland_associate.notify = handle_xwayland_associate;
    wl_signal_add(&xsurface->events.associate, &view->xwayland_associate);

    view->xwayland_dissociate.notify = handle_xwayland_dissociate;
    wl_signal_add(&xsurface->events.dissociate, &view->xwayland_dissociate);

    view->xwayland_map_request.notify = handle_xwayland_map_request;
    wl_signal_add(&xsurface->events.map_request, &view->xwayland_map_request);

    view->xwayland_request_configure.notify = handle_xwayland_request_configure;
    wl_signal_add(&xsurface->events.request_configure, &view->xwayland_request_configure);

    view->xwayland_set_geometry.notify = handle_xwayland_set_geometry;
    wl_signal_add(&xsurface->events.set_geometry, &view->xwayland_set_geometry);

    view->xwayland_request_move.notify = handle_xwayland_request_move;
    wl_signal_add(&xsurface->events.request_move, &view->xwayland_request_move);

    view->xwayland_request_resize.notify = handle_xwayland_request_resize;
    wl_signal_add(&xsurface->events.request_resize, &view->xwayland_request_resize);

    view->xwayland_request_maximize.notify = handle_xwayland_request_maximize;
    wl_signal_add(&xsurface->events.request_maximize, &view->xwayland_request_maximize);

    view->xwayland_request_fullscreen.notify = handle_xwayland_request_fullscreen;
    wl_signal_add(&xsurface->events.request_fullscreen, &view->xwayland_request_fullscreen);

    view->xwayland_request_minimize.notify = handle_xwayland_request_minimize;
    wl_signal_add(&xsurface->events.request_minimize, &view->xwayland_request_minimize);

    view->xwayland_request_close.notify = handle_xwayland_request_close;
    wl_signal_add(&xsurface->events.request_close, &view->xwayland_request_close);

    if (xsurface->surface)
    {
        xwayland_view_associate(view);
    }
}

bool wd_xwayland_view_decoration_at(struct wd_view* view, double sx, double sy) {
    return xwayland_decoration_part_at(view, sx, sy) != WD_XWAYLAND_DECORATION_NONE;
}

bool wd_xwayland_view_handle_decoration_press(struct wd_view* view, double sx, double sy) {
    enum wd_xwayland_decoration_part part = xwayland_decoration_part_at(view, sx, sy);

    if (!view || !view->xwayland_surface || !view->server || part == WD_XWAYLAND_DECORATION_NONE)
    {
        return false;
    }

    wd_scene_focus_view(view);

    switch (part)
    {
    case WD_XWAYLAND_DECORATION_CLOSE:
        wlr_xwayland_surface_close(view->xwayland_surface);
        return true;
    case WD_XWAYLAND_DECORATION_MAXIMIZE:
        xwayland_view_set_maximized(view, !view->maximized);
        return true;
    case WD_XWAYLAND_DECORATION_MINIMIZE:
        wd_xwayland_set_minimized(view, true);
        return true;
    case WD_XWAYLAND_DECORATION_TITLEBAR:
        wd_pointer_begin_move(view->server, view);
        return true;
    case WD_XWAYLAND_DECORATION_NONE:
        break;
    }

    return false;
}

// xkbcomp inherits stderr from Xwayland and bypasses the wlroots logger.
// wlroots 0.20 emits events.start immediately before forking on the compositor
// thread. Only arm that fork. The parent and unrelated children keep stderr.
struct wd_xwayland_log_pipe {
    struct wl_listener      start;
    struct wl_event_source* source;
    int                     fds[2];
    struct wd_xkb_log       filter;
};

static _Thread_local int xwayland_stderr = -1;
static pthread_once_t    log_hook_once   = PTHREAD_ONCE_INIT;
static bool              log_hook_ready;

static void disarm_stderr(void) {
    xwayland_stderr = -1;
}

static void redirect_child_stderr(void) {
    if (xwayland_stderr >= 0)
    {
        (void)dup2(xwayland_stderr, STDERR_FILENO);
        disarm_stderr();
    }
}

static void register_log_hook(void) {
    log_hook_ready = pthread_atfork(NULL, disarm_stderr, redirect_child_stderr) == 0;
}

static void xwayland_start(struct wl_listener* listener, void* data) {
    (void)data;
    struct wd_xwayland_log_pipe* log = wl_container_of(listener, log, start);
    xwayland_stderr                  = log->fds[1];
}

static int drain_xwayland_log(int fd, uint32_t mask, void* data) {
    (void)mask;
    struct wd_xwayland_log_pipe* log = data;
    char                         buffer[2048];
    for (unsigned i = 0; i < 32; ++i)
    {
        const ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n > 0)
            wd_xkb_log_write(&log->filter, stderr, buffer, (size_t)n);
        else if (n == 0 || errno != EINTR)
            break;
    }
    return 0;
}

static struct wd_xwayland_log_pipe* open_xwayland_log(struct wd_server* server) {
    pthread_once(&log_hook_once, register_log_hook);
    if (!log_hook_ready)
        return NULL;
    struct wd_xwayland_log_pipe* log = calloc(1, sizeof(*log));
    if (!log)
        return NULL;
    if (pipe2(log->fds, O_CLOEXEC) < 0)
    {
        free(log);
        return NULL;
    }

    if (log->fds[0] > STDERR_FILENO && fcntl(log->fds[0], F_SETFL, O_NONBLOCK) == 0)
        log->source =
            wl_event_loop_add_fd(wl_display_get_event_loop(server->display), log->fds[0], WL_EVENT_READABLE, drain_xwayland_log, log);
    if (!log->source)
    {
        close(log->fds[0]);
        close(log->fds[1]);
        free(log);
        return NULL;
    }
    log->start.notify = xwayland_start;
    wl_signal_add(&server->xwayland->server->events.start, &log->start);
    return log;
}

bool wd_xwayland_init(struct wd_server* server) {
    if (!server || !server->display || !server->compositor)
    {
        return false;
    }

    server->xwayland = wlr_xwayland_create(server->display, server->compositor, true);
    if (!server->xwayland)
    {
        WD_LOG_ERROR("failed to create Xwayland");
        return false;
    }

    if (!wd_log_is_verbose())
    {
        // On setup failure leave Xwayland diagnostics unfiltered.
        server->xwayland_log = open_xwayland_log(server);
    }

    wl_list_init(&server->xwayland_ready.link);
    wl_list_init(&server->new_xwayland_surface.link);

    server->xwayland_ready.notify = handle_xwayland_ready;
    wl_signal_add(&server->xwayland->events.ready, &server->xwayland_ready);

    server->new_xwayland_surface.notify = handle_new_xwayland_surface;
    wl_signal_add(&server->xwayland->events.new_surface, &server->new_xwayland_surface);

    if (server->xwayland->display_name)
    {
        WD_LOG_INFO("Xwayland enabled on DISPLAY=%s", server->xwayland->display_name);
    }
    else
    {
        WD_LOG_INFO("Xwayland enabled");
    }

    return true;
}

void wd_xwayland_destroy(struct wd_server* server) {
    if (!server)
    {
        return;
    }

    struct wd_xwayland_log_pipe* log = server->xwayland_log;
    if (log)
        remove_listener_if_linked(&log->start);
    remove_listener_if_linked(&server->xwayland_ready);
    remove_listener_if_linked(&server->new_xwayland_surface);

    if (server->xwayland)
    {
        wlr_xwayland_destroy(server->xwayland);
        server->xwayland = NULL;
    }
    if (log)
    {
        wl_event_source_remove(log->source);
        close(log->fds[1]);
        drain_xwayland_log(log->fds[0], 0, log);
        wd_xkb_log_finish(&log->filter, stderr);
        close(log->fds[0]);
        free(log);
        server->xwayland_log = NULL;
    }
}

#endif
