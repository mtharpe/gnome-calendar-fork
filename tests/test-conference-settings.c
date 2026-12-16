/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-manager.h"
#include "gcal-conference-account-page.h"
#include "gcal-conference-calendar-service.h"
#include "gcal-conference-meetings-page.h"
#include <sqlite3.h>
#include "gcal-conference-settings.h"
#include "gcal-conference-test-calendar.h"
#include "gcal-conference-test-provider.h"
#include <glib/gstdio.h>

/* Local authentication double: the manager remains real, only interactive
 * provider sign-in and browser-data removal are controlled here. */
typedef struct
{
  GObject parent_instance;
  GTask *pending;
  char *uuid;
  char *subject;
  gboolean purge_failed;
  gboolean auth_only;
  const char *id;
  guint purges;
  /* hold_disconnect: sign-out waits in disconnecting until the test finishes it. */
  gboolean hold_disconnect;
  GTask *disconnecting;
  /* hold_delete: meeting cleanup waits in deleting until the test finishes it. */
  gboolean hold_delete;
  GTask *deleting;
} LocalProvider;
typedef GObjectClass LocalProviderClass;
static void local_iface_init (GcalConferenceProviderInterface *iface);
G_DEFINE_TYPE_WITH_CODE (LocalProvider, local_provider, G_TYPE_OBJECT, G_IMPLEMENT_INTERFACE (GCAL_TYPE_CONFERENCE_PROVIDER, local_iface_init))
static const char *
local_id (GcalConferenceProvider *p)
{
  return ((LocalProvider *) p)->id ? ((LocalProvider *) p)->id : "zoom";
}
static GcalConferenceCapabilities
local_caps (GcalConferenceProvider *p)
{
  LocalProvider *self = (LocalProvider *) p;
  if (self->auth_only)
    return 0;
  return GCAL_CONFERENCE_CAPABILITY_CREATE | (self->hold_delete ? GCAL_CONFERENCE_CAPABILITY_DELETE : 0);
}
static void
local_connect (GcalConferenceProvider *p, const char *uuid, GcalConferenceConnection *existing, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  LocalProvider *self = (LocalProvider *) p;
  self->pending = g_task_new (p, cancel, callback, data);
  g_task_set_check_cancellable (self->pending, FALSE);
  g_task_set_source_tag (self->pending, gcal_conference_provider_connect_async);
  g_free (self->uuid);
  self->uuid = g_strdup (uuid);
}
static void
local_disconnect (GcalConferenceProvider *p, GcalConferenceConnection *connection, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (p, cancel, callback, data);
  g_task_set_source_tag (task, gcal_conference_provider_disconnect_async);
  ((LocalProvider *) p)->purges++;
  if (((LocalProvider *) p)->hold_disconnect)
    {
      g_set_object (&((LocalProvider *) p)->disconnecting, task);
      return;
    }
  if (((LocalProvider *) p)->purge_failed)
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Browser storage unavailable");
  else
    g_task_return_boolean (task, TRUE);
}
static void
local_delete (GcalConferenceProvider *p, GcalConferenceConnection *connection, const GcalConferenceResource *resource,
              GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (p, cancel, callback, data);
  g_task_set_source_tag (task, gcal_conference_provider_delete_async);
  if (((LocalProvider *) p)->hold_delete)
    {
      g_set_object (&((LocalProvider *) p)->deleting, task);
      return;
    }
  g_task_return_boolean (task, TRUE);
}
static void
local_iface_init (GcalConferenceProviderInterface *iface)
{
  iface->get_id = local_id;
  iface->get_capabilities = local_caps;
  iface->connect_async = local_connect;
  iface->disconnect_async = local_disconnect;
  iface->delete_async = local_delete;
}
static void
local_finalize (GObject *object)
{
  LocalProvider *self = (LocalProvider *) object;
  g_clear_object (&self->pending);
  g_clear_object (&self->disconnecting);
  g_clear_object (&self->deleting);
  g_free (self->uuid);
  g_free (self->subject);
  G_OBJECT_CLASS (local_provider_parent_class)->finalize (object);
}
static void
local_provider_class_init (LocalProviderClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = local_finalize;
}
static void
local_provider_init (LocalProvider *self)
{
  self->subject = g_strdup ("verified-subject");
}
static void
local_complete (LocalProvider *self)
{
  g_autoptr (GTask) task = g_steal_pointer (&self->pending);
  GcalConferenceConnection *connection = gcal_conference_connection_new (self->uuid, local_id (GCAL_CONFERENCE_PROVIDER (self)), self->subject,
                                                                         "issuer", "local@example.org", "Local identity", NULL);
  g_task_return_pointer (task, connection, g_object_unref);
}

/* Calendar clients are online unless a test says otherwise. */
static gboolean calendars_offline;
gboolean __wrap_e_client_is_online (EClient *client);
gboolean
__wrap_e_client_is_online (EClient *client)
{
  return !calendars_offline;
}

/* Records what the Connect an Account rows ask the manager and the desktop to do. */
typedef struct
{
  guint connects;
  char *provider, *account_key;
  gint launches;
  gboolean launched_on_main_thread;
  char *panel, *action;
} ConnectLog;
static ConnectLog connect_log;
static void
connect_log_reset (void)
{
  g_free (connect_log.provider);
  g_free (connect_log.account_key);
  g_free (connect_log.panel);
  g_free (connect_log.action);
  memset (&connect_log, 0, sizeof (connect_log));
}
void __wrap_gcal_util_launch_gnome_settings (GDBusConnection *connection, const gchar *panel_id, const gchar *action);
void
__wrap_gcal_util_launch_gnome_settings (GDBusConnection *connection, const gchar *panel_id, const gchar *action)
{
  g_free (connect_log.panel);
  g_free (connect_log.action);
  connect_log.panel = g_strdup (panel_id);
  connect_log.action = g_strdup (action);
  connect_log.launched_on_main_thread = g_main_context_is_owner (g_main_context_default ());
  g_atomic_int_inc (&connect_log.launches);
}
/* Counts every D-Bus request Calendar's code makes to GNOME Online Accounts. */
static guint online_accounts_calls;
static void
count_online_accounts (const char *a, const char *b)
{
  if ((a && strstr (a, "OnlineAccounts")) || (b && strstr (b, "OnlineAccounts")))
    online_accounts_calls++;
}
void __real_g_dbus_connection_call (GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *, GVariant *, const GVariantType *, GDBusCallFlags, gint, GCancellable *, GAsyncReadyCallback, gpointer);
void __wrap_g_dbus_connection_call (GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *, GVariant *, const GVariantType *, GDBusCallFlags, gint, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_g_dbus_connection_call (GDBusConnection *connection, const gchar *bus_name, const gchar *object_path, const gchar *interface_name, const gchar *method_name, GVariant *parameters,
                               const GVariantType *reply_type, GDBusCallFlags flags, gint timeout, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  count_online_accounts (bus_name, interface_name);
  __real_g_dbus_connection_call (connection, bus_name, object_path, interface_name, method_name, parameters, reply_type, flags, timeout, cancellable, callback, data);
}
GVariant *__real_g_dbus_connection_call_sync (GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *, GVariant *, const GVariantType *, GDBusCallFlags, gint, GCancellable *, GError **);
GVariant *__wrap_g_dbus_connection_call_sync (GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *, GVariant *, const GVariantType *, GDBusCallFlags, gint, GCancellable *, GError **);
GVariant *
__wrap_g_dbus_connection_call_sync (GDBusConnection *connection, const gchar *bus_name, const gchar *object_path, const gchar *interface_name, const gchar *method_name, GVariant *parameters,
                                    const GVariantType *reply_type, GDBusCallFlags flags, gint timeout, GCancellable *cancellable, GError **error)
{
  count_online_accounts (bus_name, interface_name);
  return __real_g_dbus_connection_call_sync (connection, bus_name, object_path, interface_name, method_name, parameters, reply_type, flags, timeout, cancellable, error);
}
GDBusProxy *__real_g_dbus_proxy_new_for_bus_sync (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const gchar *, const gchar *, const gchar *, GCancellable *, GError **);
GDBusProxy *__wrap_g_dbus_proxy_new_for_bus_sync (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const gchar *, const gchar *, const gchar *, GCancellable *, GError **);
GDBusProxy *
__wrap_g_dbus_proxy_new_for_bus_sync (GBusType type, GDBusProxyFlags flags, GDBusInterfaceInfo *info, const gchar *name, const gchar *path, const gchar *interface_name, GCancellable *cancellable, GError **error)
{
  count_online_accounts (name, interface_name);
  return __real_g_dbus_proxy_new_for_bus_sync (type, flags, info, name, path, interface_name, cancellable, error);
}
GDBusProxy *__real_g_dbus_proxy_new_sync (GDBusConnection *, GDBusProxyFlags, GDBusInterfaceInfo *, const gchar *, const gchar *, const gchar *, GCancellable *, GError **);
GDBusProxy *__wrap_g_dbus_proxy_new_sync (GDBusConnection *, GDBusProxyFlags, GDBusInterfaceInfo *, const gchar *, const gchar *, const gchar *, GCancellable *, GError **);
GDBusProxy *
__wrap_g_dbus_proxy_new_sync (GDBusConnection *connection, GDBusProxyFlags flags, GDBusInterfaceInfo *info, const gchar *name, const gchar *path, const gchar *interface_name, GCancellable *cancellable, GError **error)
{
  count_online_accounts (name, interface_name);
  return __real_g_dbus_proxy_new_sync (connection, flags, info, name, path, interface_name, cancellable, error);
}
void __real_gcal_conference_manager_connect_for_account_async (GcalConferenceManager *, const char *, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void __wrap_gcal_conference_manager_connect_for_account_async (GcalConferenceManager *, const char *, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_gcal_conference_manager_connect_for_account_async (GcalConferenceManager *manager, const char *provider, const char *account_key, const char *existing_uuid, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  connect_log.connects++;
  g_free (connect_log.provider);
  g_free (connect_log.account_key);
  connect_log.provider = g_strdup (provider);
  connect_log.account_key = g_strdup (account_key);
  __real_gcal_conference_manager_connect_for_account_async (manager, provider, account_key, existing_uuid, cancellable, callback, data);
}

/* The user's choice for a split waiting for one (#11): recorded, completed by
 * the test. */
static struct { guint calls; GcalConferenceSplitChoice choice; char *uuid; GTask *task; guint alerts; } split_log;
void __wrap_gcal_conference_manager_resolve_split_async (GcalConferenceManager *, const char *, GcalConferenceSplitChoice, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean __wrap_gcal_conference_manager_resolve_split_finish (GcalConferenceManager *, GAsyncResult *, GError **);
void __real_gcal_conference_ui_alert (GtkWidget *, const char *, const char *);
void __wrap_gcal_conference_ui_alert (GtkWidget *, const char *, const char *);
void
__wrap_gcal_conference_manager_resolve_split_async (GcalConferenceManager *manager, const char *uuid, GcalConferenceSplitChoice choice,
                                                    GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  split_log.calls++;
  split_log.choice = choice;
  g_free (split_log.uuid); split_log.uuid = g_strdup (uuid);
  g_clear_object (&split_log.task);
  split_log.task = g_task_new (manager, cancellable, callback, data);
}
gboolean
__wrap_gcal_conference_manager_resolve_split_finish (GcalConferenceManager *manager, GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}
void
__wrap_gcal_conference_ui_alert (GtkWidget *widget, const char *title, const char *detail)
{
  split_log.alerts++;
  __real_gcal_conference_ui_alert (widget, title, detail);
}
/* The user's word on a move Calendar cannot prove (#34): recorded, completed
 * by the test. */
static struct { guint calls; GcalConferenceOutcomeChoice choice; char *uuid; GTask *task; } outcome_log;
void __wrap_gcal_conference_manager_resolve_outcome_async (GcalConferenceManager *, const char *, GcalConferenceOutcomeChoice, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean __wrap_gcal_conference_manager_resolve_outcome_finish (GcalConferenceManager *, GAsyncResult *, GError **);
void
__wrap_gcal_conference_manager_resolve_outcome_async (GcalConferenceManager *manager, const char *uuid, GcalConferenceOutcomeChoice choice,
                                                      GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  outcome_log.calls++;
  outcome_log.choice = choice;
  g_free (outcome_log.uuid); outcome_log.uuid = g_strdup (uuid);
  g_clear_object (&outcome_log.task);
  outcome_log.task = g_task_new (manager, cancellable, callback, data);
}
gboolean
__wrap_gcal_conference_manager_resolve_outcome_finish (GcalConferenceManager *manager, GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}
/* A confirmation dialog, answered by the test when it intercepts them. */
static struct { gboolean intercept; guint shown; AdwAlertDialog *dialog; GAsyncReadyCallback callback; gpointer data; const char *response; } dialog_log;
void __real_adw_alert_dialog_choose (AdwAlertDialog *, GtkWidget *, GCancellable *, GAsyncReadyCallback, gpointer);
void __wrap_adw_alert_dialog_choose (AdwAlertDialog *, GtkWidget *, GCancellable *, GAsyncReadyCallback, gpointer);
const char *__real_adw_alert_dialog_choose_finish (AdwAlertDialog *, GAsyncResult *);
const char *__wrap_adw_alert_dialog_choose_finish (AdwAlertDialog *, GAsyncResult *);
void
__wrap_adw_alert_dialog_choose (AdwAlertDialog *dialog, GtkWidget *parent, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  if (!dialog_log.intercept)
    {
      __real_adw_alert_dialog_choose (dialog, parent, cancellable, callback, data);
      return;
    }
  dialog_log.shown++;
  g_clear_object (&dialog_log.dialog);
  dialog_log.dialog = g_object_ref_sink (dialog);
  dialog_log.callback = callback;
  dialog_log.data = data;
}
const char *
__wrap_adw_alert_dialog_choose_finish (AdwAlertDialog *dialog, GAsyncResult *result)
{
  return dialog_log.intercept ? dialog_log.response : __real_adw_alert_dialog_choose_finish (dialog, result);
}
static void
answer_dialog (const char *response)
{
  g_autoptr (GTask) task = g_task_new (dialog_log.dialog, NULL, NULL, NULL);
  dialog_log.response = response;
  dialog_log.callback (G_OBJECT (dialog_log.dialog), G_ASYNC_RESULT (task), dialog_log.data);
  while (g_main_context_iteration (NULL, FALSE))
    ;
}

typedef struct
{
  char *directory, *path;
  GcalConferenceStore *store;
  GcalConferenceManager *manager;
  GcalManager *calendar_manager;
  GListStore *calendars, *sources;
  GcalConferenceConnection *connection;
  GcalConferenceCredentials *credentials;
  GcalConferenceOAuth *oauth;
} Fixture;
static void
completed (GObject *source, GAsyncResult *result, gpointer data)
{
  *(GAsyncResult **) data = g_object_ref (result);
}
static GAsyncResult *
await_result (GAsyncResult **result)
{
  while (!*result)
    g_main_context_iteration (NULL, TRUE);
  return g_steal_pointer (result);
}
static void
setup (Fixture *f, gconstpointer data)
{
  f->directory = g_dir_make_tmp ("calendar-settings-XXXXXX", NULL);
  f->path = g_build_filename (f->directory, "conference.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  f->store = gcal_conference_store_new (file, NULL);
  f->calendars = gcal_test_calendar_model_new ();
  f->sources = g_list_store_new (E_TYPE_SOURCE);
  for (guint i = 0; i < 2; i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), i);
      /* Local calendars: a miss is their own store's, so a meeting they don't
       * have is "not found" (#33). A test of a server calendar says so. */
      e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (calendar), E_SOURCE_EXTENSION_CALENDAR), "local");
      g_list_store_append (f->sources, gcal_calendar_get_source (calendar));
    }
  g_autoptr (GcalCalendarWriteBackend) backend = gcal_calendar_write_backend_new (G_LIST_MODEL (f->calendars));
  f->calendar_manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", backend, NULL);
  GListStore *model = G_LIST_STORE (gcal_manager_get_calendars_model (f->calendar_manager));
  for (guint i = 0; i < 2; i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), i);
      g_list_store_append (model, calendar);
    }
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  g_autoptr (GcalConferenceProvider) provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE);
  gcal_conference_manager_add_provider (f->manager, provider);
  f->connection = gcal_conference_connection_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", "zoom", "verified-subject", "issuer", "different-email@example.org", "Verified name", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, f->connection, NULL));
  f->credentials = gcal_test_conference_credentials_new ();
  g_autoptr (GcalConferenceHttp) http = gcal_test_conference_http_new ();
  f->oauth = gcal_conference_oauth_new (http, f->credentials, f->store);
  gcal_conference_manager_set_oauth (f->manager, f->oauth);
}
static void
teardown (Fixture *f, gconstpointer data)
{
  while (g_main_context_iteration (NULL, FALSE))
    ;
  calendars_offline = FALSE;
  connect_log_reset ();
  g_clear_object (&f->manager);
  g_clear_object (&f->calendar_manager);
  g_clear_object (&f->oauth);
  g_clear_object (&f->credentials);
  g_clear_object (&f->connection);
  g_clear_object (&f->store);
  g_clear_object (&f->calendars);
  g_clear_object (&f->sources);
  gcal_test_calendar_transport_clear ();
  g_unlink (f->path);
  g_rmdir (f->directory);
  g_free (f->path);
  g_free (f->directory);
}
static void
explicit_assignments_and_removed_accounts (Fixture *f, gconstpointer data)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GListModel) a = gcal_conference_manager_list_for_account (f->manager, "source:source");
  g_assert_cmpuint (g_list_model_get_n_items (a), ==, 0);
  g_assert_true (gcal_conference_manager_assign (f->manager, "source:source", uuid, TRUE, NULL));
  g_assert_cmpuint (g_list_model_get_n_items (a), ==, 1);
  g_assert_true (gcal_conference_manager_assign (f->manager, "source:destination", uuid, TRUE, NULL));
  g_assert_true (gcal_conference_manager_set_default (f->manager, "source:destination", uuid, NULL));
  g_assert_false (gcal_conference_manager_assign (f->manager, "source:missing", uuid, TRUE, NULL));
  g_list_store_remove_all (G_LIST_STORE (gcal_manager_get_calendars_model (f->calendar_manager)));
  g_assert_false (gcal_conference_manager_set_default (f->manager, "source:source", uuid, NULL));
}
static void
disconnect_preserves_identity_and_ownership (Fixture *f, gconstpointer data)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_assert_true (gcal_conference_store_assign (f->store, "source:source", uuid, TRUE, NULL));
  g_assert_true (gcal_conference_store_set_default (f->store, "source:source", uuid, NULL));
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("source");
  op->target_uid = g_strdup ("source");
  op->event_uid = g_strdup ("event");
  op->saved_event_uid = g_strdup ("event");
  op->recurrence_id = g_strdup ("");
  op->desired_ics = g_strdup ("saved");
  op->resource = gcal_conference_resource_new ("zoom", uuid, "verified-subject", "issuer", "exact-id", "https://zoom.us/j/123", NULL);
  op->state = GCAL_CONFERENCE_OPERATION_COMMITTED;
  g_assert_true (gcal_conference_store_commit_saved (f->store, op, NULL));
  g_assert_true (gcal_conference_manager_has_owned_meetings (f->manager, uuid));
  GAsyncResult *pending = NULL;
  g_autoptr (GcalConferenceTokens) tokens = gcal_conference_tokens_new ("fixture-access", "fixture-refresh", 9999999999, "fixture-scope");
  gcal_conference_credentials_replace_async (f->credentials, f->connection, tokens, NULL, completed, &pending);
  g_autoptr (GAsyncResult) stored = await_result (&pending);
  g_assert_true (gcal_conference_credentials_replace_finish (f->credentials, stored, NULL));
  gcal_conference_manager_disconnect_async (f->manager, uuid, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_true (gcal_conference_manager_disconnect_finish (f->manager, result, NULL));
  gcal_conference_credentials_load_async (f->credentials, f->connection, NULL, completed, &pending);
  g_autoptr (GAsyncResult) loaded = await_result (&pending);
  g_autoptr (GError) credential_error = NULL;
  g_assert_null (gcal_conference_credentials_load_finish (f->credentials, loaded, &credential_error));
  g_assert_error (credential_error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
  g_assert_true (gcal_conference_store_is_disconnected (f->store, uuid));
  g_autoptr (GListModel) assigned = gcal_conference_manager_list_for_account (f->manager, "source:source");
  g_assert_cmpuint (g_list_model_get_n_items (assigned), ==, 0);
  g_autofree char *def = gcal_conference_store_dup_default (f->store, "source:source", NULL);
  g_assert_null (def);
  g_autoptr (GListModel) all = gcal_conference_store_list_all_connections (f->store, NULL);
  g_assert_cmpuint (g_list_model_get_n_items (all), ==, 1);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "event", "", NULL, NULL);
  g_assert_nonnull (owned);
  g_assert_cmpstr (owned->join_uri, ==, "https://zoom.us/j/123");
  g_assert_false (gcal_conference_manager_assign (f->manager, "source:source", uuid, TRUE, NULL));
  g_clear_object (&f->store);
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  f->store = gcal_conference_store_new (file, NULL);
  g_assert_true (gcal_conference_store_is_disconnected (f->store, uuid));
}
static void
capture_settings (GcalConferenceSettings *self)
{
  const char *path = g_getenv ("GCAL_SETTINGS_SCREENSHOT");
  if (!path)
    return;
  GtkWidget *window = adw_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), g_getenv ("GCAL_SETTINGS_NARROW") ? 400 : 640, 920);
  gtk_window_present (GTK_WINDOW (window));
  adw_dialog_present (ADW_DIALOG (self), window);
  gint64 deadline = g_get_monotonic_time () + G_TIME_SPAN_SECOND;
  while (g_get_monotonic_time () < deadline)
    g_main_context_iteration (NULL, FALSE);
  GtkWidget *group = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (self), GCAL_TYPE_CONFERENCE_SETTINGS, "connect_group"));
  g_assert_true (gtk_widget_get_mapped (group));
  g_assert_cmpint (gtk_widget_get_width (group), >, 0);
  g_autoptr (GdkPaintable) paintable = gtk_widget_paintable_new (window);
  GtkSnapshot *snapshot = gtk_snapshot_new ();
  gdk_paintable_snapshot (paintable, snapshot, gtk_widget_get_width (window), gtk_widget_get_height (window));
  g_autoptr (GskRenderNode) node = gtk_snapshot_free_to_node (snapshot);
  g_assert_nonnull (node);
  g_autoptr (GdkTexture) texture = gsk_renderer_render_texture (gtk_native_get_renderer (GTK_NATIVE (window)), node, NULL);
  g_assert_true (gdk_texture_save_to_png (texture, path));
  adw_dialog_force_close (ADW_DIALOG (self));
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
disconnect_purge_failure_stays_disabled (Fixture *f, gconstpointer data)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_assert_true (gcal_conference_manager_assign (f->manager, "source:source", uuid, TRUE, NULL));
  g_object_set_data (G_OBJECT (f->credentials), "fail-purge", GINT_TO_POINTER (1));
  GAsyncResult *pending = NULL;
  gcal_conference_manager_disconnect_async (f->manager, uuid, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_manager_disconnect_finish (f->manager, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_assert_true (gcal_conference_store_is_disconnected (f->store, uuid));
  g_autoptr (GListModel) assigned = gcal_conference_manager_list_for_account (f->manager, "source:source");
  g_assert_cmpuint (g_list_model_get_n_items (assigned), ==, 0);
  g_object_set_data (G_OBJECT (f->credentials), "fail-purge", NULL);
  gcal_conference_manager_disconnect_async (f->manager, uuid, NULL, completed, &pending);
  g_autoptr (GAsyncResult) retried = await_result (&pending);
  g_assert_true (gcal_conference_manager_disconnect_finish (f->manager, retried, NULL));
}

static GtkWidget *
find_retry_button (GtkWidget *widget)
{
  if (ADW_IS_BUTTON_ROW (widget) && g_object_get_data (G_OBJECT (widget), "operation-uuid") && !g_object_get_data (G_OBJECT (widget), "cancel-staged"))
    return widget;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *found = find_retry_button (child);
      if (found)
        return found;
    }
  return NULL;
}
static void
pending_cleanup_is_visible (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("source");
  op->target_uid = g_strdup ("source");
  op->event_uid = g_strdup ("pending@example.org");
  op->recurrence_id = g_strdup ("");
  op->state = GCAL_CONFERENCE_OPERATION_CLEANUP_PENDING;
  op->calendar_committed = TRUE;
  op->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:pending@example.org\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nSUMMARY:Pending cleanup\r\nEND:VEVENT\r\n");
  op->previous_resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->connection), "verified-subject", "issuer", "recorded-id", "https://zoom.us/j/123", NULL);
  op->previous_resource->capabilities = GCAL_CONFERENCE_CAPABILITY_DELETE;
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_clear_object (&f->manager);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  g_autoptr (GcalConferenceProvider) provider = gcal_test_conference_provider_new (0);
  gcal_conference_manager_add_provider (f->manager, provider);
  gcal_conference_manager_set_oauth (f->manager, f->oauth);
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  GtkWidget *group = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (settings), GCAL_TYPE_CONFERENCE_SETTINGS, "attention_group"));
  g_assert_true (gtk_widget_get_visible (group));
  GtkWidget *retry = find_retry_button (group);
  g_assert_nonnull (retry);
  g_signal_emit_by_name (retry, "activated");
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_true (gtk_widget_get_visible (group));
  g_clear_object (&provider);
  provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_DELETE);
  gcal_conference_manager_add_provider (f->manager, provider);
  retry = find_retry_button (group);
  g_assert_nonnull (retry);
  g_signal_emit_by_name (retry, "activated");
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_false (gtk_widget_get_visible (group));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (provider), ==, 1);
}

static void
local_cancelled_after_provider_success (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceProvider) provider = g_object_new (local_provider_get_type (), NULL);
  LocalProvider *local = (LocalProvider *) provider;
  gcal_conference_manager_add_provider (f->manager, provider);
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  GAsyncResult *pending = NULL;
  gcal_conference_manager_connect_async (f->manager, "zoom", NULL, cancel, completed, &pending);
  local_complete (local);
  g_cancellable_cancel (cancel);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_manager_connect_finish (f->manager, result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_assert_cmpuint (local->purges, ==, 1);
}
static void
local_connection_without_oauth (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceProvider) provider = g_object_new (local_provider_get_type (), NULL);
  LocalProvider *local = (LocalProvider *) provider;
  gcal_conference_manager_add_provider (f->manager, provider);
  gcal_conference_manager_set_oauth (f->manager, NULL);
  local->auth_only = TRUE;
  g_assert_true (gcal_conference_manager_can_connect (f->manager, "zoom"));
  GAsyncResult *pending = NULL;
  gcal_conference_manager_connect_async (f->manager, "zoom", NULL, NULL, completed, &pending);
  g_assert_nonnull (local->pending);
  local_complete (local);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = gcal_conference_manager_connect_finish (f->manager, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (connection);
  const char *uuid = gcal_conference_connection_get_uuid (connection);
  g_autoptr (GListModel) all = gcal_conference_store_list_all_connections (f->store, NULL);
  g_assert_cmpuint (g_list_model_get_n_items (all), ==, 2);
  g_autoptr (GListModel) assigned = gcal_conference_manager_list_for_account (f->manager, "source:source");
  g_assert_cmpuint (g_list_model_get_n_items (assigned), ==, 0);
  g_assert_true (gcal_conference_manager_assign (f->manager, "source:source", uuid, TRUE, NULL));
  g_assert_true (gcal_conference_manager_set_default (f->manager, "source:source", uuid, NULL));
  local->purge_failed = TRUE;
  gcal_conference_manager_disconnect_async (f->manager, uuid, NULL, completed, &pending);
  g_autoptr (GAsyncResult) disconnected = await_result (&pending);
  g_assert_false (gcal_conference_manager_disconnect_finish (f->manager, disconnected, &error));
  g_clear_error (&error);
  g_assert_true (gcal_conference_store_is_disconnected (f->store, uuid));
  g_assert_cmpuint (g_list_model_get_n_items (assigned), ==, 0);
  g_assert_null (gcal_conference_store_dup_default (f->store, "source:source", NULL));
  local->purge_failed = FALSE;
  gcal_conference_manager_disconnect_async (f->manager, uuid, NULL, completed, &pending);
  g_autoptr (GAsyncResult) retried = await_result (&pending);
  g_assert_true (gcal_conference_manager_disconnect_finish (f->manager, retried, &error));
  g_assert_no_error (error);
}
static void
local_reconnect_identity_and_races (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceProvider) provider = g_object_new (local_provider_get_type (), NULL);
  LocalProvider *local = (LocalProvider *) provider;
  gcal_conference_manager_add_provider (f->manager, provider);
  gcal_conference_manager_set_oauth (f->manager, NULL);
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  GAsyncResult *pending = NULL, *racing = NULL;
  gcal_conference_manager_connect_async (f->manager, "zoom", uuid, NULL, completed, &pending);
  gcal_conference_manager_disconnect_async (f->manager, uuid, NULL, completed, &racing);
  g_autoptr (GAsyncResult) conflict = await_result (&racing);
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_manager_disconnect_finish (f->manager, conflict, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_clear_error (&error);
  g_free (local->subject);
  local->subject = g_strdup ("wrong-account");
  local_complete (local);
  g_autoptr (GAsyncResult) wrong = await_result (&pending);
  g_assert_null (gcal_conference_manager_connect_finish (f->manager, wrong, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  g_clear_error (&error);
  g_autoptr (GListModel) all = gcal_conference_store_list_all_connections (f->store, NULL);
  g_assert_cmpuint (g_list_model_get_n_items (all), ==, 1);
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  gcal_conference_manager_connect_async (f->manager, "zoom", uuid, cancel, completed, &pending);
  g_cancellable_cancel (cancel);
  local_complete (local);
  g_autoptr (GAsyncResult) cancelled = await_result (&pending);
  g_assert_null (gcal_conference_manager_connect_finish (f->manager, cancelled, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}



static GtkWidget *
find_owned_button (GtkWidget *widget, const char *title)
{
  if (ADW_IS_BUTTON_ROW (widget) && g_strcmp0 (adw_preferences_row_get_title (ADW_PREFERENCES_ROW (widget)), title) == 0)
    return widget;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *found = find_owned_button (child, title);
      if (found) return found;
    }
  return NULL;
}
static void managed_zoom_requires_confirmation (Fixture *f, gconstpointer unused);

static GtkWidget *
find_pending_expander (GtkWidget *widget)
{
  if (ADW_IS_EXPANDER_ROW (widget)) return widget;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child;
       child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *found = find_pending_expander (child);
      if (found) return found;
    }
  return NULL;
}

static GtkWidget *settings_group (GcalConferenceSettings *settings, const char *name);
static gboolean
shown (GtkWidget *row)
{
  return row && gtk_widget_get_visible (row);
}
static void answer_dialog (const char *response);
typedef struct { const char *row, *heading, *body, *button; } OutcomeCopy;
/* Ask with @row: one confirmation of @appearance whose default and close
 * response is Cancel; cancelling asks the manager nothing, confirming asks
 * for exactly @choice. */
static void
confirm_outcome_row (GtkWidget *row, const OutcomeCopy *copy, AdwResponseAppearance appearance,
                     GcalConferenceOutcomeChoice choice, const char *uuid)
{
  g_assert_true (shown (row));
  g_assert_cmpstr (adw_preferences_row_get_title (ADW_PREFERENCES_ROW (row)), ==, copy->row);
  outcome_log.calls = 0;
  dialog_log.intercept = TRUE; dialog_log.shown = 0;
  g_signal_emit_by_name (row, "activated");
  g_assert_cmpuint (dialog_log.shown, ==, 1);
  g_assert_cmpstr (adw_alert_dialog_get_heading (dialog_log.dialog), ==, copy->heading);
  g_assert_cmpstr (adw_alert_dialog_get_body (dialog_log.dialog), ==, copy->body);
  g_assert_cmpstr (adw_alert_dialog_get_response_label (dialog_log.dialog, "confirm"), ==, copy->button);
  g_assert_cmpint (adw_alert_dialog_get_response_appearance (dialog_log.dialog, "confirm"), ==, appearance);
  g_assert_cmpstr (adw_alert_dialog_get_default_response (dialog_log.dialog), ==, "cancel");
  g_assert_cmpstr (adw_alert_dialog_get_close_response (dialog_log.dialog), ==, "cancel");
  answer_dialog ("cancel");
  g_assert_cmpuint (outcome_log.calls, ==, 0);
  g_signal_emit_by_name (row, "activated");
  answer_dialog ("confirm");
  g_assert_cmpuint (outcome_log.calls, ==, 1);
  g_assert_cmpuint (outcome_log.choice, ==, choice);
  g_assert_cmpstr (outcome_log.uuid, ==, uuid);
  g_task_return_boolean (g_steal_pointer (&outcome_log.task), TRUE);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_clear_pointer (&outcome_log.uuid, g_free);
  dialog_log.intercept = FALSE;
  g_clear_object (&dialog_log.dialog);
}
static void
outcome_choice_rows (Fixture *f, gconstpointer data)
{
  /* A move only the user can settle (#34) shows both answers in its Needs
   * Attention entry. Each asks first; cancelling records nothing; confirmed,
   * the manager is asked for exactly that answer. Not waiting: no rows. */
  /* 0: not waiting, 1: a move, 2: a whole-series removal (#33); found copies
   * (#35): 3: a move whose original was found, 4: a series still there.
   * Moves that changed their room (#36): 5: replaced it, 6: dropped it,
   * 7: added one; 8: replaced it, and the original was found; 9-10:
   * replaced/dropped a room whose host cannot delete it. */
  guint kind = GPOINTER_TO_UINT (data);
  gboolean offered = kind != 0;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->uuid = g_strdup ("5d0e2c4a-8f1b-4c3d-9e7f-0a1b2c3d4e5f");
  op->source_uid = g_strdup ("source"); op->target_uid = g_strdup ("destination");
  op->event_uid = g_strdup ("moved-event@example.org"); op->recurrence_id = g_strdup ("");
  op->write_kind = GCAL_CALENDAR_WRITE_MOVE; op->mod = GCAL_RECURRENCE_MOD_ALL;
  op->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:moved-event@example.org\r\nDTSTART:20261130T150000Z\r\nDTEND:20261130T160000Z\r\nSUMMARY:Moved meeting\r\nEND:VEVENT\r\n");
  op->state = GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION; op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
  op->has_resume_state = TRUE; op->resume_state = GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN;
  gboolean found_copy = kind == 3 || kind == 4 || kind == 8;
  op->outcome_offers = !offered ? 0 : found_copy ? GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED) : GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH;
  if (kind >= 5)
    {
      GcalConferenceResource *old_room = gcal_conference_resource_new ("zoom", "887a2fba-60a5-4f88-91ce-c1a113f2732b", "host", "issuer", "old-room", "https://zoom.us/j/123", NULL);
      GcalConferenceResource *new_room = gcal_conference_resource_new ("zoom", "887a2fba-60a5-4f88-91ce-c1a113f2732b", "host", "issuer", "new-room", "https://zoom.us/j/456", NULL);
      if (kind == 9 || kind == 10) old_room->capabilities = GCAL_CONFERENCE_CAPABILITY_CREATE;
      if (kind == 7) gcal_conference_resource_free (old_room); else op->previous_resource = old_room;
      if (kind == 6 || kind == 10) gcal_conference_resource_free (new_room); else op->resource = new_room;
    }
  if (kind == 2 || kind == 4)
    {
      op->write_kind = GCAL_CALENDAR_WRITE_REMOVE; op->removing = TRUE;
      g_free (op->target_uid); op->target_uid = g_strdup ("source");
      /* The meeting recorded for the event, deleted with it (#38: without
       * one, the words say no meeting is deleted). */
      op->previous_resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->connection), "host", "issuer",
                                                            "owned-resource", "https://zoom.us/j/123", NULL);
    }
  g_list_store_append (G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager)), op);
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  GtkWidget *group = settings_group (settings, "attention_group");
  GtkWidget *row = find_pending_expander (group);
  g_assert_nonnull (row);
  if (kind >= 5)
    {
      /* Each room case says what is deleted and what is kept; an answer
       * that deletes the old room is confirmed as destructive. */
      typedef struct { const char *subtitle; OutcomeCopy gone, kept; AdwResponseAppearance gone_look; } RoomWords;
      const RoomWords words[] = {
        { "The event was moved with a new meeting, but its original calendar cannot confirm that the original was removed.",
          { "Original Is Gone: Finish Move…", "Finish Move?",
            "Choose this only if the original event is no longer in its calendar. The moved event keeps its new meeting. Calendar attempts to delete the original meeting; if its host cannot delete it, that link may continue working. This cannot be undone.", "_Finish Move" },
          { "Original Still Exists: Keep Both Meetings…", "Keep Both Meetings?",
            "The move is treated as not done. The original event keeps its meeting. The copy in the other calendar keeps its new meeting; deleting that copy deletes its meeting. No meeting is deleted now.", "_Keep Both" }, ADW_RESPONSE_DESTRUCTIVE },
        { "The event was moved without its meeting, but its original calendar cannot confirm that the original was removed.",
          { "Original Is Gone: Finish Move…", "Finish Move?",
            "Choose this only if the original event is no longer in its calendar. The moved event has no meeting. Calendar attempts to delete the original meeting; if its host cannot delete it, that link may continue working. This cannot be undone.", "_Finish Move" },
          { "Original Still Exists: Keep Meeting With It…", "Keep Meeting With Original Event?",
            "The move is treated as not done. The meeting is kept with the original event and is not deleted. The copy in the other calendar has no meeting.", "_Keep With Original" }, ADW_RESPONSE_DESTRUCTIVE },
        { "The event was moved and given a meeting, but its original calendar cannot confirm that the original was removed.",
          { "Original Is Gone: Keep Meeting With Moved Event…", "Keep Meeting With Moved Event?",
            "Choose this only if the original event is no longer in its calendar. The new meeting is kept with the moved event. No meeting is deleted.", "_Keep With Moved Event" },
          { "Original Still Exists: Keep Meeting With Copy…", "Keep Meeting With Copy?",
            "The move is treated as not done. The original event has no meeting. The copy in the other calendar keeps the new meeting; deleting that copy deletes it.", "_Keep With Copy" }, ADW_RESPONSE_SUGGESTED },
        { "The event is in both calendars: the original was not removed when it was moved. The original keeps its meeting, and the copy in the other calendar keeps its new one.",
          { "Original Is Gone: Finish Move…", "Finish Move?",
            "Choose this only if the original event is no longer in its calendar. The moved event keeps its new meeting. Calendar attempts to delete the original meeting; if its host cannot delete it, that link may continue working. This cannot be undone.", "_Finish Move" },
          { "Original Still Exists: Keep Both Meetings…", "Keep Both Meetings?",
            "The move is treated as not done. The original event keeps its meeting. The copy in the other calendar keeps its new meeting; deleting that copy deletes its meeting. No meeting is deleted now.", "_Keep Both" }, ADW_RESPONSE_DESTRUCTIVE },
        { "The event was moved with a new meeting, but its original calendar cannot confirm that the original was removed.",
          { "Original Is Gone: Finish Move…", "Finish Move?",
            "Choose this only if the original event is no longer in its calendar. The moved event keeps its new meeting. Calendar attempts to delete the original meeting; if its host cannot delete it, that link may continue working. This cannot be undone.", "_Finish Move" },
          { "Original Still Exists: Keep Both Meetings…", "Keep Both Meetings?",
            "The move is treated as not done. The original event keeps its meeting. The copy in the other calendar keeps its new meeting; deleting that copy deletes its meeting. No meeting is deleted now.", "_Keep Both" }, ADW_RESPONSE_DESTRUCTIVE },
        { "The event was moved without its meeting, but its original calendar cannot confirm that the original was removed.",
          { "Original Is Gone: Finish Move…", "Finish Move?",
            "Choose this only if the original event is no longer in its calendar. The moved event has no meeting. Calendar attempts to delete the original meeting; if its host cannot delete it, that link may continue working. This cannot be undone.", "_Finish Move" },
          { "Original Still Exists: Keep Meeting With It…", "Keep Meeting With Original Event?",
            "The move is treated as not done. The meeting is kept with the original event and is not deleted. The copy in the other calendar has no meeting.", "_Keep With Original" }, ADW_RESPONSE_DESTRUCTIVE },
      };
      const char *others[] = { "Original Is Gone: Keep Meeting With Moved Event…", "Original Is Gone: Finish Move…",
                               "Original Is Gone: Delete Old Meeting…", "Original Is Gone: Delete Its Meeting…", "Original Still Exists: Keep Both Meetings…",
                               "Original Still Exists: Keep Meeting With It…", "Original Still Exists: Keep Meeting With Copy…" };
      const RoomWords *w = &words[kind - 5];
      g_test_message ("Subtitle: %s", adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (row)));
      g_assert_nonnull (strstr (adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (row)), w->subtitle));
      for (guint i = 0; i < G_N_ELEMENTS (others); i++)
        if (g_strcmp0 (others[i], w->kept.row) && (found_copy || g_strcmp0 (others[i], w->gone.row)))
          g_assert_false (shown (find_owned_button (group, others[i])));
      if (!found_copy)
        confirm_outcome_row (find_owned_button (group, w->gone.row), &w->gone, w->gone_look, GCAL_CONFERENCE_OUTCOME_APPLIED, op->uuid);
      confirm_outcome_row (find_owned_button (group, w->kept.row), &w->kept, ADW_RESPONSE_SUGGESTED, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, op->uuid);
      return;
    }
  if (kind >= 3)
    {
      /* A found copy offers keeping its meeting only, behind the same
       * confirmation; "it's gone" is never shown. */
      const char *keep = kind == 3 ? "Original Still Exists: Keep Meeting With It…" : "Event Still Exists: Keep Its Meeting…";
      const char *never = kind == 3 ? "Original Is Gone: Keep Meeting With Moved Event…" : "Event Is Gone: Delete Its Meeting…";
      const char *found = kind == 3 ? "The event is in both calendars" : "The event was not deleted: it is still in its calendar.";
      g_assert_false (shown (find_owned_button (group, never)));
      GtkWidget *keep_row = find_owned_button (group, keep);
      g_assert_true (shown (keep_row));
      g_assert_nonnull (strstr (adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (row)), found));
      outcome_log.calls = 0;
      dialog_log.intercept = TRUE; dialog_log.shown = 0;
      g_signal_emit_by_name (keep_row, "activated");
      g_assert_cmpuint (dialog_log.shown, ==, 1);
      g_assert_cmpint (adw_alert_dialog_get_response_appearance (dialog_log.dialog, "confirm"), ==, ADW_RESPONSE_SUGGESTED);
      g_assert_cmpstr (adw_alert_dialog_get_default_response (dialog_log.dialog), ==, "cancel");
      g_assert_cmpstr (adw_alert_dialog_get_close_response (dialog_log.dialog), ==, "cancel");
      answer_dialog ("cancel");
      g_assert_cmpuint (outcome_log.calls, ==, 0);
      g_signal_emit_by_name (keep_row, "activated");
      answer_dialog ("confirm");
      g_assert_cmpuint (outcome_log.calls, ==, 1);
      g_assert_cmpuint (outcome_log.choice, ==, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED);
      g_assert_cmpstr (outcome_log.uuid, ==, op->uuid);
      g_task_return_boolean (g_steal_pointer (&outcome_log.task), TRUE);
      while (g_main_context_iteration (NULL, FALSE))
        ;
      g_clear_pointer (&outcome_log.uuid, g_free);
      dialog_log.intercept = FALSE;
      g_clear_object (&dialog_log.dialog);
      return;
    }
  const char *gone_title = "Original Is Gone: Keep Meeting With Moved Event…", *kept_title = "Original Still Exists: Keep Meeting With It…";
  GtkWidget *gone = find_owned_button (group, gone_title);
  GtkWidget *kept = find_owned_button (group, kept_title);
  g_assert_true (shown (gone) == (kind == 1));
  g_assert_true (shown (kept) == (kind == 1));
  const char *subtitle = adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (row));
  g_assert_true ((strstr (subtitle, "cannot confirm that the original was removed") != NULL) == (kind == 1));
  if (kind == 2)
    {
      /* A removal's own words; "it's removed" deletes the meeting, so its
       * confirmation is destructive, and only that confirmation asks for it. */
      g_assert_nonnull (strstr (subtitle, "The event’s deletion could not be confirmed"));
      GtkWidget *deleted = find_owned_button (group, "Event Is Gone: Delete Its Meeting…");
      GtkWidget *exists = find_owned_button (group, "Event Still Exists: Keep Its Meeting…");
      g_assert_true (shown (deleted));
      g_assert_true (shown (exists));
      outcome_log.calls = 0;
      dialog_log.intercept = TRUE; dialog_log.shown = 0;
      g_signal_emit_by_name (deleted, "activated");
      g_assert_cmpuint (dialog_log.shown, ==, 1);
      g_assert_cmpint (adw_alert_dialog_get_response_appearance (dialog_log.dialog, "confirm"), ==, ADW_RESPONSE_DESTRUCTIVE);
      g_assert_cmpstr (adw_alert_dialog_get_default_response (dialog_log.dialog), ==, "cancel");
      g_assert_cmpstr (adw_alert_dialog_get_close_response (dialog_log.dialog), ==, "cancel");
      answer_dialog ("cancel");
      g_assert_cmpuint (outcome_log.calls, ==, 0);
      g_signal_emit_by_name (deleted, "activated");
      answer_dialog ("confirm");
      g_assert_cmpuint (outcome_log.calls, ==, 1);
      g_assert_cmpuint (outcome_log.choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
      g_task_return_boolean (g_steal_pointer (&outcome_log.task), TRUE);
      while (g_main_context_iteration (NULL, FALSE))
        ;
      g_signal_emit_by_name (exists, "activated");
      g_assert_cmpint (adw_alert_dialog_get_response_appearance (dialog_log.dialog, "confirm"), ==, ADW_RESPONSE_SUGGESTED);
      answer_dialog ("confirm");
      g_assert_cmpuint (outcome_log.calls, ==, 2);
      g_assert_cmpuint (outcome_log.choice, ==, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED);
      g_task_return_boolean (g_steal_pointer (&outcome_log.task), TRUE);
      while (g_main_context_iteration (NULL, FALSE))
        ;
      g_clear_pointer (&outcome_log.uuid, g_free);
      dialog_log.intercept = FALSE;
      g_clear_object (&dialog_log.dialog);
      return;
    }
  if (!offered)
    return;

  outcome_log.calls = 0; split_log.alerts = 0;
  dialog_log.intercept = TRUE; dialog_log.shown = 0;
  g_signal_emit_by_name (gone, "activated");
  g_assert_cmpuint (dialog_log.shown, ==, 1);
  g_assert_cmpstr (adw_alert_dialog_get_close_response (dialog_log.dialog), ==, "cancel");
  g_assert_cmpstr (adw_alert_dialog_get_default_response (dialog_log.dialog), ==, "cancel");
  answer_dialog ("cancel");
  g_assert_cmpuint (outcome_log.calls, ==, 0);
  g_assert_true (gtk_widget_get_sensitive (group));
  g_signal_emit_by_name (gone, "activated");
  answer_dialog ("confirm");
  g_assert_cmpuint (outcome_log.calls, ==, 1);
  g_assert_cmpuint (outcome_log.choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
  g_assert_cmpstr (outcome_log.uuid, ==, op->uuid);
  g_assert_false (gtk_widget_get_sensitive (group));
  /* Busy: the other answer is not even asked. */
  g_signal_emit_by_name (kept, "activated");
  g_assert_cmpuint (dialog_log.shown, ==, 2);
  g_assert_cmpuint (outcome_log.calls, ==, 1);
  /* It lapsed (the original was found): the entry stays, no longer offered. */
  op->outcome_offers = 0; op->reason = GCAL_CONFERENCE_ERROR_CONFLICT;
  g_task_return_boolean (g_steal_pointer (&outcome_log.task), TRUE);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_true (gtk_widget_get_sensitive (group));
  g_assert_cmpuint (split_log.alerts, ==, 0);
  g_assert_false (shown (find_owned_button (group, gone_title)));
  g_assert_false (shown (find_owned_button (group, kept_title)));
  /* Offered again: keep it with the original, which fails to be saved. */
  op->outcome_offers = GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH; op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
  gcal_conference_operation_notify_state (op);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_true (shown (find_owned_button (group, kept_title)));
  g_signal_emit_by_name (find_owned_button (group, kept_title), "activated");
  answer_dialog ("confirm");
  g_assert_cmpuint (outcome_log.calls, ==, 2);
  g_assert_cmpuint (outcome_log.choice, ==, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED);
  g_task_return_new_error (g_steal_pointer (&outcome_log.task), GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "Journal failed");
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_cmpuint (split_log.alerts, ==, 1);
  g_assert_true (gtk_widget_get_sensitive (group));
  g_assert_true (shown (find_owned_button (group, kept_title)));
  g_clear_pointer (&outcome_log.uuid, g_free);
  dialog_log.intercept = FALSE;
  g_clear_object (&dialog_log.dialog);
}
/* #45: a split being undone whose later meetings a server calendar misses
 * offers only "they are gone", in the undo's own words, behind a
 * confirmation; the split's own choices and "they still exist" stay hidden. */
static void
outcome_choice_split_undo (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->uuid = g_strdup ("4b1d6a2c-7e3f-4a5b-8c9d-0e1f2a3b4c5d");
  op->source_uid = g_strdup ("source"); op->target_uid = g_strdup ("source");
  op->event_uid = g_strdup ("source-series@example.org"); op->recurrence_id = g_strdup ("");
  op->split_series = TRUE; op->mod = GCAL_RECURRENCE_MOD_ALL; op->write_kind = GCAL_CALENDAR_WRITE_UPDATE;
  op->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:future-series@example.org\r\nDTSTART:20261116T150000Z\r\nDTEND:20261116T160000Z\r\nSUMMARY:Undone split\r\nEND:VEVENT\r\n");
  op->state = GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION; op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
  op->has_resume_state = TRUE; op->resume_state = GCAL_CONFERENCE_OPERATION_REMOTE_READY;
  op->split_future_committed = TRUE; op->split_choice = GCAL_CONFERENCE_SPLIT_UNDO;
  op->outcome_offers = GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_APPLIED);
  g_list_store_append (G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager)), op);
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  GtkWidget *group = settings_group (settings, "attention_group");
  GtkWidget *row = find_pending_expander (group);
  g_assert_nonnull (row);
  g_assert_nonnull (strstr (adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (row)), "cannot confirm that the later meetings were removed"));
  GtkWidget *gone = find_owned_button (group, "Later Meetings Are Gone: Finish Undo…");
  g_assert_true (shown (gone));
  const char *hidden[] = { "Finish Split (Overwrite Other Changes)", "Undo Split",
                           "Original Still Exists: Keep Meeting With It…", "Event Still Exists: Keep Its Meeting…",
                           "Original Is Gone: Keep Meeting With Moved Event…", "Event Is Gone: Delete Its Meeting…" };
  for (guint i = 0; i < G_N_ELEMENTS (hidden); i++)
    g_assert_false (shown (find_owned_button (group, hidden[i])));
  outcome_log.calls = 0;
  dialog_log.intercept = TRUE; dialog_log.shown = 0;
  g_signal_emit_by_name (gone, "activated");
  g_assert_cmpuint (dialog_log.shown, ==, 1);
  g_assert_cmpstr (adw_alert_dialog_get_heading (dialog_log.dialog), ==, "Finish Undo?");
  const char *body = adw_alert_dialog_get_body (dialog_log.dialog);
  g_assert_nonnull (strstr (body, "Calendar ends the undo"));
  g_assert_nonnull (strstr (body, "delete them there"));
  g_assert_nonnull (strstr (body, "listed for cleanup"));
  g_assert_cmpstr (adw_alert_dialog_get_default_response (dialog_log.dialog), ==, "cancel");
  g_assert_cmpstr (adw_alert_dialog_get_close_response (dialog_log.dialog), ==, "cancel");
  answer_dialog ("cancel");
  g_assert_cmpuint (outcome_log.calls, ==, 0);
  g_signal_emit_by_name (gone, "activated");
  answer_dialog ("confirm");
  g_assert_cmpuint (outcome_log.calls, ==, 1);
  g_assert_cmpuint (outcome_log.choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
  g_assert_cmpstr (outcome_log.uuid, ==, op->uuid);
  g_task_return_boolean (g_steal_pointer (&outcome_log.task), TRUE);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_clear_pointer (&outcome_log.uuid, g_free);
  dialog_log.intercept = FALSE;
  g_clear_object (&dialog_log.dialog);
}
/* #38: a removal that deletes no meeting either way: one occurrence
 * (0; found, 1), this and later occurrences (2), or an event Calendar holds
 * no meeting for (3). Its own words, both answers or keeping it alone when
 * it was found, each behind a confirmation that is not destructive, whose
 * default and close response is Cancel. Never the words of deleting a
 * meeting. */
static void
removal_without_meeting_rows (Fixture *f, gconstpointer data)
{
  guint kind = GPOINTER_TO_UINT (data);
  static const struct { const char *subtitle, *gone, *gone_title, *kept, *kept_title, *promise; } words[] = {
    { "This occurrence’s deletion could not be confirmed: its calendar cannot tell whether it is gone. Check that calendar, then choose what happened. No meeting is deleted either way.",
      "Occurrence Is Gone: Mark It Deleted…", "Mark Occurrence Deleted?", "Occurrence Still Exists: Keep It…", "Keep Occurrence?",
      "Nothing is sent and no meeting is deleted." },
    { "This occurrence was not deleted: it is still in its calendar.",
      "Occurrence Is Gone: Mark It Deleted…", "Mark Occurrence Deleted?", "Occurrence Still Exists: Keep It…", "Keep Occurrence?",
      "Nothing is sent and no meeting is deleted." },
    { "The deletion of this and later occurrences could not be confirmed: their calendar cannot tell whether they are gone. Check that calendar, then choose what happened. No meeting is deleted either way.",
      "Later Occurrences Are Gone: Mark Them Deleted…", "Mark Occurrences Deleted?", "Later Occurrences Still Exist: Keep Them…", "Keep Occurrences?",
      "Nothing is sent and no meeting is deleted." },
    { "The event’s deletion could not be confirmed: its calendar cannot tell whether the event is gone. Check that calendar, then choose what happened.",
      "Event Is Gone: Mark It Deleted…", "Mark Event Deleted?", "Event Still Exists: Keep It…", "Keep Event?", "Nothing is sent." },
  };
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->uuid = g_strdup ("3a7b9c1d-2e4f-4a6b-8c0d-1e2f3a4b5c6d");
  op->source_uid = g_strdup ("source"); op->target_uid = g_strdup ("source");
  op->event_uid = g_strdup ("series@example.org");
  op->recurrence_id = g_strdup (kind == 3 ? "" : kind == 2 ? "20261119T150000Z" : "20261112T150000Z");
  op->write_kind = GCAL_CALENDAR_WRITE_REMOVE; op->removing = TRUE;
  op->mod = kind == 2 ? GCAL_RECURRENCE_MOD_THIS_AND_FUTURE : GCAL_RECURRENCE_MOD_THIS_ONLY;
  op->preserve_ownership = kind != 3;
  op->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:series@example.org\r\nDTSTART:20261112T150000Z\r\nDTEND:20261112T160000Z\r\nSUMMARY:Weekly meeting\r\nEND:VEVENT\r\n");
  op->state = GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION; op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
  op->has_resume_state = TRUE; op->resume_state = GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN;
  op->outcome_offers = kind == 1 ? GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED) : GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH;
  g_list_store_append (G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager)), op);
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  GtkWidget *group = settings_group (settings, "attention_group");
  GtkWidget *row = find_pending_expander (group);
  g_assert_nonnull (row);
  const char *subtitle = adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (row));
  g_test_message ("Subtitle: %s", subtitle);
  g_assert_cmpstr (subtitle, ==, words[kind].subtitle);
  g_assert_null (strstr (subtitle, "Delete"));
  /* No meeting is deleted: never its words. */
  g_assert_false (shown (find_owned_button (group, "Event Is Gone: Delete Its Meeting…")));
  g_assert_false (shown (find_owned_button (group, "Event Still Exists: Keep Its Meeting…")));
  GtkWidget *gone = find_owned_button (group, words[kind].gone);
  GtkWidget *kept = find_owned_button (group, words[kind].kept);
  g_assert_true (shown (gone) == (kind != 1));
  g_assert_true (shown (kept));
  outcome_log.calls = 0;
  dialog_log.intercept = TRUE; dialog_log.shown = 0;
  const struct { GtkWidget *row; const char *title; GcalConferenceOutcomeChoice choice; } answers[] = {
    { gone, words[kind].gone_title, GCAL_CONFERENCE_OUTCOME_APPLIED },
    { kept, words[kind].kept_title, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED },
  };
  guint calls = 0;
  for (guint i = 0; i < G_N_ELEMENTS (answers); i++)
    {
      if (!shown (answers[i].row))
        continue;
      g_signal_emit_by_name (answers[i].row, "activated");
      g_assert_cmpuint (dialog_log.shown, ==, 2 * calls + 1);
      g_assert_cmpstr (adw_alert_dialog_get_heading (dialog_log.dialog), ==, answers[i].title);
      g_assert_nonnull (strstr (adw_alert_dialog_get_body (dialog_log.dialog), words[kind].promise));
      g_assert_null (strstr (adw_alert_dialog_get_body (dialog_log.dialog), "cannot be undone"));
      g_assert_cmpint (adw_alert_dialog_get_response_appearance (dialog_log.dialog, "confirm"), ==, ADW_RESPONSE_SUGGESTED);
      g_assert_cmpstr (adw_alert_dialog_get_default_response (dialog_log.dialog), ==, "cancel");
      g_assert_cmpstr (adw_alert_dialog_get_close_response (dialog_log.dialog), ==, "cancel");
      answer_dialog ("cancel");
      g_assert_cmpuint (outcome_log.calls, ==, calls);
      g_signal_emit_by_name (answers[i].row, "activated");
      answer_dialog ("confirm");
      calls++;
      g_assert_cmpuint (outcome_log.calls, ==, calls);
      g_assert_cmpuint (outcome_log.choice, ==, answers[i].choice);
      g_assert_cmpstr (outcome_log.uuid, ==, op->uuid);
      g_task_return_boolean (g_steal_pointer (&outcome_log.task), TRUE);
      while (g_main_context_iteration (NULL, FALSE))
        ;
    }
  g_assert_cmpuint (calls, ==, kind == 1 ? 1 : 2);
  g_clear_pointer (&outcome_log.uuid, g_free);
  dialog_log.intercept = FALSE;
  g_clear_object (&dialog_log.dialog);
}
static void
split_choice_rows (Fixture *f, gconstpointer data)
{
  /* A split an edit made elsewhere stopped offers the user's choices as rows
   * in its Needs Attention entry, only those on offer (#11, D1). Choosing one
   * calls the manager with it, with the rows disabled until it answers; a
   * choice that lapses leaves the rows of the new offers. */
  guint offers = GPOINTER_TO_UINT (data);
  guint finish = GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_FINISH), undo = GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_UNDO);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->uuid = g_strdup ("7c8c9f15-3c5c-4f53-9b9a-1b2b3c4d5e6f");
  op->source_uid = g_strdup ("source"); op->target_uid = g_strdup ("source");
  op->event_uid = g_strdup ("source-series@example.org"); op->recurrence_id = g_strdup ("");
  op->split_series = TRUE; op->mod = GCAL_RECURRENCE_MOD_ALL;
  op->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:future-series@example.org\r\nDTSTART:20261116T150000Z\r\nDTEND:20261116T160000Z\r\nSUMMARY:Stopped split\r\nEND:VEVENT\r\n");
  op->state = GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION; op->reason = GCAL_CONFERENCE_ERROR_CONFLICT;
  op->has_resume_state = TRUE; op->resume_state = GCAL_CONFERENCE_OPERATION_REMOTE_READY;
  op->split_future_committed = TRUE;
  op->split_choice_offers = offers;
  g_list_store_append (G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager)), op);
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  GtkWidget *group = settings_group (settings, "attention_group");
  GtkWidget *row = find_pending_expander (group);
  g_assert_nonnull (row);
  GtkWidget *finish_row = find_owned_button (group, "Finish Split (Overwrite Other Changes)");
  GtkWidget *undo_row = find_owned_button (group, "Undo Split");
  g_assert_true (shown (finish_row) == !!(offers & finish));
  g_assert_true (shown (undo_row) == !!(offers & undo));
  const char *subtitle = adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (row));
  if (!offers)
    {
      g_assert_null (strstr (subtitle, "changed elsewhere"));
      return;
    }
  g_assert_nonnull (strstr (subtitle, "This series was changed elsewhere while it was being split."));
  g_assert_nonnull (strstr (subtitle, "Attendees and their replies stay as they are now."));
  g_assert_true ((strstr (subtitle, "Finish the split, which overwrites that change") != NULL) == !!(offers & finish));
  g_assert_true ((strstr (subtitle, "restores the series as it was") != NULL) == !!(offers & undo));
  /* Either choice overwrites something: both are styled destructive. */
  if (finish_row) g_assert_true (gtk_widget_has_css_class (finish_row, "destructive-action"));
  if (undo_row) g_assert_true (gtk_widget_has_css_class (undo_row, "destructive-action"));
  g_assert_null (strstr (subtitle, "changed again"));
  if (offers != (finish | undo))
    return;

  /* Finish asks first; cancelling does nothing. */
  split_log.calls = split_log.alerts = 0;
  dialog_log.intercept = TRUE; dialog_log.shown = 0;
  g_signal_emit_by_name (finish_row, "activated");
  g_assert_cmpuint (dialog_log.shown, ==, 1);
  g_assert_cmpuint (split_log.calls, ==, 0);
  g_assert_cmpint (adw_alert_dialog_get_response_appearance (dialog_log.dialog, "confirm"), ==, ADW_RESPONSE_DESTRUCTIVE);
  g_assert_cmpstr (adw_alert_dialog_get_close_response (dialog_log.dialog), ==, "cancel");
  /* Enter cancels: the destructive answer is never the default (#18). */
  g_assert_cmpstr (adw_alert_dialog_get_default_response (dialog_log.dialog), ==, "cancel");
  answer_dialog ("cancel");
  g_assert_cmpuint (split_log.calls, ==, 0);
  g_assert_true (gtk_widget_get_sensitive (group));
  /* Confirmed: the manager is asked for exactly that, the rows wait for it. */
  g_signal_emit_by_name (finish_row, "activated");
  answer_dialog ("confirm");
  g_assert_cmpuint (split_log.calls, ==, 1);
  g_assert_cmpuint (split_log.choice, ==, GCAL_CONFERENCE_SPLIT_FINISH);
  g_assert_cmpstr (split_log.uuid, ==, op->uuid);
  g_assert_false (gtk_widget_get_sensitive (group));
  g_signal_emit_by_name (undo_row, "activated");
  g_assert_cmpuint (dialog_log.shown, ==, 2);
  g_assert_cmpuint (split_log.calls, ==, 1);
  /* It lapsed: the series changed again, and records were added, so only undo
   * is offered now, and the entry says to choose again. */
  op->split_choice_offers = undo;
  op->split_choice_lapsed = TRUE;
  g_task_return_boolean (g_steal_pointer (&split_log.task), TRUE);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_true (gtk_widget_get_sensitive (group));
  g_assert_cmpuint (split_log.alerts, ==, 0);
  g_assert_false (shown (find_owned_button (group, "Finish Split (Overwrite Other Changes)")));
  g_assert_true (shown (find_owned_button (group, "Undo Split")));
  g_assert_null (strstr (adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (find_pending_expander (group))), "Finish the split"));
  g_assert_nonnull (strstr (adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (find_pending_expander (group))),
                            "The series changed again after your last choice. Choose again."));

  /* Undo, confirmed, which fails: told like the other rows, still offered. */
  g_signal_emit_by_name (find_owned_button (group, "Undo Split"), "activated");
  g_assert_cmpint (adw_alert_dialog_get_response_appearance (dialog_log.dialog, "confirm"), ==, ADW_RESPONSE_DESTRUCTIVE);
  g_assert_cmpstr (adw_alert_dialog_get_default_response (dialog_log.dialog), ==, "cancel");
  answer_dialog ("confirm");
  g_assert_cmpuint (split_log.calls, ==, 2);
  g_assert_cmpuint (split_log.choice, ==, GCAL_CONFERENCE_SPLIT_UNDO);
  g_task_return_new_error (g_steal_pointer (&split_log.task), GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Not waiting");
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_cmpuint (split_log.alerts, ==, 1);
  g_assert_true (gtk_widget_get_sensitive (group));
  g_assert_true (shown (find_owned_button (group, "Undo Split")));
  g_clear_pointer (&split_log.uuid, g_free);
  dialog_log.intercept = FALSE;
  g_clear_object (&dialog_log.dialog);
}
/* A split waiting for the user's choice of @offers, listed in Needs Attention. */
static GcalConferenceOperation *
waiting_split (Fixture *f, guint offers)
{
  GcalConferenceOperation *op = gcal_conference_operation_new ();
  op->uuid = g_strdup ("5d1e2f3a-4b5c-4d6e-8f70-8192a3b4c5d6");
  op->source_uid = g_strdup ("source"); op->target_uid = g_strdup ("source");
  op->event_uid = g_strdup ("source-series@example.org"); op->recurrence_id = g_strdup ("");
  op->split_series = TRUE; op->mod = GCAL_RECURRENCE_MOD_ALL;
  op->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:future-series@example.org\r\nDTSTART:20261116T150000Z\r\nDTEND:20261116T160000Z\r\nSUMMARY:Stopped split\r\nEND:VEVENT\r\n");
  op->state = GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION; op->reason = GCAL_CONFERENCE_ERROR_CONFLICT;
  op->has_resume_state = TRUE; op->resume_state = GCAL_CONFERENCE_OPERATION_REMOTE_READY;
  op->split_future_committed = TRUE;
  op->split_choice_offers = offers;
  op->version = 4;
  g_list_store_append (G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager)), op);
  return op;
}
static void
split_confirm_while_busy (Fixture *f, gconstpointer data)
{
  /* D-no-busy-on-confirm (#18): a Finish dialog left open while the user
   * confirmed Undo from another one must not start a second choice once the
   * first is running. */
  g_autoptr (GcalConferenceOperation) op = waiting_split (f, GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_FINISH) |
                                                             GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_UNDO));
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  GtkWidget *group = settings_group (settings, "attention_group");
  split_log.calls = split_log.alerts = 0;
  dialog_log.intercept = TRUE; dialog_log.shown = 0;
  g_signal_emit_by_name (find_owned_button (group, "Finish Split (Overwrite Other Changes)"), "activated");
  g_autoptr (AdwAlertDialog) finish_dialog = g_object_ref (dialog_log.dialog);
  GAsyncReadyCallback finish_callback = dialog_log.callback;
  gpointer finish_data = dialog_log.data;
  g_signal_emit_by_name (find_owned_button (group, "Undo Split"), "activated");
  g_assert_cmpuint (dialog_log.shown, ==, 2);
  answer_dialog ("confirm");
  g_assert_cmpuint (split_log.calls, ==, 1);
  g_assert_cmpuint (split_log.choice, ==, GCAL_CONFERENCE_SPLIT_UNDO);
  g_assert_false (gtk_widget_get_sensitive (group));
  /* The Finish dialog is confirmed while Undo runs: nothing more is asked. */
  g_clear_object (&dialog_log.dialog);
  dialog_log.dialog = g_steal_pointer (&finish_dialog);
  dialog_log.callback = finish_callback; dialog_log.data = finish_data;
  answer_dialog ("confirm");
  g_assert_cmpuint (split_log.calls, ==, 1);
  g_assert_cmpuint (split_log.choice, ==, GCAL_CONFERENCE_SPLIT_UNDO);
  g_task_return_boolean (g_steal_pointer (&split_log.task), TRUE);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_true (gtk_widget_get_sensitive (group));
  g_clear_pointer (&split_log.uuid, g_free);
  dialog_log.intercept = FALSE;
  g_clear_object (&dialog_log.dialog);
}
static void
split_confirm_after_change (Fixture *f, gconstpointer data)
{
  /* L1 (#18): the split's journal changes while its Finish or Undo dialog is
   * open (here or in another Calendar: it lapsed and the same choice was
   * offered again, or it went). Confirm consented to a state the user never
   * saw, so it is refused and they are told to look again.
   * 0: re-offered with the same choices. 1: no longer waiting. 2: unchanged. */
  guint mode = GPOINTER_TO_UINT (data);
  guint both = GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_FINISH) | GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_UNDO);
  g_autoptr (GcalConferenceOperation) op = waiting_split (f, both);
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  GtkWidget *group = settings_group (settings, "attention_group");
  split_log.calls = split_log.alerts = 0;
  dialog_log.intercept = TRUE; dialog_log.shown = 0;
  g_signal_emit_by_name (find_owned_button (group, "Finish Split (Overwrite Other Changes)"), "activated");
  g_assert_cmpuint (dialog_log.shown, ==, 1);
  if (mode == 0)
    {
      /* Lapsed and offered again: a new journal version, the same offers. */
      op->version += 2; op->split_choice_lapsed = TRUE;
      gcal_conference_operation_notify_state (op);
    }
  else if (mode == 1)
    {
      GListStore *pending = G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager));
      g_list_store_remove_all (pending);
    }
  while (g_main_context_iteration (NULL, FALSE))
    ;
  answer_dialog ("confirm");
  if (mode == 2)
    {
      g_assert_cmpuint (split_log.calls, ==, 1);
      g_task_return_boolean (g_steal_pointer (&split_log.task), TRUE);
      while (g_main_context_iteration (NULL, FALSE))
        ;
    }
  else
    {
      g_assert_cmpuint (split_log.calls, ==, 0);
      g_assert_cmpuint (split_log.alerts, ==, 1);
    }
  g_assert_true (gtk_widget_get_sensitive (group));
  g_clear_pointer (&split_log.uuid, g_free);
  dialog_log.intercept = FALSE;
  g_clear_object (&dialog_log.dialog);
}
static void
split_undo_names_kept_room (Fixture *f, gconstpointer data)
{
  /* D3 (#18): Undo removes the new series but not its new Zoom meeting, which
   * stays listed for the user to delete. The dialog says so, only when the
   * split has one. */
  gboolean zoom = GPOINTER_TO_UINT (data);
  g_autoptr (GcalConferenceOperation) op = waiting_split (f, GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_UNDO));
  if (zoom)
    op->resource = gcal_conference_resource_new ("zoom", "connection", "verified-subject", "issuer", "future-id", "https://zoom.us/j/456", NULL);
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  GtkWidget *group = settings_group (settings, "attention_group");
  dialog_log.intercept = TRUE; dialog_log.shown = 0;
  g_signal_emit_by_name (find_owned_button (group, "Undo Split"), "activated");
  g_assert_cmpuint (dialog_log.shown, ==, 1);
  const char *body = adw_alert_dialog_get_body (dialog_log.dialog);
  g_assert_nonnull (strstr (body, "the new series of future meetings is removed"));
  const char *kept = "Its new Zoom meeting is not deleted: it stays listed under Meetings Created by Calendar, where you can delete it.";
  g_assert_true ((strstr (body, kept) != NULL) == zoom);
  answer_dialog ("cancel");
  dialog_log.intercept = FALSE;
  g_clear_object (&dialog_log.dialog);
}
static void
split_confirmation_window_destroyed (Fixture *f, gconstpointer data)
{
  /* #18 item 4: a Finish dialog whose window is destroyed before it answers
   * still ends, holding nothing (the #41 R15 pattern). 0: the window goes
   * with the dialog open. 1: the explicit-close control. 2: answered Confirm,
   * the dialog closes (leaving the screen) while the window stays: the answer
   * is still delivered, once, not turned into Cancel. */
  guint how = GPOINTER_TO_UINT (data);
  GcalConferenceOperation *op = waiting_split (f, GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_FINISH));
  g_object_add_weak_pointer (G_OBJECT (op), (gpointer *) &op);
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", FALSE, NULL);
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  GtkWidget *settings = gcal_conference_settings_new (f->manager);
  gtk_window_present (window);
  adw_dialog_present (ADW_DIALOG (settings), GTK_WIDGET (window));
  while (g_main_context_iteration (NULL, FALSE))
    ;
  split_log.calls = 0;
  dialog_log.intercept = FALSE;
  g_signal_emit_by_name (find_owned_button (settings_group (GCAL_CONFERENCE_SETTINGS (settings), "attention_group"),
                                            "Finish Split (Overwrite Other Changes)"), "activated");
  AdwDialog *dialog = adw_window_get_visible_dialog (ADW_WINDOW (window));
  g_assert_true (ADW_IS_ALERT_DIALOG (dialog));
  if (how == 1)
    adw_dialog_force_close (dialog);
  else if (how == 2)
    g_signal_emit_by_name (dialog, "response", "confirm");
  for (guint pass = 0; pass < 2; pass++)
    {
      if (pass == 1 || how != 2)
        gtk_window_destroy (window);
      for (gint64 end = g_get_monotonic_time () + 500 * G_TIME_SPAN_MILLISECOND; g_get_monotonic_time () < end;)
        {
          g_main_context_iteration (NULL, FALSE);
          g_usleep (1000);
        }
      g_assert_cmpuint (split_log.calls, ==, (how == 2 ? 1 : 0));
      if (split_log.task)
        g_task_return_boolean (g_steal_pointer (&split_log.task), TRUE);
      while (g_main_context_iteration (NULL, FALSE))
        ;
      if (how != 2)
        break;
    }
  g_clear_pointer (&split_log.uuid, g_free);
  /* Only the confirmation could still hold the operation now. */
  g_list_store_remove_all (G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager)));
  g_object_unref (op);
  g_assert_null (op);
}
static void
split_progress_is_truthful (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("source");
  op->target_uid = g_strdup ("source");
  op->event_uid = g_strdup ("source-series@example.org");
  op->recurrence_id = g_strdup ("");
  op->split_series = TRUE;
  op->mod = GCAL_RECURRENCE_MOD_ALL;
  op->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:future-series@example.org\r\nDTSTART:20261116T150000Z\r\nDTEND:20261116T160000Z\r\nSUMMARY:Future series test\r\nEND:VEVENT\r\n");
  op->state = mode == 1 ? GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN : GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION;
  op->reason = mode == 1 ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME : GCAL_CONFERENCE_ERROR_CONFLICT;
  op->has_resume_state = mode != 1;
  op->resume_state = GCAL_CONFERENCE_OPERATION_SAVING;
  op->split_future_committed = mode != 1;
  op->split_source_committed = mode == 2;
  op->calendar_committed = mode == 2;
  if (mode == 2) op->state = GCAL_CONFERENCE_OPERATION_CLEANUP_PENDING;
  g_list_store_append (G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager)), op);
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (
    gcal_conference_settings_new (f->manager)));
  GtkWidget *group = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (settings), GCAL_TYPE_CONFERENCE_SETTINGS, "attention_group"));
  g_assert_true (gtk_widget_get_visible (group));
  GtkWidget *row = find_pending_expander (group);
  g_assert_nonnull (row);
  const char *subtitle = adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (row));
  if (mode == 0)
    {
      g_assert_nonnull (strstr (subtitle, "future series has been saved"));
      g_assert_nonnull (strstr (subtitle, "not finished"));
    }
  else if (mode == 1)
    g_assert_nonnull (strstr (subtitle, "could not be confirmed"));
  else
    g_assert_nonnull (strstr (subtitle, "Both series have been saved"));
  GtkWidget *cancel = find_owned_button (group, "Cancel Pending Save");
  g_assert_nonnull (cancel);
  g_assert_false (gtk_widget_get_sensitive (cancel));
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
}

/* #19: a split saved whose future meetings run in UTC until Retry puts them
 * back says so, why, and that cancelling keeps them as they are. */
static void
rezone_pending_is_explained (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("source");
  op->target_uid = g_strdup ("source");
  op->event_uid = g_strdup ("plain@example.org");
  op->recurrence_id = g_strdup ("20261116T120000Z");
  op->mod = GCAL_RECURRENCE_MOD_THIS_AND_FUTURE;
  op->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:plain@example.org\r\nRECURRENCE-ID:20261116T120000Z\r\nDTSTART:20261116T120000Z\r\nDTEND:20261116T130000Z\r\nSUMMARY:Plain series\r\nEND:VEVENT\r\n");
  op->state = GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION;
  op->has_resume_state = TRUE;
  op->resume_state = GCAL_CONFERENCE_OPERATION_COMMITTED;
  op->calendar_committed = TRUE;
  /* Modes 3 and 5: the split is still unconfirmed after a lost receipt. */
  gboolean unconfirmed = mode == 3 || mode == 5;
  op->rezone_pending = !unconfirmed;
  op->rezone_intent = unconfirmed;
  op->calendar_committed = !unconfirmed;
  if (unconfirmed) op->resume_state = GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN;
  op->reason = mode == 0 || mode == 5 ? GCAL_CONFERENCE_ERROR_REMOTE_FAILURE :
               mode == 1 ? GCAL_CONFERENCE_ERROR_CONFLICT :
               mode == 4 ? GCAL_CONFERENCE_ERROR_UNSUPPORTED : GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
  g_list_store_append (G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager)), op);
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (
    gcal_conference_settings_new (f->manager)));
  GtkWidget *group = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (settings), GCAL_TYPE_CONFERENCE_SETTINGS, "attention_group"));
  GtkWidget *row = find_pending_expander (group);
  g_assert_nonnull (row);
  const char *subtitle = adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (row));
  if (unconfirmed)
    {
      g_assert_nonnull (strstr (subtitle, "The calendar change could not be confirmed"));
      g_assert_nonnull (strstr (subtitle, mode == 5 ? "Connect to the calendar, then retry" : "Retry to check them again"));
      g_assert_null (strstr (subtitle, "cancel"));
    }
  else
    {
      g_assert_nonnull (strstr (subtitle, "The series was split"));
      g_assert_nonnull (strstr (subtitle, mode == 0 ? "Connect to the calendar" : mode == 1 ? "changed elsewhere" :
                                         mode == 4 ? "could not be restored safely" : "could not be restored"));
      if (mode != 4) g_assert_null (strstr (subtitle, "safely"));
      g_assert_nonnull (strstr (subtitle, "cancel to keep them as they are"));
    }
  g_assert_true (gtk_widget_get_sensitive (find_owned_button (group, "Check Status / Retry…")));
  g_assert_cmpint (gtk_widget_get_sensitive (find_owned_button (group, "Cancel Pending Save")), ==, !unconfirmed);
}

static GtkWidget *
settings_group (GcalConferenceSettings *settings, const char *name)
{
  return GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (settings), GCAL_TYPE_CONFERENCE_SETTINGS, name));
}
static void
collect_action_rows (GtkWidget *widget, GPtrArray *rows)
{
  if (ADW_IS_ACTION_ROW (widget))
    g_ptr_array_add (rows, widget);
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    collect_action_rows (child, rows);
}
static GPtrArray *
group_rows (GtkWidget *group)
{
  GPtrArray *rows = g_ptr_array_new ();
  collect_action_rows (group, rows);
  return rows;
}
static gboolean
has_label (GtkWidget *widget, const char *text)
{
  if (GTK_IS_LABEL (widget) && gtk_widget_get_visible (widget) && g_strcmp0 (gtk_label_get_text (GTK_LABEL (widget)), text) == 0)
    return TRUE;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    if (has_label (child, text))
      return TRUE;
  return FALSE;
}
static gboolean
precedes (GtkWidget *first, GtkWidget *second)
{
  if (gtk_widget_get_parent (first) != gtk_widget_get_parent (second))
    return FALSE;
  for (GtkWidget *w = gtk_widget_get_next_sibling (first); w; w = gtk_widget_get_next_sibling (w))
    if (w == second)
      return TRUE;
  return FALSE;
}
static GcalConferenceSettings *
settings_without_identities (Fixture *f, GcalConferenceStore **store, GcalConferenceManager **manager, char **directory)
{
  *directory = g_dir_make_tmp ("calendar-settings-empty-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (*directory, "conference.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  *store = gcal_conference_store_new (file, NULL);
  *manager = gcal_conference_manager_new (*store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  return GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (*manager)));
}
static void
main_page_groups (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceStore) empty_store = NULL;
  g_autoptr (GcalConferenceManager) empty_manager = NULL;
  g_autofree char *directory = NULL;
  g_autoptr (GcalConferenceSettings) empty = settings_without_identities (f, &empty_store, &empty_manager, &directory);
  GtkWidget *attention = settings_group (empty, "attention_group");
  GtkWidget *accounts = settings_group (empty, "accounts_group");
  GtkWidget *connect = settings_group (empty, "connect_group");
  g_assert_true (precedes (attention, accounts));
  g_assert_true (precedes (accounts, connect));
  g_assert_false (gtk_widget_get_visible (attention));
  g_assert_false (gtk_widget_get_visible (accounts));
  g_assert_true (gtk_widget_get_visible (connect));
  g_assert_cmpstr (adw_preferences_group_get_title (ADW_PREFERENCES_GROUP (attention)), ==, "Needs Attention");
  g_assert_cmpstr (adw_preferences_group_get_title (ADW_PREFERENCES_GROUP (accounts)), ==, "Your Accounts");
  g_assert_cmpstr (adw_preferences_group_get_title (ADW_PREFERENCES_GROUP (connect)), ==, "Connect an Account");
  g_autoptr (GPtrArray) connect_rows_list = group_rows (connect);
  g_assert_cmpstr (adw_preferences_row_get_title (g_ptr_array_index (connect_rows_list, 0)), ==, "Zoom");

  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  accounts = settings_group (settings, "accounts_group");
  g_assert_false (gtk_widget_get_visible (settings_group (settings, "attention_group")));
  g_assert_true (gtk_widget_get_visible (accounts));
  g_autoptr (GPtrArray) rows = group_rows (accounts);
  g_assert_cmpuint (rows->len, ==, 1);
  g_assert_cmpstr (adw_preferences_row_get_title (g_ptr_array_index (rows, 0)), ==, "Zoom");
  g_assert_true (gtk_list_box_row_get_activatable (g_ptr_array_index (rows, 0)));
  g_assert_true (gtk_widget_get_visible (settings_group (settings, "connect_group")));
  g_unlink (g_build_filename (directory, "conference.db", NULL));
  g_clear_object (&empty_manager);
  g_clear_object (&empty_store);
  g_rmdir (directory);
}
static void settle (void);
static void
account_row_subtitle (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  const char *names[] = { "Work Calendar", "Home Calendar" };
  for (guint i = 0; i < 2; i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), i);
      e_source_set_display_name (gcal_calendar_get_source (calendar), names[i]);
    }
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  g_autoptr (GPtrArray) rows = group_rows (settings_group (settings, "accounts_group"));
  g_assert_cmpuint (rows->len, ==, 1);
  g_assert_cmpstr (adw_action_row_get_subtitle (g_ptr_array_index (rows, 0)), ==, "different-email@example.org · not used with any calendar");
  g_assert_true (gcal_conference_manager_assign (f->manager, "source:source", uuid, TRUE, NULL));
  settle ();
  g_autoptr (GPtrArray) one = group_rows (settings_group (settings, "accounts_group"));
  g_assert_cmpuint (one->len, ==, 1);
  g_assert_cmpstr (adw_action_row_get_subtitle (g_ptr_array_index (one, 0)), ==, "different-email@example.org · used with Work Calendar");
  g_assert_true (gcal_conference_manager_assign (f->manager, "source:destination", uuid, TRUE, NULL));
  settle ();
  g_autoptr (GPtrArray) two = group_rows (settings_group (settings, "accounts_group"));
  g_assert_cmpuint (two->len, ==, 1);
  g_assert_cmpstr (adw_action_row_get_subtitle (g_ptr_array_index (two, 0)), ==, "different-email@example.org · used with Work Calendar, Home Calendar");
}
static void
needs_attention_and_sign_in_needed (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  GtkWidget *accounts = settings_group (settings, "accounts_group");
  g_assert_false (has_label (accounts, "Sign in needed"));
  g_assert_false (gtk_widget_get_visible (settings_group (settings, "attention_group")));

  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("source");
  op->target_uid = g_strdup ("source");
  op->event_uid = g_strdup ("auth@example.org");
  op->recurrence_id = g_strdup ("");
  op->connection_uuid = g_strdup (uuid);
  op->state = GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION;
  op->reason = GCAL_CONFERENCE_ERROR_AUTH_REQUIRED;
  op->has_resume_state = TRUE;
  op->resume_state = GCAL_CONFERENCE_OPERATION_CREATING;
  op->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:auth@example.org\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nSUMMARY:Needs sign in\r\nEND:VEVENT\r\n");
  g_list_store_append (G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager)), op);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  GtkWidget *attention = settings_group (settings, "attention_group");
  g_assert_true (gtk_widget_get_visible (attention));
  g_assert_nonnull (find_retry_button (attention));
  g_assert_nonnull (find_owned_button (attention, "Cancel Pending Save"));
  g_assert_true (has_label (accounts, "Sign in needed"));
  g_list_store_remove_all (G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager)));
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_false (gtk_widget_get_visible (attention));
  g_assert_false (has_label (accounts, "Sign in needed"));

  g_assert_true (gcal_conference_store_disconnect (f->store, uuid, NULL));
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_true (has_label (accounts, "Sign in needed"));
  g_autoptr (GPtrArray) rows = group_rows (accounts);
  g_assert_cmpuint (rows->len, ==, 1);
}
static void
connect_rows (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) zoom = g_object_new (local_provider_get_type (), NULL);
  g_autoptr (GcalConferenceProvider) meet = g_object_new (local_provider_get_type (), NULL);
  ((LocalProvider *) meet)->id = "meet";
  gcal_conference_manager_add_provider (f->manager, zoom);
  gcal_conference_manager_add_provider (f->manager, meet);
  gcal_conference_manager_set_oauth (f->manager, NULL);
  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  GtkWidget *connect = settings_group (settings, "connect_group");
  g_autoptr (GPtrArray) rows = group_rows (connect);
  g_assert_cmpuint (rows->len, ==, 3);
  g_assert_cmpstr (adw_preferences_row_get_title (g_ptr_array_index (rows, 0)), ==, "Zoom");
  g_assert_cmpstr (adw_preferences_row_get_title (g_ptr_array_index (rows, 1)), ==, "Google Meet");
  g_assert_cmpstr (adw_preferences_row_get_title (g_ptr_array_index (rows, 2)), ==, "Microsoft Teams");
  g_assert_true (gtk_list_box_row_get_activatable (g_ptr_array_index (rows, 0)));
  g_assert_true (gtk_list_box_row_get_activatable (g_ptr_array_index (rows, 1)));
  g_assert_false (gtk_list_box_row_get_activatable (g_ptr_array_index (rows, 2)));
  g_assert_false (has_label (g_ptr_array_index (rows, 0), "Not available yet"));
  g_assert_false (has_label (g_ptr_array_index (rows, 1), "Not available yet"));
  g_assert_true (has_label (g_ptr_array_index (rows, 2), "Not available yet"));
  /* Zoom keeps calling the existing connect flow. */
  g_assert_null (((LocalProvider *) zoom)->pending);
  g_signal_emit_by_name (g_ptr_array_index (rows, 0), "activated");
  g_assert_nonnull (((LocalProvider *) zoom)->pending);
  local_complete ((LocalProvider *) zoom);
  while (g_main_context_iteration (NULL, FALSE))
    ;
}
static const char *
zoom_connect_subtitle (GtkWidget *connect)
{
  g_autoptr (GPtrArray) rows = group_rows (connect);

  for (guint i = 0; i < rows->len; i++)
    if (!g_strcmp0 (adw_preferences_row_get_title (g_ptr_array_index (rows, i)), "Zoom"))
      return adw_action_row_get_subtitle (ADW_ACTION_ROW (g_ptr_array_index (rows, i)));

  g_assert_not_reached ();
}
static void
connect_row_offers_another_zoom_account (Fixture *f, gconstpointer unused)
{
  const char *first_uuid = gcal_conference_connection_get_uuid (f->connection);
  const char *second_uuid = "a9e385ba-118a-477a-a2ac-3af877c93bfb";

  /* Start without a Zoom identity, with a Zoom service that can sign in. */
  g_assert_true (gcal_conference_store_disconnect (f->store, first_uuid, NULL));
  g_assert_true (gcal_conference_store_remove_connection (f->store, first_uuid, TRUE, NULL));
  g_autoptr (GcalConferenceProvider) zoom = g_object_new (local_provider_get_type (), NULL);
  gcal_conference_manager_add_provider (f->manager, zoom);
  gcal_conference_manager_set_oauth (f->manager, NULL);

  g_autoptr (GcalConferenceSettings) settings = GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
  GtkWidget *connect = settings_group (settings, "connect_group");
  g_assert_cmpstr (zoom_connect_subtitle (connect), ==, "Connect a verified conference identity");

  /* Signing in on the same row again adds another account, so once one
   * exists the row says so, without reopening Settings. */
  g_autoptr (GcalConferenceConnection) first = gcal_conference_connection_new (first_uuid, "zoom", "first-subject", "issuer", "first@example.org", "First identity", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, first, NULL));
  settle ();
  g_assert_cmpstr (zoom_connect_subtitle (connect), ==, "Connect another Zoom account");

  /* A second identity keeps the hint and gets its own account row. */
  g_autoptr (GcalConferenceConnection) second = gcal_conference_connection_new (second_uuid, "zoom", "second-subject", "issuer", "second@example.org", "Second identity", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, second, NULL));
  settle ();
  g_assert_cmpstr (zoom_connect_subtitle (connect), ==, "Connect another Zoom account");
  g_autoptr (GPtrArray) accounts = group_rows (settings_group (settings, "accounts_group"));
  g_assert_cmpuint (accounts->len, ==, 2);

  /* Removing every Zoom identity brings the first-account wording back. */
  for (guint i = 0; i < 2; i++)
    {
      const char *uuid = i ? second_uuid : first_uuid;
      g_assert_true (gcal_conference_store_disconnect (f->store, uuid, NULL));
      g_assert_true (gcal_conference_store_remove_connection (f->store, uuid, TRUE, NULL));
    }
  settle ();
  g_assert_cmpstr (zoom_connect_subtitle (connect), ==, "Connect a verified conference identity");
}

static void
settle (void)
{
  while (g_main_context_iteration (NULL, FALSE))
    ;
}
static GtkWidget *
find_type (GtkWidget *widget, GType type)
{
  if (G_TYPE_CHECK_INSTANCE_TYPE (widget, type))
    return widget;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *found = find_type (child, type);
      if (found)
        return found;
    }
  return NULL;
}
static GtkWidget *
dialog_navigation_view (GcalConferenceSettings *settings)
{
  GtkWidget *view = find_type (adw_dialog_get_child (ADW_DIALOG (settings)), ADW_TYPE_NAVIGATION_VIEW);
  g_assert_nonnull (view);
  return view;
}
static GtkWidget *
visible_page (GcalConferenceSettings *settings)
{
  return GTK_WIDGET (adw_navigation_view_get_visible_page (ADW_NAVIGATION_VIEW (dialog_navigation_view (settings))));
}
static GtkWidget *
open_account_page (GcalConferenceSettings *settings, const char *uuid)
{
  g_autoptr (GPtrArray) rows = group_rows (settings_group (settings, "accounts_group"));
  for (guint i = 0; i < rows->len; i++)
    {
      GtkWidget *row = g_ptr_array_index (rows, i);
      if (g_strcmp0 (g_object_get_data (G_OBJECT (row), "connection-uuid"), uuid))
        continue;
      g_assert_false (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (visible_page (settings)));
      g_signal_emit_by_name (row, "activated");
      settle ();
      GtkWidget *page = visible_page (settings);
      g_assert_true (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (page));
      return page;
    }
  g_assert_not_reached ();
}
static GtkWidget *
page_child (GtkWidget *page, const char *name)
{
  return GTK_WIDGET (gtk_widget_get_template_child (page, GCAL_TYPE_CONFERENCE_ACCOUNT_PAGE, name));
}
static void
collect_switches (GtkWidget *widget, GPtrArray *rows)
{
  if (ADW_IS_SWITCH_ROW (widget))
    g_ptr_array_add (rows, widget);
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    collect_switches (child, rows);
}
static GPtrArray *
page_switches (GtkWidget *page, const char *group)
{
  GPtrArray *rows = g_ptr_array_new ();
  collect_switches (page_child (page, group), rows);
  return rows;
}
static GtkWidget *
switch_for (GtkWidget *page, const char *group, const char *account)
{
  g_autoptr (GPtrArray) rows = page_switches (page, group);
  for (guint i = 0; i < rows->len; i++)
    if (!g_strcmp0 (g_object_get_data (g_ptr_array_index (rows, i), "account-key"), account))
      return g_ptr_array_index (rows, i);
  return NULL;
}
static void
toggle (GtkWidget *page, const char *group, const char *account, gboolean active)
{
  GtkWidget *row = switch_for (page, group, account);
  g_assert_nonnull (row);
  adw_switch_row_set_active (ADW_SWITCH_ROW (row), active);
  settle ();
}
static gboolean
is_active (GtkWidget *page, const char *group, const char *account)
{
  GtkWidget *row = switch_for (page, group, account);
  g_assert_nonnull (row);
  return adw_switch_row_get_active (ADW_SWITCH_ROW (row));
}
static GcalConferenceSettings *
new_settings (Fixture *f)
{
  return GCAL_CONFERENCE_SETTINGS (g_object_ref_sink (gcal_conference_settings_new (f->manager)));
}
static GtkWidget *
present_in_window (GcalConferenceSettings *settings)
{
  GtkWidget *window = adw_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 640, 800);
  gtk_window_present (GTK_WINDOW (window));
  adw_dialog_present (ADW_DIALOG (settings), window);
  settle ();
  return window;
}
static void
close_window (GcalConferenceSettings *settings, GtkWidget *window)
{
  adw_dialog_force_close (ADW_DIALOG (settings));
  gtk_window_destroy (GTK_WINDOW (window));
  settle ();
}
static void
wait_for_alert_gone (GtkWidget *window)
{
  gint64 deadline = g_get_monotonic_time () + 3 * G_TIME_SPAN_SECOND;
  while (find_type (window, ADW_TYPE_ALERT_DIALOG) && g_get_monotonic_time () < deadline)
    g_main_context_iteration (NULL, FALSE);
  g_assert_null (find_type (window, ADW_TYPE_ALERT_DIALOG));
  /* A dialog presented right after another one closes is dropped until its close animation ends. */
  gint64 settled = g_get_monotonic_time () + G_TIME_SPAN_SECOND / 2;
  while (g_get_monotonic_time () < settled)
    g_main_context_iteration (NULL, FALSE);
}

static void
main_page_capture (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  capture_settings (settings);
}
static void
main_page_has_no_legacy_groups (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  g_assert_null (gtk_widget_get_template_child (GTK_WIDGET (settings), GCAL_TYPE_CONFERENCE_SETTINGS, "account_row"));
  g_assert_null (gtk_widget_get_template_child (GTK_WIDGET (settings), GCAL_TYPE_CONFERENCE_SETTINGS, "default_row"));
  g_assert_null (gtk_widget_get_template_child (GTK_WIDGET (settings), GCAL_TYPE_CONFERENCE_SETTINGS, "connections_group"));
  /* Managed meetings moved to each account's Meetings page. */
  g_assert_null (gtk_widget_get_template_child (GTK_WIDGET (settings), GCAL_TYPE_CONFERENCE_SETTINGS, "owned_group"));
}
static void
account_page_use_with_assigns (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, uuid);
  g_autoptr (GPtrArray) rows = page_switches (page, "use_with_group");
  g_assert_cmpuint (rows->len, ==, 2);
  g_assert_cmpstr (adw_preferences_group_get_title (ADW_PREFERENCES_GROUP (page_child (page, "use_with_group"))), ==, "Use With");
  g_assert_cmpstr (adw_preferences_group_get_title (ADW_PREFERENCES_GROUP (page_child (page, "new_events_group"))), ==, "New Events");
  g_assert_cmpstr (adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (page_child (page, "use_with_group"))), ==, "Calendars where “Add Zoom Meeting” appears when you create an event.");
  g_autoptr (GListModel) source = gcal_conference_manager_list_for_account (f->manager, "source:source");
  g_autoptr (GListModel) destination = gcal_conference_manager_list_for_account (f->manager, "source:destination");
  g_assert_false (is_active (page, "use_with_group", "source:source"));
  g_assert_false (is_active (page, "use_with_group", "source:destination"));
  /* Nothing is assigned yet, so no calendar account offers New Events. */
  g_autoptr (GPtrArray) none = page_switches (page, "new_events_group");
  g_assert_cmpuint (none->len, ==, 0);
  toggle (page, "use_with_group", "source:source", TRUE);
  g_assert_cmpuint (g_list_model_get_n_items (source), ==, 1);
  g_assert_cmpuint (g_list_model_get_n_items (destination), ==, 0);
  toggle (page, "use_with_group", "source:destination", TRUE);
  g_assert_cmpuint (g_list_model_get_n_items (destination), ==, 1);
  g_assert_true (is_active (page, "use_with_group", "source:source"));
  toggle (page, "use_with_group", "source:source", FALSE);
  g_assert_cmpuint (g_list_model_get_n_items (source), ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (destination), ==, 1);
  g_assert_false (is_active (page, "use_with_group", "source:source"));
}
static void
account_page_meet_shows_only_bound_account (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) meet = g_object_new (local_provider_get_type (), NULL);
  ((LocalProvider *) meet)->id = "meet";
  gcal_conference_manager_add_provider (f->manager, meet);
  g_autoptr (ESource) root = e_source_new_with_uid ("work-account", NULL, NULL);
  e_source_set_display_name (root, "Work");
  e_source_collection_set_identity (e_source_get_extension (root, E_SOURCE_EXTENSION_COLLECTION), "person@example.org");
  e_source_goa_set_account_id (e_source_get_extension (root, E_SOURCE_EXTENSION_GOA), "42");
  g_list_store_append (f->sources, root);
  g_autoptr (GcalCalendar) work_calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  e_source_set_parent (gcal_calendar_get_source (work_calendar), "work-account");
  g_autoptr (GcalConferenceConnection) bound = gcal_conference_connection_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "meet", "meet-subject", "issuer", "meet@example.org", "Meet", NULL);
  g_assert_true (gcal_conference_store_put_workstation_connection (f->store, bound, "goa:42", NULL));
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, "a9e385ba-118a-477a-a2ac-3af877c93bfb");
  g_autoptr (GPtrArray) rows = page_switches (page, "use_with_group");
  g_assert_cmpuint (rows->len, ==, 1);
  g_assert_cmpstr (g_object_get_data (g_ptr_array_index (rows, 0), "account-key"), ==, "goa:42");
  g_assert_cmpstr (adw_preferences_row_get_title (g_ptr_array_index (rows, 0)), ==, "Work");
  g_assert_cmpstr (adw_action_row_get_subtitle (g_ptr_array_index (rows, 0)), ==, "person@example.org");
  g_assert_cmpstr (adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (page_child (page, "use_with_group"))), ==, "Calendars where “Add Google Meet Meeting” appears when you create an event.");
  /* The unbound Zoom identity still lists every calendar account. */
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (f->calendars)), ==, 2);
  adw_navigation_view_pop (ADW_NAVIGATION_VIEW (dialog_navigation_view (settings)));
  settle ();
  GtkWidget *zoom_page = open_account_page (settings, gcal_conference_connection_get_uuid (f->connection));
  g_autoptr (GPtrArray) zoom_rows = page_switches (zoom_page, "use_with_group");
  g_assert_cmpuint (zoom_rows->len, ==, 2);
}
static void
new_events_default_is_per_calendar_account (Fixture *f, gconstpointer unused)
{
  const char *first = gcal_conference_connection_get_uuid (f->connection);
  const char *second = "a9e385ba-118a-477a-a2ac-3af877c93bfb";
  g_autoptr (GcalConferenceConnection) other = gcal_conference_connection_new (second, "zoom", "other-subject", "issuer", "other@example.org", "Other", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, other, NULL));
  const char *accounts[] = { "source:source", "source:destination" };
  for (guint i = 0; i < 2; i++)
    {
      g_assert_true (gcal_conference_manager_assign (f->manager, accounts[i], first, TRUE, NULL));
      g_assert_true (gcal_conference_manager_assign (f->manager, accounts[i], second, TRUE, NULL));
    }
  g_assert_true (gcal_conference_manager_set_default (f->manager, "source:source", second, NULL));
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, first);
  g_autoptr (GPtrArray) rows = page_switches (page, "new_events_group");
  g_assert_cmpuint (rows->len, ==, 2);
  g_assert_false (is_active (page, "new_events_group", "source:source"));
  g_assert_false (is_active (page, "new_events_group", "source:destination"));
  /* On replaces another service's default for that calendar account only. */
  toggle (page, "new_events_group", "source:source", TRUE);
  g_autofree char *source_default = gcal_conference_store_dup_default (f->store, "source:source", NULL);
  g_autofree char *destination_default = gcal_conference_store_dup_default (f->store, "source:destination", NULL);
  g_assert_cmpstr (source_default, ==, first);
  g_assert_null (destination_default);
  g_assert_true (is_active (page, "new_events_group", "source:source"));
  toggle (page, "new_events_group", "source:destination", TRUE);
  g_autofree char *destination_on = gcal_conference_store_dup_default (f->store, "source:destination", NULL);
  g_assert_cmpstr (destination_on, ==, first);
  /* Off clears the default for that account only. */
  toggle (page, "new_events_group", "source:destination", FALSE);
  g_autofree char *destination_off = gcal_conference_store_dup_default (f->store, "source:destination", NULL);
  g_autofree char *source_kept = gcal_conference_store_dup_default (f->store, "source:source", NULL);
  g_assert_null (destination_off);
  g_assert_cmpstr (source_kept, ==, first);
  /* Off never clears a default that belongs to another identity. */
  g_assert_true (gcal_conference_manager_set_default (f->manager, "source:destination", second, NULL));
  settle ();
  g_assert_false (is_active (page, "new_events_group", "source:destination"));
  toggle (page, "new_events_group", "source:source", FALSE);
  g_autofree char *source_off = gcal_conference_store_dup_default (f->store, "source:source", NULL);
  g_autofree char *destination_other = gcal_conference_store_dup_default (f->store, "source:destination", NULL);
  g_assert_null (source_off);
  g_assert_cmpstr (destination_other, ==, second);
}
static void
account_page_pops_when_identity_removed (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, uuid);
  g_assert_true (visible_page (settings) == page);
  sqlite3 *db;
  g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (db, "DELETE FROM connections", NULL, NULL, NULL), ==, SQLITE_OK);
  sqlite3_close (db);
  /* The store's cached identities refresh on its next write. */
  g_autoptr (GcalConferenceConnection) other = gcal_conference_connection_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "zoom", "other-subject", "issuer", "other@example.org", "Other", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, other, NULL));
  settle ();
  g_assert_false (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (visible_page (settings)));
}
static void
sign_in_again_reconnects (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) provider = g_object_new (local_provider_get_type (), NULL);
  LocalProvider *local = (LocalProvider *) provider;
  gcal_conference_manager_add_provider (f->manager, provider);
  gcal_conference_manager_set_oauth (f->manager, NULL);
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *sign_in = page_child (page, "sign_in_row");
  g_assert_cmpstr (adw_preferences_row_get_title (ADW_PREFERENCES_ROW (sign_in)), ==, "Sign In Again…");
  g_assert_true (gtk_widget_get_sensitive (sign_in));
  g_assert_null (local->pending);
  g_signal_emit_by_name (sign_in, "activated");
  g_assert_nonnull (local->pending);
  g_assert_cmpstr (local->uuid, ==, uuid);
  local_complete (local);
  settle ();
  g_assert_true (visible_page (settings) == page);
  g_assert_true (gtk_widget_get_sensitive (sign_in));
}
static void
account_page_rows_follow_calendar_accounts (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, gcal_conference_connection_get_uuid (f->connection));
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  g_object_set_data (G_OBJECT (calendar), "test-read-only", GINT_TO_POINTER (TRUE));
  g_object_notify (G_OBJECT (calendar), "read-only");
  settle ();
  g_autoptr (GPtrArray) rows = page_switches (page, "use_with_group");
  g_assert_cmpuint (rows->len, ==, 1);
  g_object_set_data (G_OBJECT (calendar), "test-read-only", NULL);
  g_object_notify (G_OBJECT (calendar), "read-only");
  settle ();
  g_autoptr (GPtrArray) both = page_switches (page, "use_with_group");
  g_assert_cmpuint (both->len, ==, 2);
}
static void
account_page_row_uses_identity_not_child_calendar (Fixture *f, gconstpointer unused)
{
  g_autoptr (ESource) root = e_source_new_with_uid ("work-account", NULL, NULL);
  e_source_set_display_name (root, "Work");
  e_source_collection_set_identity (e_source_get_extension (root, E_SOURCE_EXTENSION_COLLECTION), "person@work.example");
  e_source_goa_set_account_id (e_source_get_extension (root, E_SOURCE_EXTENSION_GOA), "42");
  g_list_store_append (f->sources, root);
  for (guint i = 0; i < 2; i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), i);
      e_source_set_parent (gcal_calendar_get_source (calendar), "work-account");
    }
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, gcal_conference_connection_get_uuid (f->connection));
  g_autoptr (GPtrArray) rows = page_switches (page, "use_with_group");
  g_assert_cmpuint (rows->len, ==, 1);
  g_assert_cmpstr (adw_preferences_row_get_title (g_ptr_array_index (rows, 0)), ==, "Work");
  g_assert_cmpstr (adw_action_row_get_subtitle (g_ptr_array_index (rows, 0)), ==, "person@work.example");
}
static void
account_page_auth_only_not_event_ready (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) provider = g_object_new (local_provider_get_type (), NULL);
  ((LocalProvider *) provider)->auth_only = TRUE;
  gcal_conference_manager_add_provider (f->manager, provider);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, gcal_conference_connection_get_uuid (f->connection));
  GtkWidget *assignment = switch_for (page, "use_with_group", "source:source");
  g_assert_nonnull (assignment);
  g_assert_false (gtk_widget_get_sensitive (assignment));
  g_assert_nonnull (strstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (assignment)), "not available yet"));
}
static void
account_page_follows_assignments_made_elsewhere (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceConnection) second = gcal_conference_connection_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "zoom", "another-subject", "another-issuer", "different-email@example.org", "Verified name", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, second, NULL));
  const char *uuid = gcal_conference_connection_get_uuid (second);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  /* The same email never assigns automatically. */
  g_autoptr (GListModel) assigned = gcal_conference_manager_list_for_account (f->manager, "source:source");
  g_assert_cmpuint (g_list_model_get_n_items (assigned), ==, 0);
  GtkWidget *page = open_account_page (settings, uuid);
  g_assert_false (is_active (page, "use_with_group", "source:source"));
  g_autoptr (GPtrArray) none = page_switches (page, "new_events_group");
  g_assert_cmpuint (none->len, ==, 0);
  g_assert_true (gcal_conference_manager_assign (f->manager, "source:source", uuid, TRUE, NULL));
  settle ();
  g_assert_true (is_active (page, "use_with_group", "source:source"));
  g_assert_false (is_active (page, "new_events_group", "source:source"));
  g_assert_true (gcal_conference_manager_set_default (f->manager, "source:source", uuid, NULL));
  settle ();
  g_assert_true (is_active (page, "new_events_group", "source:source"));
  g_assert_true (gcal_conference_manager_assign (f->manager, "source:source", uuid, FALSE, NULL));
  settle ();
  g_autoptr (GPtrArray) after = page_switches (page, "new_events_group");
  g_assert_cmpuint (after->len, ==, 0);
}
static void
account_row_without_email (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceConnection) blank = gcal_conference_connection_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "zoom", "blank-subject", "issuer", "", "No email", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, blank, NULL));
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  g_autoptr (GPtrArray) rows = group_rows (settings_group (settings, "accounts_group"));
  g_assert_cmpuint (rows->len, ==, 2);
  for (guint i = 0; i < rows->len; i++)
    {
      GtkWidget *row = g_ptr_array_index (rows, i);
      const char *subtitle = adw_action_row_get_subtitle (ADW_ACTION_ROW (row));
      g_assert_null (strstr (subtitle, "(null)"));
      if (!g_strcmp0 (g_object_get_data (G_OBJECT (row), "connection-uuid"), "a9e385ba-118a-477a-a2ac-3af877c93bfb"))
        g_assert_cmpstr (subtitle, ==, "not used with any calendar");
    }
}

/* Records a meeting Calendar created, exactly as a committed save does. */
static void
add_owned (Fixture *f, const char *source_uid, const char *event_uid, const char *remote_id, const char *summary, const char *uuid, gboolean series)
{
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->source_uid = g_strdup (source_uid);
  op->event_uid = g_strdup (event_uid);
  op->recurrence_id = g_strdup ("");
  op->account_key = g_strdup ("source:source");
  op->desired_ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:%s\r\nDTSTART:20261109T150000Z\r\nDTEND:20261109T160000Z\r\n%sSUMMARY:%s\r\nEND:VEVENT\r\n",
                                     event_uid, series ? "RRULE:FREQ=DAILY;COUNT=2\r\n" : "", summary);
  op->resource = gcal_conference_resource_new ("zoom", uuid, "verified-subject", "issuer", remote_id, "https://zoom.us/j/123", NULL);
  op->resource->capabilities = GCAL_CONFERENCE_CAPABILITY_DELETE | (series ? GCAL_CONFERENCE_CAPABILITY_SERIES_LINK : 0);
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_assert_true (gcal_conference_store_commit_saved (f->store, op, NULL));
  op->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
}
#define PRESENT_ICS(uid) "BEGIN:VEVENT\r\nUID:" uid "\r\nDTSTART:20261109T150000Z\r\nDTEND:20261109T160000Z\r\nSUMMARY:Still here\r\nEND:VEVENT\r\n"
/* Answers every calendar check: events in present are found, events in
 * unreachable fail as an unreachable backend, all others are not found. */
static guint
answer_checks (const char *const *present, const char *const *unreachable)
{
  guint answered = 0;
  settle ();
  while (gcal_test_calendar_transport.lookup_task)
    {
      const char *uid = gcal_test_calendar_transport.last_lookup_uid;
      if (present && g_strv_contains (present, uid))
        {
          g_autofree char *ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:%s\r\nDTSTART:20261109T150000Z\r\nDTEND:20261109T160000Z\r\nSUMMARY:Still here\r\nEND:VEVENT\r\n", uid);
          gcal_test_calendar_complete_lookup (ics);
        }
      else if (unreachable && g_strv_contains (unreachable, uid))
        gcal_test_calendar_fail_lookup (G_IO_ERROR, G_IO_ERROR_FAILED);
      else
        gcal_test_calendar_complete_lookup (NULL);
      answered++;
      settle ();
    }
  return answered;
}
static GtkWidget *
meetings_row (GtkWidget *account_page)
{
  return page_child (account_page, "meetings_row");
}
static GtkWidget *
open_meetings_page (GcalConferenceSettings *settings, GtkWidget *account_page)
{
  GtkWidget *row = meetings_row (account_page);
  g_assert_true (gtk_widget_get_visible (page_child (account_page, "meetings_group")));
  g_signal_emit_by_name (row, "activated");
  settle ();
  GtkWidget *page = visible_page (settings);
  g_assert_true (GCAL_IS_CONFERENCE_MEETINGS_PAGE (page));
  return page;
}
static void
collect_expanders (GtkWidget *widget, GPtrArray *rows)
{
  if (ADW_IS_EXPANDER_ROW (widget))
    g_ptr_array_add (rows, widget);
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    collect_expanders (child, rows);
}
static GPtrArray *
meeting_rows (GtkWidget *meetings_page)
{
  GPtrArray *rows = g_ptr_array_new ();
  collect_expanders (GTK_WIDGET (gtk_widget_get_template_child (meetings_page, GCAL_TYPE_CONFERENCE_MEETINGS_PAGE, "meetings_group")), rows);
  return rows;
}
static GtkWidget *
meeting_row_titled (GtkWidget *meetings_page, const char *title)
{
  g_autoptr (GPtrArray) rows = meeting_rows (meetings_page);
  for (guint i = 0; i < rows->len; i++)
    if (!g_strcmp0 (adw_preferences_row_get_title (g_ptr_array_index (rows, i)), title))
      return g_ptr_array_index (rows, i);
  return NULL;
}
static void
respond_with (GtkWidget *alert, const char *response)
{
  g_autofree char *signal = g_strdup_printf ("response::%s", response);
  g_signal_emit_by_name (alert, signal, response);
  adw_dialog_force_close (ADW_DIALOG (alert));
}

static void
meetings_count_matches_list (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  const char *other = "a9e385ba-118a-477a-a2ac-3af877c93bfb";
  const char *blank = "2c2f3b8e-6f43-4d5c-9a55-1e2d6c4b7a10";
  g_autoptr (GcalConferenceConnection) second = gcal_conference_connection_new (other, "zoom", "other-subject", "issuer", "other@example.org", "Other", NULL);
  g_autoptr (GcalConferenceConnection) third = gcal_conference_connection_new (blank, "zoom", "blank-subject", "issuer", "blank@example.org", "Blank", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, second, NULL));
  g_assert_true (gcal_conference_store_put_connection (f->store, third, NULL));
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  add_owned (f, "source", "beta@example.org", "id-beta", "Beta", uuid, TRUE);
  add_owned (f, "source", "gamma@example.org", "id-gamma", "Gamma", uuid, FALSE);
  add_owned (f, "source", "other@example.org", "id-other", "Other identity", other, FALSE);
  /* An unparsable revision is not listed, so it is not counted either. */
  g_autoptr (GcalConferenceOperation) broken = gcal_conference_operation_new ();
  broken->source_uid = g_strdup ("source");
  broken->event_uid = g_strdup ("broken@example.org");
  broken->recurrence_id = g_strdup ("");
  broken->desired_ics = g_strdup ("saved");
  broken->resource = gcal_conference_resource_new ("zoom", uuid, "verified-subject", "issuer", "id-broken", "https://zoom.us/j/123", NULL);
  broken->state = GCAL_CONFERENCE_OPERATION_COMMITTED;
  g_assert_true (gcal_conference_store_commit_saved (f->store, broken, NULL));

  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *row = meetings_row (page);
  g_assert_cmpstr (adw_preferences_group_get_title (ADW_PREFERENCES_GROUP (page_child (page, "meetings_group"))), ==, "Meetings Created by Calendar");
  g_assert_cmpstr (adw_preferences_row_get_title (ADW_PREFERENCES_ROW (row)), ==, "3 meetings");
  /* Opening the dialog checks each recorded meeting once: these three and the other identity's. */
  const char *present[] = { "alpha@example.org", "beta@example.org", "gamma@example.org", NULL };
  g_assert_cmpuint (answer_checks (present, NULL), ==, 4);
  g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, 4);
  const char *subtitle = adw_action_row_get_subtitle (ADW_ACTION_ROW (row));
  g_assert_true (!subtitle || !*subtitle);
  GtkWidget *meetings = open_meetings_page (settings, page);
  g_autoptr (GPtrArray) rows = meeting_rows (meetings);
  g_assert_cmpuint (rows->len, ==, 3);
  g_assert_null (meeting_row_titled (meetings, "Other identity"));
  /* No second automatic check when the list opens. */
  g_assert_cmpuint (answer_checks (present, NULL), ==, 0);

  adw_navigation_view_pop (ADW_NAVIGATION_VIEW (dialog_navigation_view (settings)));
  adw_navigation_view_pop (ADW_NAVIGATION_VIEW (dialog_navigation_view (settings)));
  settle ();
  GtkWidget *other_page = open_account_page (settings, other);
  g_assert_cmpstr (adw_preferences_row_get_title (ADW_PREFERENCES_ROW (meetings_row (other_page))), ==, "1 meeting");
  /* Already checked when the dialog opened. */
  g_assert_cmpuint (answer_checks (NULL, NULL), ==, 0);
  adw_navigation_view_pop (ADW_NAVIGATION_VIEW (dialog_navigation_view (settings)));
  settle ();
  /* No meetings: the row is hidden and nothing is checked. */
  GtkWidget *blank_page = open_account_page (settings, blank);
  g_assert_false (gtk_widget_get_visible (page_child (blank_page, "meetings_group")));
  g_assert_cmpuint (answer_checks (NULL, NULL), ==, 0);
}
static void
meetings_hidden_for_other_providers (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) meet = g_object_new (local_provider_get_type (), NULL);
  ((LocalProvider *) meet)->id = "meet";
  gcal_conference_manager_add_provider (f->manager, meet);
  const char *uuid = "a9e385ba-118a-477a-a2ac-3af877c93bfb";
  g_autoptr (GcalConferenceConnection) connection = gcal_conference_connection_new (uuid, "meet", "meet-subject", "issuer", "meet@example.org", "Meet", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, connection, NULL));
  /* A record naming this identity is still not offered for Zoom cleanup. */
  add_owned (f, "source", "meet@example.org", "id-meet", "Meet meeting", uuid, FALSE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, uuid);
  g_assert_false (gtk_widget_get_visible (page_child (page, "meetings_group")));
  g_assert_cmpuint (answer_checks (NULL, NULL), ==, 0);
}
static void
meetings_leftover_first (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  add_owned (f, "source", "beta@example.org", "id-beta", "Beta", uuid, FALSE);
  add_owned (f, "source", "gamma@example.org", "id-gamma", "Gamma", uuid, TRUE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, uuid);
  const char *present[] = { "alpha@example.org", NULL };
  g_assert_cmpuint (answer_checks (present, NULL), ==, 3);
  GtkWidget *row = meetings_row (page);
  g_assert_cmpstr (adw_preferences_row_get_title (ADW_PREFERENCES_ROW (row)), ==, "3 meetings");
  g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), ==, "2 not found in your calendars");
  GtkWidget *meetings = open_meetings_page (settings, page);
  g_autoptr (GPtrArray) rows = meeting_rows (meetings);
  g_assert_cmpuint (rows->len, ==, 3);
  const char *first = adw_preferences_row_get_title (g_ptr_array_index (rows, 0));
  const char *second = adw_preferences_row_get_title (g_ptr_array_index (rows, 1));
  g_assert_true ((!g_strcmp0 (first, "Beta") && !g_strcmp0 (second, "Gamma")) || (!g_strcmp0 (first, "Gamma") && !g_strcmp0 (second, "Beta")));
  g_assert_cmpstr (adw_preferences_row_get_title (g_ptr_array_index (rows, 2)), ==, "Alpha");
  g_assert_true (has_label (g_ptr_array_index (rows, 0), "Not found in calendar"));
  g_assert_true (has_label (g_ptr_array_index (rows, 1), "Not found in calendar"));
  g_assert_false (has_label (g_ptr_array_index (rows, 2), "Not found in calendar"));
  /* Existing subtitle information is kept on each row. */
  g_assert_true (g_str_has_prefix (adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (meeting_row_titled (meetings, "Alpha"))),
                                   "Zoom meeting id-alpha · different-email@example.org · "));
  g_assert_nonnull (strstr (adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (meeting_row_titled (meetings, "Gamma"))), "Zoom series id-gamma · All occurrences"));
  /* Leftovers are only reported; nothing is deleted automatically. */
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_autoptr (GPtrArray) records = gcal_conference_store_list_owned (f->store, NULL);
  g_assert_cmpuint (records->len, ==, 3);
}
static void
meetings_unreachable_not_leftover (Fixture *f, gconstpointer data)
{
  gboolean mixed = GPOINTER_TO_INT (data);
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  add_owned (f, "source", "beta@example.org", "id-beta", "Beta", uuid, FALSE);
  /* The original calendar is gone from this machine: that is unreachable, not absent. */
  add_owned (f, "removed-calendar", "gamma@example.org", "id-gamma", "Gamma", uuid, FALSE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, uuid);
  const char *present[] = { "alpha@example.org", NULL };
  const char *unreachable[] = { "beta@example.org", NULL };
  /* Mixed: beta is not found, gamma's calendar is unavailable. */
  g_assert_cmpuint (answer_checks (present, mixed ? NULL : unreachable), ==, 2);
  GtkWidget *row = meetings_row (page);
  g_assert_cmpstr (adw_preferences_row_get_title (ADW_PREFERENCES_ROW (row)), ==, "3 meetings");
  g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), ==, mixed ? "1 not found in your calendars" : "Couldn’t check calendars");
  GtkWidget *meetings = open_meetings_page (settings, page);
  g_autoptr (GPtrArray) rows = meeting_rows (meetings);
  g_assert_cmpuint (rows->len, ==, 3);
  g_assert_false (has_label (meeting_row_titled (meetings, "Alpha"), "Not found in calendar"));
  g_assert_false (has_label (meeting_row_titled (meetings, "Gamma"), "Not found in calendar"));
  g_assert_true (has_label (meeting_row_titled (meetings, "Gamma"), "Couldn’t check"));
  g_assert_true (has_label (meeting_row_titled (meetings, "Beta"), mixed ? "Not found in calendar" : "Couldn’t check"));
  if (mixed)
    g_assert_true (g_ptr_array_index (rows, 0) == meeting_row_titled (meetings, "Beta"));
  else
    g_assert_false (has_label (meeting_row_titled (meetings, "Beta"), "Not found in calendar"));
}
static void
meetings_delete_confirms_and_cleans_exact_record (Fixture *f, gconstpointer data)
{
  gboolean series = GPOINTER_TO_INT (data);
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  /* Whole-series cleanup also needs a provider that can delete a series. */
  g_autoptr (GcalConferenceProvider) provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
  gcal_conference_manager_add_provider (f->manager, provider);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  add_owned (f, "source", "beta@example.org", "id-beta", "Beta", uuid, series);
  /* Cleanup only runs for the identity still assigned to the meeting's calendar account. */
  g_assert_true (gcal_conference_manager_assign (f->manager, "source:source", uuid, TRUE, NULL));
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  g_assert_cmpuint (answer_checks (NULL, NULL), ==, 2);
  GtkWidget *meetings = open_meetings_page (settings, page);
  GtkWidget *beta = meeting_row_titled (meetings, "Beta");
  g_assert_nonnull (beta);
  g_assert_null (find_owned_button (beta, series ? "Delete Meeting…" : "Delete Series…"));
  GtkWidget *delete = find_owned_button (beta, series ? "Delete Series…" : "Delete Meeting…");
  g_assert_nonnull (delete);
  g_assert_true (gtk_widget_has_css_class (delete, "destructive-action"));
  /* Cancelling deletes nothing. */
  g_signal_emit_by_name (delete, "activated");
  settle ();
  GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, series ? "Delete Entire Zoom Series?" : "Delete Zoom Meeting?");
  g_assert_cmpstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), ==, series
    ? "Delete the entire recorded Zoom series id-beta hosted by different-email@example.org? The Zoom meeting for all occurrences will be deleted. All calendar events and shared links pointing to this series will stop working. Calendar events and notes will be kept. This cannot be undone."
    : "Delete the recorded Zoom meeting id-beta hosted by different-email@example.org? Any calendar event or shared link still pointing to this meeting will stop working. Calendar events and notes will be kept. This cannot be undone.");
  g_assert_cmpstr (adw_alert_dialog_get_response_label (ADW_ALERT_DIALOG (alert), "delete"), ==, series ? "_Delete Entire Zoom Series" : "_Delete Zoom Meeting");
  g_assert_cmpint (adw_alert_dialog_get_response_appearance (ADW_ALERT_DIALOG (alert), "delete"), ==, ADW_RESPONSE_DESTRUCTIVE);
  g_assert_cmpstr (adw_alert_dialog_get_default_response (ADW_ALERT_DIALOG (alert)), ==, "cancel");
  respond_with (alert, "cancel");
  wait_for_alert_gone (window);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (provider), ==, 0);
  /* Confirming deletes exactly that recorded meeting. */
  delete = find_owned_button (meeting_row_titled (meetings, "Beta"), series ? "Delete Series…" : "Delete Meeting…");
  g_signal_emit_by_name (delete, "activated");
  settle ();
  alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  respond_with (alert, "delete");
  gint64 deadline = g_get_monotonic_time () + 3 * G_TIME_SPAN_SECOND;
  while (gcal_test_conference_provider_get_deletes (provider) == 0 && g_get_monotonic_time () < deadline)
    g_main_context_iteration (NULL, FALSE);
  settle ();
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (provider), ==, 1);
  g_autoptr (GcalConferenceResource) deleted = gcal_test_conference_provider_dup_deleted_resource (provider);
  g_assert_cmpstr (deleted->remote_id, ==, "id-beta");
  g_autoptr (GcalConferenceResource) gone = gcal_conference_store_lookup_owned (f->store, "source", "beta@example.org", "", NULL, NULL);
  g_autoptr (GcalConferenceResource) kept = gcal_conference_store_lookup_owned (f->store, "source", "alpha@example.org", "", NULL, NULL);
  g_assert_null (gone);
  g_assert_nonnull (kept);
  /* Success is a toast, not a dialog; the list and count follow the store. */
  g_assert_null (find_type (window, ADW_TYPE_ALERT_DIALOG));
  g_assert_null (meeting_row_titled (meetings, "Beta"));
  g_assert_nonnull (meeting_row_titled (meetings, "Alpha"));
  g_assert_cmpstr (adw_preferences_row_get_title (ADW_PREFERENCES_ROW (meetings_row (page))), ==, "1 meeting");
  close_window (settings, window);
}
static void
meetings_page_pops_to_root (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, uuid);
  answer_checks (NULL, NULL);
  open_meetings_page (settings, page);
  sqlite3 *db;
  g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (db, "DELETE FROM connections", NULL, NULL, NULL), ==, SQLITE_OK);
  sqlite3_close (db);
  g_autoptr (GcalConferenceConnection) other = gcal_conference_connection_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "zoom", "other-subject", "issuer", "other@example.org", "Other", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, other, NULL));
  settle ();
  GtkWidget *visible = visible_page (settings);
  g_assert_false (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (visible));
  g_assert_false (GCAL_IS_CONFERENCE_MEETINGS_PAGE (visible));
}
/* The backend of the "source" test calendar: "local" for one whose miss is
 * its own store's, "caldav" for a server calendar (#33). */
static void
set_source_backend (Fixture *f, const char *name)
{
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (calendar), E_SOURCE_EXTENSION_CALENDAR), name);
}
/* Manual Check Calendar re-checks, reports with the existing wording and never deletes. */
static void
managed_zoom_requires_confirmation (Fixture *f, gconstpointer data)
{
  gboolean series = GPOINTER_TO_INT (data);
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceProvider) provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_DELETE);
  gcal_conference_manager_add_provider (f->manager, provider);
  add_owned (f, "source", "owned@example.org", "exact-id", series ? "Testing Zoom Series" : "Testing Zoom", uuid, series);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  const char *present[] = { "owned@example.org", NULL };
  g_assert_cmpuint (answer_checks (present, NULL), ==, 1);
  GtkWidget *meetings = open_meetings_page (settings, page);
  GtkWidget *row = meeting_row_titled (meetings, series ? "Testing Zoom Series" : "Testing Zoom");
  g_assert_nonnull (row);
  g_assert_nonnull (find_owned_button (row, series ? "Delete Series…" : "Delete Meeting…"));
  GtkWidget *check = find_owned_button (row, "Check Calendar");
  g_assert_nonnull (check);
  const struct { const char *const *present, *const *unreachable; const char *heading; const char *row_label; } cases[] = {
    { present, NULL, "Calendar Event Found", NULL },
    { NULL, present, "Calendar Check Inconclusive", "Couldn’t check" },
    { NULL, NULL, "Calendar Event Not Found", "Not found in calendar" },
  };
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      check = find_owned_button (meeting_row_titled (meetings, series ? "Testing Zoom Series" : "Testing Zoom"), "Check Calendar");
      g_signal_emit_by_name (check, "activated");
      g_assert_cmpuint (answer_checks (cases[i].present, cases[i].unreachable), ==, 1);
      GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
      g_assert_nonnull (alert);
      g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, cases[i].heading);
      if (i == 1)
        g_assert_nonnull (strstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), "No meeting was deleted"));
      if (i == 2)
        g_assert_cmpstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), ==,
                         "Your calendar doesn’t have this event any more. If you’re sure it was deleted, you can delete this Zoom meeting. If your calendar was offline or recently re-added, check it first.");
      respond_with (alert, "close");
      wait_for_alert_gone (window);
      row = meeting_row_titled (meetings, series ? "Testing Zoom Series" : "Testing Zoom");
      if (cases[i].row_label)
        g_assert_true (has_label (row, cases[i].row_label));
      else
        g_assert_false (has_label (row, "Not found in calendar") || has_label (row, "Couldn’t check"));
    }
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (provider), ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "owned@example.org", "", NULL, NULL);
  g_assert_nonnull (owned);
  close_window (settings, window);
}
/* check_owned_finish: only a calendar that answered "no such event" is not found. */
static GcalConferenceOwned *
find_owned_record (GPtrArray *records, const char *event_uid)
{
  for (guint i = 0; i < records->len; i++)
    if (!g_strcmp0 (((GcalConferenceOwned *) g_ptr_array_index (records, i))->event_uid, event_uid))
      return g_ptr_array_index (records, i);
  g_assert_not_reached ();
}
static ICalComponent *
check_owned (Fixture *f, GcalConferenceOwned *owned, gboolean answer, const char *ics, GQuark domain, gint code, GError **error)
{
  GAsyncResult *pending = NULL;
  gcal_conference_manager_check_owned_async (f->manager, owned, NULL, completed, &pending);
  if (answer)
    {
      g_assert_nonnull (gcal_test_calendar_transport.lookup_task);
      if (ics || !domain)
        gcal_test_calendar_complete_lookup (ics);
      else
        gcal_test_calendar_fail_lookup (domain, code);
    }
  g_assert_null (gcal_test_calendar_transport.lookup_task);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  return gcal_conference_manager_check_owned_finish (f->manager, result, error);
}
/* The test calendar's failure text carries a placeholder URL, query and token. */
static void
assert_no_backend_text (const GError *error)
{
  g_assert_nonnull (error);
  g_assert_null (strstr (error->message, "example.org"));
  g_assert_null (strstr (error->message, "http"));
  g_assert_null (strstr (error->message, "?"));
  g_assert_null (strstr (error->message, "token"));
  g_assert_null (strstr (error->message, "example-token-123"));
  g_assert_null (strstr (error->message, "user@example.com"));
}
static void
check_owned_not_found_vs_unreachable (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  add_owned (f, "removed-calendar", "gone@example.org", "id-gone", "Gone", uuid, FALSE);
  g_autoptr (GPtrArray) records = gcal_conference_store_list_owned (f->store, NULL);
  GcalConferenceOwned *alpha = find_owned_record (records, "alpha@example.org");
  g_autoptr (GError) error = NULL;
  /* A server calendar's miss may be a failed read, even online (#33): only
   * a local calendar's is "not found", as below. */
  set_source_backend (f, "caldav");
  /* #39: reported apart, as not confirmed: never "not found". */
  g_assert_null (check_owned (f, alpha, TRUE, NULL, 0, 0, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
  g_clear_error (&error);
  /* Its real failures, and offline, stay unreachable. */
  g_assert_null (check_owned (f, alpha, TRUE, NULL, G_IO_ERROR, G_IO_ERROR_FAILED, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  /* The backend's own message may carry its URL and a query string. */
  assert_no_backend_text (error);
  g_clear_error (&error);
  calendars_offline = TRUE;
  g_assert_null (check_owned (f, alpha, TRUE, NULL, 0, 0, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_clear_error (&error);
  calendars_offline = FALSE;
  set_source_backend (f, "local");
  /* Found. */
  g_autoptr (ICalComponent) found = check_owned (f, alpha, TRUE, PRESENT_ICS ("alpha@example.org"), 0, 0, &error);
  g_assert_no_error (error);
  g_assert_nonnull (found);
  /* The calendar answered that the event does not exist. */
  g_assert_null (check_owned (f, alpha, TRUE, NULL, 0, 0, &error));
  g_assert_error (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND);
  g_clear_error (&error);
  /* Any other backend failure is unreachable, never "not found". */
  const struct { GQuark domain; gint code; } failures[] = {
    { G_IO_ERROR, G_IO_ERROR_FAILED },
    { G_IO_ERROR, G_IO_ERROR_TIMED_OUT },
    { E_CLIENT_ERROR, E_CLIENT_ERROR_REPOSITORY_OFFLINE },
    { E_CLIENT_ERROR, E_CLIENT_ERROR_AUTHENTICATION_REQUIRED },
    { E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_NO_SUCH_CALENDAR },
  };
  for (guint i = 0; i < G_N_ELEMENTS (failures); i++)
    {
      g_assert_null (check_owned (f, alpha, TRUE, NULL, failures[i].domain, failures[i].code, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      assert_no_backend_text (error);
      g_clear_error (&error);
    }
  /* The original calendar is not available here: unreachable, with no lookup. */
  guint lookups = gcal_test_calendar_transport.lookups;
  g_assert_null (check_owned (f, find_owned_record (records, "gone@example.org"), FALSE, NULL, 0, 0, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_clear_error (&error);
  g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, lookups);
  /* An offline calendar answers from its cache: a miss there is not proof of deletion. */
  calendars_offline = TRUE;
  g_assert_null (check_owned (f, alpha, TRUE, NULL, 0, 0, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_clear_error (&error);
  /* Going offline while the lookup runs is not a definite answer either. */
  calendars_offline = FALSE;
  GAsyncResult *pending = NULL;
  gcal_conference_manager_check_owned_async (f->manager, alpha, NULL, completed, &pending);
  calendars_offline = TRUE;
  gcal_test_calendar_complete_lookup (NULL);
  g_autoptr (GAsyncResult) dropped = await_result (&pending);
  g_assert_null (gcal_conference_manager_check_owned_finish (f->manager, dropped, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_clear_error (&error);
  /* Back online, the same miss is a definite not found again. */
  calendars_offline = FALSE;
  g_assert_null (check_owned (f, alpha, TRUE, NULL, 0, 0, &error));
  g_assert_error (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND);
  g_clear_error (&error);
}
/* The account page and list treat an offline calendar's miss as unreachable. */
static void
meetings_offline_not_leftover (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  calendars_offline = TRUE;
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, uuid);
  g_assert_cmpuint (answer_checks (NULL, NULL), ==, 1);
  g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (meetings_row (page))), ==, "Couldn’t check calendars");
  GtkWidget *meetings = open_meetings_page (settings, page);
  g_assert_false (has_label (meeting_row_titled (meetings, "Alpha"), "Not found in calendar"));
  g_assert_true (has_label (meeting_row_titled (meetings, "Alpha"), "Couldn’t check"));
}

/* #39: a server calendar (CalDAV, Google) that does not return a meeting's
 * event while online may have failed to read it (#33), so its miss is "Not
 * confirmed in calendar": listed first and warned about like a leftover, never
 * called "not found", and nothing is deleted. Offline or failing, it stays
 * "Couldn't check". @data: index into server_miss_cases. */
static GtkWidget *account_list_row (GcalConferenceSettings *settings, const char *uuid);
static GtkWidget *find_label (GtkWidget *widget, const char *text);
typedef struct
{
  const char *backend;
  gboolean offline, failing;
} ServerMissCase;
static const ServerMissCase server_miss_cases[] = {
  { "caldav", FALSE, FALSE }, { "caldav", TRUE, FALSE }, { "caldav", FALSE, TRUE },
  { "google", FALSE, FALSE }, { "google", TRUE, FALSE }, { "google", FALSE, TRUE },
};
static void
meetings_server_calendar_miss (Fixture *f, gconstpointer data)
{
  const ServerMissCase *c = &server_miss_cases[GPOINTER_TO_UINT (data)];
  gboolean unconfirmed = !c->offline && !c->failing;
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceProvider) provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
  gcal_conference_manager_add_provider (f->manager, provider);
  set_source_backend (f, c->backend);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  add_owned (f, "source", "beta@example.org", "id-beta", "Beta", uuid, FALSE);
  add_owned (f, "source", "gamma@example.org", "id-gamma", "Gamma", uuid, TRUE);
  calendars_offline = c->offline;
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  const char *present[] = { "alpha@example.org", NULL };
  const char *failing[] = { "beta@example.org", "gamma@example.org", NULL };
  g_assert_cmpuint (answer_checks (c->offline ? NULL : present, c->failing ? failing : NULL), ==, 3);
  /* The main page: a warning line only for a miss the calendar reported online. */
  GtkWidget *accounts = settings_group (settings, "accounts_group");
  GtkWidget *warning = find_label (account_list_row (settings, uuid), "2 not confirmed in your calendars");
  if (unconfirmed)
    {
      g_assert_nonnull (warning);
      g_assert_true (gtk_widget_has_css_class (warning, "warning"));
    }
  else
    g_assert_null (warning);
  g_assert_false (has_label (accounts, "2 not found in your calendars"));
  g_assert_false (has_label (accounts, "1 not found in your calendars"));
  GtkWidget *page = open_account_page (settings, uuid);
  g_assert_cmpuint (answer_checks (NULL, NULL), ==, 0);
  g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (meetings_row (page))), ==,
                   unconfirmed ? "2 not confirmed in your calendars" : "Couldn’t check calendars");
  GtkWidget *meetings = open_meetings_page (settings, page);
  g_autoptr (GPtrArray) rows = meeting_rows (meetings);
  g_assert_cmpuint (rows->len, ==, 3);
  const char *beta_label = unconfirmed ? "Not confirmed in calendar" : "Couldn’t check";
  g_assert_true (has_label (meeting_row_titled (meetings, "Beta"), beta_label));
  g_assert_true (has_label (meeting_row_titled (meetings, "Gamma"), beta_label));
  g_assert_false (has_label (meeting_row_titled (meetings, "Beta"), "Not found in calendar"));
  g_assert_false (has_label (meeting_row_titled (meetings, "Gamma"), "Not found in calendar"));
  if (unconfirmed)
    {
      /* Listed first, before the meeting that was found. */
      g_assert_cmpstr (adw_preferences_row_get_title (g_ptr_array_index (rows, 2)), ==, "Alpha");
      g_assert_false (has_label (g_ptr_array_index (rows, 2), "Not confirmed in calendar"));
      /* Checked again by hand: said as not confirmed, not as gone. */
      GtkWidget *check = find_owned_button (meeting_row_titled (meetings, "Beta"), "Check Calendar");
      g_signal_emit_by_name (check, "activated");
      g_assert_cmpuint (answer_checks (present, NULL), ==, 1);
      GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
      g_assert_nonnull (alert);
      g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Calendar Event Not Confirmed");
      g_assert_null (strstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), "doesn’t have this event"));
      respond_with (alert, "close");
      wait_for_alert_gone (window);
      g_assert_true (has_label (meeting_row_titled (meetings, "Beta"), "Not confirmed in calendar"));
    }
  /* Delete stays where it was, behind its own confirmation; nothing is deleted. */
  g_assert_nonnull (find_owned_button (meeting_row_titled (meetings, "Beta"), "Delete Meeting…"));
  g_assert_nonnull (find_owned_button (meeting_row_titled (meetings, "Gamma"), "Delete Series…"));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (provider), ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_autoptr (GPtrArray) records = gcal_conference_store_list_owned (f->store, NULL);
  g_assert_cmpuint (records->len, ==, 3);
  calendars_offline = FALSE;
  close_window (settings, window);
}

/* Real shape: a CalDAV calendar under a collection source (GOA extension) whose backend names the service. */
static void
add_calendar_account (Fixture *f, guint index, const char *uid, const char *goa_id, const char *name, const char *collection_backend)
{
  g_autoptr (ESource) root = e_source_new_with_uid (uid, NULL, NULL);
  e_source_set_display_name (root, name);
  e_source_backend_set_backend_name (e_source_get_extension (root, E_SOURCE_EXTENSION_COLLECTION), collection_backend);
  e_source_goa_set_account_id (e_source_get_extension (root, E_SOURCE_EXTENSION_GOA), goa_id);
  g_list_store_append (f->sources, root);
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), index);
  ESource *source = gcal_calendar_get_source (calendar);
  e_source_set_parent (source, uid);
  e_source_backend_set_backend_name (e_source_get_extension (source, E_SOURCE_EXTENSION_CALENDAR), "caldav");
}
static GcalConferenceProvider *
add_local_provider (Fixture *f, const char *id)
{
  GcalConferenceProvider *provider = g_object_new (local_provider_get_type (), NULL);
  ((LocalProvider *) provider)->id = id;
  gcal_conference_manager_add_provider (f->manager, provider);
  gcal_conference_manager_set_oauth (f->manager, NULL);
  return provider;
}
static GtkWidget *
connect_row (GcalConferenceSettings *settings, const char *title)
{
  g_autoptr (GPtrArray) rows = group_rows (settings_group (settings, "connect_group"));
  for (guint i = 0; i < rows->len; i++)
    if (!g_strcmp0 (adw_preferences_row_get_title (g_ptr_array_index (rows, i)), title))
      return g_ptr_array_index (rows, i);
  g_assert_not_reached ();
}
static void
local_fail (LocalProvider *self)
{
  g_autoptr (GTask) task = g_steal_pointer (&self->pending);
  g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Sign-in failed");
}
static gboolean
signin_shown (GcalConferenceSettings *settings)
{
  GtkWidget *group = settings_group (settings, "signin_group");
  return gtk_widget_get_visible (group) && has_label (group, "Waiting for Sign-In");
}
static void
connect_zoom_opens_account_page (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) zoom = add_local_provider (f, NULL);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  g_assert_false (signin_shown (settings));
  g_signal_emit_by_name (connect_row (settings, "Zoom"), "activated");
  g_assert_nonnull (((LocalProvider *) zoom)->pending);
  /* The guidance stays on the dialog, not in a toast, for the whole attempt. */
  settle ();
  g_assert_true (signin_shown (settings));
  g_assert_true (gtk_widget_get_visible (settings_group (settings, "signin_group")));
  g_assert_false (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (visible_page (settings)));
  local_complete ((LocalProvider *) zoom);
  settle ();
  g_assert_false (signin_shown (settings));
  GtkWidget *page = visible_page (settings);
  g_assert_true (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (page));
  g_assert_cmpstr (adw_navigation_page_get_title (ADW_NAVIGATION_PAGE (page)), ==, "Zoom");
}
static void
connect_failure_shows_alert (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) zoom = add_local_provider (f, NULL);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  g_signal_emit_by_name (connect_row (settings, "Zoom"), "activated");
  settle ();
  g_assert_true (signin_shown (settings));
  local_fail ((LocalProvider *) zoom);
  settle ();
  g_assert_false (signin_shown (settings));
  GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Sign-In Could Not Be Completed");
  g_assert_false (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (visible_page (settings)));
  respond_with (alert, "close");
  wait_for_alert_gone (window);
  close_window (settings, window);
}
static void
connect_cancel_clears_guidance (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) zoom = add_local_provider (f, NULL);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  g_signal_emit_by_name (connect_row (settings, "Zoom"), "activated");
  settle ();
  g_assert_true (signin_shown (settings));
  g_signal_emit_by_name (settings_group (settings, "signin_cancel"), "clicked");
  g_task_return_new_error (G_TASK (g_steal_pointer (&((LocalProvider *) zoom)->pending)), G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled");
  settle ();
  g_assert_false (signin_shown (settings));
  g_assert_false (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (visible_page (settings)));
}
static void
connect_meet_offers_google_accounts (Fixture *f, gconstpointer unused)
{
  add_calendar_account (f, 0, "google-work", "7", "Work Google", "google");
  add_calendar_account (f, 1, "other-account", "8", "Other Mail", "microsoft365");
  g_autoptr (GcalConferenceProvider) meet = add_local_provider (f, "meet");
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  g_signal_emit_by_name (connect_row (settings, "Google Meet"), "activated");
  settle ();
  GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  /* Only the Google account is offered, by name; nothing connects until one is chosen. */
  g_assert_true (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "goa:7"));
  g_assert_false (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "goa:8"));
  g_assert_nonnull (strstr (adw_alert_dialog_get_response_label (ADW_ALERT_DIALOG (alert), "goa:7"), "Work Google"));
  g_assert_true (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "cancel"));
  g_assert_cmpuint (connect_log.connects, ==, 0);
  g_assert_cmpint (g_atomic_int_get (&connect_log.launches), ==, 0);
  g_assert_false (signin_shown (settings));
  respond_with (alert, "goa:7");
  wait_for_alert_gone (window);
  g_assert_cmpuint (connect_log.connects, ==, 1);
  g_assert_cmpstr (connect_log.provider, ==, "meet");
  g_assert_cmpstr (connect_log.account_key, ==, "goa:7");
  g_assert_nonnull (((LocalProvider *) meet)->pending);
  g_assert_true (signin_shown (settings));
  local_complete ((LocalProvider *) meet);
  settle ();
  g_assert_false (signin_shown (settings));
  g_assert_true (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (visible_page (settings)));
  close_window (settings, window);
}
static void
connect_meet_declined_connects_nothing (Fixture *f, gconstpointer unused)
{
  add_calendar_account (f, 0, "google-work", "7", "Work Google", "google");
  g_autoptr (GcalConferenceProvider) meet = add_local_provider (f, "meet");
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  g_signal_emit_by_name (connect_row (settings, "Google Meet"), "activated");
  settle ();
  GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  /* A single Google account is still confirmed by name rather than used silently. */
  g_assert_cmpuint (connect_log.connects, ==, 0);
  respond_with (alert, "cancel");
  wait_for_alert_gone (window);
  g_assert_cmpuint (connect_log.connects, ==, 0);
  g_assert_null (((LocalProvider *) meet)->pending);
  g_assert_false (signin_shown (settings));
  close_window (settings, window);
}
static void
connect_teams_offers_microsoft_accounts (Fixture *f, gconstpointer unused)
{
  add_calendar_account (f, 0, "google-work", "7", "Work Google", "google");
  add_calendar_account (f, 1, "microsoft-work", "8", "Work Microsoft", "microsoft365");
  g_autoptr (GcalConferenceProvider) teams = add_local_provider (f, "teams");
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  g_signal_emit_by_name (connect_row (settings, "Microsoft Teams"), "activated");
  settle ();
  GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  /* Only the Microsoft account is offered, by name; nothing connects until one is chosen. */
  g_assert_true (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "goa:8"));
  g_assert_false (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "goa:7"));
  g_assert_nonnull (strstr (adw_alert_dialog_get_response_label (ADW_ALERT_DIALOG (alert), "goa:8"), "Work Microsoft"));
  g_assert_cmpuint (connect_log.connects, ==, 0);
  respond_with (alert, "goa:8");
  wait_for_alert_gone (window);
  g_assert_cmpuint (connect_log.connects, ==, 1);
  g_assert_cmpstr (connect_log.provider, ==, "teams");
  g_assert_cmpstr (connect_log.account_key, ==, "goa:8");
  g_assert_nonnull (((LocalProvider *) teams)->pending);
  g_assert_true (signin_shown (settings));
  local_complete ((LocalProvider *) teams);
  settle ();
  g_assert_false (signin_shown (settings));
  close_window (settings, window);
}
static void
connect_meet_without_google_opens_online_accounts (Fixture *f, gconstpointer unused)
{
  /* A writable calendar account exists, but it is not Google: it must not be used. */
  add_calendar_account (f, 0, "other-account", "8", "Other Mail", "microsoft365");
  g_autoptr (GcalConferenceProvider) meet = add_local_provider (f, "meet");
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  /* Calendar says what to do first and only opens Online Accounts when asked. */
  g_signal_emit_by_name (connect_row (settings, "Google Meet"), "activated");
  settle ();
  GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  g_assert_nonnull (strstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), "Add a Google account in Online Accounts first"));
  g_assert_true (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "cancel"));
  g_assert_cmpstr (adw_alert_dialog_get_response_label (ADW_ALERT_DIALOG (alert), "online-accounts"), ==, "_Open Online Accounts");
  g_assert_cmpstr (adw_alert_dialog_get_close_response (ADW_ALERT_DIALOG (alert)), ==, "cancel");
  g_assert_cmpint (g_atomic_int_get (&connect_log.launches), ==, 0);
  respond_with (alert, "cancel");
  wait_for_alert_gone (window);
  g_assert_cmpint (g_atomic_int_get (&connect_log.launches), ==, 0);
  g_signal_emit_by_name (connect_row (settings, "Google Meet"), "activated");
  settle ();
  alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  respond_with (alert, "online-accounts");
  wait_for_alert_gone (window);
  gint64 deadline = g_get_monotonic_time () + 3 * G_TIME_SPAN_SECOND;
  while (g_atomic_int_get (&connect_log.launches) < 1 && g_get_monotonic_time () < deadline)
    g_main_context_iteration (NULL, FALSE);
  g_assert_cmpint (g_atomic_int_get (&connect_log.launches), ==, 1);
  /* The synchronous D-Bus launcher never blocks the dialog. */
  g_assert_false (connect_log.launched_on_main_thread);
  g_assert_cmpstr (connect_log.panel, ==, "online-accounts");
  g_assert_null (connect_log.action);
  g_assert_cmpuint (connect_log.connects, ==, 0);
  g_assert_null (((LocalProvider *) meet)->pending);
  g_assert_false (signin_shown (settings));
  close_window (settings, window);
}
static void
connect_meet_escapes_account_names (Fixture *f, gconstpointer unused)
{
  add_calendar_account (f, 0, "google-work", "7", "Work_Google", "google");
  g_autoptr (GcalConferenceProvider) meet = add_local_provider (f, "meet");
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  g_signal_emit_by_name (connect_row (settings, "Google Meet"), "activated");
  settle ();
  GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  /* An underscore in a name is shown, not taken as a mnemonic. */
  g_assert_nonnull (strstr (adw_alert_dialog_get_response_label (ADW_ALERT_DIALOG (alert), "goa:7"), "Work__Google"));
  respond_with (alert, "cancel");
  wait_for_alert_gone (window);
  close_window (settings, window);
}
static GtkWidget *account_list_row (GcalConferenceSettings *settings, const char *uuid);
static GtkWidget *find_label (GtkWidget *widget, const char *text);
static gboolean has_class_ancestor (GtkWidget *widget, GtkWidget *stop, const char *css_class);
static void
main_page_warns_about_leftover_meetings (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  add_owned (f, "source", "beta@example.org", "id-beta", "Beta", uuid, FALSE);
  add_owned (f, "source", "gamma@example.org", "id-gamma", "Gamma", uuid, FALSE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *accounts = settings_group (settings, "accounts_group");
  g_assert_false (has_label (accounts, "2 not found in your calendars"));
  const char *present[] = { "alpha@example.org", NULL };
  g_assert_cmpuint (answer_checks (present, NULL), ==, 3);
  g_assert_true (has_label (accounts, "2 not found in your calendars"));
  /* A warning-styled subtitle line under the email, not a suffix that crowds the row. */
  GtkWidget *row = account_list_row (settings, uuid);
  GtkWidget *warning = find_label (row, "2 not found in your calendars");
  g_assert_true (gtk_widget_has_css_class (warning, "warning"));
  g_assert_true (has_class_ancestor (warning, row, "title"));
  g_assert_false (has_class_ancestor (warning, row, "suffixes"));
  /* The account page reuses those results: no second check, and nothing deleted. */
  GtkWidget *page = open_account_page (settings, uuid);
  g_assert_cmpuint (answer_checks (present, NULL), ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, 3);
  g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (meetings_row (page))), ==, "2 not found in your calendars");
  g_autoptr (GPtrArray) records = gcal_conference_store_list_owned (f->store, NULL);
  g_assert_cmpuint (records->len, ==, 3);
}
static void
main_page_unreachable_is_not_a_warning (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  const char *unreachable[] = { "alpha@example.org", NULL };
  g_assert_cmpuint (answer_checks (NULL, unreachable), ==, 1);
  g_autoptr (GPtrArray) rows = group_rows (settings_group (settings, "accounts_group"));
  g_assert_cmpuint (rows->len, ==, 1);
  g_assert_false (has_label (g_ptr_array_index (rows, 0), "1 not found in your calendars"));
  g_assert_false (has_label (g_ptr_array_index (rows, 0), "Couldn’t check calendars"));
}
static void
store_remove_connection (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  const char *other = "a9e385ba-118a-477a-a2ac-3af877c93bfb";
  g_autoptr (GcalConferenceConnection) second = gcal_conference_connection_new (other, "zoom", "other-subject", "issuer", "other@example.org", "Other", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, second, NULL));
  for (guint i = 0; i < 2; i++)
    {
      const char *id = i ? other : uuid;
      g_assert_true (gcal_conference_store_assign (f->store, "source:source", id, TRUE, NULL));
    }
  g_assert_true (gcal_conference_store_set_default (f->store, "source:source", uuid, NULL));
  g_assert_true (gcal_conference_store_assign (f->store, "source:destination", other, TRUE, NULL));
  g_assert_true (gcal_conference_store_set_default (f->store, "source:destination", other, NULL));
  add_owned (f, "source", "mine@example.org", "id-mine", "Mine", uuid, FALSE);
  add_owned (f, "source", "theirs@example.org", "id-theirs", "Theirs", other, FALSE);
  g_autoptr (GListModel) all = gcal_conference_store_list_all_connections (f->store, NULL);
  g_assert_cmpuint (g_list_model_get_n_items (all), ==, 2);
  /* A connected identity is never forgotten: Calendar signs out first. */
  g_autoptr (GError) live = NULL;
  g_assert_false (gcal_conference_store_remove_connection (f->store, uuid, TRUE, &live));
  g_assert_error (live, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
  g_assert_true (gcal_conference_store_disconnect (f->store, uuid, NULL));
  /* Recorded meetings are only forgotten when asked to. */
  g_autoptr (GError) owned = NULL;
  g_assert_false (gcal_conference_store_remove_connection (f->store, uuid, FALSE, &owned));
  g_assert_error (owned, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (g_list_model_get_n_items (all), ==, 2);
  g_assert_true (gcal_conference_store_remove_connection (f->store, uuid, TRUE, NULL));
  g_assert_cmpuint (g_list_model_get_n_items (all), ==, 1);
  g_autoptr (GcalConferenceConnection) kept = g_list_model_get_item (all, 0);
  g_assert_cmpstr (gcal_conference_connection_get_uuid (kept), ==, other);
  g_assert_false (gcal_conference_store_has_owned_meetings (f->store, uuid));
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, other));
  g_autoptr (GPtrArray) records = gcal_conference_store_list_owned (f->store, NULL);
  g_assert_cmpuint (records->len, ==, 1);
  g_autoptr (GListModel) source = gcal_conference_store_list_connections (f->store, "source:source", NULL);
  g_assert_cmpuint (g_list_model_get_n_items (source), ==, 1);
  g_autofree char *source_default = gcal_conference_store_dup_default (f->store, "source:source", NULL);
  g_autofree char *destination_default = gcal_conference_store_dup_default (f->store, "source:destination", NULL);
  g_assert_null (source_default);
  g_assert_cmpstr (destination_default, ==, other);
  /* Gone across a restart too. */
  g_clear_object (&f->store);
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  f->store = gcal_conference_store_new (file, NULL);
  g_autoptr (GListModel) reopened = gcal_conference_store_list_all_connections (f->store, NULL);
  g_assert_cmpuint (g_list_model_get_n_items (reopened), ==, 1);
}
static GtkWidget *
start_remove (GtkWidget *window, GtkWidget *page)
{
  GtkWidget *remove = page_child (page, "remove_row");
  g_assert_cmpstr (adw_preferences_row_get_title (ADW_PREFERENCES_ROW (remove)), ==, "Remove Account…");
  g_signal_emit_by_name (remove, "activated");
  settle ();
  GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  return alert;
}
static gboolean
connection_listed (Fixture *f, const char *uuid)
{
  g_autoptr (GListModel) all = gcal_conference_store_list_all_connections (f->store, NULL);
  for (guint i = 0; i < g_list_model_get_n_items (all); i++)
    {
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (all, i);
      if (!g_strcmp0 (gcal_conference_connection_get_uuid (connection), uuid))
        return TRUE;
    }
  return FALSE;
}
static GtkWidget *
account_list_row (GcalConferenceSettings *settings, const char *uuid)
{
  g_autoptr (GPtrArray) rows = group_rows (settings_group (settings, "accounts_group"));
  for (guint i = 0; i < rows->len; i++)
    if (!g_strcmp0 (g_object_get_data (g_ptr_array_index (rows, i), "connection-uuid"), uuid))
      return g_ptr_array_index (rows, i);
  return NULL;
}
static void
remove_account_removes_and_disappears (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_assert_true (gcal_conference_manager_assign (f->manager, "source:source", uuid, TRUE, NULL));
  g_assert_true (gcal_conference_manager_set_default (f->manager, "source:source", uuid, NULL));
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *alert = start_remove (window, page);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Remove Zoom Account?");
  g_assert_nonnull (strstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), "Your Zoom account itself isn’t affected."));
  g_assert_true (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "cancel"));
  g_assert_true (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "remove"));
  g_assert_false (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "review"));
  g_assert_cmpstr (adw_alert_dialog_get_response_label (ADW_ALERT_DIALOG (alert), "remove"), ==, "_Remove");
  g_assert_cmpint (adw_alert_dialog_get_response_appearance (ADW_ALERT_DIALOG (alert), "remove"), ==, ADW_RESPONSE_DESTRUCTIVE);
  g_assert_cmpstr (adw_alert_dialog_get_default_response (ADW_ALERT_DIALOG (alert)), ==, "cancel");
  g_assert_cmpstr (adw_alert_dialog_get_close_response (ADW_ALERT_DIALOG (alert)), ==, "cancel");
  /* Cancelling keeps the account, its sign-in and the page. */
  respond_with (alert, "cancel");
  wait_for_alert_gone (window);
  g_assert_false (gcal_conference_store_is_disconnected (f->store, uuid));
  g_assert_true (connection_listed (f, uuid));
  g_assert_true (visible_page (settings) == page);
  /* Confirming signs out, forgets the account with its assignments and defaults, and returns to the main page. */
  alert = start_remove (window, page);
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  g_assert_false (connection_listed (f, uuid));
  g_autoptr (GListModel) assigned = gcal_conference_manager_list_for_account (f->manager, "source:source");
  g_assert_cmpuint (g_list_model_get_n_items (assigned), ==, 0);
  g_autofree char *def = gcal_conference_store_dup_default (f->store, "source:source", NULL);
  g_assert_null (def);
  g_assert_false (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (visible_page (settings)));
  g_assert_null (account_list_row (settings, uuid));
  g_assert_false (gtk_widget_get_visible (settings_group (settings, "accounts_group")));
  /* Success is a toast, not an alert. */
  g_assert_null (find_type (window, ADW_TYPE_ALERT_DIALOG));
  close_window (settings, window);
}
static void
remove_account_with_meetings (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  const char *other = "a9e385ba-118a-477a-a2ac-3af877c93bfb";
  g_autoptr (GcalConferenceConnection) second = gcal_conference_connection_new (other, "zoom", "other-subject", "issuer", "other@example.org", "Other", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, second, NULL));
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  add_owned (f, "source", "theirs@example.org", "id-theirs", "Theirs", other, FALSE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  answer_checks (NULL, NULL);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *alert = start_remove (window, page);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Remove Zoom Account?");
  const char *body = adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert));
  g_assert_nonnull (strstr (body, "stay on Zoom"));
  g_assert_nonnull (strstr (body, "stops tracking them"));
  g_assert_true (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "review"));
  g_assert_cmpstr (adw_alert_dialog_get_response_label (ADW_ALERT_DIALOG (alert), "review"), ==, "_Review Meetings");
  g_assert_cmpstr (adw_alert_dialog_get_response_label (ADW_ALERT_DIALOG (alert), "remove"), ==, "_Remove Anyway");
  g_assert_cmpint (adw_alert_dialog_get_response_appearance (ADW_ALERT_DIALOG (alert), "remove"), ==, ADW_RESPONSE_DESTRUCTIVE);
  g_assert_cmpstr (adw_alert_dialog_get_default_response (ADW_ALERT_DIALOG (alert)), ==, "cancel");
  /* Review Meetings opens this account's meetings and removes nothing. */
  respond_with (alert, "review");
  wait_for_alert_gone (window);
  GtkWidget *meetings = visible_page (settings);
  g_assert_true (GCAL_IS_CONFERENCE_MEETINGS_PAGE (meetings));
  g_assert_nonnull (meeting_row_titled (meetings, "Alpha"));
  g_assert_null (meeting_row_titled (meetings, "Theirs"));
  g_assert_true (connection_listed (f, uuid));
  g_assert_false (gcal_conference_store_is_disconnected (f->store, uuid));
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, uuid));
  adw_navigation_view_pop (ADW_NAVIGATION_VIEW (dialog_navigation_view (settings)));
  settle ();
  g_assert_true (visible_page (settings) == page);
  /* Remove Anyway forgets the account and stops tracking only its meetings; nothing is deleted on Zoom. */
  alert = start_remove (window, page);
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  g_assert_false (connection_listed (f, uuid));
  g_assert_false (gcal_conference_store_has_owned_meetings (f->store, uuid));
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, other));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (gcal_conference_manager_get_provider (f->manager, "zoom")), ==, 0);
  g_assert_false (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (visible_page (settings)));
  g_assert_null (account_list_row (settings, uuid));
  g_assert_nonnull (account_list_row (settings, other));
  close_window (settings, window);
}
static void
remove_account_disconnect_failure_keeps_it (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_object_set_data (G_OBJECT (f->credentials), "fail-purge", GINT_TO_POINTER (1));
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *alert = start_remove (window, page);
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  /* The sign-out could not be confirmed: the account stays listed with an error that does not vanish. */
  alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Account Could Not Be Removed");
  g_assert_true (connection_listed (f, uuid));
  g_assert_true (visible_page (settings) == page);
  GtkWidget *row = account_list_row (settings, uuid);
  g_assert_nonnull (row);
  g_assert_true (has_label (row, "Sign in needed"));
  g_assert_true (gtk_widget_get_sensitive (page_child (page, "remove_row")));
  respond_with (alert, "close");
  wait_for_alert_gone (window);
  /* Trying again once the sign-out works removes it. */
  g_object_set_data (G_OBJECT (f->credentials), "fail-purge", NULL);
  alert = start_remove (window, page);
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  g_assert_false (connection_listed (f, uuid));
  close_window (settings, window);
}
static void
remove_account_record_failure_keeps_it (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *alert = start_remove (window, page);
  g_assert_false (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "review"));
  /* A meeting recorded after the plain Remove confirmation is never forgotten silently. */
  add_owned (f, "source", "late@example.org", "id-late", "Late", uuid, FALSE);
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Account Could Not Be Removed");
  /* Signed out, but still listed as needing sign-in, with its meeting record kept. */
  g_assert_true (connection_listed (f, uuid));
  g_assert_true (gcal_conference_store_is_disconnected (f->store, uuid));
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, uuid));
  GtkWidget *row = account_list_row (settings, uuid);
  g_assert_nonnull (row);
  g_assert_true (has_label (row, "Sign in needed"));
  g_assert_true (visible_page (settings) == page);
  respond_with (alert, "close");
  wait_for_alert_gone (window);
  close_window (settings, window);
}
static void
remove_meet_keeps_google_account (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceHttp) http = gcal_test_conference_http_new ();
  g_autoptr (GcalConferenceWorkstation) workstation = gcal_conference_workstation_new (http, NULL);
  g_autoptr (GcalConferenceCalendarService) meet = gcal_conference_calendar_service_new ("meet", workstation, TRUE);
  gcal_conference_manager_add_provider (f->manager, GCAL_CONFERENCE_PROVIDER (meet));
  add_calendar_account (f, 0, "google-work", "42", "Work Google", "google");
  const char *uuid = "a9e385ba-118a-477a-a2ac-3af877c93bfb";
  g_autoptr (GcalConferenceConnection) bound = gcal_conference_connection_new (uuid, "meet", "meet-subject", "issuer", "meet@example.org", "Meet", NULL);
  g_assert_true (gcal_conference_store_put_workstation_connection (f->store, bound, "goa:42", NULL));
  g_assert_true (gcal_conference_manager_assign (f->manager, "goa:42", uuid, TRUE, NULL));
  guint sources = g_list_model_get_n_items (G_LIST_MODEL (f->sources));
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *alert = start_remove (window, page);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Remove Google Meet Account?");
  g_assert_nonnull (strstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), "Your Google account stays in Online Accounts."));
  online_accounts_calls = 0;
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  g_assert_false (connection_listed (f, uuid));
  g_autofree char *binding = gcal_conference_store_dup_workstation_account (f->store, uuid, NULL);
  g_assert_null (binding);
  /* Only Calendar's own record went: Online Accounts was never asked to do anything. */
  g_assert_cmpuint (online_accounts_calls, ==, 0);
  g_assert_cmpint (g_atomic_int_get (&connect_log.launches), ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (f->sources)), ==, sources);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_calendars (f->manager)), ==, 2);
  /* The Zoom identity is untouched. */
  g_assert_true (connection_listed (f, gcal_conference_connection_get_uuid (f->connection)));
  close_window (settings, window);
}
static GcalConferenceOperation *
add_auth_pending (Fixture *f, const char *uuid)
{
  GcalConferenceOperation *op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("source");
  op->target_uid = g_strdup ("source");
  op->event_uid = g_strdup ("auth@example.org");
  op->recurrence_id = g_strdup ("");
  op->connection_uuid = g_strdup (uuid);
  op->state = GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION;
  op->reason = GCAL_CONFERENCE_ERROR_AUTH_REQUIRED;
  op->has_resume_state = TRUE;
  op->resume_state = GCAL_CONFERENCE_OPERATION_CREATING;
  op->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:auth@example.org\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nSUMMARY:Needs sign in\r\nEND:VEVENT\r\n");
  g_list_store_append (G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager)), op);
  return op;
}
static gboolean
has_class_ancestor (GtkWidget *widget, GtkWidget *stop, const char *css_class)
{
  for (GtkWidget *w = gtk_widget_get_parent (widget); w && w != stop; w = gtk_widget_get_parent (w))
    if (gtk_widget_has_css_class (w, css_class))
      return TRUE;
  return FALSE;
}
static GtkWidget *
find_label (GtkWidget *widget, const char *text)
{
  if (GTK_IS_LABEL (widget) && !g_strcmp0 (gtk_label_get_text (GTK_LABEL (widget)), text))
    return widget;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *found = find_label (child, text);
      if (found)
        return found;
    }
  return NULL;
}
static void
attention_stays_expanded_while_checks_run (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  add_owned (f, "source", "beta@example.org", "id-beta", "Beta", uuid, FALSE);
  g_autoptr (GcalConferenceOperation) op = add_auth_pending (f, uuid);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  settle ();
  GtkWidget *attention = settings_group (settings, "attention_group");
  GtkWidget *expander = find_pending_expander (attention);
  g_assert_nonnull (expander);
  adw_expander_row_set_expanded (ADW_EXPANDER_ROW (expander), TRUE);
  GtkWidget *row = account_list_row (settings, uuid);
  g_assert_nonnull (row);
  /* Each finished check updates the account's warning, but never rebuilds Needs Attention or the list. */
  const char *present[] = { "alpha@example.org", NULL };
  g_assert_cmpuint (answer_checks (present, NULL), ==, 2);
  g_assert_true (find_pending_expander (attention) == expander);
  g_assert_true (adw_expander_row_get_expanded (ADW_EXPANDER_ROW (expander)));
  g_assert_true (account_list_row (settings, uuid) == row);
  g_assert_true (has_label (row, "1 not found in your calendars"));
  /* An assignment changes only the row's text. */
  g_assert_true (gcal_conference_manager_assign (f->manager, "source:source", uuid, TRUE, NULL));
  settle ();
  g_assert_true (account_list_row (settings, uuid) == row);
  g_assert_nonnull (strstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), "used with"));
  g_assert_true (find_pending_expander (attention) == expander);
  g_assert_true (adw_expander_row_get_expanded (ADW_EXPANDER_ROW (expander)));
  /* A state change rewrites the operation's description in place. */
  const char *before = adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (expander));
  g_autofree char *was = g_strdup (before);
  op->reason = GCAL_CONFERENCE_ERROR_CONFLICT;
  op->has_resume_state = FALSE;
  gcal_conference_operation_notify_state (op);
  settle ();
  g_assert_true (find_pending_expander (attention) == expander);
  g_assert_true (adw_expander_row_get_expanded (ADW_EXPANDER_ROW (expander)));
  g_assert_cmpstr (adw_expander_row_get_subtitle (ADW_EXPANDER_ROW (expander)), !=, was);
  /* A new identity is a new set: the list is rebuilt to show it. */
  g_autoptr (GcalConferenceConnection) other = gcal_conference_connection_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "zoom", "other-subject", "issuer", "other@example.org", "Other", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, other, NULL));
  settle ();
  g_assert_nonnull (account_list_row (settings, "a9e385ba-118a-477a-a2ac-3af877c93bfb"));
}
static void
meeting_row_keeps_identity (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  add_owned (f, "source", "beta@example.org", "id-beta", "Beta", uuid, FALSE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *meetings = open_meetings_page (settings, page);
  GtkWidget *alpha = meeting_row_titled (meetings, "Alpha");
  GtkWidget *beta = meeting_row_titled (meetings, "Beta");
  g_assert_nonnull (alpha);
  g_assert_nonnull (beta);
  adw_expander_row_set_expanded (ADW_EXPANDER_ROW (alpha), TRUE);
  adw_expander_row_set_expanded (ADW_EXPANDER_ROW (beta), TRUE);
  const char *present[] = { "alpha@example.org", NULL };
  answer_checks (present, NULL);
  /* Statuses change in place: same rows, still expanded; the leftover still moves first. */
  g_assert_true (meeting_row_titled (meetings, "Alpha") == alpha);
  g_assert_true (meeting_row_titled (meetings, "Beta") == beta);
  g_assert_true (adw_expander_row_get_expanded (ADW_EXPANDER_ROW (alpha)));
  g_assert_true (adw_expander_row_get_expanded (ADW_EXPANDER_ROW (beta)));
  g_assert_true (has_label (beta, "Not found in calendar"));
  g_assert_false (has_label (alpha, "Not found in calendar"));
  g_autoptr (GPtrArray) rows = meeting_rows (meetings);
  g_assert_cmpuint (rows->len, ==, 2);
  g_assert_true (g_ptr_array_index (rows, 0) == beta);
  g_assert_true (visible_page (settings) == meetings);
}
static gboolean
page_signin_shown (GtkWidget *page)
{
  GtkWidget *group = page_child (page, "signin_group");
  return gtk_widget_get_visible (group) && has_label (group, "Waiting for Sign-In");
}
static void
sign_in_again_guidance_stays (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) provider = add_local_provider (f, NULL);
  LocalProvider *local = (LocalProvider *) provider;
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *sign_in = page_child (page, "sign_in_row");
  g_assert_false (page_signin_shown (page));
  /* The guidance stays on the page, not in a toast, until the attempt finishes. */
  g_signal_emit_by_name (sign_in, "activated");
  settle ();
  g_assert_nonnull (local->pending);
  g_assert_true (page_signin_shown (page));
  g_assert_nonnull (strstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (page_child (page, "signin_row"))), "Leaving this page or closing Settings cancels this request."));
  local_complete (local);
  settle ();
  g_assert_false (page_signin_shown (page));
  g_assert_null (find_type (window, ADW_TYPE_ALERT_DIALOG));
  /* Cancel cancels the attempt and clears the guidance without an error. */
  g_signal_emit_by_name (sign_in, "activated");
  settle ();
  g_assert_true (page_signin_shown (page));
  GCancellable *cancellable = g_task_get_cancellable (local->pending);
  g_assert_nonnull (cancellable);
  g_assert_false (g_cancellable_is_cancelled (cancellable));
  g_signal_emit_by_name (page_child (page, "signin_cancel"), "clicked");
  g_assert_true (g_cancellable_is_cancelled (cancellable));
  g_task_return_new_error (G_TASK (g_steal_pointer (&local->pending)), G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled");
  settle ();
  g_assert_false (page_signin_shown (page));
  g_assert_null (find_type (window, ADW_TYPE_ALERT_DIALOG));
  /* A failure clears it and explains in an alert. */
  g_signal_emit_by_name (sign_in, "activated");
  settle ();
  g_assert_true (page_signin_shown (page));
  local_fail (local);
  settle ();
  g_assert_false (page_signin_shown (page));
  GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Sign-In Could Not Be Completed");
  respond_with (alert, "close");
  wait_for_alert_gone (window);
  /* Leaving the page cancels, as its guidance says. */
  g_signal_emit_by_name (sign_in, "activated");
  settle ();
  cancellable = g_task_get_cancellable (local->pending);
  adw_navigation_view_pop (ADW_NAVIGATION_VIEW (dialog_navigation_view (settings)));
  settle ();
  g_assert_true (g_cancellable_is_cancelled (cancellable));
  g_task_return_new_error (G_TASK (g_steal_pointer (&local->pending)), G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled");
  settle ();
  close_window (settings, window);
}
static void
account_page_follows_operation_state (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceOperation) op = add_auth_pending (f, uuid);
  op->reason = GCAL_CONFERENCE_ERROR_CONFLICT;
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *status = page_child (page, "status_label");
  g_assert_null (strstr (gtk_label_get_text (GTK_LABEL (status)), "Sign in needed"));
  /* The operation fails with AUTH_REQUIRED without the pending list changing. */
  op->reason = GCAL_CONFERENCE_ERROR_AUTH_REQUIRED;
  gcal_conference_operation_notify_state (op);
  settle ();
  g_assert_nonnull (strstr (gtk_label_get_text (GTK_LABEL (status)), "Sign in needed"));
}
static void
check_owned_without_recurrence_id (Fixture *f, gconstpointer unused)
{
  /* A record without a recurrence ID is a whole event: asked for as one, never dereferenced. */
  g_autoptr (GcalConferenceOwned) owned = g_new0 (GcalConferenceOwned, 1);
  owned->source_uid = g_strdup ("source");
  owned->event_uid = g_strdup ("whole@example.org");
  owned->resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->connection), "verified-subject", "issuer", "id-whole", "https://zoom.us/j/123", NULL);
  g_autoptr (GError) error = NULL;
  g_autoptr (ICalComponent) found = check_owned (f, owned, TRUE, NULL, 0, 0, &error);
  g_assert_null (found);
  g_assert_error (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND);
  g_assert_null (gcal_test_calendar_transport.last_lookup_rid);
}
/* An unfinished operation for the identity, saved in the journal like a real save. */
static GcalConferenceOperation *
save_unfinished (Fixture *f, const char *event_uid, const char *uuid)
{
  GcalConferenceOperation *op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("source");
  op->target_uid = g_strdup ("source");
  op->event_uid = g_strdup (event_uid);
  op->recurrence_id = g_strdup ("");
  op->account_key = g_strdup ("source:source");
  op->connection_uuid = g_strdup (uuid);
  op->state = GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION;
  op->reason = GCAL_CONFERENCE_ERROR_REMOTE_FAILURE;
  op->desired_ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:%s\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nSUMMARY:Unfinished\r\nEND:VEVENT\r\n", event_uid);
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  return op;
}
static void
store_remove_refuses_unfinished_operation (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  const char *other = "a9e385ba-118a-477a-a2ac-3af877c93bfb";
  g_autoptr (GcalConferenceConnection) second = gcal_conference_connection_new (other, "zoom", "other-subject", "issuer", "other@example.org", "Other", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, second, NULL));
  add_owned (f, "source", "mine@example.org", "id-mine", "Mine", uuid, FALSE);
  g_autoptr (GcalConferenceOperation) op = save_unfinished (f, "unfinished@example.org", uuid);
  /* Another identity's unfinished work never blocks this one. */
  g_autoptr (GcalConferenceOperation) theirs = save_unfinished (f, "theirs@example.org", other);
  g_assert_true (gcal_conference_store_disconnect (f->store, uuid, NULL));
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_remove_connection (f->store, uuid, TRUE, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  /* Nothing was deleted: the identity, its sign-out mark, its meetings and the operation all stay. */
  g_assert_true (connection_listed (f, uuid));
  g_assert_true (gcal_conference_store_is_disconnected (f->store, uuid));
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, uuid));
  g_autoptr (GcalConferenceOperation) kept = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_nonnull (kept);
  g_assert_cmpint (kept->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  /* An operation that only names the identity through its conference counts too. */
  op->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_autoptr (GcalConferenceOperation) via_resource = save_unfinished (f, "resource@example.org", NULL);
  via_resource->previous_resource = gcal_conference_resource_new ("zoom", uuid, "verified-subject", "issuer", "id-resource", "https://zoom.us/j/123", NULL);
  g_assert_true (gcal_conference_store_save_operation (f->store, via_resource, NULL));
  g_clear_error (&error);
  g_assert_false (gcal_conference_store_remove_connection (f->store, uuid, TRUE, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_true (connection_listed (f, uuid));
  /* Once every operation finished, the identity can be removed. */
  via_resource->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, via_resource, NULL));
  g_assert_true (gcal_conference_store_remove_connection (f->store, uuid, TRUE, NULL));
  g_assert_false (connection_listed (f, uuid));
  g_assert_true (connection_listed (f, other));
}
static void
remove_account_with_pending_operation_is_refused (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) provider = add_local_provider (f, NULL);
  LocalProvider *local = (LocalProvider *) provider;
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceOperation) op = add_auth_pending (f, uuid);
  op->reason = GCAL_CONFERENCE_ERROR_REMOTE_FAILURE;
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *root = visible_page (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *alert = start_remove (window, page);
  /* No removal confirmation and no sign-out: the pending change must be finished first. */
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Finish Pending Changes First");
  g_assert_cmpstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), ==, "This account still has changes waiting in Needs Attention. Retry or cancel them, then remove the account.");
  g_assert_false (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "remove"));
  g_assert_cmpstr (adw_alert_dialog_get_response_label (ADW_ALERT_DIALOG (alert), "close"), ==, "_Close");
  g_assert_cmpstr (adw_alert_dialog_get_response_label (ADW_ALERT_DIALOG (alert), "show-attention"), ==, "_Show Needs Attention");
  g_assert_cmpstr (adw_alert_dialog_get_default_response (ADW_ALERT_DIALOG (alert)), ==, "close");
  g_assert_cmpstr (adw_alert_dialog_get_close_response (ADW_ALERT_DIALOG (alert)), ==, "close");
  g_assert_false (gcal_conference_store_is_disconnected (f->store, uuid));
  g_assert_cmpuint (local->purges, ==, 0);
  respond_with (alert, "close");
  wait_for_alert_gone (window);
  g_assert_true (visible_page (settings) == page);
  g_assert_true (gtk_widget_get_sensitive (page_child (page, "remove_row")));
  /* The identity and its operation stay, so Retry and Cancel can still find it. */
  g_assert_true (connection_listed (f, uuid));
  g_assert_nonnull (account_list_row (settings, uuid));
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 1);
  g_assert_true (gtk_widget_get_visible (settings_group (settings, "attention_group")));
  /* Show Needs Attention returns to the main page, where the operation is. */
  alert = start_remove (window, page);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Finish Pending Changes First");
  respond_with (alert, "show-attention");
  wait_for_alert_gone (window);
  settle ();
  g_assert_true (visible_page (settings) == root);
  g_assert_false (gcal_conference_store_is_disconnected (f->store, uuid));
  g_assert_cmpuint (local->purges, ==, 0);
  g_assert_true (connection_listed (f, uuid));
  close_window (settings, window);
}
static void
remove_account_operation_after_confirm_keeps_it (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *alert = start_remove (window, page);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Remove Zoom Account?");
  /* An operation starts after the confirmation was shown: the sign-out goes ahead, the forgetting is refused. */
  g_autoptr (GcalConferenceOperation) op = save_unfinished (f, "late@example.org", uuid);
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Account Could Not Be Removed");
  g_assert_true (connection_listed (f, uuid));
  g_assert_true (gcal_conference_store_is_disconnected (f->store, uuid));
  g_autoptr (GcalConferenceOperation) kept = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_nonnull (kept);
  GtkWidget *row = account_list_row (settings, uuid);
  g_assert_nonnull (row);
  g_assert_true (has_label (row, "Sign in needed"));
  respond_with (alert, "close");
  wait_for_alert_gone (window);
  close_window (settings, window);
}
/* expected NULL: the row has no accessible description. */
static void
assert_description (GtkWidget *widget, const char *expected)
{
  if (!expected)
    {
      g_assert_false (gtk_test_accessible_has_property (GTK_ACCESSIBLE (widget), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION));
      return;
    }
  g_assert_true (gtk_test_accessible_has_property (GTK_ACCESSIBLE (widget), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION));
  g_autofree char *mismatch = gtk_test_accessible_check_property (GTK_ACCESSIBLE (widget), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, expected);
  if (mismatch)
    g_error ("accessible description: %s", mismatch);
}
static void
warnings_are_accessible_descriptions (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *row = account_list_row (settings, uuid);
  g_assert_nonnull (row);
  assert_description (row, NULL);
  /* Main page: each visible warning line is the row's description, in the order shown. */
  g_autoptr (GcalConferenceOperation) op = add_auth_pending (f, uuid);
  settle ();
  assert_description (row, "Sign in needed");
  answer_checks (NULL, NULL);
  g_assert_true (account_list_row (settings, uuid) == row);
  assert_description (row, "Sign in needed\n1 not found in your calendars");
  g_list_store_remove_all (G_LIST_STORE (gcal_conference_manager_get_pending_operations (f->manager)));
  settle ();
  assert_description (row, "1 not found in your calendars");
  /* Account page meetings row and the meeting row. */
  GtkWidget *page = open_account_page (settings, uuid);
  assert_description (meetings_row (page), "1 not found in your calendars");
  GtkWidget *meetings = open_meetings_page (settings, page);
  GtkWidget *alpha = meeting_row_titled (meetings, "Alpha");
  g_assert_nonnull (alpha);
  assert_description (alpha, "Not found in calendar");
  /* Checking again finds the event: every warning, and its description, goes away. */
  g_signal_emit_by_name (find_owned_button (alpha, "Check Calendar"), "activated");
  settle ();
  const char *present[] = { "alpha@example.org", NULL };
  g_assert_cmpuint (answer_checks (present, NULL), ==, 1);
  g_assert_true (meeting_row_titled (meetings, "Alpha") == alpha);
  g_assert_false (has_label (alpha, "Not found in calendar"));
  assert_description (alpha, NULL);
  assert_description (meetings_row (page), NULL);
  assert_description (row, NULL);
}
static void
unreachable_check_is_accessible_description (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  const char *unreachable[] = { "alpha@example.org", NULL };
  answer_checks (NULL, unreachable);
  GtkWidget *page = open_account_page (settings, uuid);
  assert_description (meetings_row (page), "Couldn’t check calendars");
  GtkWidget *meetings = open_meetings_page (settings, page);
  assert_description (meeting_row_titled (meetings, "Alpha"), "Couldn’t check");
}
static void
count_paint (GdkFrameClock *clock, guint *painted)
{
  (*painted)++;
}
/* Returns once the widget's window has finished painting n more frames. */
static void
wait_for_paints (GtkWidget *widget, guint n)
{
  /* The window's clock: a just re-added row may not be realized yet. */
  GdkFrameClock *clock = gtk_widget_get_frame_clock (GTK_WIDGET (gtk_widget_get_root (widget)));
  g_assert_nonnull (clock);
  guint painted = 0;
  gulong handler = g_signal_connect (clock, "after-paint", G_CALLBACK (count_paint), &painted);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (painted < n)
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      gdk_frame_clock_request_phase (clock, GDK_FRAME_CLOCK_PHASE_AFTER_PAINT);
      g_main_context_iteration (NULL, TRUE);
    }
  g_signal_handler_disconnect (clock, handler);
}
static void
meeting_row_keeps_focus_when_reordered (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  add_owned (f, "source", "beta@example.org", "id-beta", "Beta", uuid, FALSE);
  add_owned (f, "source", "gamma@example.org", "id-gamma", "Gamma", uuid, FALSE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *meetings = open_meetings_page (settings, page);
  GtkWidget *beta = meeting_row_titled (meetings, "Beta");
  GtkWidget *gamma = meeting_row_titled (meetings, "Gamma");
  g_assert_nonnull (beta);
  g_assert_nonnull (gamma);
  g_assert_true (gtk_widget_grab_focus (gamma));
  GtkWidget *focus = gtk_root_get_focus (gtk_widget_get_root (gamma));
  g_assert_nonnull (focus);
  g_assert_true (focus == gamma || gtk_widget_is_ancestor (focus, gamma));
  /* Beta and Gamma become leftovers and move first. Gamma isn't the first row
   * afterwards, so focus falling back to the list's first row can't look kept. */
  const char *present[] = { "alpha@example.org", NULL };
  answer_checks (present, NULL);
  /* GTK moves focus away from a removed widget after the next frame is painted. */
  wait_for_paints (gamma, 2);
  g_autoptr (GPtrArray) rows = meeting_rows (meetings);
  g_assert_cmpuint (rows->len, ==, 3);
  g_assert_true (g_ptr_array_index (rows, 0) == beta);
  g_assert_true (g_ptr_array_index (rows, 1) == gamma);
  g_assert_true (gtk_root_get_focus (gtk_widget_get_root (gamma)) == focus);
  g_assert_true (gtk_widget_has_focus (focus));
  close_window (settings, window);
}
/* Damages one ownership record's payload; lose_origin also points it at no operation. */
static void
damage_owned (Fixture *f, const char *event_uid, gboolean lose_origin)
{
  sqlite3 *db = NULL;
  g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  char *sql = sqlite3_mprintf (lose_origin ? "UPDATE ownership SET payload='damaged',operation_uuid='missing' WHERE event_uid=%Q"
                                                      : "UPDATE ownership SET payload='damaged' WHERE event_uid=%Q", event_uid);
  g_assert_cmpint (sqlite3_exec (db, sql, NULL, NULL, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_changes (db), ==, 1);
  sqlite3_free (sql);
  sqlite3_close (db);
}
static guint
count_owned_rows (Fixture *f, const char *event_uid)
{
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "SELECT count(*) FROM ownership WHERE event_uid=?1", -1, &stmt, NULL), ==, SQLITE_OK);
  sqlite3_bind_text (stmt, 1, event_uid, -1, SQLITE_TRANSIENT);
  g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_ROW);
  guint count = sqlite3_column_int (stmt, 0);
  sqlite3_finalize (stmt);
  sqlite3_close (db);
  return count;
}
static void
store_remove_forgets_damaged_record (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  const char *other = "a9e385ba-118a-477a-a2ac-3af877c93bfb";
  const char *third = "2c2f3b8e-6f43-4d5c-9a55-1e2d6c4b7a10";
  for (guint i = 0; i < 2; i++)
    {
      g_autoptr (GcalConferenceConnection) connection = gcal_conference_connection_new (i ? third : other, "zoom", "other-subject", "issuer", "other@example.org", "Other", NULL);
      g_assert_true (gcal_conference_store_put_connection (f->store, connection, NULL));
    }
  add_owned (f, "source", "mine@example.org", "id-mine", "Mine", uuid, FALSE);
  add_owned (f, "source", "readable@example.org", "id-readable", "Readable", uuid, FALSE);
  add_owned (f, "source", "theirs@example.org", "id-theirs", "Theirs", other, FALSE);
  damage_owned (f, "mine@example.org", FALSE);
  damage_owned (f, "theirs@example.org", FALSE);
  /* A damaged record counts as a meeting of the identity whose operation recorded it. */
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, uuid));
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, other));
  g_assert_false (gcal_conference_store_has_owned_meetings (f->store, third));
  g_assert_true (gcal_conference_store_disconnect (f->store, uuid, NULL));
  /* Plain Remove still refuses, as for any recorded meeting. */
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_remove_connection (f->store, uuid, FALSE, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (count_owned_rows (f, "mine@example.org"), ==, 1);
  /* Remove Anyway forgets it with the readable ones; the other identity's damaged record stays. */
  g_assert_true (gcal_conference_store_remove_connection (f->store, uuid, TRUE, NULL));
  g_assert_false (connection_listed (f, uuid));
  g_assert_cmpuint (count_owned_rows (f, "mine@example.org"), ==, 0);
  g_assert_cmpuint (count_owned_rows (f, "readable@example.org"), ==, 0);
  g_assert_cmpuint (count_owned_rows (f, "theirs@example.org"), ==, 1);
  /* A damaged record that can't be traced to any identity might be anyone's: nothing is forgotten. */
  add_owned (f, "source", "lost@example.org", "id-lost", "Lost", other, FALSE);
  damage_owned (f, "lost@example.org", TRUE);
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, third));
  g_assert_true (gcal_conference_store_disconnect (f->store, third, NULL));
  g_clear_error (&error);
  g_assert_false (gcal_conference_store_remove_connection (f->store, third, TRUE, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_assert_true (connection_listed (f, third));
  g_assert_cmpuint (count_owned_rows (f, "lost@example.org"), ==, 1);
}
static void
remove_account_with_damaged_record (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  const char *other = "a9e385ba-118a-477a-a2ac-3af877c93bfb";
  g_autoptr (GcalConferenceConnection) second = gcal_conference_connection_new (other, "zoom", "other-subject", "issuer", "other@example.org", "Other", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, second, NULL));
  add_owned (f, "source", "mine@example.org", "id-mine", "Mine", uuid, FALSE);
  add_owned (f, "source", "theirs@example.org", "id-theirs", "Theirs", other, FALSE);
  damage_owned (f, "mine@example.org", FALSE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  answer_checks (NULL, NULL);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *alert = start_remove (window, page);
  g_assert_cmpstr (adw_alert_dialog_get_response_label (ADW_ALERT_DIALOG (alert), "remove"), ==, "_Remove Anyway");
  g_assert_nonnull (strstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), "Calendar still has meetings it created with this account."));
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  g_assert_null (find_type (window, ADW_TYPE_ALERT_DIALOG));
  g_assert_false (connection_listed (f, uuid));
  g_assert_cmpuint (count_owned_rows (f, "mine@example.org"), ==, 0);
  g_assert_cmpuint (count_owned_rows (f, "theirs@example.org"), ==, 1);
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, other));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (gcal_conference_manager_get_provider (f->manager, "zoom")), ==, 0);
  close_window (settings, window);
}
static void
open_conference_link_follows_record (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceOperation) op = add_auth_pending (f, uuid);
  op->resource = gcal_conference_resource_new ("zoom", uuid, "verified-subject", "issuer", "id-join", "https://zoom.us/j/123", NULL);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  settle ();
  GtkWidget *attention = settings_group (settings, "attention_group");
  GtkWidget *expander = find_pending_expander (attention);
  g_assert_nonnull (expander);
  GtkWidget *link = find_type (expander, GTK_TYPE_LINK_BUTTON);
  g_assert_nonnull (link);
  g_assert_cmpstr (gtk_link_button_get_uri (GTK_LINK_BUTTON (link)), ==, "https://zoom.us/j/123");
  /* The record's join link changes: the same row and button now open the new one. */
  g_free (op->resource->join_uri);
  op->resource->join_uri = g_strdup ("https://zoom.us/j/456");
  gcal_conference_operation_notify_state (op);
  settle ();
  g_assert_true (find_pending_expander (attention) == expander);
  g_assert_true (find_type (expander, GTK_TYPE_LINK_BUTTON) == link);
  g_assert_cmpstr (gtk_link_button_get_uri (GTK_LINK_BUTTON (link)), ==, "https://zoom.us/j/456");
}
static void
remove_account_finishes_after_leaving_page (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) provider = add_local_provider (f, NULL);
  LocalProvider *local = (LocalProvider *) provider;
  local->hold_disconnect = TRUE;
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *alert = start_remove (window, page);
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  g_assert_nonnull (local->disconnecting);
  GCancellable *cancellable = g_task_get_cancellable (local->disconnecting);
  /* Leaving the page doesn't stop a removal the user confirmed. */
  g_object_add_weak_pointer (G_OBJECT (page), (gpointer *) &page);
  adw_navigation_view_pop (ADW_NAVIGATION_VIEW (dialog_navigation_view (settings)));
  settle ();
  g_assert_false (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (visible_page (settings)));
  g_assert_null (page);
  g_assert_nonnull (cancellable);
  g_assert_false (g_cancellable_is_cancelled (cancellable));
  g_task_return_boolean (G_TASK (g_steal_pointer (&local->disconnecting)), TRUE);
  settle ();
  g_assert_false (connection_listed (f, uuid));
  g_assert_null (account_list_row (settings, uuid));
  /* The result still reaches the open dialog. */
  g_assert_nonnull (find_label (GTK_WIDGET (settings), "Account removed"));
  g_assert_null (find_type (window, ADW_TYPE_ALERT_DIALOG));
  close_window (settings, window);
}
static void
remove_account_cancelled_with_dialog (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) provider = add_local_provider (f, NULL);
  LocalProvider *local = (LocalProvider *) provider;
  local->hold_disconnect = TRUE;
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  GcalConferenceSettings *settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *alert = start_remove (window, page);
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  g_assert_nonnull (local->disconnecting);
  GCancellable *cancellable = g_task_get_cancellable (local->disconnecting);
  g_assert_nonnull (cancellable);
  g_assert_false (g_cancellable_is_cancelled (cancellable));
  /* Destroying the whole Settings dialog cancels it. */
  close_window (settings, window);
  g_object_run_dispose (G_OBJECT (settings));
  g_object_unref (settings);
  g_assert_true (g_cancellable_is_cancelled (cancellable));
  g_task_return_new_error (G_TASK (g_steal_pointer (&local->disconnecting)), G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled");
  settle ();
  /* Signed out but kept, so it can be removed again later. */
  g_assert_true (connection_listed (f, uuid));
}
/* The Open Conference row of a Needs Attention row, if one is shown. */
static GtkWidget *
shown_link (GtkWidget *expander)
{
  GtkWidget *link = find_type (expander, GTK_TYPE_LINK_BUTTON);
  if (!link)
    return NULL;
  for (GtkWidget *w = link; w && w != expander; w = gtk_widget_get_parent (w))
    if (!gtk_widget_get_visible (w))
      return NULL;
  return link;
}
static void
open_conference_link_follows_validity (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceOperation) op = add_auth_pending (f, uuid);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  settle ();
  GtkWidget *attention = settings_group (settings, "attention_group");
  /* Held, so a rebuilt row can never reuse the same address. */
  g_autoptr (GtkWidget) expander = g_object_ref (find_pending_expander (attention));
  g_assert_null (shown_link (expander));
  /* A conference appears later: the same row gains the link. */
  op->resource = gcal_conference_resource_new ("zoom", uuid, "verified-subject", "issuer", "id-join", "https://zoom.us/j/123", NULL);
  gcal_conference_operation_notify_state (op);
  settle ();
  g_assert_true (find_pending_expander (attention) == expander);
  g_assert_nonnull (shown_link (expander));
  g_autoptr (GtkWidget) link = g_object_ref (shown_link (expander));
  g_assert_cmpstr (gtk_link_button_get_uri (GTK_LINK_BUTTON (link)), ==, "https://zoom.us/j/123");
  /* A link that no longer passes the join-link check is hidden, never opened. */
  const char *invalid[] = { "https://example.org/not-zoom", "", NULL };
  for (guint i = 0; i < G_N_ELEMENTS (invalid); i++)
    {
      g_free (op->resource->join_uri);
      op->resource->join_uri = g_strdup (invalid[i]);
      gcal_conference_operation_notify_state (op);
      settle ();
      g_assert_true (find_pending_expander (attention) == expander);
      g_assert_null (shown_link (expander));
      g_assert_cmpstr (gtk_link_button_get_uri (GTK_LINK_BUTTON (link)), ==, "https://zoom.us/j/123");
    }
  /* A valid link again shows again. */
  g_free (op->resource->join_uri);
  op->resource->join_uri = g_strdup ("https://zoom.us/j/789");
  gcal_conference_operation_notify_state (op);
  settle ();
  g_assert_true (find_pending_expander (attention) == expander);
  g_assert_true (shown_link (expander) == link);
  g_assert_cmpstr (gtk_link_button_get_uri (GTK_LINK_BUTTON (link)), ==, "https://zoom.us/j/789");
  /* The conference goes away: the link goes with it. */
  g_clear_pointer (&op->resource, gcal_conference_resource_free);
  gcal_conference_operation_notify_state (op);
  settle ();
  g_assert_true (find_pending_expander (attention) == expander);
  g_assert_null (shown_link (expander));
}
static void
meeting_warning_on_focused_element (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  answer_checks (NULL, NULL);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *meetings = open_meetings_page (settings, page);
  GtkWidget *alpha = meeting_row_titled (meetings, "Alpha");
  g_assert_nonnull (alpha);
  /* What a screen reader announces is the element keyboard focus lands on. */
  g_assert_true (gtk_widget_grab_focus (alpha));
  GtkWidget *focus = gtk_root_get_focus (gtk_widget_get_root (alpha));
  g_assert_nonnull (focus);
  g_assert_true (focus != alpha && gtk_widget_is_ancestor (focus, alpha));
  assert_description (focus, "Not found in calendar");
  g_signal_emit_by_name (find_owned_button (alpha, "Check Calendar"), "activated");
  settle ();
  const char *present[] = { "alpha@example.org", NULL };
  g_assert_cmpuint (answer_checks (present, NULL), ==, 1);
  GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  if (alert)
    {
      respond_with (alert, "close");
      wait_for_alert_gone (window);
    }
  assert_description (focus, NULL);
  close_window (settings, window);
}
/* Remove was refused before anything signed out: the account is as it was. */
static void
assert_refused_before_sign_out (Fixture *f, GtkWidget *window, LocalProvider *local, const char *uuid, const char *heading, const char *body_part)
{
  GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, heading);
  g_assert_nonnull (strstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), body_part));
  g_assert_false (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "remove"));
  g_assert_false (gcal_conference_store_is_disconnected (f->store, uuid));
  g_assert_cmpuint (local->purges, ==, 0);
  g_assert_true (connection_listed (f, uuid));
  respond_with (alert, "close");
  wait_for_alert_gone (window);
}
static void
remove_account_untraceable_record_refused_before_sign_out (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) provider = add_local_provider (f, NULL);
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "lost@example.org", "id-lost", "Lost", uuid, FALSE);
  damage_owned (f, "lost@example.org", TRUE);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  answer_checks (NULL, NULL);
  GtkWidget *page = open_account_page (settings, uuid);
  g_signal_emit_by_name (page_child (page, "remove_row"), "activated");
  settle ();
  assert_refused_before_sign_out (f, window, (LocalProvider *) provider, uuid, "Account Could Not Be Removed", "didn’t sign out");
  g_assert_cmpuint (count_owned_rows (f, "lost@example.org"), ==, 1);
  close_window (settings, window);
}
static void
remove_account_unreadable_journal (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) provider = add_local_provider (f, NULL);
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  sqlite3 *db = NULL;
  g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (db, "INSERT INTO operations(uuid,source_uid,event_uid,rid,state,version,payload) VALUES('damaged-op','source','damaged@example.org','',9,1,'damaged')", NULL, NULL, NULL), ==, SQLITE_OK);
  sqlite3_close (db);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  GtkWidget *page = open_account_page (settings, uuid);
  g_signal_emit_by_name (page_child (page, "remove_row"), "activated");
  settle ();
  /* Not "Finish Pending Changes First": Needs Attention is empty, the records just can't be read. */
  assert_refused_before_sign_out (f, window, (LocalProvider *) provider, uuid, "Account Could Not Be Removed", "didn’t sign out");
  close_window (settings, window);
}
static void
remove_account_already_running (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) provider = add_local_provider (f, NULL);
  LocalProvider *local = (LocalProvider *) provider;
  local->hold_disconnect = TRUE;
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *alert = start_remove (window, page);
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  g_assert_nonnull (local->disconnecting);
  adw_navigation_view_pop (ADW_NAVIGATION_VIEW (dialog_navigation_view (settings)));
  settle ();
  /* The account is still listed while it signs out; Remove again says so, and starts nothing. */
  page = open_account_page (settings, uuid);
  alert = start_remove (window, page);
  g_assert_cmpstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), ==, "This account is already being removed.");
  g_assert_false (adw_alert_dialog_has_response (ADW_ALERT_DIALOG (alert), "remove"));
  g_assert_cmpuint (local->purges, ==, 1);
  respond_with (alert, "close");
  wait_for_alert_gone (window);
  g_task_return_boolean (G_TASK (g_steal_pointer (&local->disconnecting)), TRUE);
  settle ();
  g_assert_false (connection_listed (f, uuid));
  g_assert_false (GCAL_IS_CONFERENCE_ACCOUNT_PAGE (visible_page (settings)));
  close_window (settings, window);
}
static void
remove_account_outside_settings_dialog (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  g_object_set_data (G_OBJECT (f->credentials), "fail-purge", GINT_TO_POINTER (1));
  /* The page hosted in a plain navigation view, not the Settings dialog. */
  GtkWidget *window = adw_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 640, 800);
  GtkWidget *view = adw_navigation_view_new ();
  adw_window_set_content (ADW_WINDOW (window), view);
  AdwNavigationPage *root = adw_navigation_page_new (gtk_label_new ("Root"), "Root");
  adw_navigation_view_add (ADW_NAVIGATION_VIEW (view), root);
  GtkWidget *page = gcal_conference_account_page_new (f->manager, f->connection, NULL);
  adw_navigation_view_push (ADW_NAVIGATION_VIEW (view), ADW_NAVIGATION_PAGE (page));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *alert = start_remove (window, page);
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  /* The failure is still reported on the page's own window. */
  alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Account Could Not Be Removed");
  respond_with (alert, "close");
  wait_for_alert_gone (window);
  /* A success returns to the first page. */
  g_object_set_data (G_OBJECT (f->credentials), "fail-purge", NULL);
  alert = start_remove (window, page);
  respond_with (alert, "remove");
  wait_for_alert_gone (window);
  settle ();
  g_assert_false (connection_listed (f, uuid));
  g_assert_true (adw_navigation_view_get_visible_page (ADW_NAVIGATION_VIEW (view)) == root);
  gtk_window_destroy (GTK_WINDOW (window));
  settle ();
}
static void
remove_teams_names_microsoft_account (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceHttp) http = gcal_test_conference_http_new ();
  g_autoptr (GcalConferenceWorkstation) workstation = gcal_conference_workstation_new (http, NULL);
  g_autoptr (GcalConferenceCalendarService) teams = gcal_conference_calendar_service_new ("teams", workstation, TRUE);
  gcal_conference_manager_add_provider (f->manager, GCAL_CONFERENCE_PROVIDER (teams));
  add_calendar_account (f, 0, "ms-work", "77", "Work Microsoft", "microsoft365");
  const char *uuid = "b9e385ba-118a-477a-a2ac-3af877c93bfb";
  g_autoptr (GcalConferenceConnection) bound = gcal_conference_connection_new (uuid, "teams", "teams-subject", "issuer", "teams@example.org", "Teams", NULL);
  g_assert_true (gcal_conference_store_put_workstation_connection (f->store, bound, "goa:77", NULL));
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  GtkWidget *remove_group = page_child (page, "remove_group");
  const char *desc = adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (remove_group));
  g_assert_nonnull (desc);
  g_assert_nonnull (strstr (desc, "Microsoft"));
  g_assert_null (strstr (desc, "Google"));
  GtkWidget *alert = start_remove (window, page);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Remove Microsoft Teams Account?");
  g_assert_nonnull (strstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), "Your Microsoft account stays in Online Accounts."));
  g_assert_null (strstr (adw_alert_dialog_get_body (ADW_ALERT_DIALOG (alert)), "Google"));
  respond_with (alert, "cancel");
  wait_for_alert_gone (window);
  close_window (settings, window);
}
static void
meetings_cancel_allows_recheck (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "alpha@example.org", "id-alpha", "Alpha", uuid, FALSE);
  add_owned (f, "source", "beta@example.org", "id-beta", "Beta", uuid, FALSE);
  g_autoptr (GcalConferenceMeetings) meetings = gcal_conference_meetings_new (f->manager, uuid);
  gcal_conference_meetings_check_all (meetings);
  g_assert_true (gcal_conference_meetings_is_busy (meetings));
  /* Cancelling mid-check must remove cancelled and queued keys from attempted. */
  gcal_conference_meetings_cancel (meetings);
  if (gcal_test_calendar_transport.lookup_task)
    gcal_test_calendar_complete_lookup (NULL);
  settle ();
  g_assert_false (gcal_conference_meetings_is_busy (meetings));
  /* A subsequent check_all() must actually re-run checks for both meetings. */
  gcal_conference_meetings_check_all (meetings);
  g_assert_true (gcal_conference_meetings_is_busy (meetings));
  g_assert_cmpuint (answer_checks (NULL, NULL), ==, 2);
}
static void
meetings_cleanup_finishes_after_leaving_page (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) provider = add_local_provider (f, NULL);
  LocalProvider *local = (LocalProvider *) provider;
  local->hold_delete = TRUE;
  const char *uuid = gcal_conference_connection_get_uuid (f->connection);
  add_owned (f, "source", "beta@example.org", "id-beta", "Beta", uuid, FALSE);
  g_assert_true (gcal_conference_manager_assign (f->manager, "source:source", uuid, TRUE, NULL));
  g_autoptr (GcalConferenceSettings) settings = new_settings (f);
  GtkWidget *window = present_in_window (settings);
  GtkWidget *page = open_account_page (settings, uuid);
  g_assert_cmpuint (answer_checks (NULL, NULL), ==, 1);
  GtkWidget *meetings = open_meetings_page (settings, page);
  GtkWidget *delete = find_owned_button (meeting_row_titled (meetings, "Beta"), "Delete Meeting…");
  g_assert_nonnull (delete);
  g_signal_emit_by_name (delete, "activated");
  settle ();
  GtkWidget *alert = find_type (window, ADW_TYPE_ALERT_DIALOG);
  g_assert_nonnull (alert);
  respond_with (alert, "delete");
  wait_for_alert_gone (window);
  gint64 deadline = g_get_monotonic_time () + 3 * G_TIME_SPAN_SECOND;
  while (!local->deleting && g_get_monotonic_time () < deadline)
    g_main_context_iteration (NULL, FALSE);
  settle ();
  g_assert_nonnull (local->deleting);
  /* Leaving the meetings page must not cancel confirmed Zoom cleanup or drop its toast. */
  g_object_add_weak_pointer (G_OBJECT (meetings), (gpointer *) &meetings);
  adw_navigation_view_pop (ADW_NAVIGATION_VIEW (dialog_navigation_view (settings)));
  settle ();
  g_assert_null (meetings);
  g_task_return_boolean (G_TASK (g_steal_pointer (&local->deleting)), TRUE);
  settle ();
  g_autoptr (GcalConferenceResource) gone = gcal_conference_store_lookup_owned (f->store, "source", "beta@example.org", "", NULL, NULL);
  g_assert_null (gone);
  g_assert_nonnull (find_label (GTK_WIDGET (settings), "Zoom meeting deleted. Calendar events and notes were not changed."));
  close_window (settings, window);
}
int
main (int argc, char **argv)
{
  /* The runner disables accessibility; the test backend records what screen readers get. */
  g_setenv ("GTK_A11Y", "test", TRUE);
  gtk_test_init (&argc, &argv, NULL);
  adw_init ();
  g_object_set (gtk_settings_get_default (), "gtk-cursor-blink", FALSE, "gtk-enable-animations", FALSE, NULL);
  g_test_add ("/conference-settings/explicit-assignments", Fixture, NULL, setup, explicit_assignments_and_removed_accounts, teardown);
  g_test_add ("/conference-settings/disconnect-preserves-meetings", Fixture, NULL, setup, disconnect_preserves_identity_and_ownership, teardown);
  g_test_add ("/conference-settings/purge-failure", Fixture, NULL, setup, disconnect_purge_failure_stays_disabled, teardown);
  g_test_add ("/conference-settings/pending-cleanup", Fixture, NULL, setup, pending_cleanup_is_visible, teardown);
  g_test_add ("/conference-settings/rezone-pending/offline", Fixture, GUINT_TO_POINTER (0), setup, rezone_pending_is_explained, teardown);
  g_test_add ("/conference-settings/rezone-pending/changed", Fixture, GUINT_TO_POINTER (1), setup, rezone_pending_is_explained, teardown);
  g_test_add ("/conference-settings/rezone-pending/not-restored", Fixture, GUINT_TO_POINTER (2), setup, rezone_pending_is_explained, teardown);
  g_test_add ("/conference-settings/rezone-pending/search-undecided", Fixture, GUINT_TO_POINTER (3), setup, rezone_pending_is_explained, teardown);
  g_test_add ("/conference-settings/rezone-pending/unsafe", Fixture, GUINT_TO_POINTER (4), setup, rezone_pending_is_explained, teardown);
  g_test_add ("/conference-settings/rezone-pending/search-offline", Fixture, GUINT_TO_POINTER (5), setup, rezone_pending_is_explained, teardown);
  g_test_add ("/conference-settings/local-without-oauth", Fixture, NULL, setup, local_connection_without_oauth, teardown);
  g_test_add ("/conference-settings/local-cancel-after-success", Fixture, NULL, setup, local_cancelled_after_provider_success, teardown);
  g_test_add ("/conference-settings/local-reconnect-races", Fixture, NULL, setup, local_reconnect_identity_and_races, teardown);
  g_test_add ("/conference-settings/managed-zoom-confirmation", Fixture, NULL, setup, managed_zoom_requires_confirmation, teardown);
  g_test_add ("/conference-settings/managed-zoom-series-confirmation", Fixture, GINT_TO_POINTER (TRUE), setup, managed_zoom_requires_confirmation, teardown);
  g_test_add ("/conference-settings/split-partial-progress", Fixture, GUINT_TO_POINTER (0), setup, split_progress_is_truthful, teardown);
  g_test_add ("/conference-settings/split-choice/both", Fixture, GUINT_TO_POINTER (GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_FINISH) | GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_UNDO)), setup, split_choice_rows, teardown);
  g_test_add ("/conference-settings/split-choice/finish-only", Fixture, GUINT_TO_POINTER (GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_FINISH)), setup, split_choice_rows, teardown);
  g_test_add ("/conference-settings/split-choice/undo-only", Fixture, GUINT_TO_POINTER (GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_UNDO)), setup, split_choice_rows, teardown);
  g_test_add ("/conference-settings/split-choice/not-waiting", Fixture, GUINT_TO_POINTER (0), setup, split_choice_rows, teardown);
  g_test_add ("/conference-settings/split-choice/confirm-while-busy", Fixture, NULL, setup, split_confirm_while_busy, teardown);
  g_test_add ("/conference-settings/split-choice/confirm-after-reoffer", Fixture, GUINT_TO_POINTER (0), setup, split_confirm_after_change, teardown);
  g_test_add ("/conference-settings/split-choice/confirm-after-gone", Fixture, GUINT_TO_POINTER (1), setup, split_confirm_after_change, teardown);
  g_test_add ("/conference-settings/split-choice/confirm-unchanged", Fixture, GUINT_TO_POINTER (2), setup, split_confirm_after_change, teardown);
  g_test_add ("/conference-settings/split-choice/undo-names-kept-room", Fixture, GUINT_TO_POINTER (TRUE), setup, split_undo_names_kept_room, teardown);
  g_test_add ("/conference-settings/split-choice/undo-without-room", Fixture, GUINT_TO_POINTER (FALSE), setup, split_undo_names_kept_room, teardown);
  g_test_add ("/conference-settings/split-choice/ends-when-window-destroyed", Fixture, GUINT_TO_POINTER (0), setup, split_confirmation_window_destroyed, teardown);
  g_test_add ("/conference-settings/split-choice/ends-when-closed", Fixture, GUINT_TO_POINTER (1), setup, split_confirmation_window_destroyed, teardown);
  g_test_add ("/conference-settings/split-choice/answers-once-when-closing", Fixture, GUINT_TO_POINTER (2), setup, split_confirmation_window_destroyed, teardown);
  g_test_add ("/conference-settings/outcome-choice/offered", Fixture, GUINT_TO_POINTER (1), setup, outcome_choice_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/not-waiting", Fixture, GUINT_TO_POINTER (0), setup, outcome_choice_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/removal", Fixture, GUINT_TO_POINTER (2), setup, outcome_choice_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/found-move", Fixture, GUINT_TO_POINTER (3), setup, outcome_choice_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/found-removal", Fixture, GUINT_TO_POINTER (4), setup, outcome_choice_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/split-undo", Fixture, NULL, setup, outcome_choice_split_undo, teardown);
  g_test_add ("/conference-settings/outcome-choice/room-replaced", Fixture, GUINT_TO_POINTER (5), setup, outcome_choice_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/room-dropped", Fixture, GUINT_TO_POINTER (6), setup, outcome_choice_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/room-added", Fixture, GUINT_TO_POINTER (7), setup, outcome_choice_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/found-room-replaced", Fixture, GUINT_TO_POINTER (8), setup, outcome_choice_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/room-replaced-no-delete", Fixture, GUINT_TO_POINTER (9), setup, outcome_choice_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/room-dropped-no-delete", Fixture, GUINT_TO_POINTER (10), setup, outcome_choice_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/occurrence", Fixture, GUINT_TO_POINTER (0), setup, removal_without_meeting_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/occurrence-found", Fixture, GUINT_TO_POINTER (1), setup, removal_without_meeting_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/future", Fixture, GUINT_TO_POINTER (2), setup, removal_without_meeting_rows, teardown);
  g_test_add ("/conference-settings/outcome-choice/event-without-meeting", Fixture, GUINT_TO_POINTER (3), setup, removal_without_meeting_rows, teardown);
  g_test_add ("/conference-settings/split-unknown-progress", Fixture, GUINT_TO_POINTER (1), setup, split_progress_is_truthful, teardown);
  g_test_add ("/conference-settings/split-cleanup-progress", Fixture, GUINT_TO_POINTER (2), setup, split_progress_is_truthful, teardown);
  g_test_add ("/conference-settings/main-page-groups", Fixture, NULL, setup, main_page_groups, teardown);
  g_test_add ("/conference-settings/account-row-subtitle", Fixture, NULL, setup, account_row_subtitle, teardown);
  g_test_add ("/conference-settings/needs-attention-and-sign-in-needed", Fixture, NULL, setup, needs_attention_and_sign_in_needed, teardown);
  g_test_add ("/conference-settings/connect-rows", Fixture, NULL, setup, connect_rows, teardown);
  g_test_add ("/conference-settings/connect-row-offers-another-account", Fixture, NULL, setup, connect_row_offers_another_zoom_account, teardown);
  g_test_add ("/conference-settings/main-page-capture", Fixture, NULL, setup, main_page_capture, teardown);
  g_test_add ("/conference-settings/main-page-has-no-legacy-groups", Fixture, NULL, setup, main_page_has_no_legacy_groups, teardown);
  g_test_add ("/conference-settings/account-page-use-with-assigns", Fixture, NULL, setup, account_page_use_with_assigns, teardown);
  g_test_add ("/conference-settings/account-page-meet-shows-only-bound-account", Fixture, NULL, setup, account_page_meet_shows_only_bound_account, teardown);
  g_test_add ("/conference-settings/new-events-default-is-per-calendar-account", Fixture, NULL, setup, new_events_default_is_per_calendar_account, teardown);
  g_test_add ("/conference-settings/store-remove-connection", Fixture, NULL, setup, store_remove_connection, teardown);
  g_test_add ("/conference-settings/remove-account-removes-and-disappears", Fixture, NULL, setup, remove_account_removes_and_disappears, teardown);
  g_test_add ("/conference-settings/remove-account-with-meetings", Fixture, NULL, setup, remove_account_with_meetings, teardown);
  g_test_add ("/conference-settings/remove-account-disconnect-failure-keeps-it", Fixture, NULL, setup, remove_account_disconnect_failure_keeps_it, teardown);
  g_test_add ("/conference-settings/remove-account-record-failure-keeps-it", Fixture, NULL, setup, remove_account_record_failure_keeps_it, teardown);
  g_test_add ("/conference-settings/remove-meet-keeps-google-account", Fixture, NULL, setup, remove_meet_keeps_google_account, teardown);
  g_test_add ("/conference-settings/account-page-pops-when-identity-removed", Fixture, NULL, setup, account_page_pops_when_identity_removed, teardown);
  g_test_add ("/conference-settings/sign-in-again-reconnects", Fixture, NULL, setup, sign_in_again_reconnects, teardown);
  g_test_add ("/conference-settings/account-page-rows-follow-calendar-accounts", Fixture, NULL, setup, account_page_rows_follow_calendar_accounts, teardown);
  g_test_add ("/conference-settings/account-page-row-uses-identity", Fixture, NULL, setup, account_page_row_uses_identity_not_child_calendar, teardown);
  g_test_add ("/conference-settings/account-page-auth-only", Fixture, NULL, setup, account_page_auth_only_not_event_ready, teardown);
  g_test_add ("/conference-settings/account-page-follows-assignments", Fixture, NULL, setup, account_page_follows_assignments_made_elsewhere, teardown);
  g_test_add ("/conference-settings/account-row-without-email", Fixture, NULL, setup, account_row_without_email, teardown);
  g_test_add ("/conference-settings/meetings-count-matches-list", Fixture, NULL, setup, meetings_count_matches_list, teardown);
  g_test_add ("/conference-settings/meetings-hidden-for-other-providers", Fixture, NULL, setup, meetings_hidden_for_other_providers, teardown);
  g_test_add ("/conference-settings/meetings-leftover-first", Fixture, NULL, setup, meetings_leftover_first, teardown);
  g_test_add ("/conference-settings/meetings-unreachable-not-leftover", Fixture, NULL, setup, meetings_unreachable_not_leftover, teardown);
  g_test_add ("/conference-settings/meetings-unreachable-and-leftover", Fixture, GINT_TO_POINTER (TRUE), setup, meetings_unreachable_not_leftover, teardown);
  g_test_add ("/conference-settings/meetings-delete-confirms-and-cleans-exact-record", Fixture, NULL, setup, meetings_delete_confirms_and_cleans_exact_record, teardown);
  g_test_add ("/conference-settings/meetings-delete-series-confirms-and-cleans-exact-record", Fixture, GINT_TO_POINTER (TRUE), setup, meetings_delete_confirms_and_cleans_exact_record, teardown);
  g_test_add ("/conference-settings/meetings-page-pops-to-root", Fixture, NULL, setup, meetings_page_pops_to_root, teardown);
  g_test_add ("/conference-settings/check-owned-not-found-vs-unreachable", Fixture, NULL, setup, check_owned_not_found_vs_unreachable, teardown);
  static const char *const server_miss_names[] = { "caldav-online-miss", "caldav-offline", "caldav-error",
                                                   "google-online-miss", "google-offline", "google-error" };
  G_STATIC_ASSERT (G_N_ELEMENTS (server_miss_names) == G_N_ELEMENTS (server_miss_cases));
  for (guint i = 0; i < G_N_ELEMENTS (server_miss_cases); i++)
    {
      g_autofree char *name = g_strdup_printf ("/conference-settings/meetings-server-miss/%s", server_miss_names[i]);
      g_test_add (name, Fixture, GUINT_TO_POINTER (i), setup, meetings_server_calendar_miss, teardown);
    }
  g_test_add ("/conference-settings/meetings-offline-not-leftover", Fixture, NULL, setup, meetings_offline_not_leftover, teardown);
  g_test_add ("/conference-settings/connect-zoom-opens-account-page", Fixture, NULL, setup, connect_zoom_opens_account_page, teardown);
  g_test_add ("/conference-settings/connect-failure-shows-alert", Fixture, NULL, setup, connect_failure_shows_alert, teardown);
  g_test_add ("/conference-settings/connect-cancel-clears-guidance", Fixture, NULL, setup, connect_cancel_clears_guidance, teardown);
  g_test_add ("/conference-settings/connect-meet-offers-google-accounts", Fixture, NULL, setup, connect_meet_offers_google_accounts, teardown);
  g_test_add ("/conference-settings/connect-teams-offers-microsoft-accounts", Fixture, NULL, setup, connect_teams_offers_microsoft_accounts, teardown);
  g_test_add ("/conference-settings/connect-meet-declined-connects-nothing", Fixture, NULL, setup, connect_meet_declined_connects_nothing, teardown);
  g_test_add ("/conference-settings/connect-meet-without-google-opens-online-accounts", Fixture, NULL, setup, connect_meet_without_google_opens_online_accounts, teardown);
  g_test_add ("/conference-settings/main-page-warns-about-leftover-meetings", Fixture, NULL, setup, main_page_warns_about_leftover_meetings, teardown);
  g_test_add ("/conference-settings/main-page-unreachable-is-not-a-warning", Fixture, NULL, setup, main_page_unreachable_is_not_a_warning, teardown);
  g_test_add ("/conference-settings/attention-stays-expanded-while-checks-run", Fixture, NULL, setup, attention_stays_expanded_while_checks_run, teardown);
  g_test_add ("/conference-settings/meeting-row-keeps-identity", Fixture, NULL, setup, meeting_row_keeps_identity, teardown);
  g_test_add ("/conference-settings/sign-in-again-guidance-stays", Fixture, NULL, setup, sign_in_again_guidance_stays, teardown);
  g_test_add ("/conference-settings/account-page-follows-operation-state", Fixture, NULL, setup, account_page_follows_operation_state, teardown);
  g_test_add ("/conference-settings/connect-meet-escapes-account-names", Fixture, NULL, setup, connect_meet_escapes_account_names, teardown);
  g_test_add ("/conference-settings/check-owned-without-recurrence-id", Fixture, NULL, setup, check_owned_without_recurrence_id, teardown);
  g_test_add ("/conference-settings/store-remove-refuses-unfinished-operation", Fixture, NULL, setup, store_remove_refuses_unfinished_operation, teardown);
  g_test_add ("/conference-settings/remove-account-with-pending-operation-is-refused", Fixture, NULL, setup, remove_account_with_pending_operation_is_refused, teardown);
  g_test_add ("/conference-settings/remove-account-operation-after-confirm-keeps-it", Fixture, NULL, setup, remove_account_operation_after_confirm_keeps_it, teardown);
  g_test_add ("/conference-settings/warnings-are-accessible-descriptions", Fixture, NULL, setup, warnings_are_accessible_descriptions, teardown);
  g_test_add ("/conference-settings/unreachable-check-is-accessible-description", Fixture, NULL, setup, unreachable_check_is_accessible_description, teardown);
  g_test_add ("/conference-settings/meeting-warning-on-focused-element", Fixture, NULL, setup, meeting_warning_on_focused_element, teardown);
  g_test_add ("/conference-settings/meeting-row-keeps-focus-when-reordered", Fixture, NULL, setup, meeting_row_keeps_focus_when_reordered, teardown);
  g_test_add ("/conference-settings/store-remove-forgets-damaged-record", Fixture, NULL, setup, store_remove_forgets_damaged_record, teardown);
  g_test_add ("/conference-settings/remove-account-with-damaged-record", Fixture, NULL, setup, remove_account_with_damaged_record, teardown);
  g_test_add ("/conference-settings/open-conference-link-follows-record", Fixture, NULL, setup, open_conference_link_follows_record, teardown);
  g_test_add ("/conference-settings/open-conference-link-follows-validity", Fixture, NULL, setup, open_conference_link_follows_validity, teardown);
  g_test_add ("/conference-settings/remove-account-finishes-after-leaving-page", Fixture, NULL, setup, remove_account_finishes_after_leaving_page, teardown);
  g_test_add ("/conference-settings/remove-account-cancelled-with-dialog", Fixture, NULL, setup, remove_account_cancelled_with_dialog, teardown);
  g_test_add ("/conference-settings/remove-account-untraceable-record-refused-before-sign-out", Fixture, NULL, setup, remove_account_untraceable_record_refused_before_sign_out, teardown);
  g_test_add ("/conference-settings/remove-account-unreadable-journal", Fixture, NULL, setup, remove_account_unreadable_journal, teardown);
  g_test_add ("/conference-settings/remove-account-already-running", Fixture, NULL, setup, remove_account_already_running, teardown);
  g_test_add ("/conference-settings/remove-account-outside-settings-dialog", Fixture, NULL, setup, remove_account_outside_settings_dialog, teardown);
  g_test_add ("/conference-settings/remove-teams-names-microsoft-account", Fixture, NULL, setup, remove_teams_names_microsoft_account, teardown);
  g_test_add ("/conference-settings/meetings-cancel-allows-recheck", Fixture, NULL, setup, meetings_cancel_allows_recheck, teardown);
  g_test_add ("/conference-settings/meetings-cleanup-finishes-after-leaving-page", Fixture, NULL, setup, meetings_cleanup_finishes_after_leaving_page, teardown);
  return g_test_run ();
}
