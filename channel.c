/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2026 Daniel Golle <daniel@makrotopia.org>
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <gio/gio.h>

#include "channel.h"
#include "kodi-bridge-v1-client-protocol.h"

#define KW_CHANNEL_VERSION 1

static JSCContext *g_context = NULL;
static struct wl_display *g_wl_display = NULL;
static struct kodi_bridge_manager_v1 *g_bridge = NULL;
static uint32_t g_bridge_name = 0;
static const KWOperation *g_ops = NULL;
static gsize g_n_ops = 0;
static GPtrArray *g_incoming = NULL;
static gboolean g_incoming_failed = FALSE;
static guint64 g_last_request = 0;

typedef struct {
    GBytes *envelope;
    GPtrArray *bodies;
    gboolean failed;
} KWMessage;

/* WebKit dispatches the shared display inside calls a handler makes, such as a roundtrip when it
 * creates a view; a message arriving there waits for the handler of the one before to return. */
static GQueue g_messages = G_QUEUE_INIT;
static gboolean g_handling = FALSE;

/* bodies are read with pread() from offset 0, wherever the sender left the file offset */
static GBytes *body_read(int fd, uint32_t size)
{
    gsize got = 0;
    char *data;
    ssize_t n;

    data = g_malloc(size ? size : 1);
    while (got < size) {
        n = pread(fd, data + got, size - got, (off_t)got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            g_free(data);
            return NULL;
        }
        got += (gsize)n;
    }
    return g_bytes_new_take(data, size);
}

static int body_write(const void *data, gsize size)
{
    const char *p = data;
    gsize done = 0;
    ssize_t n;
    int fd;

    fd = memfd_create("kodi-bridge", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0)
        return -1;
    while (done < size) {
        n = write(fd, p + done, size - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(fd);
            return -1;
        }
        done += (gsize)n;
    }
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL)) {
        close(fd);
        return -1;
    }
    return fd;
}

static gboolean body_send(const void *data, gsize size, gboolean envelope)
{
    int fd;

    if (size > G_MAXUINT32)
        return FALSE;
    fd = body_write(data, size);
    if (fd < 0)
        return FALSE;
    /* libwayland duplicates the descriptor into the message */
    if (envelope)
        kodi_bridge_manager_v1_message(g_bridge, fd, (uint32_t)size);
    else
        kodi_bridge_manager_v1_body(g_bridge, fd, (uint32_t)size);
    close(fd);
    return TRUE;
}

static void channel_send(const char *kind, guint64 id, const char *op, JSCValue *body,
    GPtrArray *bodies)
{
    JSCValue *envelope;
    const void *data;
    gsize size;
    char *json;
    guint i;

    if (!g_bridge)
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

    for (i = 0; bodies && i < bodies->len; i++) {
        data = g_bytes_get_data(bodies->pdata[i], &size);
        if (!body_send(data, size, FALSE)) {
            g_warning("channel: cannot pass a body of %s %s: %s", kind, op, g_strerror(errno));
            g_free(json);
            return;
        }
    }
    if (!body_send(json, strlen(json), TRUE))
        g_warning("channel: cannot pass %s %s: %s", kind, op, g_strerror(errno));
    g_free(json);
    wl_display_flush(g_wl_display);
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

    if (!kw_value_uint(object, key, G_MAXUINT, &index) || !bodies || index >= bodies->len)
        return NULL;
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

    if (!kw_value_uint(envelope, "v", G_MAXUINT, &version) || version != KW_CHANNEL_VERSION) {
        g_warning("channel: Kodi speaks another version of the channel");
        return;
    }
    kw_value_string(envelope, "k", &kind);
    kw_value_string(envelope, "op", &op);
    body = kw_value_member(envelope, "b");
    if (!kind || !op || !kw_value_uint(envelope, "id", KW_JSON_INTEGER_MAX, &id) || !body ||
        !jsc_value_is_object(body)) {
        g_warning("channel: Kodi sent an invalid envelope");
    } else if (!(operation = operation_find(kind, op))) {
        g_message("channel: ignoring %s %s", kind, op);
    } else {
        operation->handler(id, body, bodies);
    }
    g_clear_object(&body);
    g_free(kind);
    g_free(op);
}

static void bridge_body(void *data, struct kodi_bridge_manager_v1 *manager, int32_t fd,
    uint32_t size)
{
    GBytes *body;

    (void)data;
    (void)manager;
    body = body_read(fd, size);
    close(fd);
    if (!body) {
        g_incoming_failed = TRUE;
        return;
    }
    g_ptr_array_add(g_incoming, body);
}

static void message_free(KWMessage *message)
{
    g_clear_pointer(&message->envelope, g_bytes_unref);
    g_ptr_array_unref(message->bodies);
    g_free(message);
}

static void message_handle(KWMessage *message)
{
    JSCValue *envelope;
    char *json;

    if (!message->envelope || message->failed) {
        g_warning("channel: cannot read a message of Kodi");
        return;
    }

    json = kw_body_text(message->envelope);
    envelope = jsc_value_new_from_json(g_context, json);
    g_free(json);
    if (envelope && jsc_value_is_object(envelope))
        envelope_dispatch(envelope, message->bodies);
    else
        g_warning("channel: Kodi sent a message that is no JSON object");
    jsc_context_clear_exception(g_context);
    g_clear_object(&envelope);
}

static void bridge_message(void *data, struct kodi_bridge_manager_v1 *manager, int32_t fd,
    uint32_t size)
{
    KWMessage *message;

    (void)data;
    (void)manager;
    message = g_new0(KWMessage, 1);
    message->envelope = body_read(fd, size);
    close(fd);
    message->bodies = g_steal_pointer(&g_incoming);
    message->failed = g_incoming_failed;
    g_incoming = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
    g_incoming_failed = FALSE;
    g_queue_push_tail(&g_messages, message);
    if (g_handling)
        return;

    g_handling = TRUE;
    while ((message = g_queue_pop_head(&g_messages))) {
        message_handle(message);
        message_free(message);
    }
    g_handling = FALSE;
}

static const struct kodi_bridge_manager_v1_listener bridge_listener = {
    bridge_body,
    bridge_message
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
    const char *interface, uint32_t version)
{
    (void)data;
    (void)version;
    if (g_bridge || strcmp(interface, kodi_bridge_manager_v1_interface.name))
        return;
    g_bridge = wl_registry_bind(registry, name, &kodi_bridge_manager_v1_interface, 1);
    g_bridge_name = name;
    kodi_bridge_manager_v1_add_listener(g_bridge, &bridge_listener, NULL);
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

gboolean kw_channel_bind(struct wl_display *display, const KWOperation *ops, gsize n_ops)
{
    struct wl_registry *registry;

    g_wl_display = display;
    g_ops = ops;
    g_n_ops = n_ops;
    g_context = jsc_context_new();
    g_incoming = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);

    registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    return g_bridge != NULL;
}

void kw_channel_ready(void)
{
    kodi_bridge_manager_v1_ready(g_bridge);
    wl_display_flush(g_wl_display);
}

struct kodi_bridge_view_v1 *kw_channel_create_view(guint view, struct wl_surface *surface)
{
    return kodi_bridge_manager_v1_create_view(g_bridge, view, surface);
}
