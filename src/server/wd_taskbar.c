#include "wd_server_internal.h"
#include "waydisplay/wd_input.h"

#include <drm_fourcc.h>
#include <pango/pangocairo.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include <wlr/interfaces/wlr_buffer.h>

enum { BAR_HEIGHT = 36, BUTTON_HEIGHT = 30, BUTTON_WIDTH = 212, GAP = 4 };

/* Immutable once handed to wlroots. Retained scene buffers stay valid while a
 * renderer is using them, including when the application is destroyed. */
struct button_pixels {
    struct wlr_buffer base;
    cairo_surface_t*  image;
};

static void destroy_pixels(struct wlr_buffer* base) {
    struct button_pixels* pixels = (struct button_pixels*)base;
    cairo_surface_destroy(pixels->image);
    wlr_buffer_finish(base);
    free(pixels);
}

static bool begin_read(struct wlr_buffer* base, uint32_t flags, void** data, uint32_t* format, size_t* stride) {
    if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE)
    {
        return false;
    }
    cairo_surface_t* image = ((struct button_pixels*)base)->image;
    *data                  = cairo_image_surface_get_data(image);
    *stride                = (size_t)cairo_image_surface_get_stride(image);
    *format                = DRM_FORMAT_XRGB8888;
    return true;
}

static void end_read(struct wlr_buffer* base) {
    (void)base;
}

static const struct wlr_buffer_impl pixels_impl = {
    .destroy               = destroy_pixels,
    .begin_data_ptr_access = begin_read,
    .end_data_ptr_access   = end_read,
};

static bool draw_icon(cairo_t* cr, struct wd_view* view) {
    if (!view->toplevel_icon)
    {
        return false;
    }
    struct wlr_xdg_toplevel_icon_v1_buffer* item;
    wl_list_for_each(item, &view->toplevel_icon->buffers, link) {
        struct wlr_buffer* b = item->buffer;
        if (b->width <= 0 || b->width > 256 || b->height != b->width)
        {
            continue;
        }
        uint32_t format;
        size_t   stride;
        void*    data;
        if (!wlr_buffer_begin_data_ptr_access(b, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format, &stride))
        {
            continue;
        }
        bool ok = false;
        if ((format == DRM_FORMAT_ARGB8888 || format == DRM_FORMAT_XRGB8888) && stride >= (size_t)b->width * 4 && stride <= INT_MAX)
        {
            cairo_format_t   fmt  = format == DRM_FORMAT_ARGB8888 ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24;
            cairo_surface_t* icon = cairo_image_surface_create_for_data(data, fmt, b->width, b->height, (int)stride);
            if (cairo_surface_status(icon) == CAIRO_STATUS_SUCCESS)
            {
                cairo_save(cr);
                cairo_translate(cr, 8, 5);
                cairo_scale(cr, 20.0 / b->width, 20.0 / b->height);
                cairo_set_source_surface(cr, icon, 0, 0);
                cairo_paint(cr);
                cairo_restore(cr);
                ok = true;
            }
            cairo_surface_destroy(icon);
        }
        wlr_buffer_end_data_ptr_access(b);
        if (ok)
        {
            return true;
        }
    }
    return false;
}

static struct wlr_buffer* render_button(struct wd_view* view, int width, bool active) {
    struct button_pixels* pixels = calloc(1, sizeof(*pixels));
    if (!pixels)
    {
        return NULL;
    }
    pixels->image = cairo_image_surface_create(CAIRO_FORMAT_RGB24, width, BUTTON_HEIGHT);
    cairo_t* cr   = cairo_create(pixels->image);
    if (active)
    {
        cairo_set_source_rgb(cr, .14, .25, .35);
    }
    else
    {
        cairo_set_source_rgb(cr, .11, .15, .21);
    }
    cairo_paint(cr);
    cairo_set_source_rgb(cr, .32, .81, .92);
    if (active)
    {
        cairo_rectangle(cr, 0, BUTTON_HEIGHT - 2, width, 2);
        cairo_fill(cr);
    }

    if (width >= 30 && !draw_icon(cr, view))
    {
        /* A window glyph for applications without a usable pixel icon. */
        cairo_set_line_width(cr, 1.5);
        cairo_rectangle(cr, 9, 8, 16, 13);
        cairo_move_to(cr, 9, 12);
        cairo_line_to(cr, 25, 12);
        cairo_stroke(cr);
    }
    if (width > 44)
    {
        const char* label = view->title && *view->title ? view->title : view->app_id;
        if (!label || !*label)
        {
            label = "Window";
        }
        PangoLayout*          layout = pango_cairo_create_layout(cr);
        PangoFontDescription* font   = pango_font_description_from_string("Sans 13px");
        pango_layout_set_font_description(layout, font);
        pango_font_description_free(font);
        pango_layout_set_single_paragraph_mode(layout, TRUE);
        pango_layout_set_width(layout, (width - 40) * PANGO_SCALE);
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
        char* text = g_utf8_make_valid(label, (gssize)strnlen(label, 512));
        pango_layout_set_text(layout, text, -1);
        g_free(text);
        int height = 0;
        pango_layout_get_pixel_size(layout, NULL, &height);
        if (view->minimized)
        {
            cairo_set_source_rgb(cr, .59, .65, .73);
        }
        else
        {
            cairo_set_source_rgb(cr, .94, .97, 1);
        }
        cairo_move_to(cr, 33, (BUTTON_HEIGHT - height) / 2);
        pango_cairo_show_layout(cr, layout);
        g_object_unref(layout);
    }
    cairo_status_t status = cairo_status(cr);
    cairo_destroy(cr);
    if (status != CAIRO_STATUS_SUCCESS)
    {
        cairo_surface_destroy(pixels->image);
        free(pixels);
        return NULL;
    }
    cairo_surface_flush(pixels->image);
    wlr_buffer_init(&pixels->base, &pixels_impl, width, BUTTON_HEIGHT);
    return &pixels->base;
}

static bool eligible(struct wd_view* view) {
#if WAYDISPLAY_ENABLE_XWAYLAND
    if (view->xwayland_surface && view->xwayland_surface->override_redirect)
    {
        return false;
    }
#endif
    return view->mapped && view->scene_tree;
}

void wd_taskbar_remove(struct wd_view* view) {
    if (view->task_button)
    {
        wd_server_mark_scene_node_dirty(view->server, &view->task_button->node);
        wlr_scene_node_destroy(&view->task_button->node);
    }
    wl_list_remove(&view->task_link);
    view->server->taskbar.dirty = true;
}

uint32_t wd_taskbar_work_height(struct wd_server* server, uint32_t height) {
    return !server->taskbar.hidden && height >= 2 * BAR_HEIGHT ? height - BAR_HEIGHT : height;
}

void wd_taskbar_toggle(struct wd_server* server) {
    server->taskbar.hidden = !server->taskbar.hidden;
    server->taskbar.dirty  = true;
    wd_scene_handle_output_resize(server);
#if WAYDISPLAY_ENABLE_XWAYLAND
    wd_xwayland_handle_output_resize(server);
#endif
    WD_LOG_INFO("taskbar visibility=%s", server->taskbar.hidden ? "hidden" : "shown");
}

/* Only metadata, focus, mapping and output changes schedule this pass. */
void wd_taskbar_refresh(struct wd_server* server) {
    struct wd_taskbar* bar = &server->taskbar;
    bar->dirty             = false;
    const double scale     = server->output_scale > 0 ? server->output_scale : 1;
    int          width     = (int)(server->display_width / scale);
    int          height    = (int)(server->display_height / scale);
    bool visible = !bar->hidden && height >= 2 * BAR_HEIGHT && width > 0 && !(server->focused_view && server->focused_view->fullscreen);
    /* The solid background is a rect, outside the scene buffer iterator.
     * Damage the whole strip only for visibility and geometry changes. */
    if (bar->height && (!visible || bar->width != width || bar->y != height - BAR_HEIGHT))
    {
        wd_server_mark_rect_dirty(server, 0, (int)(bar->y * scale), (int)server->display_width, (int)(BAR_HEIGHT * scale) + 2);
    }
    if (!visible)
    {
        if (bar->tree)
        {
            wlr_scene_node_set_enabled(&bar->tree->node, false);
        }
        bar->height = 0;
        return;
    }
    if (!bar->tree)
    {
        const float bg[] = {.055f, .082f, .125f, 1};
        bar->tree        = wlr_scene_tree_create(&server->scene->tree);
        if (!bar->tree)
        {
            return;
        }
        bar->background = wlr_scene_rect_create(bar->tree, width, BAR_HEIGHT, bg);
        if (!bar->background)
        {
            wlr_scene_node_destroy(&bar->tree->node);
            bar->tree = NULL;
            return;
        }
    }
    bool resized = !bar->height || bar->width != width || bar->y != height - BAR_HEIGHT;
    bar->width   = width;
    bar->height  = BAR_HEIGHT;
    bar->y       = height - BAR_HEIGHT;
    wlr_scene_node_set_position(&bar->tree->node, 0, bar->y);
    wlr_scene_node_set_enabled(&bar->tree->node, true);
    wlr_scene_rect_set_size(bar->background, width, BAR_HEIGHT);
    if (resized)
    {
        wd_server_mark_rect_dirty(server, 0, (int)(bar->y * scale), (int)server->display_width, (int)(BAR_HEIGHT * scale) + 2);
    }

    struct wd_view* view;
    int             count = 0;
    wl_list_for_each(view, &bar->tasks, task_link) {
        if (eligible(view))
        {
            ++count;
        }
    }
    int step = count ? (width - GAP) / count : 0;
    if (step > BUTTON_WIDTH)
    {
        step = BUTTON_WIDTH;
    }
    int x    = step > GAP ? GAP : 0;
    int size = step > GAP ? step - GAP : step;
    wl_list_for_each(view, &bar->tasks, task_link) {
        if (!eligible(view) || size <= 0)
        {
            if (view->task_button)
            {
                wd_server_mark_scene_node_dirty(server, &view->task_button->node);
                wlr_scene_node_destroy(&view->task_button->node);
                view->task_button = NULL;
            }
            continue;
        }
        bool active = server->focused_view == view;
        bool redraw = !view->task_button || view->task_dirty || view->task_active != active || view->task_minimized != view->minimized ||
                      view->task_width != size;
        bool moved = x != view->task_x;
        if ((redraw || moved) && view->task_button)
        {
            wd_server_mark_scene_node_dirty(server, &view->task_button->node);
        }
        if (redraw)
        {
            struct wlr_buffer* pixels = render_button(view, size, active);
            if (pixels)
            {
                if (!view->task_button)
                {
                    view->task_button = wlr_scene_buffer_create(bar->tree, pixels);
                }
                else
                {
                    wlr_scene_buffer_set_buffer(view->task_button, pixels);
                }
                wlr_buffer_drop(pixels);
                view->task_active    = active;
                view->task_minimized = view->minimized;
                view->task_width     = size;
                view->task_dirty     = false;
            }
        }
        if (view->task_button && (redraw || moved))
        {
            view->task_x = x;
            wlr_scene_node_set_position(&view->task_button->node, x, 3);
            wd_server_mark_scene_node_dirty(server, &view->task_button->node);
        }
        x += step;
    }
}

bool wd_taskbar_pointer(struct wd_server* server, double x, double y, uint16_t button, bool pressed) {
    struct wd_taskbar* bar = &server->taskbar;
    if (bar->grabbed_button)
    {
        if (button == bar->grabbed_button && !pressed)
        {
            bar->grabbed_button = 0;
        }
        return true;
    }
    if (!bar->height || y < bar->y || y >= bar->y + bar->height || x < 0 || x >= bar->width)
    {
        return false;
    }
    wd_cursor_set_shape(server, WD_CURSOR_SHAPE_DEFAULT);
    wd_pointer_clear_focus(server);
    if (!button || !pressed)
    {
        return true;
    }
    bar->grabbed_button = button;
    struct wd_view* view;
    wl_list_for_each(view, &bar->tasks, task_link) {
        if (!eligible(view) || !view->task_button || x < view->task_x || x >= view->task_x + view->task_width)
        {
            continue;
        }
        if (button == WD_INPUT_BUTTON_LEFT)
        {
            bool minimize = server->focused_view == view;
            WD_LOG_INFO("taskbar action=%s slot_x=%d", minimize ? "minimize" : view->minimized ? "restore" : "focus", view->task_x);
            if (minimize)
            {
                wd_scene_minimize(view);
            }
            else
            {
                wd_scene_focus_view(view);
            }
        }
        break;
    }
    return true;
}

/* Snapshot ranks on the first Tab. Raising a window changes stacking order
 * immediately but must not collapse a held-Alt cycle into a two-window loop. */
void wd_taskbar_cycle(struct wd_server* server, bool reverse) {
    struct wd_view* view;
    if (!server->taskbar.cycling)
    {
        unsigned rank = 0;
        wl_list_for_each_reverse(view, &server->views, link) {
            view->switch_rank = eligible(view) ? ++rank : 0;
        }
    }
    unsigned        current = server->focused_view ? server->focused_view->switch_rank : 0;
    struct wd_view* next    = NULL;
    struct wd_view* wrap    = NULL;
    wl_list_for_each(view, &server->taskbar.tasks, task_link) {
        unsigned rank = view->switch_rank;
        if (!rank || !eligible(view))
        {
            continue;
        }
        if (!wrap || (reverse ? rank > wrap->switch_rank : rank < wrap->switch_rank))
        {
            wrap = view;
        }
        if ((reverse ? rank < current : rank > current) && (!next || (reverse ? rank > next->switch_rank : rank < next->switch_rank)))
        {
            next = view;
        }
    }
    if (!next)
    {
        next = wrap;
    }
    if (next)
    {
        wd_scene_focus_view(next);
        WD_LOG_INFO("window switch direction=%s rank=%u", reverse ? "reverse" : "forward", next->switch_rank);
    }
}
