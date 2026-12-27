/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2026 Daniel Golle <daniel@makrotopia.org>
 *
 * kodi-webview: engine-side WPEWebKit client for Kodi's web views.
 *
 * Speaks Kodi's web channel (channel.h) and binds its views to their
 * surfaces with the kodi_bridge_v1 Wayland protocol
 * (protocol/kodi-bridge-v1.xml). Built on the WPE GLib API with the
 * WPEPlatform Wayland backend.
 *
 * Runtime model: Kodi spawns this binary with NO arguments and two
 * inherited connections, and names their descriptors in WAYLAND_SOCKET,
 * the Wayland connection, and KODI_WEB_CHANNEL, the channel. The browser
 * is the Wayland client. Kodi names every view by a number of its own; a
 * view's surface is bound to that number with create_view, and everything
 * else, Kodi's commands as well as what the views report, travels as
 * messages of the channel (kw_operations below, and the
 * kw_channel_event() calls).
 *
 * Wayland integration: WPE owns the wl_display. We fetch it with
 * wpe_display_wayland_get_wl_display(), create our OWN wl_registry on it to
 * find and bind kodi_bridge_manager_v1, and do our own roundtrip. We never
 * touch WPE's own registry. The manager/view proxies live on WPE's default
 * event queue; the display is flushed before every message of the channel.
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <gst/gst.h>

#include <wayland-client.h>

#include <wpe/webkit.h>
#include <wpe/wpe-platform.h>
#include <wpe/headless/wpe-headless.h>
#include <wpe/wayland/wpe-wayland.h>

#include "channel.h"
#include "kodi-bridge-v1-client-protocol.h"
#include "protocol/kodi-web-audio.h"
#include "protocol/kodi-web-video.h"

#ifndef KW_FILTER_HELPER
#define KW_FILTER_HELPER "/usr/libexec/kodi-webview-filter"
#endif

#define KW_FILTER_FILE_PREFIX "ContentRuleList-"
#define KW_FILTER_INDEX_GROUP "filters"
#define KW_PROFILE_MAX 255
/* keeps nothing across runs; a view that names no profile gets it */
#define KW_PROFILE_EPHEMERAL "default"
/* data-directory, cache-directory, disk-cache-enabled, uplink */
#define KW_SESSION_PROPERTIES_MAX 4
/* 48 dp at 160 dp per inch, a fingertip: a finger laid against the edge starts inside it */
#define KW_EDGE_ZONE_MM 7.62
/* Kodi's own swipe distance, SWIPE_MIN_DISTANCE of half an inch */
#define KW_SWIPE_TRAVEL_MM 12.7
/* Kodi's own swipe tolerance, SWIPE_MAX_VARIANCE_ANGLE: tan(20 degrees) */
#define KW_SWIPE_MAX_SLOPE 0.36397023
#define KW_XKB_EVDEV_OFFSET 8
#define KW_FIRST_INHERITED_FD (STDERR_FILENO + 1)

/* ------------------------------------------------------------------ */
/* Globals                                                             */
/* ------------------------------------------------------------------ */

static GApplication *g_app = NULL;
static WPEDisplay *g_display = NULL;
static struct wl_display *g_wl_display = NULL;
static int g_channel = -1;
static int g_wayland = -1;
static gboolean g_start_failed = FALSE;
static gboolean g_right_to_left = FALSE;
static GHashTable *g_views = NULL;   /* Kodi's view number -> KWView* */
static GHashTable *g_sessions = NULL;   /* profile id -> WebKitNetworkSession* */
static GHashTable *g_clearing = NULL;   /* profile id -> KWClear* */
static GHashTable *g_schemes = NULL;   /* schemes registered with the engine, for good */

static WebKitUserContentFilterStore *g_filter_store = NULL;
static char *g_filter_dir = NULL;
static GKeyFile *g_filter_index = NULL;
static char *g_filter_index_path = NULL;
static GHashTable *g_lists = NULL;
static GHashTable *g_lists_cached = NULL;
static GHashTable *g_list_gen = NULL;
static GQueue g_filter_jobs = G_QUEUE_INIT;
static GQueue g_filter_running = G_QUEUE_INIT;

/* pages show their video on Kodi's plane, which the page covers where it paints */
static gboolean g_video_plane = FALSE;
/* pages play their audio through Kodi's audio engine */
static gboolean g_audio_to_kodi = FALSE;
static gboolean g_disk_cache = TRUE;
static WebKitColor g_transparent = { 0.0, 0.0, 0.0, 0.0 };

/* ------------------------------------------------------------------ */
/* Per-view state                                                      */
/* ------------------------------------------------------------------ */

/* a view.open that waits for its profile's storage to be cleared */
typedef struct {
    guint view;
    JSCValue *setup;
    GPtrArray *bodies;
} KWOpen;

typedef struct {
    char *profile;
    WebKitNetworkSession *session;
    GQueue opens;
} KWClear;

typedef struct {
    WebKitNetworkSession *session;
    char *uplink;
    guint views;
} KWSession;

typedef struct {
    guint view;
    WebKitPolicyDecision *decision;
    char *url;
    char *mime_type;
} KWDocumentRequest;

/* a document of Kodi's, loaded once the cookies that came with it are kept */
typedef struct {
    guint view;
    GBytes *body;
    char *url;
    char *mime_type;
    char *charset;
    guint pending;
} KWDocumentLoad;

typedef struct {
    guint view;                    /* Kodi's number of the view              */
    char *profile;

    WebKitNetworkSession *session;
    WebKitSettings *settings;
    WebKitUserContentManager *ucm;
    WebKitWebView *web_view;

    struct kodi_bridge_view_v1 *binding;
    GPtrArray *load_headers;        /* name, value, ... for navigation.load   */
    char *page_request_prompt;      /* window.prompt() message to Kodi        */
    GHashTable *page_requests;      /* request id -> WebKitScriptDialog*      */
    gboolean ask_documents;         /* Kodi answers documents we cannot show  */
    GHashTable *document_requests;  /* request id -> KWDocumentRequest*       */
    char *handed_url;               /* response Kodi loads a document for     */
    GPtrArray *owned_schemes;       /* schemes whose requests Kodi answers    */
    GHashTable *resource_requests;  /* request id -> WebKitURISchemeRequest*  */

    GCancellable *cancellable;      /* cancels pending async on close         */
    GHashTable *filters;
    GHashTable *filter_gen;
    GHashTable *filter_lists;
    GHashTable *lists_waiting;      /* lists not prepared yet, each pending   */
    guint pending;
    char *pending_url;
    gboolean config_failed;
    gboolean loading;
    gboolean load_provisional;
    char *failed_uri;
    char *retry_uri;
    char *message_secret;           /* carried by the view's kodi messages    */
    gboolean exit_sent;
    GHashTable *media_frames;
    gboolean playing_audio;
    guint media_sent;
    char *last_favicon_hash;        /* sha256 of the last favicon sent        */

    guint viewport_width;           /* CSS viewport the page is written for   */
    guint viewport_height;

    char *current_url;              /* last committed URL, for recovery       */
    gboolean active;
    gboolean crash_recovering;      /* set on crash, cleared on next load     */
    gboolean reload_started;        /* recovery reload has begun loading      */

    guint touches;                  /* touch points down on the view         */
    gboolean swipe;                 /* a touch from a side edge is ours       */
    guint32 swipe_sequence;
    gboolean swipe_from_left;
    double swipe_start_x;
    double swipe_start_y;
    double swipe_px_per_mm;
} KWView;

#define KW_MEDIA_VIDEO   (1u << 0)
#define KW_MEDIA_AUDIO   (1u << 1)
#define KW_MEDIA_PLAYING (1u << 2)
#define KW_MEDIA_SENT    (1u << 3)

/* Every video codec name in WebKit's GStreamer decoder map, as patterns. */
#define KW_HARDWARE_VIDEO_TYPES \
    "*; codecs=\"avc*,x-h264,mp4v*,hvc1*,hev1*,x-h265,vp8*,x-vp8,vp9*,vp09*,x-vp9," \
    "av01*,av1,x-av1,theora\""

#define KW_MEDIA_WORLD "kodi-media"

/* 128 bits, as Kodi's own tokens */
#define KW_SECRET_BYTES 16

typedef struct {
    const char *file;
    WebKitUserContentInjectedFrames frames;
    const char *world;
    gboolean takes_secret;          /* a function called with the secret      */
} KWScript;

static const KWScript kw_scripts[] = {
    /* window.close() of the top document asks Kodi to leave the app */
    { "exit.js", WEBKIT_USER_CONTENT_INJECT_TOP_FRAME, NULL, TRUE },
    { "decoding-info.js", WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES, NULL, FALSE },
    /* its own world: pages can neither see nor post to its handler */
    { "media.js", WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES, KW_MEDIA_WORLD, FALSE },
};

/* an event of the view that carries nothing but the view */
static void view_event(KWView *v, const char *op)
{
    JSCValue *body = kw_channel_view_object(v->view);

    kw_channel_event(op, body, NULL);
    g_object_unref(body);
}

static void view_video_send(KWView *v)
{
    guint64 page_id = webkit_web_view_get_page_id(v->web_view);
    JSCValue *body;
    char *id;

    if (!g_video_plane || !page_id)
        return;

    body = kw_channel_view_object(v->view);
    id = g_strdup_printf("%" G_GUINT64_FORMAT, page_id);
    kw_channel_set_string(body, "videoId", id);
    kw_channel_event("view.video", body, NULL);
    g_object_unref(body);
    g_free(id);
}

static void on_notify_page_id(WebKitWebView *view, GParamSpec *pspec, gpointer user_data)
{
    (void)view;
    (void)pspec;
    view_video_send(user_data);
}

static void view_error(KWView *v, const char *code, const char *message)
{
    JSCValue *body = kw_channel_view_object(v->view);

    kw_channel_set_string(body, "code", code);
    kw_channel_set_string(body, "message", message);
    kw_channel_event("navigation.error", body, NULL);
    g_object_unref(body);
}

/* ------------------------------------------------------------------ */
/* GStreamer decoder-rank policy                                       */
/*                                                                     */
/* Every software VIDEO decoder ranks below the                        */
/* hardware decoders of its codec, so the engine prefers hardware and  */
/* still offers codecs the box can only decode in software. Ranks are  */
/* process-global, so this is set in this process                      */
/* (gst_plugin_feature_set_rank) and in the                            */
/* environment (GST_PLUGIN_FEATURE_RANK), which GStreamer core applies */
/* at gst_init in each child engine process that inherits our env.     */
/* ------------------------------------------------------------------ */

/* Collect the distinct video media types a factory accepts on its sink. */
static GPtrArray *factory_sink_video_types(GstElementFactory *factory)
{
    GPtrArray *types = g_ptr_array_new_with_free_func(g_free);
    const GList *templates = gst_element_factory_get_static_pad_templates(factory);
    for (const GList *l = templates; l; l = l->next) {
        GstStaticPadTemplate *tmpl = l->data;
        if (tmpl->direction != GST_PAD_SINK || !tmpl->static_caps.string)
            continue;
        g_auto(GStrv) parts = g_strsplit(tmpl->static_caps.string, ";", -1);
        for (guint i = 0; parts && parts[i]; i++) {
            char *p = g_strstrip(parts[i]);
            if (!g_str_has_prefix(p, "video/"))
                continue;
            /* media type is up to the first ',' or whitespace */
            gsize n = strcspn(p, ", \t");
            char *mt = g_strndup(p, n);
            gboolean seen = FALSE;
            for (guint k = 0; k < types->len; k++)
                if (g_strcmp0(g_ptr_array_index(types, k), mt) == 0) { seen = TRUE; break; }
            if (seen)
                g_free(mt);
            else
                g_ptr_array_add(types, mt);
        }
    }
    return types;
}

static gboolean factory_is_video_decoder(GstElementFactory *factory, gboolean *is_hw)
{
    const char *klass = gst_element_factory_get_metadata(factory, GST_ELEMENT_METADATA_KLASS);
    if (!klass)
        return FALSE;
    if (!strstr(klass, "Decoder") || !strstr(klass, "Video"))
        return FALSE;
    if (is_hw)
        *is_hw = strstr(klass, "Hardware") != NULL;
    return TRUE;
}

static void hw_ranks_add(GHashTable *hw_ranks, GstElementFactory *factory)
{
    guint rank = gst_plugin_feature_get_rank(GST_PLUGIN_FEATURE(factory));
    const char *type;
    GPtrArray *types;
    gpointer known;
    guint i;

    if (rank == GST_RANK_NONE)
        return;
    types = factory_sink_video_types(factory);
    for (i = 0; i < types->len; i++) {
        type = g_ptr_array_index(types, i);
        known = g_hash_table_lookup(hw_ranks, type);
        if (!known || rank < GPOINTER_TO_UINT(known))
            g_hash_table_insert(hw_ranks, g_strdup(type), GUINT_TO_POINTER(rank));
    }
    g_ptr_array_unref(types);
}

static guint hw_rank_lowest(GHashTable *hw_ranks, GstElementFactory *factory)
{
    GPtrArray *types = factory_sink_video_types(factory);
    guint lowest = G_MAXUINT;
    gpointer known;
    guint i;

    for (i = 0; i < types->len; i++) {
        known = g_hash_table_lookup(hw_ranks, g_ptr_array_index(types, i));
        if (known && GPOINTER_TO_UINT(known) < lowest)
            lowest = GPOINTER_TO_UINT(known);
    }
    g_ptr_array_unref(types);
    return lowest;
}

static void kw_apply_codec_policy(void)
{
    guint hw_rank, rank;

    gst_init(NULL, NULL);
    GstRegistry *registry = gst_registry_get();
    GList *features = gst_registry_get_feature_list(registry, GST_TYPE_ELEMENT_FACTORY);

    /* Pass 1: the lowest hardware decoder rank of each codec. */
    GHashTable *hw_codecs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (GList *l = features; l; l = l->next) {
        GstElementFactory *factory = GST_ELEMENT_FACTORY(l->data);
        gboolean is_hw = FALSE;
        if (!factory_is_video_decoder(factory, &is_hw) || !is_hw)
            continue;
        hw_ranks_add(hw_codecs, factory);
    }

    /* Pass 2: rank software video decoders below the hardware of their codec. */
    GString *env = g_string_new(NULL);
    GPtrArray *demoted = g_ptr_array_new_with_free_func(g_free);
    for (GList *l = features; l; l = l->next) {
        GstElementFactory *factory = GST_ELEMENT_FACTORY(l->data);
        gboolean is_hw = FALSE;
        if (!factory_is_video_decoder(factory, &is_hw) || is_hw)
            continue;
        hw_rank = hw_rank_lowest(hw_codecs, factory);
        rank = gst_plugin_feature_get_rank(GST_PLUGIN_FEATURE(factory));
        if (hw_rank == G_MAXUINT || rank < hw_rank)
            continue;

        gst_plugin_feature_set_rank(GST_PLUGIN_FEATURE(factory), hw_rank - 1);
        const char *name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
        g_ptr_array_add(demoted, g_strdup_printf("%s %u -> %u", name, rank, hw_rank - 1));
        if (env->len)
            g_string_append_c(env, ',');
        g_string_append_printf(env, "%s:%u", name, hw_rank - 1);
    }

    if (demoted->len) {
        /* One factory per line, plus a count, so syslog does not truncate the
         * decision (the GST_PLUGIN_FEATURE_RANK string itself can exceed 1 KB). */
        g_message("codec policy: demoting %u software video decoder(s)", demoted->len);
        for (guint i = 0; i < demoted->len; i++)
            g_message("codec policy: demoted %s", (const char *)g_ptr_array_index(demoted, i));

        /* Propagate to child engine processes via the environment. */
        const char *existing = g_getenv("GST_PLUGIN_FEATURE_RANK");
        char *merged = (existing && *existing)
            ? g_strdup_printf("%s,%s", existing, env->str)
            : g_strdup(env->str);
        g_setenv("GST_PLUGIN_FEATURE_RANK", merged, TRUE);
        g_free(merged);
    } else {
        g_message("codec policy: hardware video decoders already rank first");
    }

    g_ptr_array_free(demoted, TRUE);
    g_string_free(env, TRUE);
    g_hash_table_destroy(hw_codecs);
    gst_plugin_feature_list_free(features);
}

/* ------------------------------------------------------------------ */
/* User agent validation (RFC 7231 field-value, strict ASCII)          */
/* ------------------------------------------------------------------ */

static gboolean ua_is_valid(const char *s)
{
    if (!s || !*s)
        return FALSE;
    int depth = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if (c == '\t' || c == ' ')
            continue;
        if (c < 0x20 || c >= 0x7f)   /* bare control or non-ASCII/obs-text */
            return FALSE;
        if (c == '(')
            depth++;
        else if (c == ')') {
            if (depth == 0)
                return FALSE;        /* unbalanced comment */
            depth--;
        }
    }
    return depth == 0;
}

/* ------------------------------------------------------------------ */
/* Favicon                                                             */
/* ------------------------------------------------------------------ */

/*
 * WebKitImage pixels are premultiplied 32-bit ARGB (Skia kBGRA_8888, i.e.
 * cairo ARGB32 layout): byte order B,G,R,A on little-endian, the layout of
 * DRM_FORMAT_ARGB8888, which view.favicon carries.
 *
 * Ownership: `bytes` is borrowed. webkit_image_as_bytes() is (transfer none)
 * (it returns the WebKitImage's own GBytes), and webkit_image_list_get() is
 * (transfer none) (the list owns the image). We therefore never unref either.
 */
static void send_favicon(KWView *v, WebKitImage *image, GBytes *bytes)
{
    guint stride = webkit_image_get_stride(image);
    int height = webkit_image_get_height(image);
    int width = webkit_image_get_width(image);
    GPtrArray *bodies = NULL;
    const guint8 *src;
    gsize src_len = 0;
    size_t min_src;
    JSCValue *body;
    guint8 *pixels;
    size_t size;

    if (width <= 0 || height <= 0 || stride < (guint)width * 4) {
        g_message("favicon: %s send aborted: bad geometry %dx%d stride %u",
            v->profile, width, height, stride);
        return;
    }

    /*
     * webkit_image_as_bytes() returns Skia's SkPixmap::computeByteSize(), which
     * is (height-1)*stride + width*4, i.e. the last row is not padded. Kodi
     * addresses every row at row*stride, so the body holds stride*height bytes,
     * the source at least the computed minimum, and the trailing pad of the
     * last row stays zero.
     */
    src = g_bytes_get_data(bytes, &src_len);
    size = (size_t)stride * (size_t)height;
    min_src = (size_t)(height - 1) * stride + (size_t)width * 4;
    if (!src || src_len < min_src || src_len > size) {
        g_message("favicon: %s send aborted: %zu bytes of pixels, %zu to %zu expected",
            v->profile, (size_t)src_len, min_src, size);
        return;
    }
    pixels = g_malloc0(size);
    memcpy(pixels, src, src_len);

    body = kw_channel_view_object(v->view);
    kw_channel_set_number(body, "width", width);
    kw_channel_set_number(body, "height", height);
    kw_channel_set_number(body, "stride", stride);
    kw_channel_set_body(body, "pixels", &bodies, g_bytes_new_take(pixels, size));
    kw_channel_event("view.favicon", body, bodies);
    g_object_unref(body);
    g_ptr_array_unref(bodies);
    g_message("favicon: %s sent %dx%d stride %u", v->profile, width, height, stride);
}

#define KW_URI_UNPARSABLE "(unparsable URI)"

static char *uri_for_log(const char *uri)
{
    const char *scheme;
    GUri *parsed;
    char *text;

    if (!uri)
        return g_strdup(KW_URI_UNPARSABLE);
    scheme = g_uri_peek_scheme(uri);
    if (scheme && (!strcmp(scheme, "data") || !strcmp(scheme, "blob")))
        return g_strconcat(scheme, ":", NULL);
    parsed = g_uri_parse(uri, G_URI_FLAGS_PARSE_RELAXED | G_URI_FLAGS_ENCODED, NULL);
    if (!parsed)
        return g_strdup(KW_URI_UNPARSABLE);
    text = g_uri_to_string_partial(parsed, G_URI_HIDE_USERINFO | G_URI_HIDE_PASSWORD |
                                           G_URI_HIDE_QUERY | G_URI_HIDE_FRAGMENT);
    g_uri_unref(parsed);
    return text;
}

static void favicon_list_send(KWView *v, WebKitImageList *list)
{
    const guchar *data;
    WebKitImage *image;
    gsize len = 0;
    GBytes *bytes;
    char *hash;
    char *uri;
    gsize n;

    n = list ? webkit_image_list_get_length(list) : 0;
    if (!n)
        return;
    image = webkit_image_list_get(list, 0);
    bytes = webkit_image_as_bytes(image);
    if (!bytes)
        return;
    data = g_bytes_get_data(bytes, &len);
    hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256, data, len);
    uri = uri_for_log(webkit_web_view_get_uri(v->web_view));
    if (!g_strcmp0(hash, v->last_favicon_hash)) {
        g_message("favicon: %s %s -> %zu icon(s), unchanged %dx%d", v->profile, uri, (size_t)n,
                  webkit_image_get_width(image), webkit_image_get_height(image));
        g_free(hash);
        g_free(uri);
        return;
    }
    g_free(v->last_favicon_hash);
    v->last_favicon_hash = hash;
    g_message("favicon: %s %s -> %zu icon(s), sending %dx%d", v->profile, uri, (size_t)n,
              webkit_image_get_width(image), webkit_image_get_height(image));
    g_free(uri);
    send_favicon(v, image, bytes);
}

/* Icon loads cancelled by a navigation notify under the provisional URI. */
static void on_notify_page_icons(WebKitWebView *view, GParamSpec *pspec, gpointer user_data)
{
    KWView *v = user_data;

    if (v->load_provisional)
        return;
    favicon_list_send(v, webkit_web_view_get_page_icons(view));
}

/* ------------------------------------------------------------------ */
/* WebKit signals -> protocol requests                                 */
/* ------------------------------------------------------------------ */

static void view_url_event(KWView *v, const char *op, const char *url)
{
    JSCValue *body = kw_channel_view_object(v->view);

    kw_channel_set_string(body, "url", url);
    kw_channel_event(op, body, NULL);
    g_object_unref(body);
}

static void url_report(KWView *v, const char *uri)
{
    g_free(v->current_url);
    v->current_url = g_strdup(uri ? uri : "");
    view_url_event(v, "navigation.url", v->current_url);
}

static void on_notify_uri(WebKitWebView *view, GParamSpec *pspec, gpointer user_data)
{
    KWView *v = user_data;

    (void)pspec;
    if (v->loading)
        return;
    url_report(v, webkit_web_view_get_uri(view));
}

static void media_state_send(KWView *v, gboolean force)
{
    gboolean playing = v->playing_audio;
    GHashTableIter it;
    JSCValue *body;
    guint bits = 0;
    gpointer value;

    if (v->playing_audio)
        bits |= KW_MEDIA_AUDIO;
    g_hash_table_iter_init(&it, v->media_frames);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        bits |= GPOINTER_TO_UINT(value) & (KW_MEDIA_VIDEO | KW_MEDIA_AUDIO);
        playing |= (GPOINTER_TO_UINT(value) & KW_MEDIA_PLAYING) != 0;
    }
    if (playing)
        bits |= KW_MEDIA_PLAYING;

    if (!force && (v->media_sent & KW_MEDIA_SENT) && (v->media_sent & ~KW_MEDIA_SENT) == bits)
        return;
    v->media_sent = bits | KW_MEDIA_SENT;
    if (!v->binding)
        return;
    body = kw_channel_view_object(v->view);
    kw_channel_set_boolean(body, "video", !!(bits & KW_MEDIA_VIDEO));
    kw_channel_set_boolean(body, "audio", !!(bits & KW_MEDIA_AUDIO));
    kw_channel_set_boolean(body, "paused", !(bits & KW_MEDIA_PLAYING));
    kw_channel_event("media.state", body, NULL);
    g_object_unref(body);
}

static void media_reset(KWView *v)
{
    g_hash_table_remove_all(v->media_frames);
    v->playing_audio = v->web_view && webkit_web_view_is_playing_audio(v->web_view);
    media_state_send(v, TRUE);
}

static void on_notify_playing_audio(WebKitWebView *view, GParamSpec *pspec, gpointer user_data)
{
    KWView *v = user_data;

    (void)pspec;
    v->playing_audio = webkit_web_view_is_playing_audio(view);
    media_state_send(v, FALSE);
}

static void on_media_message(WebKitUserContentManager *ucm, JSCValue *value, gpointer user_data)
{
    KWView *v = user_data;
    char *message;
    guint64 bits;
    char *state;

    (void)ucm;
    if (!jsc_value_is_string(value))
        return;
    message = jsc_value_to_string(value);
    state = strrchr(message, ':');
    if (!state || state == message) {
        g_free(message);
        return;
    }
    *state++ = '\0';

    if (!strcmp(state, "gone"))
        g_hash_table_remove(v->media_frames, message);
    else if (g_ascii_string_to_unsigned(state, 10, 0,
                                        KW_MEDIA_VIDEO | KW_MEDIA_AUDIO | KW_MEDIA_PLAYING,
                                        &bits, NULL))
        g_hash_table_replace(v->media_frames, g_strdup(message), GUINT_TO_POINTER((guint)bits));
    g_free(message);
    media_state_send(v, FALSE);
}

static void view_retry(KWView *v)
{
    char *shown;
    char *uri;

    if (!v->retry_uri)
        return;
    uri = g_steal_pointer(&v->retry_uri);
    shown = uri_for_log(uri);
    g_message("view %s: retrying %s", v->profile, shown);
    g_free(shown);
    webkit_web_view_load_uri(v->web_view, uri);
    g_free(uri);
}

static void view_request_load(KWView *v, const char *url)
{
    WebKitURIRequest *request = webkit_uri_request_new(url);
    SoupMessageHeaders *headers;
    guint i;

    /* NULL for a URL outside HTTP, whose requests carry no header */
    headers = webkit_uri_request_get_http_headers(request);
    for (i = 0; headers && i + 1 < v->load_headers->len; i += 2)
        soup_message_headers_append(headers, v->load_headers->pdata[i],
                                    v->load_headers->pdata[i + 1]);
    webkit_web_view_load_request(v->web_view, request);
    g_object_unref(request);
}

static void view_exit(KWView *v)
{
    if (v->exit_sent || !v->binding)
        return;
    v->exit_sent = TRUE;
    g_message("view %s: the page asks to leave", v->profile);
    view_event(v, "view.exit");
}

static gboolean secret_matches(const char *secret, const char *candidate)
{
    gsize len = strlen(secret);
    guchar diff = 0;
    gsize i;

    if (strlen(candidate) != len)
        return FALSE;
    for (i = 0; i < len; i++)
        diff |= (guchar)(secret[i] ^ candidate[i]);
    return !diff;
}

static gboolean kodi_message_is(const KWView *v, const char *message, const char *name)
{
    gsize len = strlen(name);

    if (!v->message_secret || strncmp(message, name, len) || message[len] != ':')
        return FALSE;
    return secret_matches(v->message_secret, message + len + 1);
}

static void on_kodi_message(WebKitUserContentManager *ucm, JSCValue *value, gpointer user_data)
{
    KWView *v = user_data;
    char *message;

    (void)ucm;
    if (!jsc_value_is_string(value))
        return;
    message = jsc_value_to_string(value);
    if (kodi_message_is(v, message, "exit"))
        view_exit(v);
    else if (kodi_message_is(v, message, "retry"))
        view_retry(v);
    g_free(message);
}

static gboolean on_script_dialog(WebKitWebView *view, WebKitScriptDialog *dialog,
    gpointer user_data)
{
    GPtrArray *bodies = NULL;
    KWView *v = user_data;
    const char *text;
    JSCValue *body;
    gint64 *id;

    (void)view;
    if (!v->page_request_prompt || !v->binding ||
        webkit_script_dialog_get_dialog_type(dialog) != WEBKIT_SCRIPT_DIALOG_PROMPT ||
        g_strcmp0(webkit_script_dialog_get_message(dialog), v->page_request_prompt))
        return FALSE;

    text = webkit_script_dialog_prompt_get_default_text(dialog);
    if (!text)
        text = "";
    body = kw_channel_view_object(v->view);
    kw_channel_set_body(body, "body", &bodies, g_bytes_new(text, strlen(text)));
    id = g_new(gint64, 1);
    *id = (gint64)kw_channel_request("channel.page", body, bodies);
    /* the page waits in window.prompt() until Kodi's answer closes the dialog */
    g_hash_table_insert(v->page_requests, id, webkit_script_dialog_ref(dialog));
    g_object_unref(body);
    g_ptr_array_unref(bodies);
    return TRUE;
}

static void page_request_close(gpointer data)
{
    WebKitScriptDialog *dialog = data;

    webkit_script_dialog_close(dialog);
    webkit_script_dialog_unref(dialog);
}

static void on_close(WebKitWebView *view, gpointer user_data)
{
    (void)view;
    view_exit(user_data);
}

static void on_notify_title(WebKitWebView *view, GParamSpec *pspec, gpointer user_data)
{
    const char *title = webkit_web_view_get_title(view);
    KWView *v = user_data;
    JSCValue *body;

    (void)pspec;
    body = kw_channel_view_object(v->view);
    kw_channel_set_string(body, "title", title);
    kw_channel_event("navigation.title", body, NULL);
    g_object_unref(body);
}

static void on_notify_progress(WebKitWebView *view, GParamSpec *pspec, gpointer user_data)
{
    double progress = webkit_web_view_get_estimated_load_progress(view);
    KWView *v = user_data;
    JSCValue *body;

    (void)pspec;
    body = kw_channel_view_object(v->view);
    kw_channel_set_number(body, "percent", (guint)(progress * 100.0));
    kw_channel_event("navigation.progress", body, NULL);
    g_object_unref(body);
}

/* The engine's error page for a failed load commits under the failing URI. */
static void load_committed(KWView *v, const char *uri)
{
    gboolean error_page = v->failed_uri && !g_strcmp0(uri, v->failed_uri);

    if (error_page)
        v->retry_uri = g_steal_pointer(&v->failed_uri);
    g_clear_pointer(&v->failed_uri, g_free);
    view_url_event(v, "navigation.document", uri ? uri : "");
    media_reset(v);
    if (!error_page)
        url_report(v, uri);
}

static void navigation_state_send(KWView *v)
{
    JSCValue *body = kw_channel_view_object(v->view);

    kw_channel_set_boolean(body, "canGoBack", webkit_web_view_can_go_back(v->web_view));
    kw_channel_set_boolean(body, "canGoForward", webkit_web_view_can_go_forward(v->web_view));
    kw_channel_event("navigation.state", body, NULL);
    g_object_unref(body);
}

static void on_back_forward_list_changed(WebKitBackForwardList *list,
                                         WebKitBackForwardListItem *item_added,
                                         gpointer items_removed, gpointer user_data)
{
    (void)list;
    (void)item_added;
    (void)items_removed;
    navigation_state_send(user_data);
}

static void on_load_changed(WebKitWebView *view, WebKitLoadEvent event, gpointer user_data)
{
    KWView *v = user_data;

    /* A recovery reload has actually begun: a further crash now is a real
     * re-crash, not a duplicate of the original termination signal. */
    if (event == WEBKIT_LOAD_STARTED) {
        if (v->crash_recovering)
            v->reload_started = TRUE;
        v->load_provisional = TRUE;
        v->loading = TRUE;
        g_clear_pointer(&v->retry_uri, g_free);
    }

    if (event == WEBKIT_LOAD_COMMITTED)
        load_committed(v, webkit_web_view_get_uri(view));

    if (event == WEBKIT_LOAD_COMMITTED || event == WEBKIT_LOAD_FINISHED)
        v->load_provisional = FALSE;

    if (event == WEBKIT_LOAD_FINISHED) {
        v->loading = FALSE;
        v->crash_recovering = FALSE;     /* a load completed: recovery ok  */
        v->reload_started = FALSE;
    }
}

static const char ERROR_PAGE_HEAD[] =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><style>"
    "html{height:100%;background:#101418;color:#e8e8e8;font:2.5vw sans-serif}"
    "body{height:100%;margin:0;display:flex;flex-direction:column;"
    "align-items:center;justify-content:center;text-align:center}"
    "p{max-width:80%;margin:0 0 1.5em}"
    "button{font:inherit;font-size:3em;padding:.1em .7em;color:inherit;"
    "background:none;border:.08em solid #e8e8e8;border-radius:.3em}"
    "button:focus{background:#e8e8e8;color:#101418;outline:none}"
    "</style></head><body><p>";

static const char ERROR_PAGE_RETRY[] =
    "</p><button autofocus "
    "onclick=\"window.webkit.messageHandlers.kodi.postMessage('retry:";

static const char ERROR_PAGE_TAIL[] =
    "')\">"
    "&#x21bb;</button>"
    "<script>document.querySelector('button').focus();</script>"
    "</body></html>";

static void error_page_show(KWView *v, const char *failing_uri, const char *message)
{
    char *html;
    char *text;

    text = g_markup_escape_text(message, -1);
    html = g_strconcat(ERROR_PAGE_HEAD, text, ERROR_PAGE_RETRY,
                       v->message_secret ? v->message_secret : "", ERROR_PAGE_TAIL, NULL);
    g_free(v->failed_uri);
    v->failed_uri = g_strdup(failing_uri);
    webkit_web_view_load_alternate_html(v->web_view, html, failing_uri, NULL);
    g_free(html);
    g_free(text);
}

static gboolean on_load_failed(WebKitWebView *view, WebKitLoadEvent event,
    const char *failing_uri, GError *error, gpointer user_data)
{
    KWView *v = user_data;
    const char *message;

    (void)view;
    (void)event;
    /* a provisional load superseded by a newer navigation */
    if (g_error_matches(error, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED))
        return TRUE;
    /* the response whose document Kodi loads in its place */
    if (g_error_matches(error, WEBKIT_POLICY_ERROR,
                        WEBKIT_POLICY_ERROR_FRAME_LOAD_INTERRUPTED_BY_POLICY_CHANGE) &&
        v->handed_url && !g_strcmp0(failing_uri, v->handed_url)) {
        g_clear_pointer(&v->handed_url, g_free);
        return FALSE;
    }

    message = (error && error->message) ? error->message : "load failed";
    view_error(v, "loadFailed", message);

    /* no error page for these, as in the engine's own handler */
    if (g_error_matches(error, WEBKIT_MEDIA_ERROR, WEBKIT_MEDIA_ERROR_WILL_HANDLE_LOAD) ||
        g_error_matches(error, WEBKIT_POLICY_ERROR,
                        WEBKIT_POLICY_ERROR_FRAME_LOAD_INTERRUPTED_BY_POLICY_CHANGE))
        return FALSE;

    error_page_show(v, failing_uri, message);
    return TRUE;
}

static gboolean on_load_failed_tls(WebKitWebView *view, const char *failing_uri,
    GTlsCertificate *certificate, GTlsCertificateFlags errors, gpointer user_data)
{
    (void)view;
    (void)failing_uri;
    (void)certificate;
    (void)errors;
    view_error(user_data, "tlsFailed", "TLS handshake or certificate check failed");
    return TRUE;    /* handled: do not also emit a generic load_failed */
}

/*
 * requestMediaKeySystemAccess() routes through this permission request before
 * any key-system or configuration check. When unhandled the engine denies the
 * media-key-system request by default, so EME fails with NotSupportedError
 * before the CDM is consulted. Allow the media-key-system request (EME is the
 * point of this client); let every other permission type fall through to the
 * default deny so a TV client is not a blanket-allow.
 */
static gboolean permission_request_answer(WebKitPermissionRequest *request, const char *profile)
{
    const char *ks;

    if (!WEBKIT_IS_MEDIA_KEY_SYSTEM_PERMISSION_REQUEST(request))
        return FALSE;   /* default deny for all other permission types */

    ks = webkit_media_key_system_permission_get_name(
        WEBKIT_MEDIA_KEY_SYSTEM_PERMISSION_REQUEST(request));
    g_message("permission: %s allowing media-key-system %s", profile, ks ? ks : "(unknown)");
    webkit_permission_request_allow(request);
    return TRUE;
}

static gboolean on_permission_request(WebKitWebView *view,
    WebKitPermissionRequest *request, gpointer user_data)
{
    KWView *v = user_data;

    (void)view;
    return permission_request_answer(request, v->profile);
}

static void view_destroy(KWView *v, gboolean send_protocol_destroy);

static void on_web_process_terminated(WebKitWebView *view,
    WebKitWebProcessTerminationReason reason, gpointer user_data)
{
    KWView *v = user_data;
    const char *text = "web process terminated";
    switch (reason) {
    case WEBKIT_WEB_PROCESS_CRASHED:                text = "web process crashed"; break;
    case WEBKIT_WEB_PROCESS_EXCEEDED_MEMORY_LIMIT:  text = "web process exceeded memory limit"; break;
    default:                                        break;
    }

    /*
     * Exactly one error(engine_crashed) per crash episode. This signal can
     * arrive more than once for a single crash; crash_recovering gates the
     * single emission. A second termination is only a genuine re-crash if the
     * recovery load has actually started (reload_started); a duplicate that
     * arrives before the reload begins is ignored so recovery is not aborted.
     */
    if (v->crash_recovering) {
        if (v->reload_started) {
            g_warning("view %s re-crashed during recovery; destroying", v->profile);
            view_destroy(v, TRUE);
        } else {
            g_warning("view %s: duplicate web-process-terminated ignored", v->profile);
        }
        return;
    }

    v->crash_recovering = TRUE;
    v->reload_started = FALSE;
    view_error(v, "engineCrashed", text);
    g_hash_table_remove_all(v->media_frames);
    v->playing_audio = FALSE;
    media_state_send(v, FALSE);

    /* Recover in place: reload the current URL. url_changed follows from
     * the load. */
    if (v->current_url && *v->current_url && g_strcmp0(v->current_url, "about:blank") != 0)
        webkit_web_view_load_uri(view, v->current_url);
    else
        webkit_web_view_reload(view);
}

/* ------------------------------------------------------------------ */
/* View event handlers (compositor -> client)                          */
/* ------------------------------------------------------------------ */

static gboolean id_valid(const char *id)
{
    const char *p;

    if (!id || !*id || strlen(id) > KW_PROFILE_MAX || !strcmp(id, ".") || !strcmp(id, ".."))
        return FALSE;
    for (p = id; *p; p++)
        if (!g_ascii_isalnum(*p) && *p != '.' && *p != '_' && *p != '-')
            return FALSE;
    return TRUE;
}

static KWView *view_lookup(guint view)
{
    return g_hash_table_lookup(g_views, GUINT_TO_POINTER(view));
}

static void document_request_free(gpointer data)
{
    KWDocumentRequest *r = data;

    g_object_unref(r->decision);
    g_free(r->url);
    g_free(r->mime_type);
    g_free(r);
}

static char *cookie_header(GList *cookies)
{
    GString *header = g_string_new(NULL);
    char *cookie;
    GList *l;

    for (l = cookies; l; l = l->next) {
        cookie = soup_cookie_to_cookie_header(l->data);
        if (header->len)
            g_string_append(header, "; ");
        g_string_append(header, cookie);
        g_free(cookie);
    }
    return g_string_free(header, FALSE);
}

static void document_request_send(KWView *v, KWDocumentRequest *r, const char *cookies)
{
    JSCValue *body = kw_channel_view_object(v->view);
    gint64 *id = g_new(gint64, 1);

    kw_channel_set_string(body, "url", r->url);
    kw_channel_set_string(body, "mimeType", r->mime_type);
    kw_channel_set_string(body, "cookies", cookies);
    *id = (gint64)kw_channel_request("channel.document", body, NULL);
    g_hash_table_insert(v->document_requests, id, r);
    g_object_unref(body);
}

static void on_document_cookies(GObject *source, GAsyncResult *res, gpointer data)
{
    KWDocumentRequest *r = data;
    GError *error = NULL;
    GList *cookies;
    char *header;
    KWView *v;

    cookies = webkit_cookie_manager_get_cookies_finish(WEBKIT_COOKIE_MANAGER(source), res, &error);
    v = view_lookup(r->view);
    if (!v) {
        g_clear_error(&error);
        document_request_free(r);
        return;
    }
    if (error) {
        g_message("view %u: asking for a document without cookies: %s", v->view, error->message);
        g_clear_error(&error);
    }
    header = cookie_header(cookies);
    document_request_send(v, r, header);
    g_free(header);
    g_list_free_full(cookies, (GDestroyNotify)soup_cookie_free);
}

/* a main-frame document the engine cannot show, such as an HbbTV application's */
static gboolean on_decide_policy(WebKitWebView *view, WebKitPolicyDecision *decision,
    WebKitPolicyDecisionType type, gpointer user_data)
{
    WebKitResponsePolicyDecision *response_decision;
    WebKitURIResponse *response;
    WebKitCookieManager *cm;
    KWView *v = user_data;
    KWDocumentRequest *r;

    if (type != WEBKIT_POLICY_DECISION_TYPE_RESPONSE || !v->ask_documents || !v->binding)
        return FALSE;
    response_decision = WEBKIT_RESPONSE_POLICY_DECISION(decision);
    if (!webkit_response_policy_decision_is_main_frame_main_resource(response_decision) ||
        webkit_response_policy_decision_is_mime_type_supported(response_decision))
        return FALSE;

    response = webkit_response_policy_decision_get_response(response_decision);
    r = g_new0(KWDocumentRequest, 1);
    r->view = v->view;
    r->decision = g_object_ref(decision);
    r->url = g_strdup(webkit_uri_response_get_uri(response));
    r->mime_type = g_strdup(webkit_uri_response_get_mime_type(response));
    cm = webkit_network_session_get_cookie_manager(webkit_web_view_get_network_session(view));
    webkit_cookie_manager_get_cookies(cm, r->url, v->cancellable, on_document_cookies, r);
    return TRUE;
}

static gboolean filter_id_referenced(const char *id)
{
    gboolean found = FALSE;
    char **keys;
    char *value;
    gsize n = 0;
    gsize i;

    keys = g_key_file_get_keys(g_filter_index, KW_FILTER_INDEX_GROUP, &n, NULL);
    for (i = 0; keys && i < n && !found; i++) {
        value = g_key_file_get_string(g_filter_index, KW_FILTER_INDEX_GROUP, keys[i], NULL);
        found = !g_strcmp0(value, id);
        g_free(value);
    }
    g_strfreev(keys);
    return found;
}

static void filter_file_remove(const char *id)
{
    char *path;

    if (filter_id_referenced(id))
        return;
    path = g_strdup_printf("%s/" KW_FILTER_FILE_PREFIX "%s", g_filter_dir, id);
    g_unlink(path);
    g_free(path);
}

/* Keys are "<profile>/<filter>" and "@list/<list>"; NULL id removes the key. */
static void filter_index_set(const char *key, const char *id)
{
    char *old = g_key_file_get_string(g_filter_index, KW_FILTER_INDEX_GROUP, key, NULL);
    GError *error = NULL;

    if (id)
        g_key_file_set_string(g_filter_index, KW_FILTER_INDEX_GROUP, key, id);
    else
        g_key_file_remove_key(g_filter_index, KW_FILTER_INDEX_GROUP, key, NULL);

    if (!g_key_file_save_to_file(g_filter_index, g_filter_index_path, &error)) {
        g_warning("filters: cannot save %s: %s", g_filter_index_path, error->message);
        g_error_free(error);
    }

    if (old && g_strcmp0(old, id))
        filter_file_remove(old);
    g_free(old);
}

static void filter_store_clean(void)
{
    GDir *dir = g_dir_open(g_filter_dir, 0, NULL);
    const char *name;
    char *path;

    if (!dir)
        return;
    while ((name = g_dir_read_name(dir))) {
        if (!g_str_has_prefix(name, KW_FILTER_FILE_PREFIX) ||
            filter_id_referenced(name + strlen(KW_FILTER_FILE_PREFIX)))
            continue;
        path = g_build_filename(g_filter_dir, name, NULL);
        g_unlink(path);
        g_free(path);
    }
    g_dir_close(dir);
}

static void filter_lists_restore(void)
{
    char **keys;
    gsize n = 0;
    gsize i;

    keys = g_key_file_get_keys(g_filter_index, KW_FILTER_INDEX_GROUP, &n, NULL);
    for (i = 0; keys && i < n; i++) {
        if (!g_str_has_prefix(keys[i], "@list/"))
            continue;
        g_hash_table_replace(g_lists_cached, g_strdup(keys[i] + strlen("@list/")),
            g_key_file_get_string(g_filter_index, KW_FILTER_INDEX_GROUP, keys[i], NULL));
    }
    g_strfreev(keys);
}

static void filter_store_open(void)
{
    g_filter_dir = g_build_filename(g_get_user_data_dir(), "kodi-webview-filters", NULL);
    g_filter_index_path = g_build_filename(g_filter_dir, "index", NULL);
    g_filter_index = g_key_file_new();
    g_lists = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_lists_cached = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_list_gen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    if (g_mkdir_with_parents(g_filter_dir, 0700))
        g_warning("filters: cannot create %s: %s", g_filter_dir, g_strerror(errno));
    g_key_file_load_from_file(g_filter_index, g_filter_index_path, G_KEY_FILE_NONE, NULL);
    filter_store_clean();
    filter_lists_restore();
    g_filter_store = webkit_user_content_filter_store_new(g_filter_dir);
}

static void filter_lists_forget_cached(void)
{
    GHashTableIter it;
    gpointer name;
    char *key;

    g_hash_table_iter_init(&it, g_lists_cached);
    while (g_hash_table_iter_next(&it, &name, NULL)) {
        key = g_strconcat("@list/", name, NULL);
        filter_index_set(key, NULL);
        g_free(key);
    }
    g_hash_table_remove_all(g_lists_cached);
}

static void view_pending_done(KWView *v)
{
    char *url;

    if (!v->pending || --v->pending || !v->pending_url)
        return;
    url = v->pending_url;
    v->pending_url = NULL;
    if (!v->config_failed)
        view_request_load(v, url);
    g_free(url);
}

static void view_config_fail(KWView *v, const char *what)
{
    g_warning("view %s: %s", v->profile, what);
    g_clear_pointer(&v->pending_url, g_free);
    if (v->config_failed)
        return;
    v->config_failed = TRUE;
    view_error(v, "configFailed", what);
}

static gboolean view_filter_shared(KWView *v, const char *key, const char *id)
{
    GHashTableIter it;
    gpointer other;
    gpointer value;

    g_hash_table_iter_init(&it, v->filters);
    while (g_hash_table_iter_next(&it, &other, &value))
        if (strcmp(other, key) && !strcmp(value, id))
            return TRUE;
    return FALSE;
}

static void view_filter_replace(KWView *v, const char *key, WebKitUserContentFilter *filter)
{
    const char *old = g_hash_table_lookup(v->filters, key);

    if (old && !view_filter_shared(v, key, old))
        webkit_user_content_manager_remove_filter_by_id(v->ucm, old);

    if (!filter) {
        g_hash_table_remove(v->filters, key);
        return;
    }
    webkit_user_content_manager_add_filter(v->ucm, filter);
    g_hash_table_replace(v->filters, g_strdup(key),
                         g_strdup(webkit_user_content_filter_get_identifier(filter)));
    g_message("view %s: content filter %s applied", v->profile, key);
}

typedef struct {
    guint view;
    char *key;
    char *id;
    guint generation;
    gboolean counted;
} FilterLoad;

static gboolean filter_load_current(KWView *v, FilterLoad *load)
{
    const char *name = strchr(load->key, ':') + 1;

    if (g_str_has_prefix(load->key, "app:"))
        return GPOINTER_TO_UINT(g_hash_table_lookup(v->filter_gen, name)) == load->generation;
    return !g_strcmp0(g_hash_table_lookup(g_lists, name), load->id);
}

static void on_filter_loaded(GObject *source, GAsyncResult *res, gpointer data)
{
    WebKitUserContentFilter *filter;
    FilterLoad *load = data;
    GError *error = NULL;
    gboolean current;
    char *what;
    KWView *v;

    filter = webkit_user_content_filter_store_load_finish(WEBKIT_USER_CONTENT_FILTER_STORE(source),
                                                          res, &error);
    v = view_lookup(load->view);
    current = v && filter_load_current(v, load);

    if (current && filter) {
        view_filter_replace(v, load->key, filter);
    } else if (current && g_str_has_prefix(load->key, "app:")) {
        what = g_strdup_printf("content filter %s: %s", load->key + 4, error->message);
        view_config_fail(v, what);
        g_free(what);
    } else if (current) {
        g_message("view %s: content filter list %s not applied: %s", v->profile,
                  load->key + 5, error->message);
    }

    if (filter)
        webkit_user_content_filter_unref(filter);
    g_clear_error(&error);
    if (v && load->counted)
        view_pending_done(v);
    g_free(load->key);
    g_free(load->id);
    g_free(load);
}

static void view_filter_load(KWView *v, const char *key, const char *id, guint generation,
                             gboolean counted)
{
    FilterLoad *load = g_new0(FilterLoad, 1);

    load->view = v->view;
    load->key = g_strdup(key);
    load->id = g_strdup(id);
    load->generation = generation;
    load->counted = counted;
    if (counted)
        v->pending++;
    webkit_user_content_filter_store_load(g_filter_store, id, v->cancellable, on_filter_loaded,
                                          load);
}

typedef struct {
    guint view;                     /* the view of an app's filter, 0 for a list */
    char *name;
    guint generation;
    GBytes *list;
    GSubprocess *proc;
    GInputStream *in;
    GDataInputStream *out;
    GOutputStream *err;
    char *id;
    guint pending;
    gboolean exited;
    gboolean idle;
    gboolean abandoned;
    GFunc start;
} FilterJob;

static void filter_job_free(FilterJob *job)
{
    g_free(job->name);
    g_bytes_unref(job->list);
    g_clear_object(&job->proc);
    g_clear_object(&job->in);
    g_clear_object(&job->out);
    g_clear_object(&job->err);
    g_free(job->id);
    g_free(job);
}

/* views waiting for the list apply it now, or fail without one */
static void list_waiters_resolve(const char *name, const char *id)
{
    GHashTableIter it;
    gpointer value;
    char *what;
    char *key;
    KWView *v;

    key = g_strconcat("list:", name, NULL);
    g_hash_table_iter_init(&it, g_views);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        v = value;
        if (!g_hash_table_remove(v->lists_waiting, name))
            continue;
        if (id) {
            view_filter_load(v, key, id, 0, TRUE);
        } else {
            what = g_strdup_printf("content filter list %s cannot be prepared", name);
            view_config_fail(v, what);
            g_free(what);
        }
        view_pending_done(v);
    }
    g_free(key);
}

static void list_report(const char *name, gboolean prepared)
{
    JSCValue *body = kw_channel_object();

    kw_channel_set_string(body, "name", name);
    kw_channel_set_boolean(body, "prepared", prepared);
    kw_channel_event("filter.prepared", body, NULL);
    g_object_unref(body);
}

static void list_prepared(FilterJob *job, const char *id, const char *why)
{
    GHashTableIter it;
    const char *last;
    gpointer value;
    char *key;
    KWView *v;

    if (GPOINTER_TO_UINT(g_hash_table_lookup(g_list_gen, job->name)) != job->generation)
        return;
    if (!id) {
        last = g_hash_table_lookup(g_lists, job->name);
        g_warning("content filter list %s cannot be prepared, %s: %s", job->name,
                  last ? "keeping the last one" : "none to keep", why);
        list_waiters_resolve(job->name, last);
        list_report(job->name, last != NULL);
        return;
    }

    g_hash_table_replace(g_lists, g_strdup(job->name), g_strdup(id));
    key = g_strconcat("@list/", job->name, NULL);
    filter_index_set(key, id);
    g_free(key);

    key = g_strconcat("list:", job->name, NULL);
    g_hash_table_iter_init(&it, g_views);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        v = value;
        if (g_hash_table_contains(v->filter_lists, job->name) &&
            !g_hash_table_contains(v->lists_waiting, job->name))
            view_filter_load(v, key, id, 0, FALSE);
    }
    g_free(key);
    list_waiters_resolve(job->name, id);
    list_report(job->name, TRUE);
}

static void app_filter_compiled(FilterJob *job, const char *id, const char *why)
{
    KWView *v = view_lookup(job->view);
    char *key;

    if (!v)
        return;

    if (GPOINTER_TO_UINT(g_hash_table_lookup(v->filter_gen, job->name)) != job->generation) {
        g_message("view %s: content filter %s replaced while compiling", v->profile, job->name);
    } else if (!id) {
        key = g_strdup_printf("content filter %s: %s", job->name, why);
        view_config_fail(v, key);
        g_free(key);
    } else {
        key = g_strconcat(v->profile, "/", job->name, NULL);
        filter_index_set(key, id);
        g_free(key);
        key = g_strconcat("app:", job->name, NULL);
        view_filter_load(v, key, id, job->generation, TRUE);
        g_free(key);
    }
    view_pending_done(v);
}

static void filter_job_finish(FilterJob *job, const char *id, const char *why)
{
    if (job->view)
        app_filter_compiled(job, id, why);
    else
        list_prepared(job, id, why);
}

static gboolean filter_job_awaited(FilterJob *job)
{
    GHashTableIter it;
    gpointer value;
    KWView *v;

    if (job->view)
        return TRUE;
    if (GPOINTER_TO_UINT(g_hash_table_lookup(g_list_gen, job->name)) != job->generation)
        return FALSE;
    g_hash_table_iter_init(&it, g_views);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        v = value;
        if (g_hash_table_contains(v->lists_waiting, job->name))
            return TRUE;
    }
    return FALSE;
}

/* an unprivileged helper cannot leave SCHED_IDLE, so one a view now waits for starts over */
static void filter_jobs_hurry(void)
{
    FilterJob *again;
    FilterJob *job;
    GList *l;

    for (l = g_filter_running.head; l; l = l->next) {
        job = l->data;
        if (!job->idle || job->abandoned || !filter_job_awaited(job))
            continue;
        again = g_new0(FilterJob, 1);
        again->name = g_strdup(job->name);
        again->generation = job->generation;
        again->list = g_bytes_ref(job->list);
        g_queue_push_head(&g_filter_jobs, again);
        job->abandoned = TRUE;
        g_subprocess_force_exit(job->proc);
    }
}

/* start runs the job and adds it to g_filter_running, or finishes it at once */
static void filter_jobs_next(GFunc start)
{
    FilterJob *job;
    GList *next;
    GList *l;

    filter_jobs_hurry();
    for (l = g_filter_jobs.head; l; l = next) {
        next = l->next;
        job = l->data;
        if (!filter_job_awaited(job))
            continue;
        g_queue_delete_link(&g_filter_jobs, l);
        job->start = start;
        start(job, NULL);
    }

    while (g_queue_is_empty(&g_filter_running) && (job = g_queue_pop_head(&g_filter_jobs))) {
        job->start = start;
        start(job, NULL);
    }
}

static char *filter_job_log(FilterJob *job, GBytes *err)
{
    char *last = NULL;
    char **lines;
    char *text;
    guint i;

    if (!g_bytes_get_size(err))
        return NULL;
    text = g_strndup(g_bytes_get_data(err, NULL), g_bytes_get_size(err));
    lines = g_strsplit(text, "\n", -1);
    for (i = 0; lines[i]; i++) {
        if (!*lines[i])
            continue;
        if (job->view)
            g_message("filter of view %u %s: %s", job->view, job->name, lines[i]);
        else
            g_message("filter list %s: %s", job->name, lines[i]);
        g_free(last);
        last = g_strdup(lines[i]);
    }
    g_strfreev(lines);
    g_free(text);
    return last;
}

static void filter_job_complete(FilterJob *job)
{
    GFunc start = job->start;
    gboolean ok;
    GBytes *err;
    char *why;

    if (!g_output_stream_is_closed(job->err))
        g_output_stream_close(job->err, NULL, NULL);
    err = g_memory_output_stream_steal_as_bytes(G_MEMORY_OUTPUT_STREAM(job->err));
    if (job->abandoned)
        why = NULL;
    else if (!job->exited)
        why = g_strdup("the filter compiler could not be run");
    else
        why = filter_job_log(job, err);

    ok = job->exited && job->id && g_subprocess_get_if_exited(job->proc) &&
         !g_subprocess_get_exit_status(job->proc);
    if (!job->abandoned)
        filter_job_finish(job, ok ? job->id : NULL, why ? why : "the filter compiler failed");

    g_free(why);
    g_bytes_unref(err);
    g_queue_remove(&g_filter_running, job);
    filter_job_free(job);
    filter_jobs_next(start);
}

static void filter_job_step(FilterJob *job)
{
    if (!--job->pending)
        filter_job_complete(job);
}

static gboolean filter_id_valid(const char *id)
{
    return strlen(id) == 64 && strspn(id, "0123456789abcdef") == 64;
}

static void filter_job_progress(FilterJob *job, char **fields)
{
    JSCValue *body;
    guint64 total;
    guint64 done;

    if (job->view || job->abandoned ||
        GPOINTER_TO_UINT(g_hash_table_lookup(g_list_gen, job->name)) != job->generation)
        return;

    if (strcmp(fields[1], "compile"))
        return;

    if (!g_ascii_string_to_unsigned(fields[2], 10, 0, G_MAXUINT32, &done, NULL) ||
        !g_ascii_string_to_unsigned(fields[3], 10, 0, G_MAXUINT32, &total, NULL))
        return;

    body = kw_channel_object();
    kw_channel_set_string(body, "name", job->name);
    kw_channel_set_string(body, "stage", fields[1]);
    kw_channel_set_number(body, "done", done);
    kw_channel_set_number(body, "total", total);
    kw_channel_event("filter.progress", body, NULL);
    g_object_unref(body);
}

static void filter_job_line(FilterJob *job, const char *line)
{
    char **fields = g_strsplit(line, " ", 4);
    guint n = g_strv_length(fields);

    if (n == 2 && !strcmp(fields[0], "id") && filter_id_valid(fields[1])) {
        g_free(job->id);
        job->id = g_strdup(fields[1]);
    } else if (n == 4 && !strcmp(fields[0], "progress")) {
        filter_job_progress(job, fields);
    }
    g_strfreev(fields);
}

static void filter_job_read(GObject *source, GAsyncResult *res, gpointer data)
{
    FilterJob *job = data;
    char *line;

    line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(source), res, NULL,
                                                      NULL);
    if (!line) {
        filter_job_step(job);
        return;
    }
    filter_job_line(job, line);
    g_free(line);
    g_data_input_stream_read_line_async(job->out, G_PRIORITY_DEFAULT, NULL, filter_job_read,
                                        job);
}

static void filter_job_spliced(GObject *source, GAsyncResult *res, gpointer data)
{
    g_output_stream_splice_finish(G_OUTPUT_STREAM(source), res, NULL);
    filter_job_step(data);
}

static void filter_job_exited(GObject *source, GAsyncResult *res, gpointer data)
{
    FilterJob *job = data;

    job->exited = g_subprocess_wait_finish(G_SUBPROCESS(source), res, NULL);
    filter_job_step(job);
}

static void filter_job_start(gpointer data, gpointer unused)
{
    GOutputStreamSpliceFlags close = G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE |
                                     G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET;
    GSubprocessFlags flags = G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                             G_SUBPROCESS_FLAGS_STDERR_PIPE;
    GError *error = NULL;
    FilterJob *job = data;

    (void)unused;
    job->idle = !filter_job_awaited(job);
    if (job->idle)
        job->proc = g_subprocess_new(flags, &error, KW_FILTER_HELPER, "--idle", g_filter_dir, NULL);
    else
        job->proc = g_subprocess_new(flags, &error, KW_FILTER_HELPER, g_filter_dir, NULL);
    if (!job->proc) {
        filter_job_finish(job, NULL, error->message);
        g_clear_error(&error);
        filter_job_free(job);
        return;
    }

    g_queue_push_tail(&g_filter_running, job);
    job->in = g_memory_input_stream_new_from_bytes(job->list);
    job->out = g_data_input_stream_new(g_subprocess_get_stdout_pipe(job->proc));
    job->err = g_memory_output_stream_new_resizable();
    job->pending = 4;
    g_output_stream_splice_async(g_subprocess_get_stdin_pipe(job->proc), job->in, close,
                                 G_PRIORITY_DEFAULT, NULL, filter_job_spliced, job);
    g_output_stream_splice_async(job->err, g_subprocess_get_stderr_pipe(job->proc), close,
                                 G_PRIORITY_DEFAULT, NULL, filter_job_spliced, job);
    g_data_input_stream_read_line_async(job->out, G_PRIORITY_DEFAULT, NULL, filter_job_read,
                                        job);
    g_subprocess_wait_async(job->proc, NULL, filter_job_exited, job);
}

static void filter_job_queue(KWView *v, const char *name, guint generation, GBytes *list)
{
    FilterJob *job = g_new0(FilterJob, 1);

    job->view = v ? v->view : 0;
    job->name = g_strdup(name);
    job->generation = generation;
    job->list = list;
    g_queue_push_tail(&g_filter_jobs, job);
    filter_jobs_next(filter_job_start);
}

static void view_user_agent_set(KWView *v, const char *user_agent)
{
    if (!user_agent || !*user_agent)
        return;
    if (!ua_is_valid(user_agent)) {
        g_warning("view %s: rejecting invalid user agent, keeping current: \"%s\"",
            v->profile, user_agent);
        return;
    }
    webkit_settings_set_user_agent(v->settings, user_agent);
}

/* the compositor names no output a surface is on, so its only screen stands in */
static double view_px_per_mm(WPEView *view)
{
    WPEScreen *screen = wpe_view_get_screen(view);
    int width_mm;

    if (!screen && wpe_display_get_n_screens(g_display) > 0)
        screen = wpe_display_get_screen(g_display, 0);
    width_mm = screen ? wpe_screen_get_physical_width(screen) : 0;
    if (width_mm <= 0)
        return 0.0;
    return (double)wpe_screen_get_width(screen) / width_mm;
}

static gboolean swipe_begin(KWView *v, WPEView *view, WPEEvent *event)
{
    double px_per_mm = view_px_per_mm(view);
    double zone;
    double x;
    double y;

    if (px_per_mm <= 0.0 || !wpe_event_get_position(event, &x, &y))
        return FALSE;

    zone = KW_EDGE_ZONE_MM * px_per_mm;
    if (x > zone && x < wpe_view_get_width(view) - zone)
        return FALSE;

    v->swipe = TRUE;
    v->swipe_sequence = wpe_event_touch_get_sequence_id(event);
    v->swipe_from_left = x <= zone;
    v->swipe_start_x = x;
    v->swipe_start_y = y;
    v->swipe_px_per_mm = px_per_mm;
    return TRUE;
}

/* pages turn back from the edge where the language starts, as in a book */
static void swipe_end(KWView *v, WPEEvent *event)
{
    double inward;
    double x;
    double y;

    if (!wpe_event_get_position(event, &x, &y))
        return;

    inward = v->swipe_from_left ? x - v->swipe_start_x : v->swipe_start_x - x;
    if (inward < KW_SWIPE_TRAVEL_MM * v->swipe_px_per_mm ||
        ABS(y - v->swipe_start_y) > inward * KW_SWIPE_MAX_SLOPE)
        return;

    if (v->swipe_from_left != g_right_to_left) {
        if (webkit_web_view_can_go_back(v->web_view))
            webkit_web_view_go_back(v->web_view);
    } else if (webkit_web_view_can_go_forward(v->web_view)) {
        webkit_web_view_go_forward(v->web_view);
    }
}

/* the stock keymap gives KEY_PLAYPAUSE the keysym of KEY_PLAY */
static gboolean key_play_pause_rewrite(WPEView *view, WPEEvent *event)
{
    guint keycode = wpe_event_keyboard_get_keycode(event);
    WPEEvent *replacement;

    if (keycode != KEY_PLAYPAUSE + KW_XKB_EVDEV_OFFSET ||
        wpe_event_keyboard_get_keyval(event) != WPE_KEY_AudioPlay)
        return FALSE;

    replacement = wpe_event_keyboard_new(wpe_event_get_event_type(event), view,
                                         wpe_event_get_input_source(event),
                                         wpe_event_get_time(event),
                                         wpe_event_get_modifiers(event), keycode,
                                         XKB_KEY_XF86MediaPlayPause);
    wpe_view_event(view, replacement);
    wpe_event_unref(replacement);
    return TRUE;
}

/* runs before WebKit's own handler, so the page never sees a touch it returns TRUE for */
static gboolean on_view_event(WPEView *view, WPEEvent *event, gpointer user_data)
{
    WPEEventType type = wpe_event_get_event_type(event);
    KWView *v = user_data;
    gboolean ours;

    switch (type) {
    case WPE_EVENT_TOUCH_DOWN:
        ours = v->touches == 0 && swipe_begin(v, view, event);
        v->touches++;
        return ours;
    case WPE_EVENT_TOUCH_MOVE:
        return v->swipe && wpe_event_touch_get_sequence_id(event) == v->swipe_sequence;
    case WPE_EVENT_TOUCH_UP:
    case WPE_EVENT_TOUCH_CANCEL:
        /* wl_touch.cancel ends every touch point at once */
        if (type == WPE_EVENT_TOUCH_CANCEL)
            v->touches = 0;
        else if (v->touches > 0)
            v->touches--;
        if (!v->swipe || wpe_event_touch_get_sequence_id(event) != v->swipe_sequence)
            return FALSE;
        v->swipe = FALSE;
        if (type == WPE_EVENT_TOUCH_UP)
            swipe_end(v, event);
        return TRUE;
    case WPE_EVENT_KEYBOARD_KEY_DOWN:
    case WPE_EVENT_KEYBOARD_KEY_UP:
        return key_play_pause_rewrite(view, event);
    default:
        return FALSE;
    }
}

static void view_zoom_update(KWView *v)
{
    WPEView *view = webkit_web_view_get_wpe_view(v->web_view);
    double zoom = 1.0;
    int height;
    int width;

    width = view ? wpe_view_get_width(view) : 0;
    height = view ? wpe_view_get_height(view) : 0;
    if (v->viewport_width && v->viewport_height && width > 0 && height > 0)
        zoom = MIN((double)width / v->viewport_width, (double)height / v->viewport_height);
    webkit_web_view_set_zoom_level(v->web_view, zoom);
}

static void on_view_resized(WPEView *view, gpointer user_data)
{
    (void)view;
    view_zoom_update(user_data);
}

static void setup_each(KWView *v, JSCValue *setup, const char *key,
    void (*each)(KWView *v, JSCValue *entry, GPtrArray *bodies), GPtrArray *bodies)
{
    JSCValue *array = kw_value_member(setup, key);
    guint n = kw_value_length(array);
    JSCValue *entry;
    guint i;

    for (i = 0; i < n; i++) {
        entry = jsc_value_object_get_property_at_index(array, i);
        each(v, entry, bodies);
        g_object_unref(entry);
    }
    g_clear_object(&array);
}

static void view_viewport_set(KWView *v, JSCValue *setup)
{
    guint64 height;
    guint64 width;

    kw_value_uint(setup, "viewportWidth", G_MAXUINT, &width);
    kw_value_uint(setup, "viewportHeight", G_MAXUINT, &height);
    v->viewport_width = (guint)width;
    v->viewport_height = (guint)height;
    view_zoom_update(v);
}

static void view_software_decoding_set(KWView *v, JSCValue *setup)
{
    gboolean allowed;

    kw_value_boolean(setup, "softwareVideoDecoding", &allowed);
    webkit_settings_set_media_content_types_requiring_hardware_support(v->settings,
        allowed ? NULL : KW_HARDWARE_VIDEO_TYPES);
}

static void view_script_add(KWView *v, JSCValue *entry, GPtrArray *bodies)
{
    GBytes *source = kw_value_body(entry, "source", bodies);
    WebKitUserContentInjectedFrames frames;
    WebKitUserScript *script;
    gboolean all_frames;
    char *text;

    if (!source) {
        view_config_fail(v, "a document start script has no source");
        return;
    }
    kw_value_boolean(entry, "allFrames", &all_frames);
    frames = all_frames ? WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES :
                          WEBKIT_USER_CONTENT_INJECT_TOP_FRAME;
    text = kw_body_text(source);
    script = webkit_user_script_new(text, frames, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
                                    NULL, NULL);
    webkit_user_content_manager_add_script(v->ucm, script);
    webkit_user_script_unref(script);
    g_free(text);
}

static void view_content_filter_add(KWView *v, JSCValue *entry, GPtrArray *bodies)
{
    GBytes *list = kw_value_body(entry, "rules", bodies);
    guint generation;
    char *name;
    char *what;

    kw_value_string(entry, "name", &name);
    if (!id_valid(name) || !list) {
        what = g_strdup_printf("content filter %s: invalid name or no rules", name ? name : "");
        view_config_fail(v, what);
        g_free(what);
        g_free(name);
        return;
    }

    generation = GPOINTER_TO_UINT(g_hash_table_lookup(v->filter_gen, name)) + 1;
    g_hash_table_replace(v->filter_gen, g_strdup(name), GUINT_TO_POINTER(generation));
    v->pending++;
    filter_job_queue(v, name, generation, g_bytes_ref(list));
    g_free(name);
}

static void view_content_filter_list_add(KWView *v, JSCValue *entry, GPtrArray *bodies)
{
    const char *id;
    char *name;
    char *key;

    (void)bodies;
    name = jsc_value_is_string(entry) ? jsc_value_to_string(entry) : NULL;
    if (!id_valid(name)) {
        g_warning("view %s: ignoring content filter list with invalid name", v->profile);
        g_free(name);
        return;
    }
    g_hash_table_add(v->filter_lists, g_strdup(name));

    id = g_hash_table_lookup(g_lists, name);
    if (!id) {
        if (g_hash_table_add(v->lists_waiting, g_strdup(name)))
            v->pending++;
        filter_jobs_next(filter_job_start);
        g_free(name);
        return;
    }
    key = g_strconcat("list:", name, NULL);
    view_filter_load(v, key, id, 0, TRUE);
    g_free(key);
    g_free(name);
}

/* the checks soup_message_headers_append() answers with a critical warning */
static gboolean header_valid(const char *name, const char *value)
{
    return name && value && *name && !strpbrk(name, " \t\r\n:") && !strpbrk(value, "\r\n");
}

static void view_load_header_add(KWView *v, JSCValue *entry, GPtrArray *bodies)
{
    char *value;
    char *name;

    (void)bodies;
    kw_value_string(entry, "name", &name);
    kw_value_string(entry, "value", &value);
    if (!header_valid(name, value)) {
        g_warning("view %s: ignoring invalid load header", v->profile);
        g_free(name);
        g_free(value);
        return;
    }
    g_ptr_array_add(v->load_headers, name);
    g_ptr_array_add(v->load_headers, value);
}

static void resource_request_fail(gpointer data)
{
    WebKitURISchemeRequest *request = data;
    GError *error;

    error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no resource from Kodi");
    webkit_uri_scheme_request_finish_error(request, error);
    g_error_free(error);
    g_object_unref(request);
}

static KWView *view_of_web_view(WebKitWebView *web_view)
{
    GHashTableIter it;
    gpointer value;
    KWView *v;

    g_hash_table_iter_init(&it, g_views);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        v = value;
        if (v->web_view == web_view)
            return v;
    }
    return NULL;
}

static gboolean view_owns_scheme(KWView *v, const char *scheme)
{
    guint i;

    for (i = 0; i < v->owned_schemes->len; i++)
        if (!g_ascii_strcasecmp(v->owned_schemes->pdata[i], scheme))
            return TRUE;
    return FALSE;
}

/* the engine asks the context, shared by every view, so the view's owner is looked up here */
static void on_scheme_request(WebKitURISchemeRequest *request, gpointer user_data)
{
    WebKitWebView *web_view = webkit_uri_scheme_request_get_web_view(request);
    const char *scheme = webkit_uri_scheme_request_get_scheme(request);
    KWView *v = view_of_web_view(web_view);
    JSCValue *body;
    gint64 *id;

    (void)user_data;
    if (!v || !v->binding || !view_owns_scheme(v, scheme)) {
        resource_request_fail(g_object_ref(request));
        return;
    }
    body = kw_channel_view_object(v->view);
    kw_channel_set_string(body, "url", webkit_uri_scheme_request_get_uri(request));
    id = g_new(gint64, 1);
    *id = (gint64)kw_channel_request("channel.resource", body, NULL);
    g_hash_table_insert(v->resource_requests, id, g_object_ref(request));
    g_object_unref(body);
}

/* RFC 3986 section 3.1 */
static gboolean scheme_valid(const char *scheme)
{
    const char *p;

    if (!scheme || !g_ascii_isalpha(*scheme))
        return FALSE;
    for (p = scheme; *p; p++)
        if (!g_ascii_isalnum(*p) && *p != '+' && *p != '-' && *p != '.')
            return FALSE;
    return TRUE;
}

static void view_owned_scheme_add(KWView *v, JSCValue *entry, GPtrArray *bodies)
{
    char *scheme;
    char *lower;

    (void)bodies;
    scheme = jsc_value_is_string(entry) ? jsc_value_to_string(entry) : NULL;
    if (!scheme_valid(scheme)) {
        g_warning("view %s: ignoring an owned scheme that is no URI scheme", v->profile);
        g_free(scheme);
        return;
    }
    lower = g_ascii_strdown(scheme, -1);
    g_free(scheme);
    /* a scheme stays registered: WebKit offers no way to unregister one */
    if (!g_hash_table_contains(g_schemes, lower)) {
        webkit_web_context_register_uri_scheme(webkit_web_context_get_default(), lower,
                                               on_scheme_request, NULL, NULL);
        /* Kodi serves it, and a page served over https may embed its frames */
        webkit_security_manager_register_uri_scheme_as_secure(
            webkit_web_context_get_security_manager(webkit_web_context_get_default()), lower);
        g_hash_table_add(g_schemes, g_strdup(lower));
    }
    g_ptr_array_add(v->owned_schemes, lower);
}

static void view_setup_apply(KWView *v, JSCValue *setup, GPtrArray *bodies)
{
    gboolean encrypted_media;
    gboolean transparent;
    char *user_agent;

    kw_value_boolean(setup, "transparent", &transparent);
    if (transparent)
        webkit_web_view_set_background_color(v->web_view, &g_transparent);
    if (!kw_value_boolean(setup, "encryptedMedia", &encrypted_media))
        encrypted_media = TRUE;
    webkit_settings_set_enable_encrypted_media(v->settings, encrypted_media);

    kw_value_string(setup, "userAgent", &user_agent);
    view_user_agent_set(v, user_agent);
    g_free(user_agent);
    kw_value_string(setup, "pageRequestPrompt", &v->page_request_prompt);
    if (v->page_request_prompt && !*v->page_request_prompt)
        g_clear_pointer(&v->page_request_prompt, g_free);
    kw_value_boolean(setup, "documentRequests", &v->ask_documents);
    view_viewport_set(v, setup);
    view_software_decoding_set(v, setup);
    setup_each(v, setup, "loadHeaders", view_load_header_add, bodies);
    setup_each(v, setup, "documentStartScripts", view_script_add, bodies);
    setup_each(v, setup, "contentFilters", view_content_filter_add, bodies);
    setup_each(v, setup, "contentFilterLists", view_content_filter_list_add, bodies);
    setup_each(v, setup, "ownedSchemes", view_owned_scheme_add, bodies);
}

static void view_url_load(KWView *v, const char *url)
{
    v->exit_sent = FALSE;
    if (v->config_failed) {
        view_error(v, "configFailed", "the view's configuration could not be applied");
        return;
    }
    if (v->pending) {
        g_free(v->pending_url);
        v->pending_url = g_strdup(url);
        return;
    }
    view_request_load(v, url);
}

static void view_active_set(KWView *v, gboolean active)
{
    gboolean shown = active && !v->active;

    v->active = active;
    if (shown)
        view_retry(v);
    /*
     * An inactive view keeps its page alive (media keeps playing, scripts
     * keep running) with no action needed: WebKit only paints on content
     * change, so the "must still commit a changed frame" invariant holds by
     * default. WPE 2.54.0 exposes no public per-view render-throttle on the
     * WebKitWebView / WPEView, so no explicit frequency change is made here.
     */
}

/* ------------------------------------------------------------------ */
/* View lifecycle                                                      */
/* ------------------------------------------------------------------ */

static void view_free(gpointer data)
{
    KWView *v = data;

    if (v->binding)
        kodi_bridge_view_v1_destroy(v->binding);
    g_hash_table_destroy(v->page_requests);
    g_hash_table_destroy(v->document_requests);
    g_hash_table_destroy(v->resource_requests);
    g_ptr_array_unref(v->owned_schemes);
    g_free(v->page_request_prompt);
    if (v->web_view) {
        g_signal_handlers_disconnect_by_data(webkit_web_view_get_wpe_view(v->web_view), v);
        g_signal_handlers_disconnect_by_data(
            webkit_web_view_get_back_forward_list(v->web_view), v);
        g_signal_handlers_disconnect_by_data(v->web_view, v);
    }
    g_clear_object(&v->web_view);
    g_clear_object(&v->session);
    g_clear_object(&v->settings);
    if (v->ucm)
        g_signal_handlers_disconnect_by_data(v->ucm, v);
    g_clear_object(&v->ucm);
    if (v->cancellable)
        g_object_unref(v->cancellable);
    g_hash_table_destroy(v->filters);
    g_hash_table_destroy(v->filter_gen);
    g_hash_table_destroy(v->filter_lists);
    g_hash_table_destroy(v->lists_waiting);
    g_hash_table_destroy(v->media_frames);
    g_ptr_array_unref(v->load_headers);
    g_free(v->last_favicon_hash);
    g_free(v->current_url);
    g_free(v->pending_url);
    g_free(v->failed_uri);
    g_free(v->retry_uri);
    g_free(v->message_secret);
    g_free(v->handed_url);
    g_free(v->profile);
    g_free(v);
}

static gboolean session_property_exists(const char *name)
{
    GObjectClass *klass;
    gboolean found;

    klass = g_type_class_ref(WEBKIT_TYPE_NETWORK_SESSION);
    found = g_object_class_find_property(klass, name) != NULL;
    g_type_class_unref(klass);
    return found;
}

static void kw_choose_disk_cache(void)
{
    if (g_strcmp0(g_getenv("KODI_WEBVIEW_DISK_CACHE"), "0"))
        return;
    if (!session_property_exists("disk-cache-enabled")) {
        g_warning("the engine cannot keep HTTP resources in memory only, caching them on disk");
        return;
    }
    g_disk_cache = FALSE;
    g_message("HTTP resources are cached in memory only");
}

static void session_property_set_string(const char **names, GValue *values, guint *n,
    const char *name, const char *value)
{
    names[*n] = name;
    g_value_init(&values[*n], G_TYPE_STRING);
    g_value_set_string(&values[*n], value);
    (*n)++;
}

static void session_property_set_boolean(const char **names, GValue *values, guint *n,
    const char *name, gboolean value)
{
    names[*n] = name;
    g_value_init(&values[*n], G_TYPE_BOOLEAN);
    g_value_set_boolean(&values[*n], value);
    (*n)++;
}

/* A data_dir of NULL makes the session ephemeral. */
static WebKitNetworkSession *session_create(const char *data_dir, const char *cache_dir,
    const char *uplink, char **why)
{
    GValue values[KW_SESSION_PROPERTIES_MAX] = { G_VALUE_INIT };
    const char *names[KW_SESSION_PROPERTIES_MAX];
    WebKitNetworkSession *session;
    guint n = 0;
    guint i;

    if (uplink && *uplink && !session_property_exists("uplink")) {
        *why = g_strdup_printf("the engine cannot bind connections to uplink '%s'", uplink);
        return NULL;
    }

    if (!data_dir) {
        session_property_set_boolean(names, values, &n, "is-ephemeral", TRUE);
    } else {
        session_property_set_string(names, values, &n, "data-directory", data_dir);
        session_property_set_string(names, values, &n, "cache-directory", cache_dir);
        if (!g_disk_cache)
            session_property_set_boolean(names, values, &n, "disk-cache-enabled", FALSE);
    }
    if (uplink && *uplink) {
        g_message("network session bound to uplink '%s'", uplink);
        session_property_set_string(names, values, &n, "uplink", uplink);
    }

    session = WEBKIT_NETWORK_SESSION(g_object_new_with_properties(WEBKIT_TYPE_NETWORK_SESSION,
                                                                  n, names, values));
    for (i = 0; i < n; i++)
        g_value_unset(&values[i]);
    return session;
}

static char *profile_data_dir(const char *profile)
{
    return g_build_filename(g_get_user_data_dir(), "kodi-webview", profile, NULL);
}

static char *profile_cache_dir(const char *profile)
{
    return g_build_filename(g_get_user_cache_dir(), "kodi-webview", profile, NULL);
}

static void tree_remove(GFile *file)
{
    GFileEnumerator *children = NULL;
    GError *error = NULL;
    GFile *child;

    if (g_file_query_file_type(file, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL) ==
        G_FILE_TYPE_DIRECTORY)
        children = g_file_enumerate_children(file, G_FILE_ATTRIBUTE_STANDARD_NAME,
                                             G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
    while (children && g_file_enumerator_iterate(children, NULL, &child, NULL, NULL) && child)
        tree_remove(child);
    g_clear_object(&children);

    if (!g_file_delete(file, NULL, &error) &&
        !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        g_warning("cannot remove %s: %s", g_file_peek_path(file), error->message);
    g_clear_error(&error);
}

static void profile_storage_remove(const char *profile)
{
    char *dirs[] = { profile_data_dir(profile), profile_cache_dir(profile) };
    GFile *dir;
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(dirs); i++) {
        dir = g_file_new_for_path(dirs[i]);
        if (g_file_query_exists(dir, NULL)) {
            g_message("profile %s: removing %s", profile, dirs[i]);
            tree_remove(dir);
        }
        g_object_unref(dir);
        g_free(dirs[i]);
    }
}

static WebKitNetworkSession *profile_session_create(const char *profile, const char *uplink,
    char **why)
{
    WebKitNetworkSession *session = NULL;
    WebKitCookieManager *cm;
    char *cache_dir;
    char *data_dir;
    char *cookies;

    if (!strcmp(profile, KW_PROFILE_EPHEMERAL))
        return session_create(NULL, NULL, uplink, why);

    data_dir = profile_data_dir(profile);
    cache_dir = profile_cache_dir(profile);
    cookies = g_build_filename(data_dir, "cookies.db", NULL);

    if (g_mkdir_with_parents(data_dir, 0700) || g_mkdir_with_parents(cache_dir, 0700))
        *why = g_strdup_printf("cannot create profile storage under %s: %s", data_dir,
                               g_strerror(errno));
    else
        session = session_create(data_dir, cache_dir, uplink, why);

    if (session) {
        cm = webkit_network_session_get_cookie_manager(session);
        webkit_cookie_manager_set_persistent_storage(cm, cookies,
                                                     WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
    }

    g_free(data_dir);
    g_free(cache_dir);
    g_free(cookies);
    return session;
}

static void profile_session_free(gpointer data)
{
    KWSession *s = data;

    g_object_unref(s->session);
    g_free(s->uplink);
    g_free(s);
}

/* the views of a profile share its session, which keeps the uplink the first of them named */
static WebKitNetworkSession *profile_session_acquire(const char *profile, const char *uplink,
    char **why)
{
    KWSession *s = g_hash_table_lookup(g_sessions, profile);
    WebKitWebsiteDataManager *wdm;
    WebKitNetworkSession *session;

    if (s && strcmp(s->uplink, uplink)) {
        *why = g_strdup_printf("profile '%s' is in use with uplink '%s'", profile, s->uplink);
        return NULL;
    }
    if (s) {
        s->views++;
        return g_object_ref(s->session);
    }

    session = profile_session_create(profile, uplink, why);
    if (!session)
        return NULL;
    /* website icons are off by default; the favicon database populates with them */
    wdm = webkit_network_session_get_website_data_manager(session);
    webkit_website_data_manager_set_favicons_enabled(wdm, TRUE);

    s = g_new0(KWSession, 1);
    s->session = session;
    s->uplink = g_strdup(uplink);
    s->views = 1;
    g_hash_table_insert(g_sessions, g_strdup(profile), s);
    return g_object_ref(session);
}

/* TRUE once the profile's last view is gone */
static gboolean profile_session_release(const char *profile)
{
    KWSession *s = g_hash_table_lookup(g_sessions, profile);

    if (!s || --s->views)
        return FALSE;
    g_hash_table_remove(g_sessions, profile);
    return TRUE;
}

static char *secret_new(void)
{
    guint8 bytes[KW_SECRET_BYTES];
    char *hex;
    gsize i;

    if (getrandom(bytes, sizeof(bytes), 0) != (ssize_t)sizeof(bytes)) {
        g_warning("getrandom: %s", g_strerror(errno));
        return NULL;
    }
    hex = g_malloc(sizeof(bytes) * 2 + 1);
    for (i = 0; i < sizeof(bytes); i++)
        g_snprintf(hex + i * 2, 3, "%02x", bytes[i]);
    return hex;
}

static WebKitUserScript *script_load(const KWScript *s, const char *secret)
{
    WebKitUserScript *script;
    GError *error = NULL;
    char *called;
    char *source;
    char *path;

    if (s->takes_secret && !secret)
        return NULL;
    path = g_build_filename(KW_SCRIPT_DIR, s->file, NULL);
    if (!g_file_get_contents(path, &source, NULL, &error)) {
        g_warning("user script %s: %s", path, error->message);
        g_error_free(error);
        g_free(path);
        return NULL;
    }
    if (s->takes_secret) {
        called = g_strdup_printf("%s('%s');\n", source, secret);
        g_free(source);
        source = called;
    }

    if (s->world)
        script = webkit_user_script_new_for_world(source, s->frames,
                                                  WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
                                                  s->world, NULL, NULL);
    else
        script = webkit_user_script_new(source, s->frames,
                                        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
    g_free(source);
    g_free(path);
    return script;
}

static void view_scripts_add(KWView *v)
{
    WebKitUserScript *script;
    gsize i;

    g_signal_connect(v->ucm, "script-message-received::kodi", G_CALLBACK(on_kodi_message), v);
    g_signal_connect(v->ucm, "script-message-received::kodimedia",
                     G_CALLBACK(on_media_message), v);
    webkit_user_content_manager_register_script_message_handler(v->ucm, "kodi", NULL);
    webkit_user_content_manager_register_script_message_handler(v->ucm, "kodimedia",
                                                                KW_MEDIA_WORLD);

    for (i = 0; i < G_N_ELEMENTS(kw_scripts); i++) {
        script = script_load(&kw_scripts[i], v->message_secret);
        if (!script)
            continue;
        webkit_user_content_manager_add_script(v->ucm, script);
        webkit_user_script_unref(script);
    }
}

static KWView *view_new(guint view, const char *profile)
{
    KWView *v = g_new0(KWView, 1);

    v->view = view;
    v->profile = g_strdup(profile);
    v->active = TRUE;
    v->filters = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    v->filter_gen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    v->filter_lists = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    v->lists_waiting = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    v->media_frames = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    v->load_headers = g_ptr_array_new_with_free_func(g_free);
    v->page_requests = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
                                             page_request_close);
    v->document_requests = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
                                                 document_request_free);
    v->owned_schemes = g_ptr_array_new_with_free_func(g_free);
    v->resource_requests = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
                                                 resource_request_fail);
    v->cancellable = g_cancellable_new();
    v->message_secret = secret_new();
    return v;
}

static void view_web_view_create(KWView *v)
{
    WebKitWebsitePolicies *policies;

    v->ucm = webkit_user_content_manager_new();
    view_scripts_add(v);

    /* No user agent is set: the view uses the engine default unless its setup names one. */
    v->settings = webkit_settings_new_with_settings(
        "enable-spatial-navigation", TRUE,
        "enable-mediasource", TRUE,
        "media-playback-requires-user-gesture", FALSE,
        "enable-encrypted-media", TRUE,
        "media-content-types-requiring-hardware-support", KW_HARDWARE_VIDEO_TYPES,
        NULL);

    policies = webkit_website_policies_new_with_policies("autoplay", WEBKIT_AUTOPLAY_ALLOW, NULL);
    v->web_view = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW,
        "network-session", v->session,
        "settings", v->settings,
        "website-policies", policies,
        "user-content-manager", v->ucm,
        "display", g_display,
        NULL));
    g_object_unref(policies);
}

static struct wl_surface *view_surface(KWView *v)
{
    WPEView *wpe_view = webkit_web_view_get_wpe_view(v->web_view);

    if (!wpe_view || !WPE_IS_VIEW_WAYLAND(wpe_view))
        return NULL;
    return wpe_view_wayland_get_wl_surface(WPE_VIEW_WAYLAND(wpe_view));
}

static void view_signals_connect(KWView *v)
{
    WPEView *wpe_view = webkit_web_view_get_wpe_view(v->web_view);

    g_signal_connect(v->web_view, "notify::uri", G_CALLBACK(on_notify_uri), v);
    g_signal_connect(v->web_view, "notify::title", G_CALLBACK(on_notify_title), v);
    g_signal_connect(v->web_view, "notify::page-icons", G_CALLBACK(on_notify_page_icons), v);
    g_signal_connect(v->web_view, "notify::estimated-load-progress",
        G_CALLBACK(on_notify_progress), v);
    g_signal_connect(v->web_view, "load-changed", G_CALLBACK(on_load_changed), v);
    g_signal_connect(v->web_view, "load-failed", G_CALLBACK(on_load_failed), v);
    g_signal_connect(v->web_view, "load-failed-with-tls-errors",
        G_CALLBACK(on_load_failed_tls), v);
    g_signal_connect(v->web_view, "web-process-terminated",
        G_CALLBACK(on_web_process_terminated), v);
    g_signal_connect(v->web_view, "permission-request",
        G_CALLBACK(on_permission_request), v);
    g_signal_connect(v->web_view, "notify::is-playing-audio",
                     G_CALLBACK(on_notify_playing_audio), v);
    g_signal_connect(v->web_view, "notify::page-id", G_CALLBACK(on_notify_page_id), v);
    g_signal_connect(v->web_view, "close", G_CALLBACK(on_close), v);
    g_signal_connect(v->web_view, "script-dialog", G_CALLBACK(on_script_dialog), v);
    g_signal_connect(v->web_view, "decide-policy", G_CALLBACK(on_decide_policy), v);
    g_signal_connect(webkit_web_view_get_back_forward_list(v->web_view), "changed",
                     G_CALLBACK(on_back_forward_list_changed), v);
    g_signal_connect(wpe_view, "resized", G_CALLBACK(on_view_resized), v);
    g_signal_connect(wpe_view, "event", G_CALLBACK(on_view_event), v);
}

/* Returns NULL with *why set on failure. Does NOT load any URL. */
static KWView *view_create(guint view, const char *profile, const char *uplink, char **why)
{
    struct wl_surface *surface;
    KWView *v;

    *why = NULL;
    if (!id_valid(profile)) {
        *why = g_strdup("invalid profile identifier");
        return NULL;
    }
    if (view_lookup(view)) {
        *why = g_strdup_printf("view %u already exists", view);
        return NULL;
    }

    v = view_new(view, profile);
    v->session = profile_session_acquire(profile, uplink, why);
    if (!v->session) {
        view_free(v);
        return NULL;
    }
    view_web_view_create(v);
    surface = view_surface(v);
    if (surface)
        v->binding = kw_channel_create_view(view, surface);
    if (!v->binding) {
        *why = g_strdup("could not obtain the view's wl_surface from WPE");
        profile_session_release(profile);
        view_free(v);
        return NULL;
    }
    view_signals_connect(v);
    g_hash_table_insert(g_views, GUINT_TO_POINTER(view), v);
    return v;
}

static void view_unavailable(guint view, const char *reason)
{
    JSCValue *body = kw_channel_view_object(view);

    g_warning("view %u unavailable: %s", view, reason);
    kw_channel_set_string(body, "reason", reason);
    kw_channel_event("view.unavailable", body, NULL);
    g_object_unref(body);
}

/* No URL is loaded: navigation.load follows view.created. */
static void view_open(guint view, const char *profile, JSCValue *setup, GPtrArray *bodies)
{
    char *uplink;
    char *why;
    KWView *v;

    kw_value_string(setup, "uplink", &uplink);
    v = view_create(view, profile, uplink ? uplink : "", &why);
    g_free(uplink);
    if (!v) {
        view_unavailable(view, why);
        g_free(why);
        return;
    }
    view_event(v, "view.created");
    view_video_send(v);
    view_setup_apply(v, setup, bodies);
}

static void open_free(gpointer data)
{
    KWOpen *o = data;

    g_clear_object(&o->setup);
    g_ptr_array_unref(o->bodies);
    g_free(o);
}

static void clear_free(gpointer data)
{
    KWClear *c = data;

    g_queue_clear_full(&c->opens, open_free);
    g_clear_object(&c->session);
    g_free(c->profile);
    g_free(c);
}

static void profile_cleared_send(const char *profile)
{
    JSCValue *body = kw_channel_object();

    kw_channel_set_string(body, "profile", profile);
    kw_channel_event("profile.cleared", body, NULL);
    g_object_unref(body);
}

static void profile_clear_finish(KWClear *c)
{
    char *profile = g_steal_pointer(&c->profile);
    GQueue opens = c->opens;
    KWOpen *o;

    g_queue_init(&c->opens);
    g_clear_object(&c->session);
    profile_storage_remove(profile);
    g_message("profile %s: storage cleared", profile);
    profile_cleared_send(profile);

    g_hash_table_remove(g_clearing, profile);
    while ((o = g_queue_pop_head(&opens))) {
        view_open(o->view, profile, o->setup, o->bodies);
        open_free(o);
    }
    g_free(profile);
}

static void on_profile_data_cleared(GObject *source, GAsyncResult *res, gpointer data)
{
    GError *error = NULL;
    KWClear *c = data;

    if (!webkit_website_data_manager_clear_finish(WEBKIT_WEBSITE_DATA_MANAGER(source), res,
                                                  &error)) {
        g_warning("profile %s: %s", c->profile, error ? error->message : "clearing failed");
        g_clear_error(&error);
    }
    profile_clear_finish(c);
}

/* WebKit keeps the session of a closed view with the web process it caches; clearing ends both. */
static void profile_clear_start(KWClear *c, WebKitNetworkSession *session)
{
    if (!session) {
        profile_clear_finish(c);
        return;
    }
    c->session = g_object_ref(session);
    webkit_website_data_manager_clear(webkit_network_session_get_website_data_manager(session),
                                      WEBKIT_WEBSITE_DATA_ALL, 0, NULL, on_profile_data_cleared,
                                      c);
}

/* Kodi learns of the end from view.closed, after the binding of the surface ends. */
static void view_destroy(KWView *v, gboolean send_protocol_destroy)
{
    WebKitNetworkSession *session = NULL;
    gboolean last;
    KWClear *c;

    if (v->cancellable)
        g_cancellable_cancel(v->cancellable);

    if (send_protocol_destroy && v->binding) {
        kodi_bridge_view_v1_destroy(v->binding);
        v->binding = NULL;
        view_event(v, "view.closed");
    }

    c = g_hash_table_lookup(g_clearing, v->profile);
    last = profile_session_release(v->profile);
    if (c && last)
        session = g_object_ref(v->session);
    g_hash_table_remove(g_views, GUINT_TO_POINTER(v->view));  /* value-destroy frees the rest */
    if (session) {
        profile_clear_start(c, session);
        g_object_unref(session);
    }
}

/* ------------------------------------------------------------------ */
/* Channel operations (Kodi -> client)                                 */
/* ------------------------------------------------------------------ */

static KWView *view_of(JSCValue *body)
{
    guint64 view;
    KWView *v;

    if (!kw_value_uint(body, "view", G_MAXUINT, &view))
        return NULL;
    v = view_lookup((guint)view);
    if (!v)
        g_message("ignoring a message for view %u, which does not exist", (guint)view);
    return v;
}

static char *setup_profile(JSCValue *setup)
{
    char *profile;

    kw_value_string(setup, "storageProfile", &profile);
    if (profile && *profile)
        return profile;
    g_free(profile);
    return g_strdup(KW_PROFILE_EPHEMERAL);
}

static GPtrArray *bodies_copy(GPtrArray *bodies)
{
    GPtrArray *copy = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
    guint i;

    for (i = 0; bodies && i < bodies->len; i++)
        g_ptr_array_add(copy, g_bytes_ref(bodies->pdata[i]));
    return copy;
}

static void op_view_open(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    JSCValue *setup;
    char *profile;
    guint64 view;
    KWClear *c;
    KWOpen *o;

    (void)id;
    if (!kw_value_uint(body, "view", G_MAXUINT, &view) || !view) {
        g_warning("view.open names no view");
        return;
    }
    setup = kw_value_member(body, "setup");
    profile = setup_profile(setup);
    c = g_hash_table_lookup(g_clearing, profile);
    if (c) {
        o = g_new0(KWOpen, 1);
        o->view = (guint)view;
        o->setup = g_steal_pointer(&setup);
        o->bodies = bodies_copy(bodies);
        g_queue_push_tail(&c->opens, o);
    } else {
        view_open((guint)view, profile, setup, bodies);
    }
    g_clear_object(&setup);
    g_free(profile);
}

static void op_view_close(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    KWView *v = view_of(body);

    (void)id;
    (void)bodies;
    if (!v)
        return;
    webkit_web_view_load_uri(v->web_view, "about:blank");  /* unload, stop media */
    view_destroy(v, TRUE);
}

static void op_view_show(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    KWView *v = view_of(body);

    (void)id;
    (void)bodies;
    if (v)
        view_active_set(v, TRUE);
}

static void op_view_hide(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    KWView *v = view_of(body);

    (void)id;
    (void)bodies;
    if (v)
        view_active_set(v, FALSE);
}

static void op_navigation_load(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    KWView *v = view_of(body);
    char *url;

    (void)id;
    (void)bodies;
    if (!v)
        return;
    kw_value_string(body, "url", &url);
    view_url_load(v, url && *url ? url : "about:blank");
    g_free(url);
}

static void op_navigation_back(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    KWView *v = view_of(body);

    (void)id;
    (void)bodies;
    if (v && webkit_web_view_can_go_back(v->web_view))
        webkit_web_view_go_back(v->web_view);
}

static void op_navigation_forward(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    KWView *v = view_of(body);

    (void)id;
    (void)bodies;
    if (v && webkit_web_view_can_go_forward(v->web_view))
        webkit_web_view_go_forward(v->web_view);
}

static void op_navigation_reload(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    KWView *v = view_of(body);

    (void)id;
    (void)bodies;
    if (v)
        webkit_web_view_reload(v->web_view);
}

static void op_navigation_stop(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    KWView *v = view_of(body);

    (void)id;
    (void)bodies;
    if (v)
        webkit_web_view_stop_loading(v->web_view);
}

static void op_channel_script(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    GBytes *script = kw_value_body(body, "script", bodies);
    KWView *v = view_of(body);
    char *text;

    (void)id;
    if (!v || !script)
        return;
    text = kw_body_text(script);
    webkit_web_view_evaluate_javascript(v->web_view, text, -1, NULL, NULL, v->cancellable, NULL,
                                        NULL);
    g_free(text);
}

static void op_channel_page(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    GBytes *answer = kw_value_body(body, "answer", bodies);
    WebKitScriptDialog *dialog;
    KWView *v = view_of(body);
    gint64 key = (gint64)id;
    char *text;

    if (!v)
        return;
    dialog = g_hash_table_lookup(v->page_requests, &key);
    if (!dialog) {
        g_message("view %u: ignoring the answer to page request %" G_GUINT64_FORMAT
                  ", which is not pending", v->view, id);
        return;
    }
    /* an answer Kodi could not write comes without its content */
    if (answer) {
        text = kw_body_text(answer);
        webkit_script_dialog_prompt_set_text(dialog, text);
        g_free(text);
    }
    g_hash_table_remove(v->page_requests, &key);
}

static void document_load_free(KWDocumentLoad *load)
{
    g_clear_pointer(&load->body, g_bytes_unref);
    g_free(load->url);
    g_free(load->mime_type);
    g_free(load->charset);
    g_free(load);
}

static void document_load_step(KWDocumentLoad *load)
{
    const char *charset = load->charset && *load->charset ? load->charset : NULL;
    KWView *v;

    if (--load->pending)
        return;
    v = view_lookup(load->view);
    if (v)
        webkit_web_view_load_bytes(v->web_view, load->body, load->mime_type, charset, load->url);
    document_load_free(load);
}

static void on_document_cookie_added(GObject *source, GAsyncResult *res, gpointer data)
{
    GError *error = NULL;

    if (!webkit_cookie_manager_add_cookie_finish(WEBKIT_COOKIE_MANAGER(source), res, &error)) {
        g_message("a cookie of Kodi's document is not kept: %s", error->message);
        g_clear_error(&error);
    }
    document_load_step(data);
}

static void document_cookies_add(KWView *v, KWDocumentLoad *load, JSCValue *document)
{
    JSCValue *cookies = kw_value_member(document, "setCookies");
    guint n = kw_value_length(cookies);
    WebKitCookieManager *cm;
    SoupCookie *cookie;
    JSCValue *entry;
    GUri *origin;
    char *value;
    guint i;

    origin = g_uri_parse(load->url, SOUP_HTTP_URI_FLAGS, NULL);
    cm = webkit_network_session_get_cookie_manager(v->session);
    for (i = 0; origin && i < n; i++) {
        entry = jsc_value_object_get_property_at_index(cookies, i);
        value = jsc_value_is_string(entry) ? jsc_value_to_string(entry) : NULL;
        cookie = value ? soup_cookie_parse(value, origin) : NULL;
        if (cookie) {
            load->pending++;
            webkit_cookie_manager_add_cookie(cm, cookie, v->cancellable, on_document_cookie_added,
                                             load);
            soup_cookie_free(cookie);
        }
        g_free(value);
        g_object_unref(entry);
    }
    g_clear_pointer(&origin, g_uri_unref);
    g_clear_object(&cookies);
}

static void document_load(KWView *v, JSCValue *document, GPtrArray *bodies)
{
    GBytes *content = kw_value_body(document, "body", bodies);
    KWDocumentLoad *load = g_new0(KWDocumentLoad, 1);

    load->view = v->view;
    kw_value_string(document, "url", &load->url);
    kw_value_string(document, "mimeType", &load->mime_type);
    kw_value_string(document, "charset", &load->charset);
    if (!content || !load->url || !load->mime_type ||
        !webkit_web_view_can_show_mime_type(v->web_view, load->mime_type)) {
        view_error(v, "loadFailed", "Kodi's document has no body, URL or type the engine shows");
        document_load_free(load);
        return;
    }
    load->body = g_bytes_ref(content);
    load->pending = 1;
    document_cookies_add(v, load, document);
    document_load_step(load);
}

static void op_channel_document(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    KWView *v = view_of(body);
    gint64 key = (gint64)id;
    KWDocumentRequest *r;
    JSCValue *document;
    gpointer stolen;

    if (!v)
        return;
    if (!g_hash_table_steal_extended(v->document_requests, &key, &stolen, (gpointer *)&r)) {
        g_message("view %u: ignoring the answer to document request %" G_GUINT64_FORMAT
                  ", which is not pending", v->view, id);
        return;
    }
    g_free(stolen);

    document = kw_value_member(body, "document");
    if (document) {
        g_free(v->handed_url);
        v->handed_url = g_strdup(r->url);
        webkit_policy_decision_ignore(r->decision);
        document_load(v, document, bodies);
    } else {
        webkit_policy_decision_use(r->decision);
    }
    g_clear_object(&document);
    document_request_free(r);
}

static gboolean resource_finish(WebKitURISchemeRequest *request, JSCValue *resource,
    GPtrArray *bodies)
{
    GBytes *content = kw_value_body(resource, "body", bodies);
    WebKitURISchemeResponse *response;
    SoupMessageHeaders *headers;
    char *content_type = NULL;
    GInputStream *stream;
    gboolean no_store;
    char *mime_type;
    char *charset;

    if (!content)
        return FALSE;
    kw_value_string(resource, "mimeType", &mime_type);
    kw_value_string(resource, "charset", &charset);
    kw_value_boolean(resource, "noStore", &no_store);
    if (mime_type && *mime_type && charset && *charset)
        content_type = g_strdup_printf("%s; charset=%s", mime_type, charset);
    else if (mime_type && *mime_type)
        content_type = g_strdup(mime_type);

    stream = g_memory_input_stream_new_from_bytes(content);
    response = webkit_uri_scheme_response_new(stream, (gint64)g_bytes_get_size(content));
    if (content_type)
        webkit_uri_scheme_response_set_content_type(response, content_type);
    if (no_store) {
        headers = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
        soup_message_headers_append(headers, "Cache-Control", "no-store");
        webkit_uri_scheme_response_set_http_headers(response, headers);
    }
    webkit_uri_scheme_request_finish_with_response(request, response);
    g_object_unref(response);
    g_object_unref(stream);
    g_free(content_type);
    g_free(mime_type);
    g_free(charset);
    return TRUE;
}

static void op_channel_resource(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    WebKitURISchemeRequest *request;
    KWView *v = view_of(body);
    gint64 key = (gint64)id;
    JSCValue *resource;
    gpointer stolen;

    if (!v)
        return;
    if (!g_hash_table_steal_extended(v->resource_requests, &key, &stolen, (gpointer *)&request)) {
        g_message("view %u: ignoring the answer to resource request %" G_GUINT64_FORMAT
                  ", which is not pending", v->view, id);
        return;
    }
    g_free(stolen);

    resource = kw_value_member(body, "resource");
    if (resource && resource_finish(request, resource, bodies))
        g_object_unref(request);
    else
        resource_request_fail(request);
    g_clear_object(&resource);
}

static void op_profile_clear(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    char *profile;
    KWClear *c;

    (void)id;
    (void)bodies;
    kw_value_string(body, "profile", &profile);
    if (!id_valid(profile)) {
        g_warning("clear profile: invalid profile identifier");
        g_free(profile);
        return;
    }
    if (g_hash_table_contains(g_clearing, profile)) {
        g_free(profile);
        return;
    }

    c = g_new0(KWClear, 1);
    c->profile = g_strdup(profile);
    g_queue_init(&c->opens);
    g_hash_table_insert(g_clearing, profile, c);
    if (!g_hash_table_contains(g_sessions, c->profile))
        profile_clear_start(c, NULL);
}

static void op_filter_list(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    GBytes *list = kw_value_body(body, "rules", bodies);
    guint generation;
    char *cached;
    char *name;

    (void)id;
    kw_value_string(body, "name", &name);
    if (!id_valid(name) || !list) {
        g_warning("content filter list %s: invalid name or no rules", name ? name : "");
        g_free(name);
        return;
    }

    if (g_hash_table_steal_extended(g_lists_cached, name, NULL, (gpointer *)&cached)) {
        g_hash_table_replace(g_lists, g_strdup(name), cached);
        list_waiters_resolve(name, cached);
        list_report(name, TRUE);
    }

    generation = GPOINTER_TO_UINT(g_hash_table_lookup(g_list_gen, name)) + 1;
    g_hash_table_replace(g_list_gen, g_strdup(name), GUINT_TO_POINTER(generation));
    filter_job_queue(NULL, name, generation, g_bytes_ref(list));
    g_free(name);
}

static void op_filter_remove(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    GHashTableIter it;
    guint generation;
    gpointer value;
    char *name;
    char *key;

    (void)id;
    (void)bodies;
    if (!kw_value_string(body, "name", &name))
        return;
    generation = GPOINTER_TO_UINT(g_hash_table_lookup(g_list_gen, name)) + 1;
    g_hash_table_replace(g_list_gen, g_strdup(name), GUINT_TO_POINTER(generation));
    g_hash_table_remove(g_lists, name);
    g_hash_table_remove(g_lists_cached, name);
    list_waiters_resolve(name, NULL);

    key = g_strconcat("@list/", name, NULL);
    filter_index_set(key, NULL);
    g_free(key);

    key = g_strconcat("list:", name, NULL);
    g_hash_table_iter_init(&it, g_views);
    while (g_hash_table_iter_next(&it, NULL, &value))
        view_filter_replace(value, key, NULL);
    g_free(key);
    g_free(name);
}

static void op_engine_layout_direction(guint64 id, JSCValue *body, GPtrArray *bodies)
{
    (void)id;
    (void)bodies;
    kw_value_boolean(body, "rightToLeft", &g_right_to_left);
}

static const KWOperation kw_operations[] = {
    { KW_CHANNEL_EVENT, "view.open", op_view_open },
    { KW_CHANNEL_EVENT, "view.close", op_view_close },
    { KW_CHANNEL_EVENT, "view.show", op_view_show },
    { KW_CHANNEL_EVENT, "view.hide", op_view_hide },
    { KW_CHANNEL_EVENT, "navigation.load", op_navigation_load },
    { KW_CHANNEL_EVENT, "navigation.back", op_navigation_back },
    { KW_CHANNEL_EVENT, "navigation.forward", op_navigation_forward },
    { KW_CHANNEL_EVENT, "navigation.reload", op_navigation_reload },
    { KW_CHANNEL_EVENT, "navigation.stop", op_navigation_stop },
    { KW_CHANNEL_EVENT, "channel.script", op_channel_script },
    { KW_CHANNEL_REPLY, "channel.page", op_channel_page },
    { KW_CHANNEL_REPLY, "channel.document", op_channel_document },
    { KW_CHANNEL_REPLY, "channel.resource", op_channel_resource },
    { KW_CHANNEL_EVENT, "profile.clear", op_profile_clear },
    { KW_CHANNEL_EVENT, "filter.list", op_filter_list },
    { KW_CHANNEL_EVENT, "filter.remove", op_filter_remove },
    { KW_CHANNEL_EVENT, "engine.layoutDirection", op_engine_layout_direction },
};

/* ------------------------------------------------------------------ */
/* What the engine can do                                              */
/* ------------------------------------------------------------------ */

#define KW_CLEARKEY_PROBE \
    "return navigator.requestMediaKeySystemAccess('org.w3.clearkey', [{videoCapabilities: [" \
    "{contentType: 'video/mp4; codecs=\"avc1.42E01E\"'}, " \
    "{contentType: 'video/webm; codecs=\"vp9\"'}]}]).then(() => true, () => false);"

typedef struct {
    WPEDisplay *display;
    WebKitWebView *web_view;
    gboolean asked;
    gboolean done;
} KWProbe;

/* one per run; a late answer still finds it */
static KWProbe g_probe;

/* The product token and its comment, as WebKit's own user agent carries them. */
static char *engine_product(void)
{
    WebKitSettings *settings = webkit_settings_new();
    const char *user_agent = webkit_settings_get_user_agent(settings);
    const char *start = user_agent ? strstr(user_agent, "AppleWebKit/") : NULL;
    const char *end = start ? strchr(start, ')') : NULL;
    char *product = end ? g_strndup(start, end - start + 1) : NULL;

    g_object_unref(settings);
    return product;
}

static void abilities_report(gboolean encrypted_media, gboolean cdm_from_kodi)
{
    gboolean uplink = session_property_exists("uplink");
    JSCValue *body = kw_channel_object();
    char *product = engine_product();
    char *engine;

    engine = g_strdup_printf("WPE WebKit %u.%u.%u", webkit_get_major_version(),
                             webkit_get_minor_version(), webkit_get_micro_version());
    kw_channel_set_string(body, "engine", engine);
    if (product)
        kw_channel_set_string(body, "product", product);
    kw_channel_set_boolean(body, "encryptedMedia", encrypted_media);
    kw_channel_set_boolean(body, "cdmFromKodi", cdm_from_kodi);
    kw_channel_set_boolean(body, "uplink", uplink);
    kw_channel_set_boolean(body, "audioToKodi", g_audio_to_kodi);
    kw_channel_set_boolean(body, "videoToKodi", g_video_plane);
    kw_channel_set_boolean(body, "contentRules", TRUE);
    kw_channel_event("engine.abilities", body, NULL);
    g_object_unref(body);
    g_message("engine: %s, encrypted media %s, Widevine CDM from Kodi %s, uplinks %s, "
              "audio to Kodi %s, video to Kodi %s", engine,
              encrypted_media ? "yes" : "no", cdm_from_kodi ? "yes" : "no",
              uplink ? "yes" : "no", g_audio_to_kodi ? "yes" : "no",
              g_video_plane ? "yes" : "no");
    g_free(engine);
    g_free(product);
    kw_channel_ready();
}

/* WebKit lists a feature only where it was built with it */
static gboolean engine_has_feature(const char *identifier)
{
    WebKitFeatureList *features = webkit_settings_get_all_features();
    gboolean found = FALSE;
    gsize i;

    for (i = 0; i < webkit_feature_list_get_length(features) && !found; i++)
        found = !g_strcmp0(webkit_feature_get_identifier(webkit_feature_list_get(features, i)),
                           identifier);
    webkit_feature_list_unref(features);
    return found;
}

static gboolean probe_free(gpointer data)
{
    KWProbe *probe = data;

    g_clear_object(&probe->web_view);
    g_clear_object(&probe->display);
    return G_SOURCE_REMOVE;
}

/* the view goes once WebKit has left the call that ended the probe */
static void probe_finish(KWProbe *probe, gboolean cdm_from_kodi)
{
    if (probe->done)
        return;

    probe->done = TRUE;
    g_signal_handlers_disconnect_by_data(probe->web_view, probe);
    g_idle_add(probe_free, probe);
    abilities_report(TRUE, cdm_from_kodi);
}

static void on_probe_answer(GObject *source, GAsyncResult *res, gpointer data)
{
    GError *error = NULL;
    JSCValue *value;

    value = webkit_web_view_call_async_javascript_function_finish(WEBKIT_WEB_VIEW(source), res,
                                                                  &error);
    if (error) {
        g_warning("engine: the key system probe failed: %s", error->message);
        g_error_free(error);
    }
    probe_finish(data, value && jsc_value_is_boolean(value) && jsc_value_to_boolean(value));
    g_clear_object(&value);
}

static void on_probe_load_changed(WebKitWebView *view, WebKitLoadEvent event, gpointer data)
{
    KWProbe *probe = data;

    if (event != WEBKIT_LOAD_FINISHED || probe->asked)
        return;

    probe->asked = TRUE;
    webkit_web_view_call_async_javascript_function(view, KW_CLEARKEY_PROBE, -1, NULL, NULL, NULL,
                                                   NULL, on_probe_answer, probe);
}

static gboolean on_probe_load_failed(WebKitWebView *view, WebKitLoadEvent event,
                                     const char *failing_uri, GError *error, gpointer data)
{
    (void)view;
    (void)event;
    (void)failing_uri;
    g_warning("engine: the key system probe cannot load: %s", error ? error->message : "");
    probe_finish(data, FALSE);
    return TRUE;
}

static gboolean on_probe_permission_request(WebKitWebView *view,
                                            WebKitPermissionRequest *request, gpointer data)
{
    (void)view;
    (void)data;
    return permission_request_answer(request, "key system probe");
}

static void on_probe_terminated(WebKitWebView *view, WebKitWebProcessTerminationReason reason,
                                gpointer data)
{
    (void)view;
    g_warning("engine: the web process of the key system probe ended (%d)", reason);
    probe_finish(data, FALSE);
}

/* on this port only the external CDM, which also loads Kodi's Widevine CDM, offers ClearKey */
static void abilities_find(void)
{
    WebKitNetworkSession *session;
    WebKitSettings *settings;
    KWProbe *probe;

    /* the preference EncryptedMediaAPIEnabled: feature identifiers drop the "Enabled" */
    if (!engine_has_feature("EncryptedMediaAPI")) {
        abilities_report(FALSE, FALSE);
        return;
    }

    probe = &g_probe;
    probe->display = wpe_display_headless_new();
    session = webkit_network_session_new_ephemeral();
    settings = webkit_settings_new_with_settings("enable-encrypted-media", TRUE, NULL);
    probe->web_view = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW,
        "network-session", session,
        "settings", settings,
        "display", probe->display,
        NULL));
    g_object_unref(settings);
    g_object_unref(session);

    g_signal_connect(probe->web_view, "load-changed", G_CALLBACK(on_probe_load_changed), probe);
    g_signal_connect(probe->web_view, "load-failed", G_CALLBACK(on_probe_load_failed), probe);
    g_signal_connect(probe->web_view, "web-process-terminated",
                     G_CALLBACK(on_probe_terminated), probe);
    g_signal_connect(probe->web_view, "permission-request",
                     G_CALLBACK(on_probe_permission_request), probe);
    webkit_web_view_load_html(probe->web_view, "<!DOCTYPE html><html></html>", NULL);
}

/* ------------------------------------------------------------------ */
/* Application                                                         */
/* ------------------------------------------------------------------ */

static void on_display_disconnected(WPEDisplay *display, GError *error, gpointer user_data)
{
    (void)display;
    (void)user_data;
    if (error)
        g_warning("WPE display disconnected: %s", error->message);
    else
        g_warning("WPE display disconnected");
    _exit(1);
}

/* an uplink that comes back, or comes back with other addresses, changes routes */
static void on_network_changed(GNetworkMonitor *monitor, gboolean available, gpointer user_data)
{
    GHashTableIter iter;
    gpointer view;

    (void)monitor;
    (void)user_data;
    if (!available || !g_views)
        return;

    g_hash_table_iter_init(&iter, g_views);
    while (g_hash_table_iter_next(&iter, NULL, &view))
        view_retry(view);
}

static void start_fail(GApplication *application)
{
    g_start_failed = TRUE;
    g_application_quit(application);
}

static void activate(GApplication *application, gpointer user_data)
{
    WPEDisplayWayland *wayland;
    GError *error = NULL;
    (void)user_data;
    g_application_hold(application);

    /* 1. Connect over the inherited Wayland socket (WAYLAND_SOCKET fd). */
    wayland = WPE_DISPLAY_WAYLAND(wpe_display_wayland_new());
    if (!wpe_display_wayland_connect(wayland, NULL, &error)) {
        g_printerr("kodi-webview: cannot connect to Wayland display: %s\n",
            error ? error->message : "unknown error");
        g_clear_error(&error);
        start_fail(application);
        return;
    }
    g_display = WPE_DISPLAY(wayland);
    wpe_display_set_primary(g_display);
    g_signal_connect(g_display, "disconnected", G_CALLBACK(on_display_disconnected), NULL);

    /* 2. Bind kodi_bridge_manager_v1 using our OWN registry + roundtrip on
     * WPE's wl_display, without touching WPE's own global handling. */
    g_wl_display = wpe_display_wayland_get_wl_display(wayland);
    if (!g_wl_display) {
        g_printerr("kodi-webview: WPE returned no wl_display\n");
        start_fail(application);
        return;
    }
    g_views = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, view_free);
    g_sessions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, profile_session_free);
    g_clearing = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, clear_free);
    g_schemes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_signal_connect(g_network_monitor_get_default(), "network-changed",
                     G_CALLBACK(on_network_changed), NULL);
    kw_choose_disk_cache();
    filter_store_open();

    if (!kw_channel_bind(g_wl_display, g_channel, kw_operations, G_N_ELEMENTS(kw_operations))) {
        g_printerr("kodi-webview: compositor does not offer kodi_bridge_manager_v1\n");
        start_fail(application);
        return;
    }
    abilities_find();
}

static gboolean quit_on_signal(gpointer app)
{
    g_application_quit(G_APPLICATION(app));
    return G_SOURCE_REMOVE;
}

/* Above every system audio sink, pulsesink being PRIMARY + 10. */
#define KW_AUDIO_SINK_RANK (GST_RANK_PRIMARY + 100)

static gboolean sink_installed(const char *name)
{
    GstPluginFeature *feature = gst_registry_lookup_feature(gst_registry_get(), name);

    if (!feature)
        return FALSE;
    gst_object_unref(feature);
    return TRUE;
}

static void kw_route_audio_to_kodi(void)
{
    const char *path = g_getenv(KODI_WEB_AUDIO_ENV);
    const char *existing;
    char *rank;

    if (!path || !g_file_test(path, G_FILE_TEST_EXISTS)) {
        g_message("audio: no Kodi audio socket, pages use the system audio sink");
        return;
    }
    if (!sink_installed("kodiaudiosink")) {
        g_message("audio: no kodiaudiosink, pages use the system audio sink");
        return;
    }

    webkit_web_context_add_path_to_sandbox(webkit_web_context_get_default(),
        path, FALSE);

    existing = g_getenv("GST_PLUGIN_FEATURE_RANK");
    if (existing && *existing)
        rank = g_strdup_printf("%s,kodiaudiosink:%d", existing, KW_AUDIO_SINK_RANK);
    else
        rank = g_strdup_printf("kodiaudiosink:%d", KW_AUDIO_SINK_RANK);
    g_setenv("GST_PLUGIN_FEATURE_RANK", rank, TRUE);
    g_free(rank);
    g_audio_to_kodi = TRUE;

    g_message("audio: pages play through Kodi at %s", path);
}

static void kw_route_video_to_kodi(void)
{
    const char *path = g_getenv(KODI_WEB_VIDEO_ENV);

    if (!path || !g_file_test(path, G_FILE_TEST_EXISTS)) {
        g_message("video: no Kodi video socket, pages draw their video");
        return;
    }
    if (!sink_installed("kodivideosink")) {
        g_message("video: no kodivideosink, pages draw their video");
        return;
    }

    webkit_web_context_add_path_to_sandbox(webkit_web_context_get_default(),
        path, FALSE);
    g_setenv("WEBKIT_GST_HOLE_PUNCH_QUIRK", "kodi", TRUE);
    g_video_plane = TRUE;
    g_message("video: pages show their video on Kodi's plane at %s", path);
}

/* The engine binds and loads the CDM named by WPE_WIDEVINE_CDM_PATH. A CDM
 * the vendor supplies is named apart so that inputstreamhelper leaves it be. */
static void kw_offer_widevine(void)
{
    static const char *const names[] = {
        "libwidevinecdm-vendor.so", "libwidevinecdm.so"
    };
    const char *dir = g_getenv("KODI_WEB_CDM_DIR");
    char *path = NULL;
    gsize i;

    if (!dir || g_getenv("WPE_WIDEVINE_CDM_PATH"))
        return;

    for (i = 0; i < G_N_ELEMENTS(names) && !path; i++) {
        path = g_build_filename(dir, names[i], NULL);
        if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
            g_clear_pointer(&path, g_free);
    }
    if (!path) {
        g_message("drm: no Widevine CDM in %s", dir);
        return;
    }
    g_setenv("WPE_WIDEVINE_CDM_PATH", path, TRUE);
    g_message("drm: pages decrypt with %s", path);
    g_free(path);
}

#ifndef KW_WIDEVINE_PRELOAD
#define KW_WIDEVINE_PRELOAD ""
#endif

static void kw_preload_drop(const char *library)
{
    const char *preload = g_getenv("LD_PRELOAD");
    GString *kept;
    char **entries;
    int i;

    if (!preload)
        return;

    entries = g_strsplit_set(preload, " :", -1);
    kept = g_string_new(NULL);
    for (i = 0; entries[i]; i++) {
        if (!*entries[i] || !strcmp(entries[i], library))
            continue;
        if (kept->len)
            g_string_append_c(kept, ':');
        g_string_append(kept, entries[i]);
    }
    if (kept->len)
        g_setenv("LD_PRELOAD", kept->str, TRUE);
    else
        g_unsetenv("LD_PRELOAD");
    g_string_free(kept, TRUE);
    g_strfreev(entries);
}

/* Kodi starts with the library its own CDM loader needs; of our children
 * only the web process loads the CDM, and the engine preloads it there. */
static void kw_preload_for_widevine(void)
{
    if (!*KW_WIDEVINE_PRELOAD)
        return;

    kw_preload_drop(KW_WIDEVINE_PRELOAD);
    if (g_getenv("WPE_WIDEVINE_CDM_PATH"))
        g_setenv("WPE_WIDEVINE_CDM_PRELOAD", KW_WIDEVINE_PRELOAD, FALSE);
}

static void kw_enable_adaptive_streaming(void)
{
    g_setenv("WEBKIT_GST_ENABLE_DASH_SUPPORT", "1", FALSE);
}

/* /var/tmp in the sandbox is a tmpfs, so the download file sits in memory. */
static void kw_disable_media_disk_cache(void)
{
    g_setenv("WPE_SHELL_DISABLE_MEDIA_DISK_CACHE", "1", FALSE);
}

static int kw_inherited_fd(const char *name)
{
    const char *env = g_getenv(name);
    gint64 fd;

    if (!env || !g_ascii_string_to_signed(env, 10, KW_FIRST_INHERITED_FD, G_MAXINT - 1, &fd, NULL))
        return -1;
    if (fcntl((int)fd, F_GETFD) < 0)
        return -1;
    return (int)fd;
}

static gboolean kw_channel_inherit(void)
{
    int fd = kw_inherited_fd("KODI_WEB_CHANNEL");

    if (fd < 0 || fd == g_wayland)
        return FALSE;
    /* the engine's child processes get no channel */
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
        return FALSE;
    g_channel = fd;
    return TRUE;
}

static void kw_close_inherited_fds(void)
{
    int last = MAX(g_channel, g_wayland);
    int fd;

    for (fd = KW_FIRST_INHERITED_FD; fd < last; fd++)
        if (fd != g_channel && fd != g_wayland)
            close(fd);
    g_closefrom(last + 1);
}

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    g_wayland = kw_inherited_fd("WAYLAND_SOCKET");
    if (g_wayland < 0) {
        g_printerr("kodi-webview: WAYLAND_SOCKET names no open descriptor\n");
        return 1;
    }
    if (!kw_channel_inherit()) {
        g_printerr("kodi-webview: KODI_WEB_CHANNEL names no open descriptor of its own\n");
        return 1;
    }
    kw_close_inherited_fds();

    /* Decoder-rank policy must be in place before the engine's media
     * pipeline (and the child processes that run it) start. */
    kw_apply_codec_policy();
    kw_route_audio_to_kodi();
    kw_route_video_to_kodi();
    kw_offer_widevine();
    kw_preload_for_widevine();
    kw_enable_adaptive_streaming();
    kw_disable_media_disk_cache();

    g_app = g_application_new("org.kodi.webview", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(g_app, "activate", G_CALLBACK(activate), NULL);

    g_unix_signal_add(SIGINT, quit_on_signal, g_app);
    g_unix_signal_add(SIGTERM, quit_on_signal, g_app);

    int status = g_application_run(g_app, 0, NULL);

    /* the compositor sends the lists in use at some point during a run */
    if (g_lists_cached)
        filter_lists_forget_cached();
    if (g_views)
        g_hash_table_destroy(g_views);
    if (g_clearing)
        g_hash_table_destroy(g_clearing);
    g_object_unref(g_app);
    return g_start_failed ? 1 : status;
}
