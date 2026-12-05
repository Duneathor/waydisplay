#pragma once
#include "waydisplay/wd_net.h"
#include "wd_security_binding.h"
#include "wd_security_telemetry.h"

#include <poll.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Socket owner for bound input, selection, video and audio TLS channels. The caller supplies
 * the current admitted control session and its negotiated legacy correlation
 * tuple. All operations on keys and their children run on the same execution
 * owner. Close the control on loss, service/retire children, then destroy it.
 * No raw fd sender may access an owned socket. The descriptor transfers only
 * on successful construction. This is not a production listener mode switch. */
struct wd_security_auxiliary;
enum wd_security_auxiliary_state {
    WD_SECURITY_AUX_HANDSHAKE,
    WD_SECURITY_AUX_BINDING,
    WD_SECURITY_AUX_CANDIDATE,
    WD_SECURITY_AUX_HELLO,
    WD_SECURITY_AUX_READY,
    WD_SECURITY_AUX_CLOSED,
};
int wd_security_auxiliary_accept(struct wd_security_auxiliary** out, int fd, const struct wd_security_tls_server* profile,
                                 struct wd_security_keys* keys, uint8_t session_id, uint64_t connection_token, uint64_t now_ns);
struct wd_security_socket;
/* Take a TLS-routed server socket, retaining the verified ALPN and pending
 * ciphertext. The channel must still bind to the supplied control keys. */
int wd_security_auxiliary_adopt(struct wd_security_auxiliary** out, struct wd_security_socket* socket, struct wd_security_keys* keys,
                                const struct wd_server_config_payload* config);
int wd_security_auxiliary_connect(struct wd_security_auxiliary** out, int fd, enum wd_security_channel_class channel,
                                  const struct wd_security_pin* pin, struct wd_security_keys* keys, uint8_t session_id,
                                  uint64_t connection_token, uint64_t now_ns);
/* Set the single codec from authenticated SERVER_CONFIG before servicing
 * a video candidate (both endpoints). Server candidates may have unknown ALPN
 * at construction; zero/unset never authorizes video. Immutable thereafter. */
int wd_security_auxiliary_set_video_codec(struct wd_security_auxiliary* a, uint32_t codec);
/* Install immutable negotiated audio parameters from authenticated SERVER_CONFIG
 * before servicing an audio candidate. Both endpoints must supply the same
 * parameters; a zero/unset codec cannot authorize audio. */
int  wd_security_auxiliary_set_audio_config(struct wd_security_auxiliary* a, const struct wd_server_config_payload* config);
void wd_security_auxiliary_close(struct wd_security_auxiliary* a);
void wd_security_auxiliary_destroy(struct wd_security_auxiliary* a);
enum wd_security_auxiliary_state wd_security_auxiliary_state(const struct wd_security_auxiliary* a);
enum wd_security_channel_class   wd_security_auxiliary_channel(const struct wd_security_auxiliary* a);
uint64_t                         wd_security_auxiliary_instance(const struct wd_security_auxiliary* a);
int                              wd_security_auxiliary_fd(const struct wd_security_auxiliary* a);
short                            wd_security_auxiliary_events(const struct wd_security_auxiliary* a);
uint64_t                         wd_security_auxiliary_deadline_ns(const struct wd_security_auxiliary* a);
/* 1 = validated application frame, caller owns message; 2 = progress;
 * 0 = wait; negative = terminal, socket closed. Service fairly on I/O,
 * deadlines, admission, control state/policy changes and producer wakes.
 * No application dispatch until both the binding/legacy hello and the control
 * ACTIVE transition complete. READY means the channel hello is complete,
 * not that the parent session has become ACTIVE. */
int wd_security_auxiliary_step(struct wd_security_auxiliary* a, uint64_t now_ns, struct wd_tcp_message* message);
/* Registry commits the verified candidate and retires the superseded owner
 * in one serialized action. Both endpoints call this on CANDIDATE. */
int wd_security_auxiliary_admit(struct wd_security_auxiliary* a, uint64_t now_ns);
/* Queue one immutable serialized application frame. No additional producer
 * queue. Never cancel committed TLS bytes. Returns -EAGAIN for occupied slot,
 * -EACCES for unauthorized/not active; -EPROTO for an invalid frame. */
int wd_security_auxiliary_queue(struct wd_security_auxiliary* a, struct wd_buffer* frame, uint64_t now_ns);
/* Video fast path: copies only the fixed prefix, retains the immutable encoded
 * buffer range until TLS consumes it. EOS/resize use NULL packet and offset 0.
 * Same single outbound slot as queue(). Producer retains its own reference. */
int wd_security_auxiliary_queue_video(struct wd_security_auxiliary* a, const struct wd_video_frame_payload_header* header,
                                      struct wd_buffer* packet, size_t offset, uint64_t now_ns);
/* 1 = cancelled unstarted frame (caller must rearm keyframe recovery as needed),
 * 0 = no queued work, -EBUSY = committed TLS bytes or outstanding write retry;
 * finish in order or retire entire channel, never discard an encrypted suffix.
 * Does not claim delivery of bytes already accepted by the kernel. */
int wd_security_auxiliary_cancel_video(struct wd_security_auxiliary* a);
/* Audio uses the existing immutable contiguous serialized frame (queue()).
 * Cancel only an unstarted audio data packet, never AUDIO_CONFIG or EOS. Same retry and
 * committed-byte rules as video. On cancellation the producer must preserve
 * sequence gaps and rearm its existing discontinuity/encoder reset policy. */
int    wd_security_auxiliary_cancel_audio(struct wd_security_auxiliary* a);
int    wd_security_auxiliary_queued(const struct wd_security_auxiliary* a);
size_t wd_security_auxiliary_pending_ciphertext(const struct wd_security_auxiliary* a);
/* Registry ownership check, not channel authorization. */
int wd_security_auxiliary_belongs(const struct wd_security_auxiliary* a, const struct wd_security_keys* keys);
/* Current committed binding and completed hello, including negotiation. */
int wd_security_auxiliary_bound(const struct wd_security_auxiliary* a);
/* Recheck immediately before dispatching a previously returned message. */
int wd_security_auxiliary_current(const struct wd_security_auxiliary* a);

void wd_security_auxiliary_get_metrics(const struct wd_security_auxiliary* a, struct wd_security_tcp_metrics* out);

#ifdef __cplusplus
}
#endif
