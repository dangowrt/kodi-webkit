/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2026 Daniel Golle <daniel@makrotopia.org>
 *
 * Kodi's web channel, a stream of frames. Every message is an envelope
 * {"v":1,"k":kind,"id":n,"op":"<group>.<operation>","b":{...}} with the
 * bodies that travel next to it; "b" names a body by its index. Its frame
 * is the envelope's length, the number of bodies and each body's length,
 * all unsigned 32-bit little endian, then the envelope and the bodies.
 * Kind "req" is answered by one "rep" of the same "op" and "id", "ev" by
 * none. The operations Kodi knows are listed in Kodi's
 * xbmc/web/WebChannel.h; Kodi ignores events of the engine it does not know.
 */

#ifndef KW_CHANNEL_H
#define KW_CHANNEL_H

#include <glib.h>
#include <jsc/jsc.h>
#include <wayland-client.h>

#define KW_CHANNEL_EVENT "ev"
#define KW_CHANNEL_REQUEST "req"
#define KW_CHANNEL_REPLY "rep"

/* the largest integer a JSON number, an IEEE 754 double, holds exactly */
#define KW_JSON_INTEGER_MAX (G_GUINT64_CONSTANT(1) << 53)

struct kodi_bridge_view_v1;

/* bodies is an array of GBytes, valid for the call */
typedef void (*KWHandler)(guint64 id, JSCValue *body, GPtrArray *bodies);

typedef struct {
    const char *kind;
    const char *op;
    KWHandler handler;
} KWOperation;

/* reads the channel from fd; FALSE if Kodi offers no kodi_bridge_manager_v1 on the display */
gboolean kw_channel_bind(struct wl_display *display, int fd, const KWOperation *ops, gsize n_ops);
void kw_channel_ready(void);
struct kodi_bridge_view_v1 *kw_channel_create_view(guint view, struct wl_surface *surface);

JSCValue *kw_channel_object(void);
JSCValue *kw_channel_view_object(guint view);
void kw_channel_set_string(JSCValue *object, const char *key, const char *value);
void kw_channel_set_number(JSCValue *object, const char *key, double value);
void kw_channel_set_boolean(JSCValue *object, const char *key, gboolean value);
/* takes the body, appended to bodies, which is created when NULL */
void kw_channel_set_body(JSCValue *object, const char *key, GPtrArray **bodies, GBytes *body);

/* bodies may be NULL; both are only borrowed */
void kw_channel_event(const char *op, JSCValue *body, GPtrArray *bodies);
guint64 kw_channel_request(const char *op, JSCValue *body, GPtrArray *bodies);

/* FALSE or NULL for a member missing or of another type; a body not carried ends the channel */
gboolean kw_value_string(JSCValue *object, const char *key, char **out);
gboolean kw_value_uint(JSCValue *object, const char *key, guint64 max, guint64 *out);
gboolean kw_value_boolean(JSCValue *object, const char *key, gboolean *out);
GBytes *kw_value_body(JSCValue *object, const char *key, GPtrArray *bodies);
char *kw_body_text(GBytes *body);
JSCValue *kw_value_member(JSCValue *object, const char *key);
guint kw_value_length(JSCValue *array);

#endif
