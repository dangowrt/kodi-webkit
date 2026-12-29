/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2026 Daniel Golle <daniel@makrotopia.org>
 */

#include <string.h>

#include "bounds.h"

static gsize text_size(const char *text)
{
    return text ? strlen(text) : 0;
}

static gboolean character_starts(const char *text)
{
    gunichar c = g_utf8_get_char_validated(text, -1);

    return c != (gunichar)-1 && c != (gunichar)-2;
}

char *kw_title_bounded(const char *title)
{
    gsize end = text_size(title);

    if (end <= (gsize)KW_MAX_TITLE_BYTES)
        return g_strndup(title, end);
    end = KW_MAX_TITLE_BYTES;
    while (end && !character_starts(title + end))
        end--;
    return g_strndup(title, end);
}

gboolean kw_url_within(const char *url)
{
    return text_size(url) <= (gsize)KW_MAX_URL_BYTES;
}

const char *kw_url_bounded(const char *url)
{
    return url && kw_url_within(url) ? url : "";
}

gboolean kw_document_request_within(const char *url, const char *mime_type, const char *cookies)
{
    return kw_url_within(url) && text_size(mime_type) <= (gsize)KW_MAX_MIME_TYPE_BYTES &&
           text_size(cookies) <= (gsize)KW_MAX_COOKIE_HEADER_BYTES;
}

gboolean kw_page_request_within(const char *body)
{
    return text_size(body) <= (gsize)KW_MAX_PAGE_REQUEST_BYTES;
}
