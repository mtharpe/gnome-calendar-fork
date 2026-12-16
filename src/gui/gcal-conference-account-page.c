/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-account-page.h"
#include "config.h"
#include "gcal-conference-calendar-service.h"
#include "gcal-conference-meetings-page.h"
#include "gcal-conference-settings-common.h"
#include <glib/gi18n.h>

struct _GcalConferenceAccountPage
{
  AdwNavigationPage parent_instance;
  AdwPreferencesGroup *header_group, *signin_group, *use_with_group, *new_events_group, *meetings_group, *sign_in_group, *remove_group;
  AdwActionRow *meetings_row, *signin_row;
  GtkWidget *signin_cancel;
  /* Pending operations whose state changes can change "Sign in needed". */
  GPtrArray *watched_operations;
  GtkWidget *meetings_warning;
  GcalConferenceMeetings *meetings;
  gboolean owns_meetings;
  GtkImage *icon;
  GtkLabel *name_label, *status_label;
  AdwButtonRow *sign_in_row, *remove_row;
  GcalConferenceManager *manager;
  GListModel *calendars;
  GPtrArray *use_rows, *event_rows;
  char *uuid;
  GCancellable *cancellable;
  gboolean building, busy, signing_in;
  guint refresh_source;
};
G_DEFINE_FINAL_TYPE (GcalConferenceAccountPage, gcal_conference_account_page, ADW_TYPE_NAVIGATION_PAGE)

static void schedule_refresh (GcalConferenceAccountPage *self);

gboolean
gcal_conference_account_needs_sign_in (GcalConferenceManager *manager, GcalConferenceConnection *connection)
{
  const char *uuid = gcal_conference_connection_get_uuid (connection);
  if (gcal_conference_store_is_disconnected (gcal_conference_manager_get_store (manager), uuid))
    return TRUE;
  GListModel *pending = gcal_conference_manager_get_pending_operations (manager);
  for (guint i = 0; i < g_list_model_get_n_items (pending); i++)
    {
      g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (pending, i);
      GcalConferenceResource *resource = op->resource ? op->resource : op->previous_resource;
      if (op->reason == GCAL_CONFERENCE_ERROR_AUTH_REQUIRED &&
          (!g_strcmp0 (op->connection_uuid, uuid) || (resource && !g_strcmp0 (resource->connection_uuid, uuid))))
        return TRUE;
    }
  return FALSE;
}
static GcalConferenceConnection *
dup_connection (GcalConferenceAccountPage *self)
{
  g_autoptr (GListModel) all = gcal_conference_store_list_all_connections (gcal_conference_manager_get_store (self->manager), NULL);
  for (guint i = 0; all && i < g_list_model_get_n_items (all); i++)
    {
      GcalConferenceConnection *connection = g_list_model_get_item (all, i);
      if (!g_strcmp0 (gcal_conference_connection_get_uuid (connection), self->uuid))
        return connection;
      g_object_unref (connection);
    }
  return NULL;
}
/* Calendar accounts this identity may be used with: the bound account for a
 * calendar-bound identity, otherwise every writable calendar account. */
static void
collect_accounts (GcalConferenceAccountPage *self, GPtrArray *keys, GPtrArray *names)
{
  GcalConferenceStore *store = gcal_conference_manager_get_store (self->manager);
  g_autofree char *bound = gcal_conference_store_dup_workstation_account (store, self->uuid, NULL);
  for (guint i = 0; self->calendars && i < g_list_model_get_n_items (self->calendars); i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (self->calendars, i);
      g_autofree char *key = gcal_conference_manager_dup_account_key (self->manager, calendar, NULL);
      if (!key || (bound && g_strcmp0 (bound, key)) || g_ptr_array_find_with_equal_func (keys, key, g_str_equal, NULL))
        continue;
      g_autofree char *name = gcal_conference_manager_dup_account_name (self->manager, calendar);
      g_ptr_array_add (names, g_strdup (name && *name ? name : _ ("Calendar Account")));
      g_ptr_array_add (keys, g_steal_pointer (&key));
    }
}
/* Account names read "Name — identity"; the identity becomes the row subtitle. */
static void
split_account_name (const char *full, char **title, char **subtitle)
{
  const char *separator = strstr (full, " — ");
  *title = separator ? g_strndup (full, separator - full) : g_strdup (full);
  *subtitle = separator ? g_strdup (separator + strlen (" — ")) : NULL;
}
static void
on_use_with_changed (AdwSwitchRow *row, GParamSpec *pspec, GcalConferenceAccountPage *self)
{
  if (self->building || self->busy)
    return;
  const char *account = g_object_get_data (G_OBJECT (row), "account-key");
  g_autoptr (GError) error = NULL;
  if (!gcal_conference_manager_assign (self->manager, account, self->uuid, adw_switch_row_get_active (row), &error))
    gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Assignment Could Not Be Saved"), _ ("The calendar account or connection is no longer available. Reconnect the service and try again."));
  schedule_refresh (self);
}
static void
on_new_events_changed (AdwSwitchRow *row, GParamSpec *pspec, GcalConferenceAccountPage *self)
{
  if (self->building || self->busy)
    return;
  const char *account = g_object_get_data (G_OBJECT (row), "account-key");
  GcalConferenceStore *store = gcal_conference_manager_get_store (self->manager);
  g_autoptr (GError) error = NULL;
  gboolean enabled = adw_switch_row_get_active (row);
  g_autofree char *current = gcal_conference_store_dup_default (store, account, NULL);
  gboolean saved = TRUE;
  if (enabled)
    saved = gcal_conference_manager_set_default (self->manager, account, self->uuid, &error);
  else if (!g_strcmp0 (current, self->uuid))
    saved = gcal_conference_manager_set_default (self->manager, account, NULL, &error);
  if (!saved)
    gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Default Could Not Be Saved"), _ ("Choose a connection assigned to this calendar account."));
  schedule_refresh (self);
}
/* "Meetings Created by Calendar": the count is exactly the meetings page's list. */
static void
update_meetings_row (GcalConferenceAccountPage *self)
{
  GPtrArray *records = self->meetings ? gcal_conference_meetings_get_records (self->meetings) : NULL;
  gboolean failed = self->meetings && gcal_conference_meetings_get_load_failed (self->meetings);
  guint n = records ? records->len : 0;
  gtk_widget_set_visible (GTK_WIDGET (self->meetings_group), failed || n > 0);
  gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (self->meetings_row), !failed && n > 0);
  if (failed)
    {
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->meetings_row), _ ("Meetings Unavailable"));
      adw_action_row_set_subtitle (self->meetings_row, _ ("Recorded meeting ownership could not be read. No cleanup will be attempted."));
      gtk_widget_set_visible (self->meetings_warning, TRUE);
      gcal_conference_ui_set_warning_description (GTK_WIDGET (self->meetings_row), adw_action_row_get_subtitle (self->meetings_row));
      return;
    }
  if (!n)
    {
      gtk_widget_set_visible (self->meetings_warning, FALSE);
      gcal_conference_ui_set_warning_description (GTK_WIDGET (self->meetings_row), NULL);
      return;
    }
  g_autofree char *title = g_strdup_printf (ngettext ("%u meeting", "%u meetings", n), n);
  g_autofree char *missing = gcal_conference_meetings_dup_missing_text (self->meetings);
  gboolean leftovers = missing != NULL;
  guint unreachable = gcal_conference_meetings_count_status (self->meetings, GCAL_CONFERENCE_MEETING_UNREACHABLE);
  /* Leftovers (and unconfirmed meetings, #39) win over unreachable checks;
   * unreachable alone is never called a leftover. */
  g_autofree char *subtitle = missing ? g_strdup (missing)
                            : unreachable ? g_strdup (_ ("Couldn’t check calendars"))
                            : g_strdup ("");
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->meetings_row), title);
  adw_action_row_set_subtitle (self->meetings_row, subtitle);
  gtk_widget_set_visible (self->meetings_warning, leftovers || unreachable);
  gcal_conference_ui_set_warning_description (GTK_WIDGET (self->meetings_row), leftovers || unreachable ? subtitle : NULL);
}
static void
open_meetings_page (GcalConferenceAccountPage *self)
{
  GtkWidget *dialog = gtk_widget_get_ancestor (GTK_WIDGET (self), ADW_TYPE_PREFERENCES_DIALOG);
  GtkWidget *view = gtk_widget_get_ancestor (GTK_WIDGET (self), ADW_TYPE_NAVIGATION_VIEW);
  if ((!dialog && !view) || !self->meetings || !gcal_conference_meetings_get_records (self->meetings)->len)
    return;
  AdwNavigationPage *page = ADW_NAVIGATION_PAGE (gcal_conference_meetings_page_new (self->manager, self->meetings));
  if (dialog)
    adw_preferences_dialog_push_subpage (ADW_PREFERENCES_DIALOG (dialog), page);
  else
    adw_navigation_view_push (ADW_NAVIGATION_VIEW (view), page);
}
static void
on_meetings_row_activated (AdwActionRow *row, GcalConferenceAccountPage *self)
{
  open_meetings_page (self);
}
static const char *
workstation_account_provider_name (const char *provider_id)
{
  if (!g_strcmp0 (provider_id, "teams"))
    return "Microsoft";
  if (!g_strcmp0 (provider_id, "meet"))
    return "Google";
  return gcal_conference_ui_provider_name (provider_id);
}

static void
rebuild (GcalConferenceAccountPage *self)
{
  g_autoptr (GcalConferenceConnection) connection = self->manager ? dup_connection (self) : NULL;
  if (!connection)
    {
      gcal_conference_ui_pop_to_root (GTK_WIDGET (self));
      return;
    }
  GcalConferenceStore *store = gcal_conference_manager_get_store (self->manager);
  const char *provider_id = gcal_conference_connection_get_provider (connection);
  const char *service = gcal_conference_ui_provider_name (provider_id);
  GcalConferenceProvider *adapter = gcal_conference_manager_get_provider (self->manager, provider_id);
  gboolean hosting = adapter && (gcal_conference_provider_get_capabilities (adapter) & GCAL_CONFERENCE_CAPABILITY_CREATE);
  gboolean disconnected = gcal_conference_store_is_disconnected (store, self->uuid);
  gboolean needs_sign_in = gcal_conference_account_needs_sign_in (self->manager, connection);
  g_autofree char *bound = gcal_conference_store_dup_workstation_account (store, self->uuid, NULL);
  const char *email = gcal_conference_connection_get_email (connection);

  self->building = TRUE;
  adw_navigation_page_set_title (ADW_NAVIGATION_PAGE (self), service);
  gtk_label_set_text (self->name_label, service);
  g_autofree char *status = g_strdup_printf ("%s%s%s", email && *email ? email : "", email && *email ? " · " : "",
                                             needs_sign_in ? _ ("Sign in needed") : _ ("Signed in"));
  gtk_label_set_text (self->status_label, status);
  if (needs_sign_in)
    gtk_widget_add_css_class (GTK_WIDGET (self->status_label), "warning");
  else
    gtk_widget_remove_css_class (GTK_WIDGET (self->status_label), "warning");

  const char *account_provider = workstation_account_provider_name (provider_id);
  g_autofree char *description = g_strdup_printf (_ ("Calendars where “Add %s Meeting” appears when you create an event."), service);
  adw_preferences_group_set_description (self->use_with_group, description);
  g_autofree char *remove_description = bound
    ? g_strdup_printf (_ ("%s comes with your %s account. Removing it here removes %s from Calendar, not your %s account."),
                       service, account_provider, service, account_provider)
    : NULL;
  adw_preferences_group_set_description (self->remove_group, remove_description);

  g_autoptr (GPtrArray) keys = g_ptr_array_new_with_free_func (g_free);
  g_autoptr (GPtrArray) names = g_ptr_array_new_with_free_func (g_free);
  collect_accounts (self, keys, names);
  gcal_conference_ui_clear_rows (self->use_with_group, self->use_rows);
  gcal_conference_ui_clear_rows (self->new_events_group, self->event_rows);
  for (guint i = 0; i < keys->len; i++)
    {
      const char *key = g_ptr_array_index (keys, i);
      g_autofree char *title = NULL, *subtitle = NULL;
      split_account_name (g_ptr_array_index (names, i), &title, &subtitle);
      gboolean assigned = gcal_conference_ui_is_assigned_to (self->manager, key, self->uuid);
      GtkWidget *row = adw_switch_row_new ();
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
      adw_action_row_set_subtitle (ADW_ACTION_ROW (row), !hosting ? _ ("Meeting creation for this service is not available yet.") : subtitle);
      adw_switch_row_set_active (ADW_SWITCH_ROW (row), assigned);
      gtk_widget_set_sensitive (row, !disconnected && hosting);
      g_object_set_data_full (G_OBJECT (row), "account-key", g_strdup (key), g_free);
      g_signal_connect_object (row, "notify::active", G_CALLBACK (on_use_with_changed), self, 0);
      gcal_conference_ui_add_row (self->use_with_group, self->use_rows, row);
      if (!assigned || !hosting || disconnected)
        continue;
      g_autofree char *current = gcal_conference_store_dup_default (store, key, NULL);
      GtkWidget *event_row = adw_switch_row_new ();
      g_autofree char *event_title = g_strdup_printf (_ ("Add %s to new %s events automatically"), service, title);
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (event_row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (event_row), event_title);
      adw_switch_row_set_active (ADW_SWITCH_ROW (event_row), !g_strcmp0 (current, self->uuid));
      g_object_set_data_full (G_OBJECT (event_row), "account-key", g_strdup (key), g_free);
      g_signal_connect_object (event_row, "notify::active", G_CALLBACK (on_new_events_changed), self, 0);
      gcal_conference_ui_add_row (self->new_events_group, self->event_rows, event_row);
    }
  gtk_widget_set_visible (GTK_WIDGET (self->use_with_group), self->use_rows->len > 0);
  gtk_widget_set_visible (GTK_WIDGET (self->new_events_group), self->event_rows->len > 0);
  gtk_widget_set_sensitive (GTK_WIDGET (self->sign_in_row), !self->busy && gcal_conference_manager_can_connect (self->manager, provider_id));
  gtk_widget_set_sensitive (GTK_WIDGET (self->remove_row), !self->busy);
  update_meetings_row (self);
  self->building = FALSE;
}
static gboolean
refresh_idle (gpointer data)
{
  GcalConferenceAccountPage *self = data;
  self->refresh_source = 0;
  rebuild (self);
  return G_SOURCE_REMOVE;
}
/* Store writes can happen inside a switch's notify handler; rebuilding then
 * would destroy the switch while GTK is still updating it. */
static void
schedule_refresh (GcalConferenceAccountPage *self)
{
  if (!self->refresh_source)
    self->refresh_source = g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, refresh_idle, g_object_ref (self), g_object_unref);
}
static void
set_busy (GcalConferenceAccountPage *self, gboolean busy)
{
  self->busy = busy;
  gtk_widget_set_sensitive (GTK_WIDGET (self->use_with_group), !busy);
  gtk_widget_set_sensitive (GTK_WIDGET (self->new_events_group), !busy);
  gtk_widget_set_sensitive (GTK_WIDGET (self->meetings_group), !busy);
  gtk_widget_set_sensitive (GTK_WIDGET (self->sign_in_group), !busy);
  gtk_widget_set_sensitive (GTK_WIDGET (self->remove_group), !busy);
}

typedef struct
{
  GWeakRef page;
  /* A confirmed removal: the Settings dialog that shows its result, and the
   * cancellable that only that dialog's destruction cancels. */
  GWeakRef dialog;
  GCancellable *removal;
  GcalConferenceManager *manager;
  char *uuid, *service;
  gboolean forget_meetings;
} PageRequest;
static void
request_free (PageRequest *request)
{
  g_weak_ref_clear (&request->page);
  g_weak_ref_clear (&request->dialog);
  g_clear_object (&request->removal);
  g_clear_object (&request->manager);
  g_free (request->uuid);
  g_free (request->service);
  g_free (request);
}
static PageRequest *
request_new (GcalConferenceAccountPage *self)
{
  PageRequest *request = g_new0 (PageRequest, 1);
  g_weak_ref_init (&request->page, self);
  g_weak_ref_init (&request->dialog, NULL);
  request->manager = g_object_ref (self->manager);
  request->uuid = g_strdup (self->uuid);
  g_clear_object (&self->cancellable);
  self->cancellable = g_cancellable_new ();
  set_busy (self, TRUE);
  return request;
}
static void
on_connected (GObject *source, GAsyncResult *result, gpointer data)
{
  PageRequest *request = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = gcal_conference_manager_connect_finish (GCAL_CONFERENCE_MANAGER (source), result, &error);
  g_autoptr (GcalConferenceAccountPage) self = g_weak_ref_get (&request->page);
  if (self)
    {
      set_busy (self, FALSE);
      self->signing_in = FALSE;
      gtk_widget_set_visible (GTK_WIDGET (self->signin_group), FALSE);
      if (connection)
        gcal_conference_ui_notify (GTK_WIDGET (self), _ ("Signed in again."));
      else if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Sign-In Could Not Be Completed"), _ ("Try again with the original conference identity and organization. Check that this build supports the service and that its saved session is available."));
      rebuild (self);
    }
  request_free (request);
}
static void
on_sign_in_again (AdwButtonRow *row, GcalConferenceAccountPage *self)
{
  if (self->busy)
    return;
  g_autoptr (GcalConferenceConnection) connection = dup_connection (self);
  if (!connection)
    return;
  const char *provider_id = gcal_conference_connection_get_provider (connection);
  PageRequest *request = request_new (self);
  GcalConferenceProvider *service = gcal_conference_manager_get_provider (self->manager, provider_id);
  /* Where to finish signing in stays on the page until the attempt ends. */
  adw_action_row_set_subtitle (self->signin_row, gcal_conference_ui_sign_in_hint (service, TRUE));
  gtk_widget_set_visible (GTK_WIDGET (self->signin_group), TRUE);
  self->signing_in = TRUE;
  gcal_conference_manager_connect_for_account_async (self->manager, provider_id, NULL, self->uuid, self->cancellable, on_connected, request);
}
/* Identities whose confirmed removal is still running, whichever page started it. */
static GHashTable *removing;
static gboolean
is_being_removed (const char *uuid)
{
  return removing && g_hash_table_contains (removing, uuid);
}
/* Remove Account, like GNOME Online Accounts: sign out (the existing disconnect), then,
 * only once that succeeded, forget the account. Calendar's record is deleted even if the
 * page went away meanwhile, because the user confirmed it; the provider account and
 * Online Accounts are never touched. */
static void
on_removed (GObject *source, GAsyncResult *result, gpointer data)
{
  PageRequest *request = data;
  g_autoptr (GError) error = NULL;
  gboolean signed_out = gcal_conference_manager_disconnect_finish (GCAL_CONFERENCE_MANAGER (source), result, &error);
  gboolean removed = signed_out && gcal_conference_manager_remove_connection (request->manager, request->uuid, request->forget_meetings, &error);
  g_autoptr (GcalConferenceAccountPage) self = g_weak_ref_get (&request->page);
  g_autoptr (GtkWidget) dialog = g_weak_ref_get (&request->dialog);
  if (removing)
    g_hash_table_remove (removing, request->uuid);
  /* The page if it's still in the dialog, otherwise the dialog if it's still open;
   * a page hosted outside a Settings dialog reports on itself. */
  GtkWidget *target = self && gtk_widget_get_ancestor (GTK_WIDGET (self), ADW_TYPE_PREFERENCES_DIALOG) ? GTK_WIDGET (self)
                    : dialog ? dialog : GTK_WIDGET (self);
  if (self)
    set_busy (self, FALSE);
  if (target && removed)
    {
      gcal_conference_ui_notify (target, _ ("Account removed"));
      if (self)
        gcal_conference_ui_pop_to_root (GTK_WIDGET (self));
    }
  else if (target && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
      g_autofree char *body = signed_out
        ? g_strdup_printf (_ ("Calendar signed out of %s but couldn’t forget this account, so it stays listed and needs signing in again. No meeting was deleted. Try removing it again."), request->service)
        : g_strdup_printf (_ ("Calendar couldn’t confirm signing out of %s, so the account stays listed. No meeting was deleted. Try removing it again."), request->service);
      gcal_conference_ui_alert (target, _ ("Account Could Not Be Removed"), body);
    }
  if (self && !removed)
    rebuild (self);
  request_free (request);
}
static void
on_dialog_destroyed (GCancellable *removal)
{
  g_cancellable_cancel (removal);
}
static void
on_remove_confirmed (GObject *source, GAsyncResult *result, gpointer data)
{
  PageRequest *request = data;
  const char *response = adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);
  g_autoptr (GcalConferenceAccountPage) self = g_weak_ref_get (&request->page);
  if (!self || g_strcmp0 (response, "remove"))
    {
      if (self)
        {
          set_busy (self, FALSE);
          if (!g_strcmp0 (response, "review"))
            open_meetings_page (self);
        }
      request_free (request);
      return;
    }
  /* Once confirmed, the removal outlives the page: only closing Settings for good
   * cancels it. Outside a Settings dialog it ends with the page, as before. */
  GtkWidget *dialog = gtk_widget_get_ancestor (GTK_WIDGET (self), ADW_TYPE_PREFERENCES_DIALOG);
  if (dialog)
    {
      request->removal = g_cancellable_new ();
      g_weak_ref_set (&request->dialog, dialog);
      g_signal_connect_object (dialog, "destroy", G_CALLBACK (on_dialog_destroyed), request->removal, G_CONNECT_SWAPPED);
    }
  if (!removing)
    removing = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_hash_table_add (removing, g_strdup (request->uuid));
  gcal_conference_manager_disconnect_async (request->manager, request->uuid, request->removal ? request->removal : self->cancellable, on_removed, request);
}
static void
on_pending_alert_response (AdwAlertDialog *dialog, const char *response, GcalConferenceAccountPage *self)
{
  if (!g_strcmp0 (response, "show-attention"))
    gcal_conference_ui_pop_to_root (GTK_WIDGET (self));
}
/* Retry and Cancel in Needs Attention need the identity, so it can't go while they're pending. */
static void
show_pending_changes_alert (GcalConferenceAccountPage *self)
{
  AdwDialog *dialog = adw_alert_dialog_new (_ ("Finish Pending Changes First"),
                                            _ ("This account still has changes waiting in Needs Attention. Retry or cancel them, then remove the account."));
  adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog), "close", _ ("_Close"), "show-attention", _ ("_Show Needs Attention"), NULL);
  adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "close");
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "close");
  g_signal_connect_object (dialog, "response", G_CALLBACK (on_pending_alert_response), self, 0);
  adw_dialog_present (dialog, GTK_WIDGET (self));
}
static void
on_remove_account (AdwButtonRow *row, GcalConferenceAccountPage *self)
{
  if (self->busy)
    return;
  g_autoptr (GcalConferenceConnection) connection = dup_connection (self);
  if (!connection)
    return;
  const char *provider_id = gcal_conference_connection_get_provider (connection);
  const char *service = gcal_conference_ui_provider_name (provider_id);
  const char *account_provider = workstation_account_provider_name (provider_id);
  if (is_being_removed (self->uuid))
    {
      gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Removal in Progress"), _ ("This account is already being removed."));
      return;
    }
  /* Checked before anything signs out, so these refusals never leave the account
   * half-removed; an operation that starts later makes the store refuse instead. */
  g_autoptr (GError) error = NULL;
  if (!gcal_conference_manager_check_remove_connection (self->manager, self->uuid, &error))
    {
      if (g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT))
        show_pending_changes_alert (self);
      else
        {
          g_message ("Not removing conference account: %s", error ? error->message : "unknown error");
          g_autofree char *body = g_strdup_printf (_ ("Calendar couldn’t read its saved records for this account, so it didn’t sign out of %s or remove anything. No meeting was deleted."), service);
          gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Account Could Not Be Removed"), body);
        }
      return;
    }
  g_autofree char *bound = gcal_conference_store_dup_workstation_account (gcal_conference_manager_get_store (self->manager), self->uuid, NULL);
  /* Any recorded meeting counts, even one the meetings page doesn't list. */
  gboolean owned = gcal_conference_manager_has_owned_meetings (self->manager, self->uuid);
  gboolean review = owned && self->meetings && gcal_conference_meetings_get_records (self->meetings)->len > 0;
  g_autofree char *heading = g_strdup_printf (_ ("Remove %s Account?"), service);
  g_autofree char *forget = bound
    ? g_strdup_printf (_ ("Calendar will stop using %s with this %s account and forget it, including which calendars use it. Your %s account stays in Online Accounts."),
                       service, account_provider, account_provider)
    : g_strdup_printf (_ ("Calendar will sign out of %s and forget this account, including which calendars use it. Your %s account itself isn’t affected."), service, service);
  g_autofree char *meetings = owned ? g_strdup_printf (_ ("Calendar still has meetings it created with this account. Those meetings stay on %s and Calendar stops tracking them."), service) : NULL;
  g_autofree char *body = meetings ? g_strdup_printf ("%s\n\n%s", forget, meetings) : g_strdup (forget);
  AdwDialog *dialog = adw_alert_dialog_new (heading, body);
  adw_alert_dialog_add_response (ADW_ALERT_DIALOG (dialog), "cancel", _ ("_Cancel"));
  if (review)
    adw_alert_dialog_add_response (ADW_ALERT_DIALOG (dialog), "review", _ ("_Review Meetings"));
  adw_alert_dialog_add_response (ADW_ALERT_DIALOG (dialog), "remove", owned ? _ ("_Remove Anyway") : _ ("_Remove"));
  adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog), "remove", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "cancel");
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "cancel");
  PageRequest *request = request_new (self);
  request->service = g_strdup (service);
  /* Only what the user was told about is forgotten; a meeting recorded after a plain
   * Remove keeps the account (the store refuses), so nothing is half-removed. */
  request->forget_meetings = owned;
  adw_alert_dialog_choose (ADW_ALERT_DIALOG (dialog), GTK_WIDGET (self), self->cancellable, on_remove_confirmed, request);
}
static void
on_signin_cancel (GcalConferenceAccountPage *self)
{
  if (self->signing_in && self->cancellable)
    g_cancellable_cancel (self->cancellable);
}
/* Leaving the page ends a sign-in it started, as its guidance says. */
static void
on_hidden (GcalConferenceAccountPage *self)
{
  on_signin_cancel (self);
}
static void
watch_operations (GcalConferenceAccountPage *self)
{
  for (guint i = 0; i < self->watched_operations->len; i++)
    g_signal_handlers_disconnect_by_func (g_ptr_array_index (self->watched_operations, i), schedule_refresh, self);
  g_ptr_array_set_size (self->watched_operations, 0);
  GListModel *pending = gcal_conference_manager_get_pending_operations (self->manager);
  for (guint i = 0; i < g_list_model_get_n_items (pending); i++)
    {
      GcalConferenceOperation *op = g_list_model_get_item (pending, i);
      g_signal_connect_object (op, "notify::state", G_CALLBACK (schedule_refresh), self, G_CONNECT_SWAPPED);
      g_ptr_array_add (self->watched_operations, op);
    }
}
static void
on_pending_changed (GcalConferenceAccountPage *self)
{
  watch_operations (self);
  schedule_refresh (self);
}
static void
on_calendars_changed (GcalConferenceAccountPage *self)
{
  schedule_refresh (self);
}
static void
gcal_conference_account_page_dispose (GObject *object)
{
  GcalConferenceAccountPage *self = GCAL_CONFERENCE_ACCOUNT_PAGE (object);
  if (self->cancellable)
    g_cancellable_cancel (self->cancellable);
  if (self->refresh_source)
    g_source_remove (self->refresh_source);
  self->refresh_source = 0;
  if (self->manager)
    {
      g_signal_handlers_disconnect_by_func (gcal_conference_manager_get_store (self->manager), schedule_refresh, self);
      g_signal_handlers_disconnect_by_func (gcal_conference_manager_get_pending_operations (self->manager), on_pending_changed, self);
    }
  if (self->watched_operations)
    for (guint i = 0; i < self->watched_operations->len; i++)
      g_signal_handlers_disconnect_by_func (g_ptr_array_index (self->watched_operations, i), schedule_refresh, self);
  g_clear_pointer (&self->watched_operations, g_ptr_array_unref);
  if (self->calendars)
    g_signal_handlers_disconnect_by_func (self->calendars, on_calendars_changed, self);
  if (self->meetings)
    {
      g_signal_handlers_disconnect_by_func (self->meetings, update_meetings_row, self);
      /* A model shared with the main page keeps checking; its owner stops it. */
      if (self->owns_meetings)
        gcal_conference_meetings_cancel (self->meetings);
    }
  g_clear_object (&self->meetings);
  g_clear_pointer (&self->use_rows, g_ptr_array_unref);
  g_clear_pointer (&self->event_rows, g_ptr_array_unref);
  g_clear_object (&self->calendars);
  g_clear_object (&self->manager);
  g_clear_object (&self->cancellable);
  g_clear_pointer (&self->uuid, g_free);
  gtk_widget_dispose_template (GTK_WIDGET (self), GCAL_TYPE_CONFERENCE_ACCOUNT_PAGE);
  G_OBJECT_CLASS (gcal_conference_account_page_parent_class)->dispose (object);
}
static void
gcal_conference_account_page_class_init (GcalConferenceAccountPageClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  object_class->dispose = gcal_conference_account_page_dispose;
  gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/calendar/ui/gui/gcal-conference-account-page.ui");
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, header_group);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, signin_group);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, signin_row);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, signin_cancel);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, use_with_group);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, new_events_group);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, meetings_group);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, meetings_row);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, meetings_warning);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, sign_in_group);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, remove_group);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, icon);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, name_label);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, status_label);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, sign_in_row);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceAccountPage, remove_row);
}
static void
gcal_conference_account_page_init (GcalConferenceAccountPage *self)
{
  self->use_rows = g_ptr_array_new_with_free_func (g_object_unref);
  self->event_rows = g_ptr_array_new_with_free_func (g_object_unref);
  self->watched_operations = g_ptr_array_new_with_free_func (g_object_unref);
  gtk_widget_init_template (GTK_WIDGET (self));
  g_signal_connect_swapped (self->signin_cancel, "clicked", G_CALLBACK (on_signin_cancel), self);
  g_signal_connect (self, "hidden", G_CALLBACK (on_hidden), NULL);
  g_signal_connect (self->sign_in_row, "activated", G_CALLBACK (on_sign_in_again), self);
  g_signal_connect (self->remove_row, "activated", G_CALLBACK (on_remove_account), self);
  g_signal_connect (self->meetings_row, "activated", G_CALLBACK (on_meetings_row_activated), self);
}
GtkWidget *
gcal_conference_account_page_new (GcalConferenceManager *manager, GcalConferenceConnection *connection, GcalConferenceMeetings *meetings)
{
  g_return_val_if_fail (manager && connection, NULL);
  GcalConferenceAccountPage *self = g_object_new (GCAL_TYPE_CONFERENCE_ACCOUNT_PAGE, NULL);
  self->manager = g_object_ref (manager);
  self->uuid = g_strdup (gcal_conference_connection_get_uuid (connection));
  GtkBoolFilter *writable = gtk_bool_filter_new (gtk_property_expression_new (GCAL_TYPE_CALENDAR, NULL, "read-only"));
  gtk_bool_filter_set_invert (writable, TRUE);
  GtkFilterListModel *calendars = gtk_filter_list_model_new (g_object_ref (gcal_conference_manager_get_calendars (manager)), GTK_FILTER (writable));
  gtk_filter_list_model_set_watch_items (calendars, TRUE);
  self->calendars = G_LIST_MODEL (calendars);
  g_signal_connect_object (gcal_conference_manager_get_store (manager), "changed", G_CALLBACK (schedule_refresh), self, G_CONNECT_SWAPPED);
  /* Like the main page: the pending list and each operation's state. */
  g_signal_connect_object (gcal_conference_manager_get_pending_operations (manager), "items-changed", G_CALLBACK (on_pending_changed), self, G_CONNECT_SWAPPED);
  watch_operations (self);
  g_signal_connect_object (self->calendars, "items-changed", G_CALLBACK (on_calendars_changed), self, G_CONNECT_SWAPPED);
  /* Only Zoom has meeting cleanup today. */
  if (!g_strcmp0 (gcal_conference_connection_get_provider (connection), "zoom"))
    {
      self->owns_meetings = !meetings;
      self->meetings = meetings ? g_object_ref (meetings) : gcal_conference_meetings_new (manager, self->uuid);
      g_signal_connect_object (self->meetings, "changed", G_CALLBACK (update_meetings_row), self, G_CONNECT_SWAPPED);
    }
  rebuild (self);
  /* A page with its own model checks each meeting once; with the main page's
   * shared model the main page already did. Nothing is ever deleted here. */
  if (self->meetings && self->owns_meetings)
    gcal_conference_meetings_check_all (self->meetings);
  return GTK_WIDGET (self);
}
