/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-types.h"
#include <libsoup/soup.h>

G_BEGIN_DECLS

/* Bounds on the response headers Calendar retains, so a hostile peer cannot
 * exhaust memory with a very numerous or oversized header set. */
#define GCAL_CONFERENCE_HTTP_MAX_HEADERS 128
#define GCAL_CONFERENCE_HTTP_MAX_HEADER_BYTES (64 * 1024)

typedef struct _GcalConferenceHttpRequest GcalConferenceHttpRequest;
typedef struct _GcalConferenceHttpResponse GcalConferenceHttpResponse;

/* Immutable, reference-counted request. Only HTTPS and numeric loopback HTTP
 * are accepted; bearer credentials are kept out of diagnostic strings. */
GcalConferenceHttpRequest *gcal_conference_http_request_new (const char *method, const char *uri, const char *nullable_bearer, const char *nullable_content_type, GBytes *nullable_body, GError **error);
GcalConferenceHttpRequest *gcal_conference_http_request_new_conditional (const char *method, const char *uri, const char *nullable_bearer, const char *nullable_content_type, GBytes *nullable_body, const char *nullable_if_match, GError **error);
const char *gcal_conference_http_request_get_if_match (const GcalConferenceHttpRequest *);
GcalConferenceHttpRequest *gcal_conference_http_request_ref (GcalConferenceHttpRequest *);
void gcal_conference_http_request_unref (GcalConferenceHttpRequest *);
const char *gcal_conference_http_request_get_method (const GcalConferenceHttpRequest *);
const char *gcal_conference_http_request_get_uri (const GcalConferenceHttpRequest *);
const char *gcal_conference_http_request_get_bearer (const GcalConferenceHttpRequest *);
const char *gcal_conference_http_request_get_content_type (const GcalConferenceHttpRequest *);
GBytes *gcal_conference_http_request_get_body (const GcalConferenceHttpRequest *);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GcalConferenceHttpRequest, gcal_conference_http_request_unref)

GcalConferenceHttpResponse *gcal_conference_http_response_new (guint status, GHashTable *headers, GBytes *body);
void gcal_conference_http_response_free (GcalConferenceHttpResponse *);
guint gcal_conference_http_response_get_status (const GcalConferenceHttpResponse *);
guint gcal_conference_http_response_get_retry_after (const GcalConferenceHttpResponse *);
const char *gcal_conference_http_response_get_header (const GcalConferenceHttpResponse *, const char *name);
GBytes *gcal_conference_http_response_get_body (const GcalConferenceHttpResponse *);
gboolean gcal_conference_http_response_check (const GcalConferenceHttpResponse *, GError **);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GcalConferenceHttpResponse, gcal_conference_http_response_free)

/* Copies @headers into a new lowercase-name -> value table, or returns NULL
 * with G_IO_ERROR_INVALID_DATA when either limit above is exceeded. Bytes
 * count strlen (name) + strlen (value). */
GHashTable *gcal_conference_http_collect_headers (SoupMessageHeaders *headers, GError **error);

#define GCAL_TYPE_CONFERENCE_HTTP (gcal_conference_http_get_type ())
G_DECLARE_DERIVABLE_TYPE (GcalConferenceHttp, gcal_conference_http, GCAL, CONFERENCE_HTTP, GObject)
struct _GcalConferenceHttpClass
{
  GObjectClass parent_class;
  /* Returns a GTask tagged with gcal_conference_http_send_async. */
  void (*send_async) (GcalConferenceHttp *, GcalConferenceHttpRequest *, GCancellable *, GAsyncReadyCallback, gpointer);
};
GcalConferenceHttp *gcal_conference_http_new (void);
void gcal_conference_http_send_async (GcalConferenceHttp *, GcalConferenceHttpRequest *, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceHttpResponse *gcal_conference_http_send_finish (GcalConferenceHttp *, GAsyncResult *, GError **);
G_END_DECLS
