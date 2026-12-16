/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-web-flow.h"
#include <glib/gstdio.h>
#include <libsoup/soup.h>

typedef struct
{
  SoupServer *server;
  GcalConferenceWebFlow *flow;
  GCancellable *cancel;
  char *origin;
  char *profile_dir;
  guint mutations;
  guint sso_requests;
  guint script_started;
  guint probe_attempts;
  guint timeout;
  gboolean interactive;
  gboolean cancel_on_mutation;
  SoupServerMessage *held_resource;
} Fixture;
static void
remove_dir_recursive (const char *path)
{
  if (!path)
    return;
  GDir *dir = g_dir_open (path, 0, NULL);
  if (dir)
    {
      const char *name;
      while ((name = g_dir_read_name (dir)))
        {
          g_autofree char *child = g_build_filename (path, name, NULL);
          if (g_file_test (child, G_FILE_TEST_IS_DIR) && !g_file_test (child, G_FILE_TEST_IS_SYMLINK))
            remove_dir_recursive (child);
          else
            g_unlink (child);
        }
      g_dir_close (dir);
    }
  g_rmdir (path);
}
static GAsyncResult *
await_result (GAsyncResult **pending, gint64 timeout_seconds)
{
  gint64 deadline = g_get_monotonic_time () + timeout_seconds * G_TIME_SPAN_SECOND;
  while (!*pending && g_get_monotonic_time () < deadline)
    {
      if (!g_main_context_iteration (NULL, FALSE))
        g_usleep (1000);
    }
  g_assert_nonnull (*pending);
  return g_steal_pointer (pending);
}
static void
await_flag (gboolean *flag, gint64 timeout_seconds)
{
  gint64 deadline = g_get_monotonic_time () + timeout_seconds * G_TIME_SPAN_SECOND;
  while (!*flag && g_get_monotonic_time () < deadline)
    {
      if (!g_main_context_iteration (NULL, FALSE))
        g_usleep (1000);
    }
  g_assert_true (*flag);
}
static void
await_held_resource (Fixture *f, GAsyncResult **pending, gint64 timeout_seconds)
{
  gint64 deadline = g_get_monotonic_time () + timeout_seconds * G_TIME_SPAN_SECOND;
  while (!f->held_resource && !*pending && g_get_monotonic_time () < deadline)
    {
      if (!g_main_context_iteration (NULL, FALSE))
        g_usleep (1000);
    }
  g_assert_nonnull (f->held_resource);
}
static void
completed (GObject *source, GAsyncResult *result, gpointer data)
{
  *(GAsyncResult **) data = g_object_ref (result);
}
static void
serve (SoupServer *server, SoupServerMessage *message, const char *path, GHashTable *query, gpointer data)
{
  Fixture *f = data;
  const char *body = "<!doctype html><title>Provider fixture</title><script>window.providerData = {subject:'fixture-host'};</script>";
  const char *type = "text/html";
  guint status = 200;
  if (g_str_equal (path, "/sso"))
    f->sso_requests++;
  if (g_str_equal (path, "/callback-started"))
    f->script_started++;
  if (g_str_equal (path, "/probe-attempt"))
    {
      f->probe_attempts++;
      body = "{}";
      type = "application/json";
    }
  if (g_str_equal (path, "/redirect"))
    {
      soup_server_message_set_redirect (message, 302, "/other");
      return;
    }
  if (g_str_equal (path, "/profile-to-sso"))
    {
      soup_server_message_set_redirect (message, 302, "/sso");
      return;
    }
  if (g_str_equal (path, "/held-resource"))
    {
      g_assert_null (f->held_resource);
      f->held_resource = g_object_ref (message);
      soup_server_message_pause (message);
      return;
    }
  if (g_str_equal (path, "/profile-with-held-resource"))
    body = "<!doctype html><title>Provider fixture</title>"
           "<script>window.providerData = {subject:'fixture-host'};</script>"
           "<img src='/held-resource'>";
  if (g_str_equal (path, "/profile-without-model"))
    body = "<!doctype html><title>Provider fixture</title><img src='/held-resource'>";
  /* The model is readable only after DOMContentLoaded, and the held subresource
   * keeps WEBKIT_LOAD_FINISHED from ever arriving: a single early read cannot
   * see it, so only a re-probe while the document is still loading can. */
  if (g_str_equal (path, "/profile-with-late-model"))
    body = "<!doctype html><title>Provider fixture</title>"
           "<script>window.probeCount = 0;</script>"
           "<img src='/held-resource'>";
  if (g_str_equal (path, "/forbidden-profile"))
    status = 403;
  if (g_str_equal (path, "/mutate"))
    {
      g_assert_cmpstr (soup_server_message_get_method (message), ==, "POST");
      f->mutations++;
      body = "{\"id\":\"only-once\"}";
      type = "application/json";
      if (f->cancel_on_mutation)
        g_cancellable_cancel (f->cancel);
    }
  soup_server_message_set_status (message, status, NULL);
  soup_server_message_set_response (message, type, SOUP_MEMORY_COPY, body, strlen (body));
}
static void
setup (Fixture *f, gconstpointer data)
{
  f->profile_dir = g_dir_make_tmp ("calendar-web-flow-XXXXXX", NULL);
  g_assert_nonnull (f->profile_dir);
  g_autofree char *root_path = g_build_filename (f->profile_dir, "web", NULL);
  g_autoptr (GFile) root = g_file_new_for_path (root_path);
  g_autoptr (GcalConferenceWebSessions) sessions = gcal_conference_web_sessions_new (root, NULL);
  f->flow = gcal_conference_web_flow_new (sessions);
  f->cancel = g_cancellable_new ();
  f->timeout = 10;
  f->server = soup_server_new (NULL, NULL);
  soup_server_add_handler (f->server, NULL, serve, f, NULL);
  g_assert_true (soup_server_listen_local (f->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, NULL));
  GSList *uris = soup_server_get_uris (f->server);
  f->origin = g_uri_to_string (uris->data);
  g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);
}
static void
teardown (Fixture *f, gconstpointer data)
{
  g_clear_object (&f->flow);
  if (f->held_resource)
    {
      soup_server_message_set_status (f->held_resource, 200, NULL);
      soup_server_message_set_response (f->held_resource, "image/png", SOUP_MEMORY_STATIC, "", 0);
      soup_server_message_unpause (f->held_resource);
      g_clear_object (&f->held_resource);
    }
  soup_server_disconnect (f->server);
  g_clear_object (&f->server);
  g_clear_object (&f->cancel);
  g_free (f->origin);
  remove_dir_recursive (f->profile_dir);
  g_clear_pointer (&f->profile_dir, g_free);
}
static char *
run (Fixture *f, const char *path, const char *script, gboolean mutating, GError **error)
{
  g_autofree char *uri = g_strconcat (f->origin, path, NULL);
  GAsyncResult *pending = NULL;
  gcal_conference_web_flow_run_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b",
                                      uri, script, f->interactive, mutating, NULL, f->timeout,
                                      f->cancel, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending, MAX ((gint64) f->timeout + 15, 30));
  return gcal_conference_web_flow_run_finish (f->flow, result, error);
}
static const char *submit = "return await fetch('/mutate', {method: 'POST'}).then(r => r.text());";
static void
provider_page_world (Fixture *f, gconstpointer data)
{
  GAsyncResult *pending = NULL;
  g_autofree char *uri = g_strconcat (f->origin, "trusted", NULL);
  gcal_conference_web_flow_run_page_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b", uri,
                                           "return JSON.stringify({subject:window.providerData.subject});", FALSE, FALSE, NULL, 10, f->cancel, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending, 30);
  g_autoptr (GError) error = NULL;
  g_autofree char *json = gcal_conference_web_flow_run_finish (f->flow, result, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (json, ==, "{\"subject\":\"fixture-host\"}");
  g_assert_cmpuint (f->mutations, ==, 0);
}
static GtkWidget *
find_continue (GtkWidget *widget)
{
  if (GTK_IS_BUTTON (widget) && g_strcmp0 (gtk_button_get_label (GTK_BUTTON (widget)), "Continue") == 0)
    return widget;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *found = find_continue (child);
      if (found)
        return found;
    }
  return NULL;
}
static void
interactive_waits_for_continue (Fixture *f, gconstpointer data)
{
  GAsyncResult *pending = NULL;
  g_autofree char *uri = g_strconcat (f->origin, "trusted", NULL);
  gcal_conference_web_flow_run_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b", uri,
                                      "return '{}';", TRUE, FALSE, NULL, 10, f->cancel, completed, &pending);
  GListModel *windows = gtk_window_get_toplevels ();
  g_autoptr (GtkWindow) window = g_list_model_get_item (windows, g_list_model_get_n_items (windows) - 1);
  GtkWidget *button = find_continue (GTK_WIDGET (window));
  g_assert_nonnull (button);
  g_assert_null (pending);
  g_signal_emit_by_name (button, "clicked");
  g_autoptr (GAsyncResult) result = await_result (&pending, 30);
  g_autoptr (GError) error = NULL;
  g_autofree char *json = gcal_conference_web_flow_run_finish (f->flow, result, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (json, ==, "{}");
}
static void
interactive_profile_before_subresources (Fixture *f, gconstpointer data)
{
  GAsyncResult *pending = NULL;
  g_autofree char *uri = g_strconcat (f->origin, "profile-with-held-resource", NULL);
  gcal_conference_web_flow_run_page_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b", uri,
                                           "return JSON.stringify({subject:window.providerData.subject});",
                                           TRUE, FALSE, NULL, 5, f->cancel, completed, &pending);
  GListModel *windows = gtk_window_get_toplevels ();
  g_autoptr (GtkWindow) window = g_list_model_get_item (windows, g_list_model_get_n_items (windows) - 1);
  GtkWidget *button = find_continue (GTK_WIDGET (window));
  g_assert_nonnull (button);
  await_held_resource (f, &pending, 20);
  g_assert_true (webkit_web_view_is_loading (WEBKIT_WEB_VIEW (gtk_window_get_child (window))));
  g_signal_emit_by_name (button, "clicked");
  g_autoptr (GAsyncResult) result = await_result (&pending, 20);
  g_autoptr (GError) error = NULL;
  g_autofree char *json = gcal_conference_web_flow_run_finish (f->flow, result, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (json, ==, "{\"subject\":\"fixture-host\"}");
}
static void
interactive_profile_when_model_arrives_late (Fixture *f, gconstpointer data)
{
  GAsyncResult *pending = NULL;
  g_autofree char *uri = g_strconcat (f->origin, "profile-with-late-model", NULL);
  const char *script = "window.probeCount = (window.probeCount || 0) + 1; await fetch('/probe-attempt');"
                       "if (window.probeCount < 2) return JSON.stringify({error:'not_ready'});"
                       "return JSON.stringify({subject:'fixture-host'});";
  gcal_conference_web_flow_run_page_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b", uri,
                                           script, TRUE, FALSE, NULL, 5, f->cancel, completed, &pending);
  GListModel *windows = gtk_window_get_toplevels ();
  g_autoptr (GtkWindow) window = g_list_model_get_item (windows, g_list_model_get_n_items (windows) - 1);
  GtkWidget *button = find_continue (GTK_WIDGET (window));
  g_assert_nonnull (button);
  await_held_resource (f, &pending, 20);
  g_assert_true (webkit_web_view_is_loading (WEBKIT_WEB_VIEW (gtk_window_get_child (window))));
  g_signal_emit_by_name (button, "clicked");
  g_autoptr (GAsyncResult) result = await_result (&pending, 20);
  g_autoptr (GError) error = NULL;
  g_autofree char *json = gcal_conference_web_flow_run_finish (f->flow, result, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (json, ==, "{\"subject\":\"fixture-host\"}");
  g_assert_cmpuint (f->probe_attempts, >=, 2);
}
static void
interactive_profile_without_model_times_out (Fixture *f, gconstpointer data)
{
  GAsyncResult *pending = NULL;
  g_autofree char *uri = g_strconcat (f->origin, "profile-without-model", NULL);
  const char *script = "await fetch('/probe-attempt');"
                       "if (!window.providerData) return JSON.stringify({error:'not_ready'});"
                       "return JSON.stringify({subject:window.providerData.subject});";
  gcal_conference_web_flow_run_page_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b", uri,
                                           script, TRUE, FALSE, NULL, 2, f->cancel, completed, &pending);
  GListModel *windows = gtk_window_get_toplevels ();
  g_autoptr (GtkWindow) window = g_list_model_get_item (windows, g_list_model_get_n_items (windows) - 1);
  GtkWidget *button = find_continue (GTK_WIDGET (window));
  g_assert_nonnull (button);
  await_held_resource (f, &pending, 20);
  /* This document never sets window.providerData: re-probing must stay bounded
   * by the flow's own timeout and end in the same remote failure. */
  g_signal_emit_by_name (button, "clicked");
  g_autoptr (GAsyncResult) result = await_result (&pending, 20);
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_web_flow_run_finish (f->flow, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_cmpuint (f->probe_attempts, >=, 2);
}
static void
interactive_page_world_rejects_http_error (Fixture *f, gconstpointer data)
{
  GAsyncResult *pending = NULL;
  g_autofree char *uri = g_strconcat (f->origin, "forbidden-profile", NULL);
  gcal_conference_web_flow_run_page_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b", uri,
                                           "return JSON.stringify({subject:window.providerData.subject});",
                                           TRUE, FALSE, NULL, 10, f->cancel, completed, &pending);
  GListModel *windows = gtk_window_get_toplevels ();
  g_autoptr (GtkWindow) window = g_list_model_get_item (windows, g_list_model_get_n_items (windows) - 1);
  GtkWidget *button = find_continue (GTK_WIDGET (window));
  g_assert_nonnull (button);
  g_signal_emit_by_name (button, "clicked");
  g_autoptr (GAsyncResult) result = await_result (&pending, 30);
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_web_flow_run_finish (f->flow, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
}
static void
interactive_page_world_rejects_redirect (Fixture *f, gconstpointer data)
{
  GAsyncResult *pending = NULL;
  g_autofree char *uri = g_strconcat (f->origin, "profile-to-sso", NULL);
  gcal_conference_web_flow_run_page_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b", uri,
                                           "return JSON.stringify({subject:window.providerData.subject});",
                                           TRUE, FALSE, NULL, 5, f->cancel, completed, &pending);
  GListModel *windows = gtk_window_get_toplevels ();
  g_autoptr (GtkWindow) window = g_list_model_get_item (windows, g_list_model_get_n_items (windows) - 1);
  GtkWidget *button = find_continue (GTK_WIDGET (window));
  g_assert_nonnull (button);
  g_signal_emit_by_name (button, "clicked");
  gint64 deadline = g_get_monotonic_time () + 20 * G_TIME_SPAN_SECOND;
  while (!gtk_widget_get_sensitive (button) && !pending && g_get_monotonic_time () < deadline)
    {
      if (!g_main_context_iteration (NULL, FALSE))
        g_usleep (1000);
    }
  g_assert_true (gtk_widget_get_sensitive (button));
  g_assert_null (pending);
  g_assert_cmpuint (f->sso_requests, >, 0);
  g_cancellable_cancel (f->cancel);
  g_autoptr (GAsyncResult) result = await_result (&pending, 20);
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_web_flow_run_finish (f->flow, result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}
static void
interactive_view_transition (Fixture *f, gconstpointer data)
{
  GAsyncResult *pending = NULL;
  g_autofree char *uri = g_strconcat (f->origin, "trusted", NULL);
  const char *script = "const transition = document.startViewTransition(() => {document.body.style.backgroundColor = 'red';});"
                       "await transition.finished; return '{\"transitionFinished\":true}';";
  gcal_conference_web_flow_run_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b", uri,
                                      script, TRUE, FALSE, NULL, 10, f->cancel, completed, &pending);
  GListModel *windows = gtk_window_get_toplevels ();
  g_autoptr (GtkWindow) window = g_list_model_get_item (windows, g_list_model_get_n_items (windows) - 1);
  GtkWidget *button = find_continue (GTK_WIDGET (window));
  g_assert_nonnull (button);
  g_signal_emit_by_name (button, "clicked");
  g_autoptr (GAsyncResult) result = await_result (&pending, 30);
  g_autoptr (GError) error = NULL;
  g_autofree char *json = gcal_conference_web_flow_run_finish (f->flow, result, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (json, ==, "{\"transitionFinished\":true}");
}
static void
interactive_page_script_timeout (Fixture *f, gconstpointer data)
{
  GAsyncResult *pending = NULL;
  g_autofree char *uri = g_strconcat (f->origin, "trusted", NULL);
  f->timeout = 5;
  gcal_conference_web_flow_run_page_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b", uri,
                                           "if (window.providerData.subject !== 'fixture-host') return '{\"wrongPage\":true}';"
                                           "await fetch('/callback-started'); await new Promise(() => {}); return '{}';",
                                           TRUE, FALSE, NULL, f->timeout, f->cancel, completed, &pending);
  GListModel *windows = gtk_window_get_toplevels ();
  g_autoptr (GtkWindow) window = g_list_model_get_item (windows, g_list_model_get_n_items (windows) - 1);
  GtkWidget *button = find_continue (GTK_WIDGET (window));
  g_assert_nonnull (button);
  g_signal_emit_by_name (button, "clicked");
  g_autoptr (GAsyncResult) result = await_result (&pending, 30);
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_web_flow_run_finish (f->flow, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_cmpuint (f->script_started, ==, 1);
  g_assert_cmpuint (f->mutations, ==, 0);
}
static void
interactive_sso_fragment (Fixture *f, gconstpointer data)
{
  GAsyncResult *pending = NULL, *script_pending = NULL;
  g_autofree char *uri = g_strconcat (f->origin, "trusted", NULL);
  gcal_conference_web_flow_run_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b", uri,
                                      "return '{}';", TRUE, FALSE, NULL, 10, f->cancel, completed, &pending);
  GListModel *windows = gtk_window_get_toplevels ();
  g_autoptr (GtkWindow) window = g_list_model_get_item (windows, g_list_model_get_n_items (windows) - 1);
  WebKitWebView *view = WEBKIT_WEB_VIEW (gtk_window_get_child (window));
  gint64 load_deadline = g_get_monotonic_time () + 20 * G_TIME_SPAN_SECOND;
  while (webkit_web_view_is_loading (view) && !pending && g_get_monotonic_time () < load_deadline)
    {
      if (!g_main_context_iteration (NULL, FALSE))
        g_usleep (1000);
    }
  g_assert_false (webkit_web_view_is_loading (view));
  webkit_web_view_evaluate_javascript (view, "location.href = '/sso#signed-in';", -1, NULL, NULL, NULL, completed, &script_pending);
  g_autoptr (GAsyncResult) script_result = await_result (&script_pending, 20);
  g_autoptr (JSCValue) ignored = webkit_web_view_evaluate_javascript_finish (view, script_result, NULL);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!f->sso_requests && !pending && g_get_monotonic_time () < deadline)
    {
      while (g_main_context_iteration (NULL, FALSE))
        {
        }
      g_usleep (1000);
    }
  guint requests = f->sso_requests;
  g_cancellable_cancel (f->cancel);
  g_autoptr (GAsyncResult) result = await_result (&pending, 20);
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_web_flow_run_finish (f->flow, result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_assert_cmpuint (requests, ==, 1);
}
static void
single_submission (Fixture *f, gconstpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autofree char *result = run (f, "trusted", submit, TRUE, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (result, ==, "{\"id\":\"only-once\"}");
  g_assert_cmpuint (f->mutations, ==, 1);
}
static void
cancel_after_submit_unknown (Fixture *f, gconstpointer data)
{
  f->cancel_on_mutation = TRUE;
  g_autoptr (GError) error = NULL;
  g_autofree char *result = run (f, "trusted", submit, TRUE, &error);
  g_assert_null (result);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (f->mutations, ==, 1);
}
static void
redirect_never_submits (Fixture *f, gconstpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autofree char *result = run (f, "redirect", submit, TRUE, &error);
  g_assert_null (result);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
  g_assert_cmpuint (f->mutations, ==, 0);
}
static void
cancel_before_load (Fixture *f, gconstpointer data)
{
  g_cancellable_cancel (f->cancel);
  g_autoptr (GError) error = NULL;
  g_autofree char *result = run (f, "trusted", submit, TRUE, &error);
  g_assert_null (result);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_assert_cmpuint (f->mutations, ==, 0);
}
static void
invalid_response_unknown (Fixture *f, gconstpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autofree char *result = run (f, "trusted", "return '<html>changed page</html>';", TRUE, &error);
  g_assert_null (result);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
}
static void
lost_response_unknown (Fixture *f, gconstpointer data)
{
  f->timeout = 2;
  g_autoptr (GError) error = NULL;
  g_autofree char *result = run (f, "trusted", "await fetch('/mutate', {method: 'POST'}); await new Promise(() => {});", TRUE, &error);
  g_assert_null (result);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (f->mutations, ==, 1);
}
static gboolean
wait_finished (gpointer data)
{
  *(gboolean *) data = TRUE;
  return G_SOURCE_REMOVE;
}
static void
interactive_waits_for_sso (Fixture *f, gconstpointer data)
{
  GAsyncResult *pending = NULL;
  g_autofree char *uri = g_strconcat (f->origin, "trusted", NULL);
  gcal_conference_web_flow_run_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b", uri,
                                      "return '{}';", TRUE, FALSE, NULL, 2, f->cancel, completed, &pending);
  GListModel *windows = gtk_window_get_toplevels ();
  g_autoptr (GtkWindow) window = g_list_model_get_item (windows, g_list_model_get_n_items (windows) - 1);
  gboolean waited = FALSE;
  g_timeout_add (2500, wait_finished, &waited);
  await_flag (&waited, 10);
  g_assert_null (pending);
  GtkWidget *button = find_continue (GTK_WIDGET (window));
  g_assert_nonnull (button);
  g_signal_emit_by_name (button, "clicked");
  g_autoptr (GAsyncResult) result = await_result (&pending, 20);
  g_autoptr (GError) error = NULL;
  g_autofree char *json = gcal_conference_web_flow_run_finish (f->flow, result, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (json, ==, "{}");
}
static void
interactive_load_failure (Fixture *f, gconstpointer data)
{
  f->interactive = TRUE;
  soup_server_disconnect (f->server);
  g_autoptr (GError) error = NULL;
  g_autofree char *result = run (f, "trusted", "return '{}';", FALSE, &error);
  g_assert_null (result);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  /* Exercise queued WebKit work after the error result, with a mapped view. */
  gboolean finished = FALSE;
  g_timeout_add (100, wait_finished, &finished);
  await_flag (&finished, 10);
  g_assert_cmpuint (f->mutations, ==, 0);
}
static void
timeout_stops_late_submission (Fixture *f, gconstpointer data)
{
  GAsyncResult *pending = NULL;
  g_autofree char *uri = g_strconcat (f->origin, "trusted", NULL);
  gcal_conference_web_flow_run_async (f->flow, "887a2fba-60a5-4f88-91ce-c1a113f2732b", uri,
                                      "await new Promise(resolve => setTimeout(resolve, 4000)); return await fetch('/mutate', {method:'POST'}).then(r => r.text());",
                                      FALSE, TRUE, NULL, 2, f->cancel, completed, &pending);
  /* Retain the result, as an ordinary caller may do. Teardown must not depend
   * on the result being finalized or on the promise eventually resolving. */
  g_autoptr (GAsyncResult) retained = await_result (&pending, 20);
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_web_flow_run_finish (f->flow, retained, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_clear_error (&error);
  g_autofree char *next = run (f, "trusted", "return '{\"fresh\":true}';", FALSE, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (next, ==, "{\"fresh\":true}");
  gboolean finished = FALSE;
  g_timeout_add (4500, wait_finished, &finished);
  await_flag (&finished, 15);
  g_assert_cmpuint (f->mutations, ==, 0);
}
int
main (int argc, char **argv)
{
  gtk_test_init (&argc, &argv, NULL);
  /* The suite declares it has no Flatpak portal; WebKit's sandboxed
   * subprocesses need one, inside a Flatpak build and in the native
   * container alike. */
  if (g_strcmp0 (g_getenv ("CALENDAR_TEST_NO_FLATPAK_PORTAL"), "1") == 0)
    {
      g_test_message ("SKIP: this test run has no Flatpak portal for sandboxed WebKit subprocesses");
      return 77;
    }
  g_test_add ("/web-flow/one-submit", Fixture, NULL, setup, single_submission, teardown);
  g_test_add ("/web-flow/cancel-after-submit", Fixture, NULL, setup, cancel_after_submit_unknown, teardown);
  g_test_add ("/web-flow/redirect", Fixture, NULL, setup, redirect_never_submits, teardown);
  g_test_add ("/web-flow/cancel-before-load", Fixture, NULL, setup, cancel_before_load, teardown);
  g_test_add ("/web-flow/invalid-response", Fixture, NULL, setup, invalid_response_unknown, teardown);
  g_test_add ("/web-flow/lost-response", Fixture, NULL, setup, lost_response_unknown, teardown);
  g_test_add ("/web-flow/timeout-stops-late-submit", Fixture, NULL, setup, timeout_stops_late_submission, teardown);
  g_test_add ("/web-flow/interactive-load-failure", Fixture, NULL, setup, interactive_load_failure, teardown);
  g_test_add ("/web-flow/interactive-continue", Fixture, NULL, setup, interactive_waits_for_continue, teardown);
  g_test_add ("/web-flow/interactive-profile-before-subresources", Fixture, NULL, setup, interactive_profile_before_subresources, teardown);
  g_test_add ("/web-flow/interactive-profile-late-model", Fixture, NULL, setup, interactive_profile_when_model_arrives_late, teardown);
  g_test_add ("/web-flow/interactive-profile-no-model", Fixture, NULL, setup, interactive_profile_without_model_times_out, teardown);
  g_test_add ("/web-flow/interactive-page-world-http-error", Fixture, NULL, setup, interactive_page_world_rejects_http_error, teardown);
  g_test_add ("/web-flow/interactive-page-world-redirect", Fixture, NULL, setup, interactive_page_world_rejects_redirect, teardown);
  g_test_add ("/web-flow/interactive-sso-fragment", Fixture, NULL, setup, interactive_sso_fragment, teardown);
  g_test_add ("/web-flow/interactive-sso-wait", Fixture, NULL, setup, interactive_waits_for_sso, teardown);
  g_test_add ("/web-flow/interactive-view-transition", Fixture, NULL, setup, interactive_view_transition, teardown);
  g_test_add ("/web-flow/interactive-page-script-timeout", Fixture, NULL, setup, interactive_page_script_timeout, teardown);
  g_test_add ("/web-flow/provider-page-world", Fixture, NULL, setup, provider_page_world, teardown);
  return g_test_run ();
}
