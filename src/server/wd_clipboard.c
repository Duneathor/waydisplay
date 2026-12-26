#include "waydisplay/wd_input.h"
#include "waydisplay/wd_selection.h"
#include "waydisplay/wd_time.h"
#include "wd_async_tcp.h"
#include "wd_selection_capture.h"
#include "wd_server_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <wayland-util.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>
#include <xkbcommon/xkbcommon.h>

struct wd_remote_data_source {
    struct wlr_data_source source;
    struct wd_server*      server;
    uint8_t*               text;
    uint32_t               text_size;
};

struct wd_remote_primary_source {
    struct wlr_primary_selection_source source;
    struct wd_server*                   server;
    uint8_t*                            text;
    uint32_t                            text_size;
};

struct wd_selection_capture {
    struct wd_server*                  server;
    bool                               primary;
    int                                read_fd;
    struct wl_event_source*            read_source;
    struct wl_event_source*            timeout_source;
    struct wd_selection_capture_buffer buffer;
};

struct wd_selection_transfer {
    struct wd_server*             server;
    struct wd_selection_transfer* next;
    int                           fd;
    struct wl_event_source*       write_source;
    struct wl_event_source*       timeout_source;
    uint8_t*                      text;
    uint32_t                      text_size;
    uint32_t                      offset;
    bool                          primary;
};

static struct wd_selection_capture** selection_capture_slot(struct wd_server* server, bool primary) {
    return primary ? &server->primary_capture : &server->clipboard_capture;
}

static struct wd_selection_delivery* local_selection_delivery(struct wd_server* server, bool primary) {
    return primary ? &server->local_primary : &server->local_clipboard;
}

static void mark_local_selection_unknown(struct wd_server* server, bool primary) {
    if (server)
    {
        pthread_mutex_lock(&server->net.lock);
        wd_selection_delivery_mark_unknown(local_selection_delivery(server, primary));
        pthread_mutex_unlock(&server->net.lock);
    }
}

static void store_local_selection(struct wd_server* server, bool primary, uint8_t* text, uint32_t text_size) {
    if (!server)
    {
        free(text);
        return;
    }
    pthread_mutex_lock(&server->net.lock);
    const bool stored = wd_selection_delivery_set_owned(local_selection_delivery(server, primary), text, text_size);
    pthread_mutex_unlock(&server->net.lock);
    if (!stored)
    {
        return;
    }

    WD_LOG_DEBUG("captured local %s selection (%u bytes)", primary ? "primary" : "clipboard", text_size);
}

static void selection_capture_finish(struct wd_selection_capture* capture, bool complete) {
    if (!capture)
    {
        return;
    }

    struct wd_server*             server = capture->server;
    struct wd_selection_capture** slot   = selection_capture_slot(server, capture->primary);
    if (*slot == capture)
    {
        *slot = NULL;
    }

    if (capture->read_source)
    {
        wl_event_source_remove(capture->read_source);
        capture->read_source = NULL;
    }
    if (capture->timeout_source)
    {
        wl_event_source_remove(capture->timeout_source);
        capture->timeout_source = NULL;
    }
    if (capture->read_fd >= 0)
    {
        close(capture->read_fd);
        capture->read_fd = -1;
    }

    if (complete)
    {
        uint8_t* text      = NULL;
        uint32_t text_size = 0;
        if (wd_selection_capture_buffer_finish(&capture->buffer, &text, &text_size))
        {
            store_local_selection(server, capture->primary, text, text_size);
        }
        else
        {
            mark_local_selection_unknown(server, capture->primary);
            WD_LOG_WARN("discarding invalid local %s selection", capture->primary ? "primary" : "clipboard");
        }
    }
    else
    {
        mark_local_selection_unknown(server, capture->primary);
    }

    wd_selection_capture_buffer_destroy(&capture->buffer);
    free(capture);
}

static void cancel_selection_capture(struct wd_server* server, bool primary) {
    if (!server)
    {
        return;
    }

    struct wd_selection_capture* capture = *selection_capture_slot(server, primary);
    if (capture)
    {
        selection_capture_finish(capture, false);
    }
}

static int selection_capture_readable(int fd, uint32_t mask, void* data) {
    (void)fd;
    struct wd_selection_capture* capture = data;
    uint8_t                      chunk[8192];

    for (;;)
    {
        ssize_t count = read(capture->read_fd, chunk, sizeof(chunk));
        if (count > 0)
        {
            if (!wd_selection_capture_buffer_append(&capture->buffer, chunk, (size_t)count))
            {
                WD_LOG_WARN("local %s selection exceeds capture limits", capture->primary ? "primary" : "clipboard");
                selection_capture_finish(capture, false);
                return 0;
            }
            continue;
        }

        if (count == 0)
        {
            selection_capture_finish(capture, true);
            return 0;
        }

        if (errno == EINTR)
        {
            continue;
        }
        if (errno == EAGAIN)
        {
            if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) == 0)
            {
                return 0;
            }
            selection_capture_finish(capture, true);
            return 0;
        }

        WD_LOG_WARN("failed to read local %s selection: %s", capture->primary ? "primary" : "clipboard", strerror(errno));
        selection_capture_finish(capture, false);
        return 0;
    }
}

static int selection_capture_timeout(void* data) {
    struct wd_selection_capture* capture = data;
    WD_LOG_WARN("timed out capturing local %s selection", capture->primary ? "primary" : "clipboard");
    selection_capture_finish(capture, false);
    return 0;
}

static const char* choose_text_mime_type(const struct wl_array* mime_types) {
    static const char* const preferred[] = {
        "text/plain;charset=utf-8",
        "UTF8_STRING",
        "text/plain",
    };

    for (size_t preference = 0; preference < sizeof(preferred) / sizeof(preferred[0]); ++preference)
    {
        char** offered;
        wl_array_for_each(offered, mime_types) {
            if (*offered && strcmp(*offered, preferred[preference]) == 0)
            {
                return *offered;
            }
        }
    }
    return NULL;
}

static bool prepare_capture_pipe(int pipe_fds[2]) {
    if (pipe(pipe_fds) != 0)
    {
        return false;
    }

    int read_flags     = fcntl(pipe_fds[0], F_GETFL);
    int read_fd_flags  = fcntl(pipe_fds[0], F_GETFD);
    int write_fd_flags = fcntl(pipe_fds[1], F_GETFD);
    if (read_flags < 0 || read_fd_flags < 0 || write_fd_flags < 0 || fcntl(pipe_fds[0], F_SETFL, read_flags | O_NONBLOCK) != 0 ||
        fcntl(pipe_fds[0], F_SETFD, read_fd_flags | FD_CLOEXEC) != 0 || fcntl(pipe_fds[1], F_SETFD, write_fd_flags | FD_CLOEXEC) != 0)
    {
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return false;
    }
    return true;
}

static struct wd_selection_capture* begin_selection_capture(struct wd_server* server, bool primary, int* out_write_fd) {
    if (out_write_fd)
    {
        *out_write_fd = -1;
    }
    if (!server || !server->event_loop || !out_write_fd)
    {
        return NULL;
    }

    cancel_selection_capture(server, primary);
    mark_local_selection_unknown(server, primary);

    int pipe_fds[2];
    if (!prepare_capture_pipe(pipe_fds))
    {
        WD_LOG_WARN("failed to create local selection capture pipe: %s", strerror(errno));
        return NULL;
    }

    struct wd_selection_capture* capture = calloc(1, sizeof(*capture));
    if (!capture)
    {
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return NULL;
    }

    capture->server  = server;
    capture->primary = primary;
    capture->read_fd = pipe_fds[0];
    wd_selection_capture_buffer_init(&capture->buffer);

    capture->read_source = wl_event_loop_add_fd(server->event_loop, capture->read_fd, WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
                                                selection_capture_readable, capture);
    capture->timeout_source = wl_event_loop_add_timer(server->event_loop, selection_capture_timeout, capture);
    if (!capture->read_source || !capture->timeout_source ||
        wl_event_source_timer_update(capture->timeout_source, WD_SELECTION_CAPTURE_TIMEOUT_MS) != 0)
    {
        if (capture->read_source)
        {
            wl_event_source_remove(capture->read_source);
        }
        if (capture->timeout_source)
        {
            wl_event_source_remove(capture->timeout_source);
        }
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        wd_selection_capture_buffer_destroy(&capture->buffer);
        free(capture);
        return NULL;
    }

    *selection_capture_slot(server, primary) = capture;
    *out_write_fd                            = pipe_fds[1];
    return capture;
}

static void capture_data_source(struct wd_server* server, struct wlr_data_source* source) {
    cancel_selection_capture(server, false);
    if (!source)
    {
        store_local_selection(server, false, NULL, 0);
        return;
    }

    const char* mime_type = choose_text_mime_type(&source->mime_types);
    char**      offered;
    wl_array_for_each(offered, &source->mime_types) {
        if (*offered && !strcmp(*offered, "image/png"))
        {
            mime_type = *offered;
            break;
        }
    }
    if (!mime_type)
    {
        mark_local_selection_unknown(server, false);
        WD_LOG_DEBUG("local clipboard offers no supported UTF-8 text MIME type");
        return;
    }

    int write_fd = -1;
    struct wd_selection_capture* capture  = begin_selection_capture(server, false, &write_fd);
    if (!capture)
    {
        return;
    }

    capture->buffer.png = !strcmp(mime_type, "image/png");
    WD_LOG_DEBUG("capturing local clipboard selection as %s", mime_type);
    wlr_data_source_send(source, mime_type, write_fd);
}

static void capture_primary_source(struct wd_server* server, struct wlr_primary_selection_source* source) {
    cancel_selection_capture(server, true);
    if (!source)
    {
        store_local_selection(server, true, NULL, 0);
        return;
    }

    const char* mime_type = choose_text_mime_type(&source->mime_types);
    if (!mime_type)
    {
        mark_local_selection_unknown(server, true);
        WD_LOG_DEBUG("local primary selection offers no supported UTF-8 text MIME type");
        return;
    }

    int write_fd = -1;
    if (!begin_selection_capture(server, true, &write_fd))
    {
        return;
    }

    WD_LOG_DEBUG("capturing local primary selection as %s", mime_type);
    wlr_primary_selection_source_send(source, mime_type, write_fd);
}

static bool is_text_mime_type(const char* mime_type) {
    return mime_type && (strcmp(mime_type, "text/plain;charset=utf-8") == 0 || strcmp(mime_type, "text/plain") == 0 ||
                         strcmp(mime_type, "UTF8_STRING") == 0 || strcmp(mime_type, "TEXT") == 0 || strcmp(mime_type, "STRING") == 0);
}

static bool add_mime_type(struct wl_array* mime_types, const char* mime_type) {
    if (!mime_types || !mime_type)
    {
        return false;
    }

    char* copy = strdup(mime_type);
    if (!copy)
    {
        return false;
    }

    char** slot = wl_array_add(mime_types, sizeof(*slot));
    if (!slot)
    {
        free(copy);
        return false;
    }

    *slot = copy;
    return true;
}

static bool add_text_mime_types(struct wl_array* mime_types) {
    return add_mime_type(mime_types, "text/plain;charset=utf-8") && add_mime_type(mime_types, "text/plain") &&
           add_mime_type(mime_types, "UTF8_STRING") && add_mime_type(mime_types, "TEXT") && add_mime_type(mime_types, "STRING");
}

static void selection_transfer_unlink(struct wd_selection_transfer* transfer) {
    if (!transfer || !transfer->server)
    {
        return;
    }

    struct wd_selection_transfer** link = &transfer->server->selection_transfers;
    while (*link && *link != transfer)
    {
        link = &(*link)->next;
    }
    if (*link == transfer)
    {
        *link = transfer->next;
    }
}

static void selection_transfer_finish(struct wd_selection_transfer* transfer) {
    if (!transfer)
    {
        return;
    }

    selection_transfer_unlink(transfer);
    if (transfer->write_source)
    {
        wl_event_source_remove(transfer->write_source);
        transfer->write_source = NULL;
    }
    if (transfer->timeout_source)
    {
        wl_event_source_remove(transfer->timeout_source);
        transfer->timeout_source = NULL;
    }
    if (transfer->fd >= 0)
    {
        close(transfer->fd);
        transfer->fd = -1;
    }
    free(transfer->text);
    free(transfer);
}

static int selection_transfer_writable(int fd, uint32_t mask, void* data) {
    (void)fd;
    struct wd_selection_transfer* transfer = data;

    while (transfer->offset < transfer->text_size)
    {
        ssize_t written = write(transfer->fd, transfer->text + transfer->offset, (size_t)(transfer->text_size - transfer->offset));
        if (written > 0)
        {
            transfer->offset += (uint32_t)written;
            continue;
        }
        if (written < 0 && errno == EINTR)
        {
            continue;
        }
        if (written < 0 &&
            (errno == EAGAIN
#if EWOULDBLOCK != EAGAIN
             || errno == EWOULDBLOCK
#endif
             ) &&
            (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) == 0)
        { return 0; }

        WD_LOG_DEBUG("ending remote %s selection delivery after %u/%u bytes: %s", transfer->primary ? "primary" : "clipboard",
                     transfer->offset, transfer->text_size, written < 0 ? strerror(errno) : "peer closed");
        selection_transfer_finish(transfer);
        return 0;
    }

    selection_transfer_finish(transfer);
    return 0;
}

static int selection_transfer_timeout(void* data) {
    struct wd_selection_transfer* transfer = data;
    WD_LOG_WARN("timed out delivering remote %s selection after %u/%u bytes", transfer->primary ? "primary" : "clipboard", transfer->offset,
                transfer->text_size);
    selection_transfer_finish(transfer);
    return 0;
}

static bool begin_selection_transfer(struct wd_server* server, bool primary, int fd, const uint8_t* text, uint32_t text_size) {
    if (!server || !server->event_loop || fd < 0 || (!text && text_size != 0))
    {
        if (fd >= 0)
        {
            close(fd);
        }
        return false;
    }

    if (text_size == 0)
    {
        close(fd);
        return true;
    }

    int flags    = fcntl(fd, F_GETFL);
    int fd_flags = fcntl(fd, F_GETFD);
    if (flags < 0 || fd_flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0 || fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) != 0)
    {
        close(fd);
        return false;
    }

    struct wd_selection_transfer* transfer = calloc(1, sizeof(*transfer));
    if (!transfer)
    {
        close(fd);
        return false;
    }

    transfer->text = malloc(text_size);
    if (!transfer->text)
    {
        close(fd);
        free(transfer);
        return false;
    }
    memcpy(transfer->text, text, text_size);
    transfer->server    = server;
    transfer->fd        = fd;
    transfer->text_size = text_size;
    transfer->primary   = primary;

    transfer->write_source   = wl_event_loop_add_fd(server->event_loop, fd, WL_EVENT_WRITABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
                                                    selection_transfer_writable, transfer);
    transfer->timeout_source = wl_event_loop_add_timer(server->event_loop, selection_transfer_timeout, transfer);
    if (!transfer->write_source || !transfer->timeout_source ||
        wl_event_source_timer_update(transfer->timeout_source, WD_SELECTION_DELIVERY_TIMEOUT_MS) != 0)
    {
        if (transfer->write_source)
        {
            wl_event_source_remove(transfer->write_source);
            transfer->write_source = NULL;
        }
        if (transfer->timeout_source)
        {
            wl_event_source_remove(transfer->timeout_source);
            transfer->timeout_source = NULL;
        }
        close(fd);
        free(transfer->text);
        free(transfer);
        return false;
    }

    transfer->next              = server->selection_transfers;
    server->selection_transfers = transfer;
    (void)selection_transfer_writable(fd, WL_EVENT_WRITABLE, transfer);
    return true;
}

static void remote_data_source_send(struct wlr_data_source* source, const char* mime_type, int fd) {
    struct wd_remote_data_source* remote = wl_container_of(source, remote, source);
    struct wd_server*             server = remote->server;

    if (!server || !mime_type ||
        (wd_selection_is_png(remote->text, remote->text_size) ? strcmp(mime_type, "image/png") != 0 : !is_text_mime_type(mime_type)))
    {
        WD_LOG_DEBUG("rejecting remote clipboard request for mime=%s", mime_type ? mime_type : "(null)");
        close(fd);
        return;
    }

    WD_LOG_DEBUG("sending remote clipboard selection mime=%s size=%u", mime_type, remote->text_size);

    if (!begin_selection_transfer(server, false, fd, remote->text, remote->text_size))
    {
        WD_LOG_WARN("failed to start remote clipboard delivery");
    }
}

static void remote_data_source_destroy(struct wlr_data_source* source) {
    struct wd_remote_data_source* remote = wl_container_of(source, remote, source);

    if (remote->server && remote->server->remote_clipboard_source == source)
    {
        remote->server->remote_clipboard_source = NULL;
    }

    free(remote->text);
    free(remote);
}

static const struct wlr_data_source_impl remote_data_source_impl = {
    .send    = remote_data_source_send,
    .destroy = remote_data_source_destroy,
};

static void remote_primary_source_send(struct wlr_primary_selection_source* source, const char* mime_type, int fd) {
    struct wd_remote_primary_source* remote = wl_container_of(source, remote, source);
    struct wd_server*                server = remote->server;

    if (!server || !is_text_mime_type(mime_type))
    {
        WD_LOG_DEBUG("rejecting remote primary request for mime=%s", mime_type ? mime_type : "(null)");
        close(fd);
        return;
    }

    WD_LOG_DEBUG("sending remote primary selection mime=%s size=%u", mime_type, remote->text_size);

    if (!begin_selection_transfer(server, true, fd, remote->text, remote->text_size))
    {
        WD_LOG_WARN("failed to start remote primary delivery");
    }
}

static void remote_primary_source_destroy(struct wlr_primary_selection_source* source) {
    struct wd_remote_primary_source* remote = wl_container_of(source, remote, source);

    if (remote->server && remote->server->remote_primary_source == source)
    {
        remote->server->remote_primary_source = NULL;
    }

    free(remote->text);
    free(remote);
}

static const struct wlr_primary_selection_source_impl remote_primary_source_impl = {
    .send    = remote_primary_source_send,
    .destroy = remote_primary_source_destroy,
};

static void clear_remote_selection_source(struct wd_server* server, bool primary);

static void handle_request_set_selection(struct wl_listener* listener, void* data) {
    struct wd_server*                            server = wl_container_of(listener, server, request_set_selection);
    struct wlr_seat_request_set_selection_event* event  = data;

    wlr_seat_set_selection(server->seat, event->source, event->serial);
    capture_data_source(server, event->source);
}

static void handle_request_set_primary_selection(struct wl_listener* listener, void* data) {
    struct wd_server*                                    server = wl_container_of(listener, server, request_set_primary_selection);
    struct wlr_seat_request_set_primary_selection_event* event  = data;

    wlr_seat_set_primary_selection(server->seat, event->source, event->serial);
    capture_primary_source(server, event->source);
}

static void remove_listener_if_linked(struct wl_listener* listener) {
    if (!listener)
    {
        return;
    }

    if (listener->link.prev && listener->link.next)
    {
        wl_list_remove(&listener->link);
        wl_list_init(&listener->link);
    }
}

bool wd_clipboard_init(struct wd_server* server) {
    if (!server || !server->display || !server->seat)
    {
        return false;
    }

    wd_selection_delivery_init(&server->local_clipboard);
    wd_selection_delivery_init(&server->local_primary);

    server->data_device_manager = wlr_data_device_manager_create(server->display);

    if (!server->data_device_manager)
    {
        WD_LOG_ERROR("failed to create data device manager");
        return false;
    }

    server->primary_selection_manager = wlr_primary_selection_v1_device_manager_create(server->display);

    if (!server->primary_selection_manager)
    {
        WD_LOG_ERROR("failed to create primary selection manager");
        return false;
    }

    server->request_set_selection.notify = handle_request_set_selection;
    wl_signal_add(&server->seat->events.request_set_selection, &server->request_set_selection);

    server->request_set_primary_selection.notify = handle_request_set_primary_selection;
    wl_signal_add(&server->seat->events.request_set_primary_selection, &server->request_set_primary_selection);

    return true;
}

void wd_clipboard_destroy(struct wd_server* server) {
    if (!server)
    {
        return;
    }

    remove_listener_if_linked(&server->request_set_selection);
    remove_listener_if_linked(&server->request_set_primary_selection);

    cancel_selection_capture(server, false);
    cancel_selection_capture(server, true);

    while (server->selection_transfers)
    {
        selection_transfer_finish(server->selection_transfers);
    }

    clear_remote_selection_source(server, false);
    clear_remote_selection_source(server, true);

    free(server->remote_clipboard_text);
    server->remote_clipboard_text      = NULL;
    server->remote_clipboard_text_size = 0;

    free(server->remote_primary_text);
    server->remote_primary_text      = NULL;
    server->remote_primary_text_size = 0;

    wd_selection_delivery_destroy(&server->local_clipboard);
    wd_selection_delivery_destroy(&server->local_primary);
}

static bool payload_to_text_copy(uint8_t expected_session_id, uint64_t expected_connection_token, const uint8_t* payload,
                                 uint32_t payload_size, uint8_t** out_text, uint32_t* out_text_size) {
    if (out_text)
    {
        *out_text = NULL;
    }

    if (out_text_size)
    {
        *out_text_size = 0;
    }

    if (!payload || !out_text || !out_text_size || payload_size < sizeof(struct wd_selection_payload_header))
    {
        return false;
    }

    struct wd_selection_text_view view;
    if (!wd_selection_payload_decode(payload, payload_size, expected_session_id, expected_connection_token, &view))
    {
        return false;
    }

    uint8_t* text = calloc((size_t)view.size + 1u, 1);
    if (!text)
    {
        return false;
    }

    if (view.size > 0)
    {
        memcpy(text, view.data, view.size);
    }

    *out_text      = text;
    *out_text_size = view.size;
    return true;
}

void wd_clipboard_queue_client_set_locked(struct wd_net_state* net, uint8_t expected_session_id, uint64_t expected_connection_token,
                                          const uint8_t* payload, uint32_t payload_size, bool primary) {
    if (!net)
    {
        return;
    }

    uint8_t* text      = NULL;
    uint32_t text_size = 0;

    if (!payload_to_text_copy(expected_session_id, expected_connection_token, payload, payload_size, &text, &text_size))
    {
        return;
    }

    if (primary && wd_selection_is_png(text, text_size))
    {
        free(text);
        return;
    }
    if (primary)
    {
        free(net->primary_text);
        net->primary_text         = text;
        net->primary_text_size    = text_size;
        net->primary_text_pending = true;
    }
    else
    {
        free(net->clipboard_text);
        net->clipboard_text         = text;
        net->clipboard_text_size    = text_size;
        net->clipboard_text_pending = true;
    }
}

void wd_clipboard_queue_client_paste_locked(struct wd_net_state* net) {
    if (net)
    {
        net->clipboard_paste_pending = true;
    }
}

void wd_clipboard_queue_client_request_locked(struct wd_net_state* net, bool primary) {
    if (!net)
    {
        return;
    }

    if (primary)
    {
        net->primary_request_pending = true;
    }
    else
    {
        net->clipboard_request_pending = true;
    }
}

static bool send_local_selection_locked(struct wd_server* server, bool primary) {
    struct wd_net_state*          net          = &server->net;
    struct wd_selection_delivery* delivery     = local_selection_delivery(server, primary);
    const uint8_t*                text         = NULL;
    uint32_t                      text_size    = 0;
    const uint16_t                message_type = primary ? WD_MSG_PRIMARY_SET : WD_MSG_CLIPBOARD_SET;

    if (!wd_selection_delivery_pending(delivery, &text, &text_size) || !net->client_connected || !wd_net_selection_ready(net) ||
        !net->selection_tx || net->session_id == 0 || net->connection_token == 0)
    {
        return false;
    }

    if (wd_async_tcp_sender_has_message_type(net->selection_tx, message_type))
    {
        return false;
    }

    const size_t capacity = sizeof(struct wd_selection_payload_header) + (size_t)text_size;
    if (capacity > UINT32_MAX || !wd_async_tcp_sender_can_queue(net->selection_tx, (uint32_t)capacity))
    {
        return false;
    }

    uint8_t* payload = malloc(capacity);
    if (!payload)
    {
        return false;
    }

    uint32_t   payload_size = 0;
    const bool encoded      = wd_selection_payload_encode(
        net->session_id, net->connection_token, wd_selection_is_png(text, text_size) ? WD_SELECTION_MIME_PNG : WD_SELECTION_MIME_TEXT_UTF8,
        text, text_size, payload, capacity, &payload_size);
    const bool queued = encoded && wd_async_tcp_send_message(net->selection_tx, net->selection_tcp_fd, message_type, payload, payload_size);
    free(payload);

    if (queued)
    {
        wd_selection_delivery_mark_queued(delivery);
        WD_LOG_DEBUG("queued local %s selection for client (%u bytes)", primary ? "primary" : "clipboard", text_size);
    }
    return queued;
}

void wd_clipboard_send_pending_locked(struct wd_server* server) {
    if (!server)
    {
        return;
    }

    (void)send_local_selection_locked(server, false);
    (void)send_local_selection_locked(server, true);
}

static void clear_remote_selection_source(struct wd_server* server, bool primary) {
    if (!server || !server->seat || !server->display)
    {
        return;
    }

    uint32_t serial = wl_display_next_serial(server->display);

    if (primary)
    {
        if (server->remote_primary_source)
        {
            wlr_seat_set_primary_selection(server->seat, NULL, serial);
            server->remote_primary_source = NULL;
        }
    }
    else
    {
        if (server->remote_clipboard_source)
        {
            wlr_seat_set_selection(server->seat, NULL, serial);
            server->remote_clipboard_source = NULL;
        }
    }
}

static bool set_source_text_copy(uint8_t** dst_text, uint32_t* dst_size, const uint8_t* src_text, uint32_t src_size) {
    if (!dst_text || !dst_size || (!src_text && src_size > 0))
    {
        return false;
    }

    uint8_t* copy = calloc((size_t)src_size + 1u, 1);
    if (!copy)
    {
        return false;
    }

    if (src_size > 0)
    {
        memcpy(copy, src_text, src_size);
    }

    *dst_text = copy;
    *dst_size = src_size;
    return true;
}

static bool publish_remote_clipboard_selection(struct wd_server* server) {
    if (!server || !server->seat || !server->display)
    {
        return false;
    }

    struct wd_remote_data_source* source = calloc(1, sizeof(*source));
    if (!source)
    {
        return false;
    }

    source->server = server;

    if (!set_source_text_copy(&source->text, &source->text_size, server->remote_clipboard_text, server->remote_clipboard_text_size))
    {
        free(source);
        return false;
    }

    wlr_data_source_init(&source->source, &remote_data_source_impl);

    if (!(wd_selection_is_png(source->text, source->text_size) ? add_mime_type(&source->source.mime_types, "image/png")
                                                               : add_text_mime_types(&source->source.mime_types)))
    {
        wlr_data_source_destroy(&source->source);
        return false;
    }

    uint32_t serial = wl_display_next_serial(server->display);
    wlr_seat_set_selection(server->seat, &source->source, serial);
    server->remote_clipboard_source = &source->source;
    return true;
}

static bool publish_remote_primary_selection(struct wd_server* server) {
    if (!server || !server->seat || !server->display)
    {
        return false;
    }

    struct wd_remote_primary_source* source = calloc(1, sizeof(*source));
    if (!source)
    {
        return false;
    }

    source->server = server;

    if (!set_source_text_copy(&source->text, &source->text_size, server->remote_primary_text, server->remote_primary_text_size))
    {
        free(source);
        return false;
    }

    wlr_primary_selection_source_init(&source->source, &remote_primary_source_impl);

    if (!add_text_mime_types(&source->source.mime_types))
    {
        wlr_primary_selection_source_destroy(&source->source);
        return false;
    }

    uint32_t serial = wl_display_next_serial(server->display);
    wlr_seat_set_primary_selection(server->seat, &source->source, serial);
    server->remote_primary_source = &source->source;
    return true;
}

static void update_keyboard_modifiers_for_key(struct wd_server* server, uint32_t evdev_key_code, bool pressed) {
    if (!server || !server->keyboard || !server->keyboard->xkb_state)
    {
        return;
    }

    enum xkb_key_direction direction = pressed ? XKB_KEY_DOWN : XKB_KEY_UP;
    xkb_state_update_key(server->keyboard->xkb_state, evdev_key_code + WD_INPUT_XKB_KEYCODE_OFFSET, direction);

    server->keyboard->modifiers.depressed = xkb_state_serialize_mods(server->keyboard->xkb_state, XKB_STATE_MODS_DEPRESSED);
    server->keyboard->modifiers.latched   = xkb_state_serialize_mods(server->keyboard->xkb_state, XKB_STATE_MODS_LATCHED);
    server->keyboard->modifiers.locked    = xkb_state_serialize_mods(server->keyboard->xkb_state, XKB_STATE_MODS_LOCKED);
    server->keyboard->modifiers.group     = xkb_state_serialize_layout(server->keyboard->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);

    if (server->seat && server->focused_surface)
    {
        wlr_seat_keyboard_notify_modifiers(server->seat, &server->keyboard->modifiers);
    }
}

static void synthesize_key(struct wd_server* server, uint32_t evdev_key_code, bool pressed, uint32_t time_msec) {
    update_keyboard_modifiers_for_key(server, evdev_key_code, pressed);

    enum wl_keyboard_key_state state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED;

    wd_keyboard_note_key_state(server, evdev_key_code, pressed);

    wlr_seat_keyboard_notify_key(server->seat, time_msec, evdev_key_code, state);
}

static bool keyboard_modifier_active(struct wd_server* server, const char* name) {
    if (!server || !server->keyboard || !server->keyboard->xkb_state || !name)
    {
        return false;
    }

    return xkb_state_mod_name_is_active(server->keyboard->xkb_state, name, XKB_STATE_MODS_EFFECTIVE) > 0;
}

static void synthesize_clipboard_paste_shortcut(struct wd_server* server) {
    if (!server || !server->seat || !server->keyboard || !server->focused_surface)
    {
        return;
    }

    /* Linux evdev key codes: KEY_LEFTCTRL and KEY_V. */
    const uint32_t key_leftctrl        = 29;
    const uint32_t key_v               = 47;
    const uint32_t time_msec           = (uint32_t)(wd_now_ns() / WD_NSEC_PER_MSEC);
    const bool     ctrl_already_active = keyboard_modifier_active(server, XKB_MOD_NAME_CTRL);

    wd_keyboard_notify_enter(server, server->focused_surface);

    if (ctrl_already_active)
    {
        /*
         * Prefer the real, already-forwarded Ctrl modifier when available. This
         * avoids disturbing the user's modifier state while still replaying the
         * suppressed V key after publishing the data-device selection.
         */
        WD_LOG_DEBUG("synthesizing V with existing Ctrl paste modifier");
        synthesize_key(server, key_v, true, time_msec);
        synthesize_key(server, key_v, false, time_msec);
        return;
    }

    /* Fallback for unusual event ordering where Ctrl was not still depressed. */
    WD_LOG_DEBUG("synthesizing full Ctrl+V paste trigger");
    synthesize_key(server, key_leftctrl, true, time_msec);
    synthesize_key(server, key_v, true, time_msec);
    synthesize_key(server, key_v, false, time_msec);
    synthesize_key(server, key_leftctrl, false, time_msec);
}

static bool remote_selection_matches(struct wlr_data_source* source, const uint8_t* text, uint32_t text_size) {
    if (!source)
    {
        return false;
    }

    struct wd_remote_data_source* remote = wl_container_of(source, remote, source);
    return remote->text_size == text_size && (text_size == 0 || memcmp(remote->text, text, text_size) == 0);
}

static void store_remote_selection(struct wd_server* server, uint8_t* text, uint32_t text_size, bool primary) {
    if (!server)
    {
        free(text);
        return;
    }

    if (text_size == 0)
    {
        free(text);

        if (primary)
        {
            free(server->remote_primary_text);
            server->remote_primary_text      = NULL;
            server->remote_primary_text_size = 0;
        }
        else
        {
            free(server->remote_clipboard_text);
            server->remote_clipboard_text      = NULL;
            server->remote_clipboard_text_size = 0;
        }

        clear_remote_selection_source(server, primary);
        WD_LOG_DEBUG("cleared remote %s selection", primary ? "primary" : "clipboard");
        return;
    }

    bool published = false;

    if (primary)
    {
        free(server->remote_primary_text);
        server->remote_primary_text      = text;
        server->remote_primary_text_size = text_size;
        published                        = publish_remote_primary_selection(server);
    }
    else
    {
        if (remote_selection_matches(server->remote_clipboard_source, text, text_size))
        {
            free(server->remote_clipboard_text);
            server->remote_clipboard_text      = text;
            server->remote_clipboard_text_size = text_size;
            published                          = true;
        }
        else
        {
            free(server->remote_clipboard_text);
            server->remote_clipboard_text      = text;
            server->remote_clipboard_text_size = text_size;
            published                          = publish_remote_clipboard_selection(server);
        }
    }

    if (!published)
    {
        WD_LOG_ERROR("failed to publish remote %s selection", primary ? "primary" : "clipboard");
        return;
    }

    WD_LOG_DEBUG("published remote %s selection (%u bytes)", primary ? "primary" : "clipboard", text_size);
}

void wd_clipboard_drain_and_apply(struct wd_server* server) {
    if (!server)
    {
        return;
    }

    uint8_t* clipboard_text      = NULL;
    uint32_t clipboard_text_size = 0;
    bool     have_clipboard      = false;
    bool     paste_requested     = false;

    uint8_t* primary_text        = NULL;
    uint32_t primary_text_size   = 0;
    bool     have_primary        = false;
    bool     clipboard_requested = false;
    bool     primary_requested   = false;

    pthread_mutex_lock(&server->net.lock);

    if (server->net.clipboard_text_pending)
    {
        clipboard_text                     = server->net.clipboard_text;
        clipboard_text_size                = server->net.clipboard_text_size;
        server->net.clipboard_text         = NULL;
        server->net.clipboard_text_size    = 0;
        server->net.clipboard_text_pending = false;
        have_clipboard                     = true;
    }

    paste_requested                     = server->net.clipboard_paste_pending;
    server->net.clipboard_paste_pending = false;

    if (server->net.primary_text_pending)
    {
        primary_text                     = server->net.primary_text;
        primary_text_size                = server->net.primary_text_size;
        server->net.primary_text         = NULL;
        server->net.primary_text_size    = 0;
        server->net.primary_text_pending = false;
        have_primary                     = true;
    }

    clipboard_requested                   = server->net.clipboard_request_pending;
    primary_requested                     = server->net.primary_request_pending;
    server->net.clipboard_request_pending = false;
    server->net.primary_request_pending   = false;

    if (clipboard_requested)
    {
        wd_selection_delivery_request(&server->local_clipboard);
    }
    if (primary_requested)
    {
        wd_selection_delivery_request(&server->local_primary);
    }

    pthread_mutex_unlock(&server->net.lock);

    if (have_clipboard)
    {
        store_remote_selection(server, clipboard_text, clipboard_text_size, false);
    }

    if (paste_requested)
    {
        synthesize_clipboard_paste_shortcut(server);
    }

    if (have_primary)
    {
        store_remote_selection(server, primary_text, primary_text_size, true);
    }
}
