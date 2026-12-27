/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2026 Daniel Golle <daniel@makrotopia.org>
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib-unix.h>

#include "channel.h"
#include "kodi-bridge-v1-client-protocol.h"

#define KW_CHANNEL_VERSION 1

enum {
    KW_FRAME_ENVELOPE_LENGTH,
    KW_FRAME_BODY_COUNT,
    KW_FRAME_FIXED
};

static JSCContext *g_context = NULL;
static struct wl_display *g_wl_display = NULL;
static struct kodi_bridge_manager_v1 *g_bridge = NULL;
static uint32_t g_bridge_name = 0;
static const KWOperation *g_ops = NULL;
static gsize g_n_ops = 0;
static guint64 g_last_request = 0;
static int g_channel = -1;

G_GNUC_NORETURN static void channel_end(const char *reason)
{
    g_warning("channel: %s", reason);
    close(g_channel);
    _exit(1);
}

static gboolean stream_read(void *data, gsize size)
{
    guint8 *p = data;
    gsize got = 0;
    ssize_t n;

    while (got < size) {
        n = read(g_channel, p + got, size - got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return FALSE;
        got += (gsize)n;
    }
    return TRUE;
}

static gboolean stream_write(const void *data, gsize size)
{
    const guint8 *p = data;
    gsize done = 0;
    ssize_t n;

    while (done < size) {
        n = send(g_channel, p + done, size - done, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return FALSE;
        done += (gsize)n;
    }
    return TRUE;
}

static gsize buffer_grown(gsize allocated, gsize size)
{
    if (!allocated)
        return MIN(size, (gsize)BUFSIZ);
    return size - allocated < allocated ? size : allocated * 2;
}

/* a length claims no memory before its bytes arrive */
static GBytes *stream_bytes(gsize size)
{
    gsize allocated = 0;
    guint8 *data = NULL;
    guint8 *grown;
    gsize got = 0;

    while (got < size) {
        allocated = buffer_grown(allocated, size);
        grown = g_try_realloc(data, allocated);
        if (!grown || !stream_read(grown + got, allocated - got)) {
            g_free(grown ? grown : data);
            return NULL;
        }
        data = grown;
        got = allocated;
    }
    return g_bytes_new_take(data, size);
}

static gboolean frame_header(guint32 *header, gsize envelope, GPtrArray *bodies)
{
    guint n_bodies = bodies ? bodies->len : 0;
    gsize size;
    guint i;

    if (envelope > G_MAXUINT32)
        return FALSE;
    header[KW_FRAME_ENVELOPE_LENGTH] = GUINT32_TO_LE((guint32)envelope);
    header[KW_FRAME_BODY_COUNT] = GUINT32_TO_LE(n_bodies);
    for (i = 0; i < n_bodies; i++) {
        size = g_bytes_get_size(bodies->pdata[i]);
        if (size > G_MAXUINT32)
            return FALSE;
        header[KW_FRAME_FIXED + i] = GUINT32_TO_LE((guint32)size);
    }
    return TRUE;
}

static gboolean frame_write(const guint32 *header, const char *envelope, GPtrArray *bodies)
{
    guint n_bodies = bodies ? bodies->len : 0;
    const void *data;
    gsize size;
    guint i;

    if (!stream_write(header, (KW_FRAME_FIXED + n_bodies) * sizeof(*header)) ||
        !stream_write(envelope, strlen(envelope)))
        return FALSE;
    for (i = 0; i < n_bodies; i++) {
        data = g_bytes_get_data(bodies->pdata[i], &size);
        if (!stream_write(data, size))
            return FALSE;
    }
    return TRUE;
}

static void channel_send(const char *kind, guint64 id, const char *op, JSCValue *body,
    GPtrArray *bodies)
{
    JSCValue *envelope;
    guint32 *header;
    char *json;

    if (g_channel < 0)
        return;

    envelope = kw_channel_object();
    kw_channel_set_number(envelope, "v", KW_CHANNEL_VERSION);
    kw_channel_set_string(envelope, "k", kind);
    kw_channel_set_number(envelope, "id", (double)id);
    kw_channel_set_string(envelope, "op", op);
    jsc_value_object_set_property(envelope, "b", body);
    json = jsc_value_to_json(envelope, 0);
    g_object_unref(envelope);
    if (!json) {
        g_warning("channel: cannot write %s %s", kind, op);
        return;
    }

    header = g_new(guint32, KW_FRAME_FIXED + (bodies ? bodies->len : 0));
    if (!frame_header(header, strlen(json), bodies)) {
        g_warning("channel: %s %s is larger than a frame holds", kind, op);
        g_free(header);
        g_free(json);
        return;
    }
    /* create_view reaches Kodi before the view.created that follows it */
    wl_display_flush(g_wl_display);
    if (!frame_write(header, json, bodies))
        channel_end("cannot write a message to Kodi");
    g_free(header);
    g_free(json);
}

void kw_channel_event(const char *op, JSCValue *body, GPtrArray *bodies)
{
    channel_send(KW_CHANNEL_EVENT, 0, op, body, bodies);
}

guint64 kw_channel_request(const char *op, JSCValue *body, GPtrArray *bodies)
{
    channel_send(KW_CHANNEL_REQUEST, ++g_last_request, op, body, bodies);
    return g_last_request;
}

JSCValue *kw_channel_object(void)
{
    return jsc_value_new_object(g_context, NULL, NULL);
}

JSCValue *kw_channel_view_object(guint view)
{
    JSCValue *object = kw_channel_object();

    kw_channel_set_number(object, "view", view);
    return object;
}

static void object_set(JSCValue *object, const char *key, JSCValue *value)
{
    jsc_value_object_set_property(object, key, value);
    g_object_unref(value);
}

void kw_channel_set_string(JSCValue *object, const char *key, const char *value)
{
    object_set(object, key, jsc_value_new_string(g_context, value ? value : ""));
}

void kw_channel_set_number(JSCValue *object, const char *key, double value)
{
    object_set(object, key, jsc_value_new_number(g_context, value));
}

void kw_channel_set_boolean(JSCValue *object, const char *key, gboolean value)
{
    object_set(object, key, jsc_value_new_boolean(g_context, value));
}

void kw_channel_set_body(JSCValue *object, const char *key, GPtrArray **bodies, GBytes *body)
{
    if (!*bodies)
        *bodies = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
    kw_channel_set_number(object, key, (*bodies)->len);
    g_ptr_array_add(*bodies, body);
}

JSCValue *kw_value_member(JSCValue *object, const char *key)
{
    JSCValue *value;

    if (!object || !jsc_value_is_object(object))
        return NULL;
    value = jsc_value_object_get_property(object, key);
    if (jsc_value_is_undefined(value) || jsc_value_is_null(value)) {
        g_object_unref(value);
        return NULL;
    }
    return value;
}

gboolean kw_value_string(JSCValue *object, const char *key, char **out)
{
    JSCValue *value = kw_value_member(object, key);
    gboolean found;

    found = value && jsc_value_is_string(value);
    *out = found ? jsc_value_to_string(value) : NULL;
    g_clear_object(&value);
    return found;
}

gboolean kw_value_uint(JSCValue *object, const char *key, guint64 max, guint64 *out)
{
    JSCValue *value = kw_value_member(object, key);
    gboolean found = FALSE;
    double number;

    *out = 0;
    max = MIN(max, KW_JSON_INTEGER_MAX);
    if (value && jsc_value_is_number(value)) {
        number = jsc_value_to_double(value);
        found = number >= 0 && number <= (double)max && (double)(guint64)number == number;
        if (found)
            *out = (guint64)number;
    }
    g_clear_object(&value);
    return found;
}

gboolean kw_value_boolean(JSCValue *object, const char *key, gboolean *out)
{
    JSCValue *value = kw_value_member(object, key);
    gboolean found;

    found = value && jsc_value_is_boolean(value);
    *out = found && jsc_value_to_boolean(value);
    g_clear_object(&value);
    return found;
}

char *kw_body_text(GBytes *body)
{
    const char *data;
    gsize size;

    data = g_bytes_get_data(body, &size);
    return data ? g_strndup(data, size) : g_strdup("");
}

GBytes *kw_value_body(JSCValue *object, const char *key, GPtrArray *bodies)
{
    guint64 index;

    if (!kw_value_uint(object, key, KW_JSON_INTEGER_MAX, &index))
        return NULL;
    if (!bodies || index >= bodies->len)
        channel_end("Kodi named a body that its message does not carry");
    return bodies->pdata[index];
}

guint kw_value_length(JSCValue *array)
{
    guint64 length;

    if (!array || !jsc_value_is_array(array) || !kw_value_uint(array, "length", G_MAXUINT, &length))
        return 0;
    return (guint)length;
}

static const KWOperation *operation_find(const char *kind, const char *op)
{
    gsize i;

    for (i = 0; i < g_n_ops; i++)
        if (!strcmp(g_ops[i].kind, kind) && !strcmp(g_ops[i].op, op))
            return &g_ops[i];
    return NULL;
}

static void envelope_dispatch(JSCValue *envelope, GPtrArray *bodies)
{
    const KWOperation *operation;
    guint64 version;
    JSCValue *body;
    char *kind;
    guint64 id;
    char *op;

    if (!kw_value_uint(envelope, "v", G_MAXUINT, &version) || version != KW_CHANNEL_VERSION)
        channel_end("Kodi speaks another version of the channel");
    kw_value_string(envelope, "k", &kind);
    kw_value_string(envelope, "op", &op);
    body = kw_value_member(envelope, "b");
    if (!kind || !op || !kw_value_uint(envelope, "id", KW_JSON_INTEGER_MAX, &id) || !body ||
        !jsc_value_is_object(body))
        channel_end("Kodi sent an invalid envelope");
    operation = operation_find(kind, op);
    if (operation)
        operation->handler(id, body, bodies);
    else
        g_message("channel: ignoring %s %s", kind, op);
    g_object_unref(body);
    g_free(kind);
    g_free(op);
}

static void message_handle(GBytes *message, GPtrArray *bodies)
{
    JSCValue *envelope;
    char *json;

    json = kw_body_text(message);
    envelope = jsc_value_new_from_json(g_context, json);
    g_free(json);
    if (!envelope || !jsc_value_is_object(envelope))
        channel_end("Kodi sent a message that is no JSON object");
    envelope_dispatch(envelope, bodies);
    jsc_context_clear_exception(g_context);
    g_object_unref(envelope);
}

static gboolean frame_bodies_read(GBytes *lengths, guint32 count, GPtrArray *bodies)
{
    const guint32 *length = g_bytes_get_data(lengths, NULL);
    GBytes *body;
    guint32 i;

    for (i = 0; i < count; i++) {
        body = stream_bytes(GUINT32_FROM_LE(length[i]));
        if (!body)
            return FALSE;
        g_ptr_array_add(bodies, body);
    }
    return TRUE;
}

static gboolean frame_read(GBytes **envelope, GPtrArray *bodies)
{
    guint32 fixed[KW_FRAME_FIXED];
    gboolean complete;
    GBytes *lengths;
    guint32 count;
    gsize size;

    if (!stream_read(fixed, sizeof(fixed)))
        return FALSE;
    count = GUINT32_FROM_LE(fixed[KW_FRAME_BODY_COUNT]);
    if (!g_size_checked_mul(&size, count, sizeof(guint32)))
        return FALSE;
    lengths = stream_bytes(size);
    if (!lengths)
        return FALSE;
    *envelope = stream_bytes(GUINT32_FROM_LE(fixed[KW_FRAME_ENVELOPE_LENGTH]));
    complete = *envelope && frame_bodies_read(lengths, count, bodies);
    g_bytes_unref(lengths);
    return complete;
}

static gboolean channel_readable(gint fd, GIOCondition condition, gpointer data)
{
    GBytes *envelope = NULL;
    GPtrArray *bodies;

    (void)fd;
    (void)condition;
    (void)data;
    bodies = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
    if (!frame_read(&envelope, bodies))
        channel_end("cannot read a message of Kodi");
    message_handle(envelope, bodies);
    g_bytes_unref(envelope);
    g_ptr_array_unref(bodies);
    return G_SOURCE_CONTINUE;
}

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
    const char *interface, uint32_t version)
{
    (void)data;
    (void)version;
    if (g_bridge || strcmp(interface, kodi_bridge_manager_v1_interface.name))
        return;
    g_bridge = wl_registry_bind(registry, name, &kodi_bridge_manager_v1_interface, 1);
    g_bridge_name = name;
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    if (!g_bridge || name != g_bridge_name)
        return;
    g_warning("kodi_bridge_manager_v1 global removed by compositor");
    g_application_quit(g_application_get_default());
}

static const struct wl_registry_listener registry_listener = {
    registry_global,
    registry_global_remove
};

gboolean kw_channel_bind(struct wl_display *display, int fd, const KWOperation *ops, gsize n_ops)
{
    struct wl_registry *registry;

    g_wl_display = display;
    g_ops = ops;
    g_n_ops = n_ops;
    g_context = jsc_context_new();

    registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    if (!g_bridge)
        return FALSE;

    g_channel = fd;
    g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR, channel_readable, NULL);
    return TRUE;
}

void kw_channel_ready(void)
{
    JSCValue *body = kw_channel_object();

    kw_channel_event("engine.ready", body, NULL);
    g_object_unref(body);
}

struct kodi_bridge_view_v1 *kw_channel_create_view(guint view, struct wl_surface *surface)
{
    return kodi_bridge_manager_v1_create_view(g_bridge, view, surface);
}
