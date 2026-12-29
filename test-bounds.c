/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2026 Daniel Golle <daniel@makrotopia.org>
 */

#include <string.h>

#include "bounds.h"

#define TWO_BYTE_CHARACTER "\xc3\xa9"
#define THREE_BYTE_CHARACTER "\xe2\x82\xac"
#define FOUR_BYTE_CHARACTER "\xf0\x90\x8d\x88"

static char *text_new(gsize ascii, const char *tail)
{
    gsize tail_size = strlen(tail);
    char *text;

    text = g_malloc(ascii + tail_size + 1);
    memset(text, 'a', ascii);
    memcpy(text + ascii, tail, tail_size + 1);
    return text;
}

static void title_at_bound_is_kept_whole(void)
{
    char *title = text_new(KW_MAX_TITLE_BYTES, "");
    char *sent = kw_title_bounded(title);

    g_assert_cmpstr(sent, ==, title);
    g_free(sent);
    g_free(title);
}

static void title_past_bound_is_cut_to_bound(void)
{
    char *title = text_new(KW_MAX_TITLE_BYTES + 1, "");
    char *whole = text_new(KW_MAX_TITLE_BYTES, "");
    char *sent = kw_title_bounded(title);

    g_assert_cmpstr(sent, ==, whole);
    g_free(sent);
    g_free(whole);
    g_free(title);
}

static void title_absent_stays_absent(void)
{
    g_assert_null(kw_title_bounded(NULL));
}

static void title_ends_before_character_across_bound(gconstpointer data)
{
    const char *character = data;
    gsize start;
    char *title;
    char *whole;
    char *sent;

    for (start = KW_MAX_TITLE_BYTES - strlen(character) + 1; start < KW_MAX_TITLE_BYTES;
         start++) {
        title = text_new(start, character);
        whole = text_new(start, "");
        sent = kw_title_bounded(title);
        g_assert_cmpstr(sent, ==, whole);
        g_free(sent);
        g_free(whole);
        g_free(title);
    }
}

static void title_keeps_character_ending_at_bound(gconstpointer data)
{
    const char *character = data;
    char *whole;
    char *title;
    char *sent;

    whole = text_new(KW_MAX_TITLE_BYTES - strlen(character), character);
    title = g_strconcat(whole, character, NULL);
    sent = kw_title_bounded(title);
    g_assert_cmpuint(strlen(whole), ==, KW_MAX_TITLE_BYTES);
    g_assert_cmpstr(sent, ==, whole);
    g_free(sent);
    g_free(title);
    g_free(whole);
}

static void url_at_bound_is_sent_whole(void)
{
    char *url = text_new(KW_MAX_URL_BYTES, "");

    g_assert_true(kw_url_bounded(url) == url);
    g_free(url);
}

static void url_past_bound_is_sent_empty(void)
{
    char *url = text_new(KW_MAX_URL_BYTES + 1, "");

    g_assert_cmpstr(kw_url_bounded(url), ==, "");
    g_free(url);
}

static void url_absent_is_sent_empty(void)
{
    g_assert_cmpstr(kw_url_bounded(NULL), ==, "");
}

static void resource_url_at_bound_is_requested(void)
{
    char *url = text_new(KW_MAX_URL_BYTES, "");

    g_assert_true(kw_url_within(url));
    g_free(url);
}

static void resource_url_past_bound_is_answered_by_client(void)
{
    char *url = text_new(KW_MAX_URL_BYTES + 1, "");

    g_assert_false(kw_url_within(url));
    g_free(url);
}

static gboolean document_request_within(gsize url_size, gsize mime_type_size, gsize cookies_size)
{
    char *mime_type = text_new(mime_type_size, "");
    char *cookies = text_new(cookies_size, "");
    char *url = text_new(url_size, "");
    gboolean within;

    within = kw_document_request_within(url, mime_type, cookies);
    g_free(url);
    g_free(cookies);
    g_free(mime_type);
    return within;
}

static void document_with_every_field_at_bound_is_requested(void)
{
    g_assert_true(document_request_within(KW_MAX_URL_BYTES, KW_MAX_MIME_TYPE_BYTES,
                                          KW_MAX_COOKIE_HEADER_BYTES));
}

static void document_url_past_bound_is_answered_by_client(void)
{
    g_assert_false(document_request_within(KW_MAX_URL_BYTES + 1, KW_MAX_MIME_TYPE_BYTES,
                                           KW_MAX_COOKIE_HEADER_BYTES));
}

static void document_mime_type_past_bound_is_answered_by_client(void)
{
    g_assert_false(document_request_within(KW_MAX_URL_BYTES, KW_MAX_MIME_TYPE_BYTES + 1,
                                           KW_MAX_COOKIE_HEADER_BYTES));
}

static void document_cookies_past_bound_are_answered_by_client(void)
{
    g_assert_false(document_request_within(KW_MAX_URL_BYTES, KW_MAX_MIME_TYPE_BYTES,
                                           KW_MAX_COOKIE_HEADER_BYTES + 1));
}

static void document_without_mime_type_and_cookies_is_requested(void)
{
    g_assert_true(kw_document_request_within("", NULL, NULL));
}

static void page_body_at_bound_is_sent(void)
{
    char *body = text_new(KW_MAX_PAGE_REQUEST_BYTES, "");

    g_assert_true(kw_page_request_within(body));
    g_free(body);
}

static void page_body_past_bound_is_answered_by_client(void)
{
    char *body = text_new(KW_MAX_PAGE_REQUEST_BYTES + 1, "");

    g_assert_false(kw_page_request_within(body));
    g_free(body);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/title/a title at the bound is kept whole", title_at_bound_is_kept_whole);
    g_test_add_func("/title/a title one byte past the bound is cut to the bound",
                    title_past_bound_is_cut_to_bound);
    g_test_add_func("/title/an absent title stays absent", title_absent_stays_absent);
    g_test_add_data_func("/title/a title ends before a two-byte character across the bound",
                         TWO_BYTE_CHARACTER, title_ends_before_character_across_bound);
    g_test_add_data_func("/title/a title ends before a three-byte character across the bound",
                         THREE_BYTE_CHARACTER, title_ends_before_character_across_bound);
    g_test_add_data_func("/title/a title ends before a four-byte character across the bound",
                         FOUR_BYTE_CHARACTER, title_ends_before_character_across_bound);
    g_test_add_data_func("/title/a title keeps a two-byte character ending at the bound",
                         TWO_BYTE_CHARACTER, title_keeps_character_ending_at_bound);
    g_test_add_data_func("/title/a title keeps a three-byte character ending at the bound",
                         THREE_BYTE_CHARACTER, title_keeps_character_ending_at_bound);
    g_test_add_data_func("/title/a title keeps a four-byte character ending at the bound",
                         FOUR_BYTE_CHARACTER, title_keeps_character_ending_at_bound);

    g_test_add_func("/url/a URL at the bound is sent whole", url_at_bound_is_sent_whole);
    g_test_add_func("/url/a URL one byte past the bound is sent empty",
                    url_past_bound_is_sent_empty);
    g_test_add_func("/url/an absent URL is sent empty", url_absent_is_sent_empty);

    g_test_add_func("/resource/a resource URL at the bound is requested from Kodi",
                    resource_url_at_bound_is_requested);
    g_test_add_func("/resource/a resource URL one byte past the bound is answered by the client",
                    resource_url_past_bound_is_answered_by_client);

    g_test_add_func("/document/a document with every field at its bound is requested from Kodi",
                    document_with_every_field_at_bound_is_requested);
    g_test_add_func("/document/a document URL one byte past the bound is answered by the client",
                    document_url_past_bound_is_answered_by_client);
    g_test_add_func("/document/a MIME type one byte past the bound is answered by the client",
                    document_mime_type_past_bound_is_answered_by_client);
    g_test_add_func("/document/cookies one byte past the bound are answered by the client",
                    document_cookies_past_bound_are_answered_by_client);
    g_test_add_func("/document/a document without MIME type and cookies is requested from Kodi",
                    document_without_mime_type_and_cookies_is_requested);

    g_test_add_func("/page/a page request body at the bound is sent",
                    page_body_at_bound_is_sent);
    g_test_add_func("/page/a page request body one byte past the bound is answered by the client",
                    page_body_past_bound_is_answered_by_client);

    return g_test_run();
}
