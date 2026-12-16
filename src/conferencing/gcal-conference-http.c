/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-http.h"
#include <libsoup/soup.h>
#include <stdlib.h>

#define MAX_RESPONSE_SIZE (1024 * 1024)

struct _GcalConferenceHttpRequest
{
  gatomicrefcount refs;
  char *method;
  char *uri;
  char *bearer;
  char *content_type;
  char *if_match;
  GBytes *body;
};
struct _GcalConferenceHttpResponse
{
  guint status;
  GHashTable *headers;
  GBytes *body;
};
typedef struct
{
  SoupSession *session;
} GcalConferenceHttpPrivate;
typedef struct
{
  SoupMessage *message;
  GInputStream *stream;
  GByteArray *body;
} PendingHttp;
G_DEFINE_TYPE_WITH_PRIVATE (GcalConferenceHttp, gcal_conference_http, G_TYPE_OBJECT)

GcalConferenceHttpRequest *
gcal_conference_http_request_new_conditional (const char *method, const char *uri, const char *bearer, const char *content_type, GBytes *body, const char *if_match, GError **error)
{
  g_autoptr (GUri) parsed = uri ? g_uri_parse (uri, G_URI_FLAGS_NONE, NULL) : NULL;
  const char *host = parsed ? g_uri_get_host (parsed) : NULL;
  const char *scheme = parsed ? g_uri_get_scheme (parsed) : NULL;
  gboolean loopback = host && (g_str_equal (host, "127.0.0.1") || g_str_equal (host, "::1"));
  GcalConferenceHttpRequest *request;

  if (!parsed || !host || !*host || !method ||
      (!g_str_equal (method, "GET") && !g_str_equal (method, "POST") &&
       !g_str_equal (method, "PATCH") && !g_str_equal (method, "DELETE")) ||
      g_uri_get_userinfo (parsed) || g_uri_get_fragment (parsed) ||
      (g_strcmp0 (scheme, "https") != 0 && !(loopback && g_strcmp0 (scheme, "http") == 0)) ||
      (bearer && (strchr (bearer, '\r') || strchr (bearer, '\n'))) ||
      (content_type && (strchr (content_type, '\r') || strchr (content_type, '\n'))) ||
      (if_match && (!*if_match || strchr (if_match, '\r') || strchr (if_match, '\n'))))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid conference HTTP request");
      return NULL;
    }
  request = g_new0 (GcalConferenceHttpRequest, 1);
  g_atomic_ref_count_init (&request->refs);
  request->method = g_strdup (method);
  request->uri = g_strdup (uri);
  request->bearer = g_strdup (bearer);
  request->content_type = g_strdup (content_type);
  request->if_match = g_strdup (if_match);
  request->body = body ? g_bytes_ref (body) : NULL;
  return request;
}
GcalConferenceHttpRequest *
gcal_conference_http_request_new (const char *method, const char *uri, const char *bearer, const char *content_type, GBytes *body, GError **error)
{
  return gcal_conference_http_request_new_conditional (method, uri, bearer, content_type, body, NULL, error);
}
const char *gcal_conference_http_request_get_if_match (const GcalConferenceHttpRequest *request) { return request->if_match; }
GcalConferenceHttpRequest *
gcal_conference_http_request_ref (GcalConferenceHttpRequest *request)
{
  g_atomic_ref_count_inc (&request->refs);
  return request;
}
void
gcal_conference_http_request_unref (GcalConferenceHttpRequest *request)
{
  if (!request || !g_atomic_ref_count_dec (&request->refs))
    return;
  g_free (request->method);
  g_free (request->uri);
  if (request->bearer)
    {
      explicit_bzero (request->bearer, strlen (request->bearer));
      g_free (request->bearer);
    }
  g_free (request->content_type);
  g_free (request->if_match);
  g_clear_pointer (&request->body, g_bytes_unref);
  g_free (request);
}
const char *
gcal_conference_http_request_get_method (const GcalConferenceHttpRequest *r)
{
  return r->method;
}
const char *
gcal_conference_http_request_get_uri (const GcalConferenceHttpRequest *r)
{
  return r->uri;
}
const char *
gcal_conference_http_request_get_bearer (const GcalConferenceHttpRequest *r)
{
  return r->bearer;
}
const char *
gcal_conference_http_request_get_content_type (const GcalConferenceHttpRequest *r)
{
  return r->content_type;
}
GBytes *
gcal_conference_http_request_get_body (const GcalConferenceHttpRequest *r)
{
  return r->body;
}

GcalConferenceHttpResponse *
gcal_conference_http_response_new (guint status, GHashTable *headers, GBytes *body)
{
  GcalConferenceHttpResponse *response = g_new0 (GcalConferenceHttpResponse, 1);
  GHashTableIter iter;
  gpointer key, value;

  response->status = status;
  response->body = body ? g_bytes_ref (body) : g_bytes_new_static ("", 0);
  response->headers = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  if (headers)
    {
      g_hash_table_iter_init (&iter, headers);
      while (g_hash_table_iter_next (&iter, &key, &value))
        g_hash_table_insert (response->headers, g_ascii_strdown (key, -1), g_strdup (value));
    }
  return response;
}
void
gcal_conference_http_response_free (GcalConferenceHttpResponse *response)
{
  if (!response)
    return;
  g_hash_table_unref (response->headers);
  g_bytes_unref (response->body);
  g_free (response);
}
guint
gcal_conference_http_response_get_status (const GcalConferenceHttpResponse *r)
{
  return r->status;
}
GBytes *
gcal_conference_http_response_get_body (const GcalConferenceHttpResponse *r)
{
  return r->body;
}
const char *
gcal_conference_http_response_get_header (const GcalConferenceHttpResponse *response, const char *name)
{
  g_autofree char *lower = g_ascii_strdown (name, -1);
  return g_hash_table_lookup (response->headers, lower);
}
guint
gcal_conference_http_response_get_retry_after (const GcalConferenceHttpResponse *response)
{
  const char *value = gcal_conference_http_response_get_header (response, "retry-after");
  char *end = NULL;
  guint64 seconds;
  g_autoptr (GDateTime) date = NULL;

  if (!value)
    return 0;
  seconds = g_ascii_strtoull (value, &end, 10);
  if (*value && !*end && *value != '-')
    return MIN (seconds, 300);
  date = soup_date_time_new_from_http_string (value);
  if (date)
    return CLAMP (g_date_time_to_unix (date) - g_get_real_time () / G_USEC_PER_SEC, 0, 300);
  return 0;
}
gboolean
gcal_conference_http_response_check (const GcalConferenceHttpResponse *response, GError **error)
{
  if (response->status >= 200 && response->status < 300)
    return TRUE;
  g_set_error (error, GCAL_CONFERENCE_ERROR,
               response->status == 401 ? GCAL_CONFERENCE_ERROR_AUTH_REQUIRED : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE,
               "Conference service returned HTTP %u", response->status);
  return FALSE;
}

static void
pending_http_free (PendingHttp *pending)
{
  g_clear_object (&pending->message);
  g_clear_object (&pending->stream);
  g_byte_array_unref (pending->body);
  g_free (pending);
}
typedef struct
{
  GHashTable *headers;
  gsize bytes;
  guint count;
  gboolean too_many;
  gboolean too_large;
} HeaderCollection;

static void
collect_header (const char *name, const char *value, gpointer data)
{
  HeaderCollection *collection = data;

  /* Once the response is rejected, later headers cannot change the verdict.
   * Skip the strlen and byte accounting they would otherwise pay for. */
  if (collection->too_many || collection->too_large)
    return;

  if (collection->count >= GCAL_CONFERENCE_HTTP_MAX_HEADERS)
    {
      collection->too_many = TRUE;
      return;
    }
  collection->bytes += strlen (name) + strlen (value);
  if (collection->bytes > GCAL_CONFERENCE_HTTP_MAX_HEADER_BYTES)
    {
      collection->too_large = TRUE;
      return;
    }
  collection->count++;
  /* Retain response headers, never request Authorization. */
  g_hash_table_replace (collection->headers, g_ascii_strdown (name, -1), g_strdup (value));
}

GHashTable *
gcal_conference_http_collect_headers (SoupMessageHeaders *headers, GError **error)
{
  HeaderCollection collection = { 0 };

  collection.headers = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  soup_message_headers_foreach (headers, collect_header, &collection);
  if (collection.too_many || collection.too_large)
    {
      g_hash_table_unref (collection.headers);
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                           collection.too_many
                             ? "Conference HTTP response has too many headers"
                             : "Conference HTTP response headers exceed size limit");
      return NULL;
    }
  return g_steal_pointer (&collection.headers);
}
static void read_next (GTask *task);
static void
on_read (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  PendingHttp *pending = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GBytes) chunk = g_input_stream_read_bytes_finish (G_INPUT_STREAM (source), result, &error);
  gsize length = chunk ? g_bytes_get_size (chunk) : 0;

  if (!chunk)
    g_task_return_new_error (task, G_IO_ERROR, g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? G_IO_ERROR_CANCELLED : G_IO_ERROR_FAILED,
                             "Conference HTTP response could not be read");
  else if (length + pending->body->len > MAX_RESPONSE_SIZE)
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Conference HTTP response exceeds size limit");
  else if (length)
    {
      g_byte_array_append (pending->body, g_bytes_get_data (chunk, NULL), length);
      read_next (task);
    }
  else
    {
      g_autoptr (GHashTable) headers = NULL;
      g_autoptr (GBytes) body = g_bytes_new (pending->body->data, pending->body->len);
      headers = gcal_conference_http_collect_headers (soup_message_get_response_headers (pending->message), &error);
      if (!headers)
        g_task_return_error (task, g_steal_pointer (&error));
      else
        g_task_return_pointer (task, gcal_conference_http_response_new (soup_message_get_status (pending->message), headers, body),
                               (GDestroyNotify) gcal_conference_http_response_free);
    }
}
static void
read_next (GTask *task)
{
  PendingHttp *pending = g_task_get_task_data (task);
  g_input_stream_read_bytes_async (pending->stream, 8192, G_PRIORITY_DEFAULT, g_task_get_cancellable (task), on_read, g_object_ref (task));
}
static void
on_sent (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  PendingHttp *pending = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;

  pending->stream = soup_session_send_finish (SOUP_SESSION (source), result, &error);
  if (!pending->stream)
    g_task_return_new_error (task, G_IO_ERROR, g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? G_IO_ERROR_CANCELLED : G_IO_ERROR_FAILED,
                             "Conference HTTP request was not confirmed");
  else
    read_next (task);
}
static void
native_send_async (GcalConferenceHttp *self, GcalConferenceHttpRequest *request, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancellable, callback, data);
  GcalConferenceHttpPrivate *priv = gcal_conference_http_get_instance_private (self);

  g_task_set_source_tag (task, gcal_conference_http_send_async);
  g_task_set_check_cancellable (task, FALSE);
  if (g_task_return_error_if_cancelled (task))
    return;
  g_autoptr (SoupMessage) message = soup_message_new (request->method, request->uri);
  if (!message)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid conference HTTP request");
      return;
    }
  PendingHttp *pending = g_new0 (PendingHttp, 1);
  pending->message = g_steal_pointer (&message);
  if (request->if_match)
    soup_message_headers_replace (soup_message_get_request_headers (pending->message), "If-Match", request->if_match);
  pending->body = g_byte_array_new ();
  g_task_set_task_data (task, pending, (GDestroyNotify) pending_http_free);
  /* No redirects, including same-origin redirects: mutation retry belongs to
   * the durable operation manager, never the bearer transport. */
  soup_message_add_flags (pending->message, SOUP_MESSAGE_NO_REDIRECT);
  if (request->bearer)
    {
      g_autofree char *authorization = g_strconcat ("Bearer ", request->bearer, NULL);
      soup_message_headers_replace (soup_message_get_request_headers (pending->message), "Authorization", authorization);
      explicit_bzero (authorization, strlen (authorization));
    }
  if (request->body)
    soup_message_set_request_body_from_bytes (pending->message, request->content_type, request->body);
  soup_session_send_async (priv->session, pending->message, G_PRIORITY_DEFAULT, cancellable, on_sent, g_object_ref (task));
}
static void
gcal_conference_http_finalize (GObject *object)
{
  GcalConferenceHttpPrivate *priv = gcal_conference_http_get_instance_private (GCAL_CONFERENCE_HTTP (object));
  g_clear_object (&priv->session);
  G_OBJECT_CLASS (gcal_conference_http_parent_class)->finalize (object);
}
static void
gcal_conference_http_class_init (GcalConferenceHttpClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = gcal_conference_http_finalize;
  klass->send_async = native_send_async;
}
static void
gcal_conference_http_init (GcalConferenceHttp *self)
{
  GcalConferenceHttpPrivate *priv = gcal_conference_http_get_instance_private (self);
  priv->session = soup_session_new_with_options ("timeout", 30, "user-agent", "GNOME-Calendar", NULL);
  /* Deliberately no cookie jar, authentication manager, logger, or disk cache. */
}
GcalConferenceHttp *
gcal_conference_http_new (void)
{
  return g_object_new (GCAL_TYPE_CONFERENCE_HTTP, NULL);
}
void
gcal_conference_http_send_async (GcalConferenceHttp *self, GcalConferenceHttpRequest *request, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  GCAL_CONFERENCE_HTTP_GET_CLASS (self)->send_async (self, request, cancellable, callback, data);
}
GcalConferenceHttpResponse *
gcal_conference_http_send_finish (GcalConferenceHttp *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_http_send_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}
