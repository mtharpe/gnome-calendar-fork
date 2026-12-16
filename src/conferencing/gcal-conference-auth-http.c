/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-auth-http.h"
typedef struct
{
  GcalConferenceCredentials *credentials;
  GcalConferenceOAuth *oauth;
  GcalConferenceConnection *connection;
  GcalConferenceHttpRequest *request;
} AuthorizedCall;
static void
call_free (AuthorizedCall *call)
{
  g_clear_object (&call->credentials);
  g_clear_object (&call->oauth);
  g_clear_object (&call->connection);
  gcal_conference_http_request_unref (call->request);
  g_free (call);
}
static void
on_sent (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  GcalConferenceHttpResponse *response = gcal_conference_http_send_finish (GCAL_CONFERENCE_HTTP (source), result, &error);
  if (response)
    g_task_return_pointer (task, response, (GDestroyNotify) gcal_conference_http_response_free);
  else
    g_task_return_error (task, g_steal_pointer (&error));
}
static void
send_token (GTask *task, GcalConferenceTokens *tokens)
{
  AuthorizedCall *call = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceHttpRequest) request = gcal_conference_http_request_new_conditional (
      gcal_conference_http_request_get_method (call->request), gcal_conference_http_request_get_uri (call->request),
      tokens->access_token, gcal_conference_http_request_get_content_type (call->request),
      gcal_conference_http_request_get_body (call->request), gcal_conference_http_request_get_if_match (call->request), &error);
  if (!request)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Stored conference authorization is invalid");
      return;
    }
  if (g_task_return_error_if_cancelled (task))
    return;
  gcal_conference_http_send_async (g_task_get_source_object (task), request, g_task_get_cancellable (task), on_sent, g_object_ref (task));
}
static void
on_refreshed (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceTokens) tokens = gcal_conference_oauth_refresh_finish (GCAL_CONFERENCE_OAUTH (source), result, &error);
  if (!tokens)
    {
      if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
          (error && error->domain == GCAL_CONFERENCE_ERROR))
        g_task_return_error (task, g_steal_pointer (&error));
      else
        g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Conference authorization requires sign-in again");
    }
  else
    send_token (task, tokens);
}
static void
on_loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  AuthorizedCall *call = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceTokens) tokens = gcal_conference_credentials_load_finish (GCAL_CONFERENCE_CREDENTIALS (source), result, &error);
  if (!tokens)
    {
      if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
          (error && error->domain == GCAL_CONFERENCE_ERROR))
        g_task_return_error (task, g_steal_pointer (&error));
      else
        g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Unlock or reconnect this conference identity");
      return;
    }
  if (tokens->expires_at <= g_get_real_time () / G_USEC_PER_SEC + 60)
    {
      if (!call->oauth)
        g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Conference authorization has expired");
      else
        gcal_conference_oauth_refresh_async (call->oauth, call->connection, g_task_get_cancellable (task), on_refreshed, g_object_ref (task));
      return;
    }
  send_token (task, tokens);
}
void
gcal_conference_auth_http_send_async (GcalConferenceHttp *http, GcalConferenceCredentials *credentials, GcalConferenceOAuth *oauth, GcalConferenceConnection *connection, GcalConferenceHttpRequest *request, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (http, cancel, callback, data);
  g_task_set_source_tag (task, gcal_conference_auth_http_send_async);
  g_task_set_check_cancellable (task, FALSE);
  if (g_task_return_error_if_cancelled (task))
    return;
  AuthorizedCall *call = g_new0 (AuthorizedCall, 1);
  call->credentials = g_object_ref (credentials);
  call->oauth = oauth ? g_object_ref (oauth) : NULL;
  call->connection = g_object_ref (connection);
  call->request = gcal_conference_http_request_ref (request);
  g_task_set_task_data (task, call, (GDestroyNotify) call_free);
  gcal_conference_credentials_load_async (credentials, connection, cancel, on_loaded, g_object_ref (task));
}
GcalConferenceHttpResponse *
gcal_conference_auth_http_send_finish (GcalConferenceHttp *http, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, http), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_auth_http_send_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}
