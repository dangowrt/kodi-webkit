/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2026 Daniel Golle <daniel@makrotopia.org>
 */

#ifndef KW_BOUNDS_H
#define KW_BOUNDS_H

#include <glib.h>

#define KW_JSON_BYTES_PER_UTF16_CODE_UNIT 6

/* RFC 9110 section 4.1 */
#define KW_MAX_URL_BYTES 8000
#define KW_MAX_TEXT_FIELD_BYTES KW_MAX_URL_BYTES
#define KW_MAX_TITLE_BYTES KW_MAX_URL_BYTES

#define KW_REPORT_FOCUSED "kodi-text-focus:1"
#define KW_TEXT_FOCUS_MARKER_BYTES (sizeof(KW_REPORT_FOCUSED) - 1)
#define KW_TEXT_FOCUS_JSON_BYTES 119
#define KW_MAX_PAGE_REQUEST_BYTES \
    (KW_TEXT_FOCUS_MARKER_BYTES + KW_TEXT_FOCUS_JSON_BYTES + \
     KW_JSON_BYTES_PER_UTF16_CODE_UNIT * KW_MAX_TEXT_FIELD_BYTES)

/* RFC 6265 section 6.1 */
#define KW_COOKIES_PER_DOMAIN 50
#define KW_COOKIE_BYTES 4096
#define KW_COOKIE_NAME_VALUE_SEPARATOR_BYTES 1
#define KW_COOKIE_SEPARATOR_BYTES 2
#define KW_MAX_COOKIE_HEADER_BYTES \
    (KW_COOKIES_PER_DOMAIN * (KW_COOKIE_BYTES + KW_COOKIE_NAME_VALUE_SEPARATOR_BYTES) + \
     (KW_COOKIES_PER_DOMAIN - 1) * KW_COOKIE_SEPARATOR_BYTES)

/* RFC 6838 section 4.2 */
#define KW_MIME_TYPE_RESTRICTED_NAME_BYTES 127
#define KW_MAX_MIME_TYPE_BYTES (2 * KW_MIME_TYPE_RESTRICTED_NAME_BYTES + 1)

char *kw_title_bounded(const char *title);
gboolean kw_url_within(const char *url);
const char *kw_url_bounded(const char *url);
gboolean kw_document_request_within(const char *url, const char *mime_type, const char *cookies);
gboolean kw_page_request_within(const char *body);

#endif
