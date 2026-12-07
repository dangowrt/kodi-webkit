/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2026 Daniel Golle <daniel@makrotopia.org>
 *
 * Compile a filter list in Adblock Plus syntax, read from stdin, into the
 * content filter store STORE, unless the store holds it already. Prints
 * "progress STAGE DONE TOTAL" lines while converting and compiling, the
 * stage being convert or compile, and then "id ID", the identifier the
 * list is stored under. With --idle the compile only takes CPU time no
 * other thread wants.
 *
 * usage: kodi-webview-filter [--idle] STORE
 */

#define _GNU_SOURCE

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <wpe/webkit.h>

#include "filter-convert.h"

#define PERMILLE 1000

typedef struct {
    WebKitUserContentFilterStore *store;
    GMainLoop *loop;
    GBytes *json;
    char *id;
    int status;
    guint convert_permille;
    guint compile_permille;
} FilterJob;

static void progress_report(const char *stage, guint *last, guint64 done, guint64 total)
{
    guint permille;

    if (!total || done > total || total > G_MAXUINT32)
        return;
    permille = done * PERMILLE / total;
    if (permille == *last)
        return;
    *last = permille;
    printf("progress %s %" G_GUINT64_FORMAT " %" G_GUINT64_FORMAT "\n", stage, done, total);
    fflush(stdout);
}

static void convert_progress(guint done, guint total, gpointer data)
{
    FilterJob *job = data;

    progress_report("convert", &job->convert_permille, done, total);
}

static guint64 value_count(const GValue *value)
{
    if (G_VALUE_HOLDS_UINT(value))
        return g_value_get_uint(value);
    if (G_VALUE_HOLDS_UINT64(value))
        return g_value_get_uint64(value);
    return 0;
}

static void compile_progress(GClosure *closure, GValue *ret, guint n_params,
                             const GValue *params, gpointer hint, gpointer marshal_data)
{
    FilterJob *job = closure->data;

    (void)ret;
    (void)hint;
    (void)marshal_data;
    if (n_params == 4)
        progress_report("compile", &job->compile_permille, value_count(&params[2]),
                        value_count(&params[3]));
}

/* a WebKit without the compile-progress signal compiles without reports */
static void compile_progress_watch(FilterJob *job)
{
    GClosure *closure;

    if (!g_signal_lookup("compile-progress", WEBKIT_TYPE_USER_CONTENT_FILTER_STORE))
        return;
    closure = g_closure_new_simple(sizeof(GClosure), job);
    g_closure_set_marshal(closure, compile_progress);
    g_signal_connect_closure(job->store, "compile-progress", closure, FALSE);
}

static void job_saved(GObject *source, GAsyncResult *res, gpointer data)
{
    WebKitUserContentFilterStore *store = WEBKIT_USER_CONTENT_FILTER_STORE(source);
    WebKitUserContentFilter *filter;
    FilterJob *job = data;
    GError *error = NULL;

    filter = webkit_user_content_filter_store_save_finish(store, res, &error);
    if (!filter) {
        fprintf(stderr, "compiling failed: %s\n", error->message);
        g_error_free(error);
        job->status = 1;
    } else {
        webkit_user_content_filter_unref(filter);
        job->status = 0;
    }

    g_main_loop_quit(job->loop);
}

static void job_loaded(GObject *source, GAsyncResult *res, gpointer data)
{
    WebKitUserContentFilterStore *store = WEBKIT_USER_CONTENT_FILTER_STORE(source);
    WebKitUserContentFilter *filter;
    FilterJob *job = data;
    GError *error = NULL;

    filter = webkit_user_content_filter_store_load_finish(store, res, &error);
    if (filter) {
        webkit_user_content_filter_unref(filter);
        job->status = 0;
        g_main_loop_quit(job->loop);
        return;
    }

    g_error_free(error);
    webkit_user_content_filter_store_save(store, job->id, job->json, NULL, job_saved, job);
}

static GBytes *stdin_read(void)
{
    GByteArray *buf = g_byte_array_new();
    guint8 chunk[65536];
    ssize_t n;

    for (;;) {
        n = read(STDIN_FILENO, chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        g_byte_array_append(buf, chunk, n);
    }

    if (n < 0) {
        perror("stdin");
        g_byte_array_unref(buf);
        return NULL;
    }

    return g_byte_array_free_to_bytes(buf);
}

static GBytes *list_convert(GBytes *list, FilterJob *job)
{
    FilterStats stats;
    const char *text;
    GString *json;
    gsize len = 0;
    guint count;
    char *line;

    text = g_bytes_get_data(list, &len);
    if (!g_utf8_validate_len(text, len, NULL)) {
        fprintf(stderr, "the list is not UTF-8 text\n");
        return NULL;
    }

    json = filter_convert(text, len, &count, &stats, convert_progress, job);
    line = filter_stats_format(&stats);
    fprintf(stderr, "%u rules: %s\n", count, line);
    g_free(line);

    if (!count || count > FILTER_MAX_RULES) {
        fprintf(stderr, "%u rules, WebKit takes 1 to %u\n", count, FILTER_MAX_RULES);
        g_string_free(json, TRUE);
        return NULL;
    }

    return g_string_free_to_bytes(json);
}

static void priority_idle(void)
{
    struct rlimit nice_limit = { 0, 0 };
    struct sched_param param = { 0 };
    int err;

    /* WebKit sets its threads' scheduling; RLIMIT_NICE keeps them idle */
    if (setpriority(PRIO_PROCESS, 0, 19))
        fprintf(stderr, "nice 19: %s\n", strerror(errno));
    err = pthread_setschedparam(pthread_self(), SCHED_IDLE, &param);
    if (err)
        fprintf(stderr, "SCHED_IDLE: %s\n", strerror(err));
    if (setrlimit(RLIMIT_NICE, &nice_limit))
        fprintf(stderr, "RLIMIT_NICE: %s\n", strerror(errno));
}

int main(int argc, char **argv)
{
    FilterJob job = { NULL, NULL, NULL, NULL, 1, G_MAXUINT, G_MAXUINT };
    gboolean idle = argc == 3 && !strcmp(argv[1], "--idle");
    GBytes *list;

    if (argc != 2 && !idle) {
        fprintf(stderr, "usage: %s [--idle] STORE\n", argv[0]);
        return 2;
    }

    /* the client has no use for a compile it can no longer receive */
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() == 1)
        return 1;

    if (idle)
        priority_idle();

    list = stdin_read();
    if (!list)
        return 1;

    job.json = list_convert(list, &job);
    g_bytes_unref(list);
    if (!job.json)
        return 1;

    job.id = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, job.json);
    job.loop = g_main_loop_new(NULL, FALSE);
    job.store = webkit_user_content_filter_store_new(argv[argc - 1]);
    compile_progress_watch(&job);

    webkit_user_content_filter_store_load(job.store, job.id, NULL, job_loaded, &job);
    g_main_loop_run(job.loop);

    if (!job.status)
        printf("id %s\n", job.id);

    g_object_unref(job.store);
    g_main_loop_unref(job.loop);
    g_bytes_unref(job.json);
    g_free(job.id);
    return job.status;
}
