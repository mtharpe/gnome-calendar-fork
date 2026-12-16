/* SPDX-License-Identifier: GPL-3.0-or-later */
#define G_LOG_DOMAIN "GcalConferenceWebFlow"
#include "gcal-conference-web-flow.h"
#include <glib/gi18n.h>
#include <json-glib/json-glib.h>

struct _GcalConferenceWebFlow
{
  GObject parent_instance;
  GcalConferenceWebSessions *sessions;
};
typedef struct
{
  char *uuid, *uri, *script;
  WebKitWebView *view;
  GtkWindow *window;
  GtkWidget *continue_button;
  char *result_json;
  gboolean result_cancelled, confirmed;
  GcalConferenceError result_reason;
  GCancellable *internal;
  GSource *timeout_source, *early_retry_source;
  guint timeout_seconds;
  gulong cancelled;
  gboolean interactive, mutating, invoked, done, page_world;
  gboolean target_committed, load_finished, allow_loopback;
  gint loopback_port;
  guint generation;
} FlowRun;
G_DEFINE_FINAL_TYPE (GcalConferenceWebFlow, gcal_conference_web_flow, G_TYPE_OBJECT)
static void start_timeout (GTask *task);
static void probe_early (GTask *task);
static void schedule_early_retry (GTask *task);
static void
finalize (GObject *object)
{
  g_clear_object (&GCAL_CONFERENCE_WEB_FLOW (object)->sessions);
  G_OBJECT_CLASS (gcal_conference_web_flow_parent_class)->finalize (object);
}
static void
gcal_conference_web_flow_class_init (GcalConferenceWebFlowClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = finalize;
}
static void
gcal_conference_web_flow_init (GcalConferenceWebFlow *self)
{
}
GcalConferenceWebFlow *
gcal_conference_web_flow_new (GcalConferenceWebSessions *sessions)
{
  GcalConferenceWebFlow *self = g_object_new (GCAL_TYPE_CONFERENCE_WEB_FLOW, NULL);
  self->sessions = g_object_ref (sessions);
  return self;
}
static void
clear_source (GSource **source)
{
  if (*source)
    {
      g_source_destroy (*source);
      g_clear_pointer (source, g_source_unref);
    }
}
static void
run_free (FlowRun *run)
{
  clear_source (&run->timeout_source);
  clear_source (&run->early_retry_source);
  g_clear_object (&run->view);
  g_clear_object (&run->window);
  g_clear_object (&run->internal);
  g_free (run->uuid);
  g_free (run->uri);
  g_free (run->script);
  g_free (run->result_json);
  g_free (run);
}
static gboolean
teardown_idle (gpointer data)
{
  GTask *task = data;
  FlowRun *run = g_task_get_task_data (task);
  g_cancellable_cancel (run->internal);
  webkit_web_view_stop_loading (run->view);
  /* Cancelling an async JavaScript result does not stop its executing promise.
   * Each flow has its own WebContext/process group, so terminating this process
   * cannot interrupt another identity. Stop it before releasing the lease. */
  webkit_web_view_terminate_web_process (run->view);
  gtk_window_destroy (run->window);
  g_clear_object (&run->view);
  GcalConferenceWebFlow *self = g_task_get_source_object (task);
  gcal_conference_web_sessions_release (self->sessions, run->uuid);
  if (run->result_json)
    g_task_return_pointer (task, g_steal_pointer (&run->result_json), g_free);
  else if (run->mutating && run->invoked)
    g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "The conference website operation was not confirmed; do not submit it again");
  else if (run->result_cancelled)
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Conference website operation cancelled");
  else
    g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, run->result_reason, "The conference website flow could not be completed");
  g_object_unref (task); /* Lifetime reference held since the flow was started. */
  return G_SOURCE_REMOVE;
}
static void
finish (GTask *task, char *json, gboolean cancelled, GcalConferenceError reason)
{
  FlowRun *run = g_task_get_task_data (task);
  if (run->done)
    {
      g_free (json);
      return;
    }
  run->done = TRUE;
  run->result_json = json;
  run->result_cancelled = cancelled;
  run->result_reason = reason;
  clear_source (&run->timeout_source);
  clear_source (&run->early_retry_source);
  if (run->cancelled)
    {
      g_cancellable_disconnect (g_task_get_cancellable (task), run->cancelled);
      run->cancelled = 0;
    }
  g_signal_handlers_disconnect_by_data (run->view, task);
  g_signal_handlers_disconnect_by_data (run->window, task);
  if (run->continue_button)
    g_signal_handlers_disconnect_by_data (run->continue_button, task);
  /* A mapped WebView can still be inside WebKit's IPC/signal dispatch here.
   * Destroy it after that stack returns, retaining the UUID lease until teardown. */
  GSource *idle = g_idle_source_new ();
  g_source_set_callback (idle, teardown_idle, g_object_ref (task), g_object_unref);
  g_source_attach (idle, g_task_get_context (task));
  g_source_unref (idle);
}
static void
continue_signin (GtkButton *button, GTask *task)
{
  FlowRun *run = g_task_get_task_data (task);
  if (run->done || run->confirmed)
    return;
  run->confirmed = TRUE;
  start_timeout (task);
  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  /* Zoom SSO may land on its dashboard. Return to the adapter's exact target
   * only after the user confirms the full organization sign-in has finished. */
  if (!webkit_web_view_is_loading (run->view) ||
      g_strcmp0 (webkit_web_view_get_uri (run->view), run->uri))
    webkit_web_view_load_uri (run->view, run->uri);
  else
    probe_early (task);
}
static gboolean
cancel_idle (gpointer data)
{
  finish (data, NULL, TRUE, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  return G_SOURCE_REMOVE;
}
static void
cancelled (GCancellable *cancel, GTask *task)
{
  /* Cancellation can arrive from another thread. Always queue it, so finish()
   * may disconnect this handler without deadlocking inside cancellation. */
  GSource *source = g_idle_source_new ();
  g_source_set_callback (source, cancel_idle, g_object_ref (task), g_object_unref);
  g_source_attach (source, g_task_get_context (task));
  g_source_unref (source);
}
static gboolean
timed_out (gpointer data)
{
  FlowRun *run = g_task_get_task_data (data);
  clear_source (&run->timeout_source);
  finish (data, NULL, FALSE, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  return G_SOURCE_REMOVE;
}
static void
start_timeout (GTask *task)
{
  FlowRun *run = g_task_get_task_data (task);
  clear_source (&run->timeout_source);
  GSource *source = g_timeout_source_new_seconds (run->timeout_seconds);
  g_source_set_callback (source, timed_out, g_object_ref (task), g_object_unref);
  g_source_attach (source, g_task_get_context (task));
  run->timeout_source = source;
}
static gboolean
closed (GtkWindow *window, GTask *task)
{
  finish (task, NULL, TRUE, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  return TRUE;
}
static gboolean
allowed_uri (const char *text, gboolean allow_fragment, gboolean allow_loopback, gint pinned_port)
{
  g_autoptr (GUri) uri = text ? g_uri_parse (text, G_URI_FLAGS_NONE, NULL) : NULL;
  const char *host = uri ? g_uri_get_host (uri) : NULL;
  const char *scheme = uri ? g_uri_get_scheme (uri) : NULL;
  if (!uri || !host || !*host || g_uri_get_userinfo (uri) || (!allow_fragment && g_uri_get_fragment (uri)))
    return FALSE;
  if (g_strcmp0 (scheme, "https") == 0)
    return TRUE;
  if (allow_loopback && g_strcmp0 (scheme, "http") == 0 && g_strcmp0 (host, "127.0.0.1") == 0)
    return pinned_port < 0 || g_uri_get_port (uri) == pinned_port;
  return FALSE;
}
static gboolean
policy (WebKitWebView *view, WebKitPolicyDecision *decision, WebKitPolicyDecisionType type, GTask *task)
{
  FlowRun *run = g_task_get_task_data (task);
  if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION || type == WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION)
    {
      WebKitNavigationAction *action = webkit_navigation_policy_decision_get_navigation_action (WEBKIT_NAVIGATION_POLICY_DECISION (decision));
      const char *uri = webkit_uri_request_get_uri (webkit_navigation_action_get_request (action));
      /* Never launch an external app, file or browser from a website flow. */
      if (type == WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION ||
          !allowed_uri (uri, TRUE, run->allow_loopback, run->loopback_port))
        {
          webkit_policy_decision_ignore (decision);
          return TRUE;
        }
    }
  return FALSE;
}
typedef struct
{
  GTask *task;
  guint generation;
  gboolean early;
} ScriptCall;
static void finish_loaded (GTask *task);
static guint
response_status (WebKitWebView *view)
{
  WebKitWebResource *resource = webkit_web_view_get_main_resource (view);
  WebKitURIResponse *response = resource ? webkit_web_resource_get_response (resource) : NULL;
  return response ? webkit_uri_response_get_status_code (response) : 0;
}
static void
on_script (GObject *source, GAsyncResult *result, gpointer data)
{
  ScriptCall *call = data;
  g_autoptr (GTask) task = call->task;
  guint generation = call->generation;
  gboolean early = call->early;
  g_free (call);
  FlowRun *run = g_task_get_task_data (task);
  g_autoptr (JSCValue) value = webkit_web_view_call_async_javascript_function_finish (WEBKIT_WEB_VIEW (source), result, NULL);
  if (run->done || (run->interactive && generation != run->generation))
    return;
  g_autofree char *text = value && jsc_value_is_string (value) ? jsc_value_to_string (value) : NULL;
  g_autoptr (JsonParser) parser = json_parser_new ();
  JsonNode *root = NULL;
  gboolean valid = text && strlen (text) <= 1024 * 1024 && json_parser_load_from_data (parser, text, -1, NULL) &&
                   (root = json_parser_get_root (parser)) != NULL && JSON_NODE_HOLDS_OBJECT (root) &&
                   !g_strcmp0 (webkit_web_view_get_uri (run->view), run->uri);
  /* A profile can be ready before a slow image or enterprise resource ends
   * the page load. Accept an early identity, but retry an early error: the
   * profile model may still be filling in, and the page may withhold
   * WEBKIT_LOAD_FINISHED behind a subresource it holds open. */
  if (early && (!valid || json_object_has_member (json_node_get_object (root), "error")))
    {
      run->invoked = FALSE;
      finish_loaded (task);
      if (!run->done && !run->invoked && !run->load_finished)
        schedule_early_retry (task);
      return;
    }
  if (!valid)
    finish (task, NULL, FALSE, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  else
    finish (task, g_steal_pointer (&text), FALSE, 0);
}
/* The early read can precede the page's own model, so an early error is not
 * final while the exact target document is still loading. Retry it there: the
 * page's load-finished event is not guaranteed (a held subresource), and the
 * flow's own timer bounds these retries. */
static gboolean
retry_early_probe (gpointer data)
{
  GTask *task = data;
  FlowRun *run = g_task_get_task_data (task);
  clear_source (&run->early_retry_source);
  probe_early (task);
  return G_SOURCE_REMOVE;
}
static void
schedule_early_retry (GTask *task)
{
  FlowRun *run = g_task_get_task_data (task);
  if (run->early_retry_source)
    return;
  GSource *source = g_timeout_source_new (500);
  g_source_set_callback (source, retry_early_probe, g_object_ref (task), g_object_unref);
  g_source_attach (source, g_task_get_context (task));
  run->early_retry_source = source;
}
static void
invoke_script (GTask *task, gboolean early)
{
  FlowRun *run = g_task_get_task_data (task);
  g_autofree char *script = early
    ? g_strconcat ("if (document.readyState === 'loading') "
                   "await new Promise(resolve => document.addEventListener('DOMContentLoaded', resolve, {once:true}));\n",
                   run->script, NULL)
    : NULL;
  ScriptCall *call = g_new0 (ScriptCall, 1);
  call->task = g_object_ref (task);
  call->generation = run->generation;
  call->early = early;
  run->invoked = TRUE;
  webkit_web_view_call_async_javascript_function (run->view, script ? script : run->script, -1, NULL,
                                                  run->page_world ? NULL : "calendar-provider", NULL,
                                                  run->internal, on_script, call);
}
static void
probe_early (GTask *task)
{
  FlowRun *run = g_task_get_task_data (task);
  if (run->done || !run->interactive || !run->page_world || run->mutating ||
      !run->confirmed || !run->target_committed || run->invoked ||
      g_strcmp0 (webkit_web_view_get_uri (run->view), run->uri))
    return;
  guint status = response_status (run->view);
  if (status >= 200 && status < 300)
    invoke_script (task, TRUE);
}
static void
reset_continue (GTask *task)
{
  FlowRun *run = g_task_get_task_data (task);
  run->generation++;
  run->invoked = FALSE;
  run->confirmed = FALSE;
  run->target_committed = FALSE;
  run->load_finished = FALSE;
  clear_source (&run->early_retry_source);
  clear_source (&run->timeout_source);
  gtk_widget_set_sensitive (run->continue_button, TRUE);
}
static void
finish_loaded (GTask *task)
{
  FlowRun *run = g_task_get_task_data (task);
  if (run->done || run->invoked || !run->load_finished || (run->interactive && !run->confirmed))
    return;
  if (g_strcmp0 (webkit_web_view_get_uri (run->view), run->uri))
    {
      if (!run->interactive)
        finish (task, NULL, FALSE, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
      else
        reset_continue (task);
      return;
    }
  guint status = response_status (run->view);
  if (status < 200 || status >= 300)
    {
      g_debug ("Conference website returned HTTP status %u", status);
      finish (task, NULL, FALSE, status == 401 || status == 403 ? GCAL_CONFERENCE_ERROR_AUTH_REQUIRED : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
      return;
    }
  invoke_script (task, FALSE);
}
static void
loaded (WebKitWebView *view, WebKitLoadEvent event, GTask *task)
{
  FlowRun *run = g_task_get_task_data (task);
  if (run->done)
    return;
  if (event == WEBKIT_LOAD_STARTED || event == WEBKIT_LOAD_REDIRECTED)
    {
      run->target_committed = FALSE;
      run->load_finished = FALSE;
      clear_source (&run->early_retry_source);
      if (run->interactive && run->page_world && !run->mutating)
        {
          run->generation++;
          run->invoked = FALSE;
        }
      return;
    }
  if (event == WEBKIT_LOAD_COMMITTED)
    {
      run->target_committed = !g_strcmp0 (webkit_web_view_get_uri (view), run->uri);
      probe_early (task);
      return;
    }
  if (event != WEBKIT_LOAD_FINISHED)
    return;
  run->load_finished = TRUE;
  clear_source (&run->early_retry_source);
  if (run->interactive && run->confirmed && g_strcmp0 (webkit_web_view_get_uri (view), run->uri))
    {
      reset_continue (task);
      return;
    }
  finish_loaded (task);
}
static gboolean
load_failed (WebKitWebView *view, WebKitLoadEvent event, const char *uri, GError *error, GTask *task)
{
  FlowRun *run = g_task_get_task_data (task);
  if (run->interactive && (!run->invoked || (run->page_world && !run->mutating)) &&
      (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
       g_error_matches (error, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED) ||
       g_error_matches (error, WEBKIT_POLICY_ERROR, WEBKIT_POLICY_ERROR_FRAME_LOAD_INTERRUPTED_BY_POLICY_CHANGE)))
    return TRUE;
  g_debug ("Conference website load failed (%s:%d)", g_quark_to_string (error->domain), error->code);
  finish (task, NULL, FALSE, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  return TRUE;
}
static void
terminated (WebKitWebView *view, WebKitWebProcessTerminationReason reason, GTask *task)
{
  g_debug ("Conference website process terminated (reason %u)", reason);
  finish (task, NULL, FALSE, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
}
static void
run_flow_async (GcalConferenceWebFlow *self, gboolean page_world, const char *uuid, const char *uri, const char *script, gboolean interactive, gboolean mutating, GtkWindow *parent, guint timeout_seconds, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  GTask *task = g_task_new (self, cancel, callback, data);
  g_task_set_source_tag (task, page_world ? gcal_conference_web_flow_run_page_async : gcal_conference_web_flow_run_async);
  g_task_set_check_cancellable (task, FALSE);
  g_autoptr (GError) error = NULL;
  if (g_task_return_error_if_cancelled (task))
    {
      g_object_unref (task);
      return;
    }
  if (!allowed_uri (uri, FALSE, TRUE, -1) || !script || !*script || (interactive && mutating) || !timeout_seconds || timeout_seconds > 600)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Invalid conference website flow");
      g_object_unref (task);
      return;
    }
  g_autoptr (WebKitNetworkSession) session = gcal_conference_web_sessions_acquire (self->sessions, uuid, &error);
  if (!session)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      g_object_unref (task);
      return;
    }
  FlowRun *run = g_new0 (FlowRun, 1);
  run->uuid = g_strdup (uuid);
  run->uri = g_strdup (uri);
  run->script = g_strdup (script);
  run->interactive = interactive;
  run->mutating = mutating;
  run->page_world = page_world;
  run->timeout_seconds = timeout_seconds;
  g_autoptr (GUri) target_uri = g_uri_parse (uri, G_URI_FLAGS_NONE, NULL);
  run->allow_loopback = target_uri && g_strcmp0 (g_uri_get_scheme (target_uri), "http") == 0 &&
                        g_strcmp0 (g_uri_get_host (target_uri), "127.0.0.1") == 0 &&
                        g_uri_get_port (target_uri) > 0;
  run->loopback_port = run->allow_loopback ? g_uri_get_port (target_uri) : -1;
  run->internal = g_cancellable_new ();
  g_task_set_task_data (task, run, (GDestroyNotify) run_free);
  /* Keep WebKit's normal compositing policy. Modern sign-in pages use view
   * transitions even without video; forcing NEVER aborts FrameRenderer in 2.54. */
  g_autoptr (WebKitWebContext) context = webkit_web_context_new ();
  run->view = g_object_ref_sink (g_object_new (WEBKIT_TYPE_WEB_VIEW, "network-session", session,
                                               "web-context", context, NULL));
  run->window = g_object_ref_sink (GTK_WINDOW (gtk_window_new ()));
  gtk_window_set_title (run->window, _ ("Conference Sign-In"));
  gtk_window_set_default_size (run->window, 900, 760);
  gtk_window_set_child (run->window, GTK_WIDGET (run->view));
  if (interactive)
    {
      GtkWidget *header = gtk_header_bar_new ();
      GtkWidget *title = gtk_label_new (_ ("Sign in, then Continue"));
      gtk_header_bar_set_title_widget (GTK_HEADER_BAR (header), title);
      run->continue_button = gtk_button_new_with_label (_ ("Continue"));
      gtk_widget_add_css_class (run->continue_button, "suggested-action");
      gtk_header_bar_pack_end (GTK_HEADER_BAR (header), run->continue_button);
      gtk_window_set_titlebar (run->window, header);
      g_signal_connect (run->continue_button, "clicked", G_CALLBACK (continue_signin), task);
    }
  if (parent)
    {
      gtk_window_set_transient_for (run->window, parent);
      gtk_window_set_modal (run->window, TRUE);
    }
  /* Keep the browser's normal user agent and TLS handling. No provider-specific
   * fingerprint spoofing or sandbox bypasses are used by the application. */
  g_signal_connect (run->view, "load-changed", G_CALLBACK (loaded), task);
  g_signal_connect (run->view, "load-failed", G_CALLBACK (load_failed), task);
  g_signal_connect (run->view, "web-process-terminated", G_CALLBACK (terminated), task);
  g_signal_connect (run->view, "decide-policy", G_CALLBACK (policy), task);
  g_signal_connect (run->window, "close-request", G_CALLBACK (closed), task);
  if (!interactive)
    start_timeout (task);
  if (cancel)
    run->cancelled = g_cancellable_connect (cancel, G_CALLBACK (cancelled), g_object_ref (task), g_object_unref);
  webkit_web_view_load_uri (run->view, uri);
  if (interactive)
    gtk_window_present (run->window);
}
void
gcal_conference_web_flow_run_async (GcalConferenceWebFlow *self, const char *uuid, const char *uri, const char *script, gboolean interactive, gboolean mutating, GtkWindow *parent, guint timeout_seconds, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  run_flow_async (self, FALSE, uuid, uri, script, interactive, mutating, parent, timeout_seconds, cancel, callback, data);
}
void
gcal_conference_web_flow_run_page_async (GcalConferenceWebFlow *self, const char *uuid, const char *uri, const char *script, gboolean interactive, gboolean mutating, GtkWindow *parent, guint timeout_seconds, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  run_flow_async (self, TRUE, uuid, uri, script, interactive, mutating, parent, timeout_seconds, cancel, callback, data);
}

char *
gcal_conference_web_flow_run_finish (GcalConferenceWebFlow *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  gpointer tag = g_task_get_source_tag (G_TASK (result));
  g_return_val_if_fail (tag == gcal_conference_web_flow_run_async || tag == gcal_conference_web_flow_run_page_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}
