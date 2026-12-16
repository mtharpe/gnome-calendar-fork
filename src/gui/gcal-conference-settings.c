/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-settings.h"
#include "config.h"
#include "gcal-conference-event.h"
#include "gcal-conference-calendar-service.h"
#include "gcal-conference-account-page.h"
#include "gcal-conference-meetings-page.h"
#include "gcal-conference-settings-common.h"
#include "gcal-utils.h"
#include <glib/gi18n.h>

struct _GcalConferenceSettings
{
  AdwPreferencesDialog parent_instance;
  AdwPreferencesGroup *status_group, *attention_group, *accounts_group, *connect_group, *signin_group;
  AdwActionRow *status_row, *signin_row;
  GtkWidget *signin_cancel;
  GcalConferenceManager *manager;
  GListModel *connections, *calendars;
  GPtrArray *service_rows;
  GPtrArray *pending_rows, *watched_operations, *account_list_rows;
  /* Zoom meeting status per identity uuid, shared with the account pages so
   * opening the dialog checks each meeting once. */
  GHashTable *meetings;
  /* Identities whose meetings still wait to be checked, and the one being checked: one identity at a time. */
  GPtrArray *check_queue;
  char *checking;
  GCancellable *cancellable;
  gboolean busy;
  guint refresh_source;
};
G_DEFINE_FINAL_TYPE (GcalConferenceSettings, gcal_conference_settings, ADW_TYPE_PREFERENCES_DIALOG)
static void rebuild_pending (GcalConferenceSettings *self);
static void refresh_your_accounts (GcalConferenceSettings *self);
static void on_connections_changed (GcalConferenceSettings *self);

static void
show_unavailable (GcalConferenceSettings *self, const char *title, const char *detail)
{
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->status_row), title);
  adw_action_row_set_subtitle (self->status_row, detail);
  gtk_widget_set_visible (GTK_WIDGET (self->status_group), TRUE);
}
static void
set_busy (GcalConferenceSettings *self, gboolean busy)
{
  self->busy = busy;
  gtk_widget_set_sensitive (GTK_WIDGET (self->connect_group), !busy && self->manager);
  gtk_widget_set_sensitive (GTK_WIDGET (self->accounts_group), !busy && self->manager);
  gtk_widget_set_sensitive (GTK_WIDGET (self->attention_group), !busy && self->manager);
}
typedef struct
{
  GWeakRef settings;
  GcalConferenceManager *manager;
  char *provider, *uuid;
} SettingsRequest;
static void
request_free (SettingsRequest *request)
{
  g_weak_ref_clear (&request->settings);
  g_clear_object (&request->manager);
  g_free (request->provider);
  g_free (request->uuid);
  g_free (request);
}
static SettingsRequest *
request_new (GcalConferenceSettings *self, const char *provider, const char *uuid)
{
  SettingsRequest *request = g_new0 (SettingsRequest, 1);
  g_weak_ref_init (&request->settings, self);
  request->manager = g_object_ref (self->manager);
  request->provider = g_strdup (provider);
  request->uuid = g_strdup (uuid);
  g_clear_object (&self->cancellable);
  self->cancellable = g_cancellable_new ();
  set_busy (self, TRUE);
  return request;
}
static void
on_connected (GObject *source, GAsyncResult *result, gpointer data)
{
  SettingsRequest *request = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = gcal_conference_manager_connect_finish (GCAL_CONFERENCE_MANAGER (source), result, &error);
  g_autoptr (GcalConferenceSettings) self = g_weak_ref_get (&request->settings);
  if (self)
    {
      set_busy (self, FALSE);
      gtk_widget_set_visible (GTK_WIDGET (self->signin_group), FALSE);
      if (connection)
        {
          GcalConferenceProvider *provider = gcal_conference_manager_get_provider (self->manager, gcal_conference_connection_get_provider (connection));
          gboolean hosting = provider && (gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_CREATE);
          gcal_conference_ui_notify (GTK_WIDGET (self), hosting ? _ ("Account connected. Choose which calendar accounts may use it.")
                                : _ ("Account connected. Meeting creation for this service is not available yet."));
          refresh_your_accounts (self);
          adw_preferences_dialog_push_subpage (ADW_PREFERENCES_DIALOG (self), ADW_NAVIGATION_PAGE (gcal_conference_account_page_new (self->manager, connection, g_hash_table_lookup (self->meetings, gcal_conference_connection_get_uuid (connection)))));
        }
      else if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Sign-In Could Not Be Completed"), _ ("Try again with the original conference identity and organization. Check that this build supports the service and that its saved session is available."));
    }
  request_free (request);
}
static void
connect_identity (GcalConferenceSettings *self, const char *provider, const char *uuid, const char *account_key)
{
  if (self->busy)
    return;
  SettingsRequest *request = request_new (self, provider, uuid);
  GcalConferenceProvider *service = gcal_conference_manager_get_provider (self->manager, provider);
  /* Where to finish signing in stays on the dialog until the attempt ends. */
  adw_action_row_set_subtitle (self->signin_row, gcal_conference_ui_sign_in_hint (service, FALSE));
  gtk_widget_set_visible (GTK_WIDGET (self->signin_group), TRUE);
  gcal_conference_manager_connect_for_account_async (self->manager, provider, account_key, uuid, self->cancellable, on_connected, request);
}
static void
on_signin_cancel (GcalConferenceSettings *self)
{
  if (self->cancellable)
    g_cancellable_cancel (self->cancellable);
}
typedef struct
{
  const char *provider;
  const char *backend;
  const char *company;
  const char *product;
  const char *short_name;
} CalendarServiceChoice;

static const CalendarServiceChoice meet_choice = { "meet", "google", "Google", "Google Meet", "Meet" };
static const CalendarServiceChoice teams_choice = { "teams", "microsoft365", "Microsoft", "Microsoft Teams", "Teams" };

/* Calendar accounts the user can pick for a calendar-service conference
 * provider: writable calendars in a collection of @choice's backend that belong
 * to an Online Accounts (GOA) account, one entry per account. */
static GPtrArray *
dup_calendar_accounts (GcalConferenceSettings *self, const CalendarServiceChoice *choice, GPtrArray **names)
{
  g_autofree char *fallback = g_strdup_printf (_ ("%s Account"), choice->company);
  GPtrArray *keys = g_ptr_array_new_with_free_func (g_free);
  *names = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; self->manager && self->calendars && i < g_list_model_get_n_items (self->calendars); i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (self->calendars, i);
      /* Real service calendars are CalDAV children of the account's collection. */
      g_autofree char *backend = gcal_conference_manager_dup_collection_backend (self->manager, calendar);
      if (g_strcmp0 (backend, choice->backend))
        continue;
      g_autofree char *key = gcal_conference_manager_dup_account_key (self->manager, calendar, NULL);
      if (!key || !g_str_has_prefix (key, "goa:") || g_ptr_array_find_with_equal_func (keys, key, g_str_equal, NULL))
        continue;
      g_autofree char *name = gcal_conference_manager_dup_account_name (self->manager, calendar);
      g_ptr_array_add (*names, g_strdup (name && *name ? name : fallback));
      g_ptr_array_add (keys, g_steal_pointer (&key));
    }
  return keys;
}

typedef struct
{
  GWeakRef settings;
  char *provider;
} AccountChoiceRequest;

static void
on_calendar_account_chosen (GObject *source, GAsyncResult *result, gpointer data)
{
  AccountChoiceRequest *request = data;
  g_autoptr (GcalConferenceSettings) self = g_weak_ref_get (&request->settings);
  g_autofree char *response = g_strdup (adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result));
  if (self && g_strcmp0 (response, "cancel"))
    connect_identity (self, request->provider, NULL, response);
  g_weak_ref_clear (&request->settings);
  g_free (request->provider);
  g_free (request);
}
/* gcal_util_launch_gnome_settings waits for D-Bus replies; keep that off the UI thread. */
static void
launch_online_accounts_thread (GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
  gcal_util_launch_gnome_settings (data, "online-accounts", NULL);
  g_task_return_boolean (task, TRUE);
}
static void
on_online_accounts_chosen (GObject *source, GAsyncResult *result, gpointer data)
{
  if (g_strcmp0 (adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result), "online-accounts"))
    return;
  GApplication *app = g_application_get_default ();
  GDBusConnection *connection = app ? g_application_get_dbus_connection (app) : NULL;
  g_autoptr (GTask) task = g_task_new (NULL, NULL, NULL, NULL);
  g_task_set_source_tag (task, on_online_accounts_chosen);
  if (connection)
    g_task_set_task_data (task, g_object_ref (connection), g_object_unref);
  g_task_run_in_thread (task, launch_online_accounts_thread);
}
static void
connect_calendar_service (GcalConferenceSettings *self, const CalendarServiceChoice *choice)
{
  g_autoptr (GPtrArray) names = NULL;
  g_autoptr (GPtrArray) keys = dup_calendar_accounts (self, choice, &names);
  if (!keys->len)
    {
      g_autofree char *heading = g_strdup_printf (_ ("Add a %s Account First"), choice->company);
      g_autofree char *body = g_strdup_printf (_ ("Add a %s account in Online Accounts first. Calendar creates %s links with its sign-in. Then connect %s here."),
                                                choice->company, choice->short_name, choice->product);
      AdwDialog *dialog = adw_alert_dialog_new (heading, body);
      adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog), "cancel", _ ("_Cancel"), "online-accounts", _ ("_Open Online Accounts"), NULL);
      adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog), "online-accounts", ADW_RESPONSE_SUGGESTED);
      adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "online-accounts");
      adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "cancel");
      adw_alert_dialog_choose (ADW_ALERT_DIALOG (dialog), GTK_WIDGET (self), NULL, on_online_accounts_chosen, NULL);
      return;
    }
  g_autofree char *heading = g_strdup_printf (_ ("Connect %s"), choice->product);
  g_autofree char *body = g_strdup_printf (_ ("Calendar creates %s links with the calendar sign-in from Online Accounts. Choose the %s account to use."),
                                            choice->short_name, choice->company);
  AdwDialog *dialog = adw_alert_dialog_new (heading, body);
  adw_alert_dialog_add_response (ADW_ALERT_DIALOG (dialog), "cancel", _ ("_Cancel"));
  for (guint i = 0; i < keys->len; i++)
    {
      /* Response labels use mnemonics: show an underscore in a name as itself. */
      g_auto (GStrv) parts = g_strsplit (g_ptr_array_index (names, i), "_", -1);
      g_autofree char *label = g_strjoinv ("__", parts);
      adw_alert_dialog_add_response (ADW_ALERT_DIALOG (dialog), g_ptr_array_index (keys, i), label);
    }
  adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), keys->len == 1 ? g_ptr_array_index (keys, 0) : "cancel");
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "cancel");
  AccountChoiceRequest *request = g_new0 (AccountChoiceRequest, 1);
  g_weak_ref_init (&request->settings, self);
  request->provider = g_strdup (choice->provider);
  adw_alert_dialog_choose (ADW_ALERT_DIALOG (dialog), GTK_WIDGET (self), NULL, on_calendar_account_chosen, request);
}
static void
on_connect_row_activated (AdwActionRow *row, GcalConferenceSettings *self)
{
  const char *provider = g_object_get_data (G_OBJECT (row), "provider-id");
  if (self->busy)
    return;
  if (!g_strcmp0 (provider, "meet"))
    connect_calendar_service (self, &meet_choice);
  else if (!g_strcmp0 (provider, "teams"))
    connect_calendar_service (self, &teams_choice);
  else
    connect_identity (self, provider, NULL, NULL);
}
static void
on_operation_resolved (GObject *source, GAsyncResult *result, gpointer data)
{
  SettingsRequest *request = data;
  g_autoptr (GError) error = NULL;
  gboolean checked = gcal_conference_manager_retry_finish (GCAL_CONFERENCE_MANAGER (source), result, &error);
  g_autoptr (GcalConferenceSettings) self = g_weak_ref_get (&request->settings);
  if (self)
    {
      set_busy (self, FALSE);
      if (checked)
        gcal_conference_ui_notify (GTK_WIDGET (self), _ ("Operation checked. Review the current status in Needs Attention."));
      else
        gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Operation Needs Attention"),
               _ ("The operation could not be completed. Reconnect the original identity and review the event and conference before trying again."));
      on_connections_changed (self);
    }
  request_free (request);
}
static void
on_pending_action (AdwButtonRow *row, GcalConferenceSettings *self)
{
  if (self->busy)
    return;
  const char *uuid = g_object_get_data (G_OBJECT (row), "operation-uuid");
  gboolean cancel = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (row), "cancel-staged"));
  SettingsRequest *request = request_new (self, NULL, uuid);
  if (cancel)
    gcal_conference_manager_cancel_operation_async (request->manager, request->uuid, self->cancellable, on_operation_resolved, request);
  else
    gcal_conference_manager_retry_async (request->manager, request->uuid, self->cancellable, on_operation_resolved, request);
}
static void
on_split_resolved (GObject *source, GAsyncResult *result, gpointer data)
{
  SettingsRequest *request = data;
  g_autoptr (GError) error = NULL;
  gboolean resolved = gcal_conference_manager_resolve_split_finish (GCAL_CONFERENCE_MANAGER (source), result, &error);
  g_autoptr (GcalConferenceSettings) self = g_weak_ref_get (&request->settings);
  if (self)
    {
      set_busy (self, FALSE);
      if (!resolved)
        gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Split Needs Attention"),
               _ ("The split could not be finished or undone. Review the series in your calendar and its current choices here before trying again."));
      /* A choice that lapsed (the series changed again) leaves the new ones. */
      on_connections_changed (self);
    }
  request_free (request);
}
typedef struct
{
  GWeakRef settings;
  char *uuid;
  GcalConferenceSplitChoice choice;
  /* The journal the user was asked about (#18, L1): any later write, here or
   * in another Calendar, may have lapsed and re-offered the choice. */
  GcalConferenceOperation *op;
  guint64 version;
  /* Cancelled when the dialog leaves the screen before it answers, so a
   * window destroyed with it open still ends it (#18, the #41 R15 pattern). */
  GCancellable *cancellable;
  gulong unmap_handler, response_handler;
} SplitConfirmation;
static GcalConferenceOperation *
find_pending (GcalConferenceSettings *self, const char *uuid)
{
  GListModel *pending = self->manager ? gcal_conference_manager_get_pending_operations (self->manager) : NULL;
  for (guint i = 0; pending && i < g_list_model_get_n_items (pending); i++)
    {
      g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (pending, i);
      if (!g_strcmp0 (op->uuid, uuid))
        return g_steal_pointer (&op);
    }
  return NULL;
}
static void
split_confirmation_free (SplitConfirmation *confirmation)
{
  g_weak_ref_clear (&confirmation->settings);
  g_free (confirmation->uuid);
  g_clear_object (&confirmation->op);
  g_clear_object (&confirmation->cancellable);
  g_free (confirmation);
}
/* The dialog answered: leaving the screen no longer cancels it, which would
 * turn the answer into Cancel before it is delivered. */
static void
on_split_dialog_responded (AdwAlertDialog *dialog, const char *response, SplitConfirmation *confirmation)
{
  g_clear_signal_handler (&confirmation->unmap_handler, dialog);
  g_clear_signal_handler (&confirmation->response_handler, dialog);
}
static void
on_split_confirmed (GObject *source, GAsyncResult *result, gpointer data)
{
  SplitConfirmation *confirmation = data;
  const char *response = adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);
  /* Nothing on the dialog may reach @confirmation once it is freed. */
  on_split_dialog_responded (ADW_ALERT_DIALOG (source), NULL, confirmation);
  g_autoptr (GcalConferenceSettings) self = g_weak_ref_get (&confirmation->settings);
  /* Cancelled, or the settings went meanwhile: nothing happens. */
  if (self && self->manager && !self->busy && !g_strcmp0 (response, "confirm"))
    {
      g_autoptr (GcalConferenceOperation) op = find_pending (self, confirmation->uuid);
      /* The split changed since the user was asked: what they confirmed is
       * not what it is now. They look again and choose from what it offers. */
      if (!op || op != confirmation->op || op->version != confirmation->version ||
          !(gcal_conference_manager_get_split_choices (self->manager, confirmation->uuid) & GCAL_CONFERENCE_SPLIT_OFFERS (confirmation->choice)))
        {
          gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Split Changed"),
                 _ ("The split changed while you were choosing. Review its current choices here, then choose again."));
          on_connections_changed (self);
          split_confirmation_free (confirmation);
          return;
        }
      SettingsRequest *request = request_new (self, NULL, confirmation->uuid);
      gcal_conference_manager_resolve_split_async (request->manager, request->uuid, confirmation->choice, self->cancellable,
                                                   on_split_resolved, request);
    }
  split_confirmation_free (confirmation);
}
/* Finish or undo a split an edit made elsewhere stopped (#11), once the user
 * confirms: either overwrites something in their calendar. */
static void
on_split_choice (AdwButtonRow *row, GcalConferenceSettings *self)
{
  if (self->busy)
    return;
  GcalConferenceSplitChoice choice = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (row), "split-choice"));
  gboolean finish = choice == GCAL_CONFERENCE_SPLIT_FINISH;
  const char *uuid = g_object_get_data (G_OBJECT (row), "split-uuid");
  g_autoptr (GcalConferenceOperation) op = find_pending (self, uuid);
  /* Undo keeps the new series' Zoom meeting, for an explicit delete (#18, D3). */
  gboolean kept_room = !finish && op && op->resource && !g_strcmp0 (op->resource->provider_id, "zoom");
  const char *undo_body = kept_room
    ? _ ("The series is restored as it was before the split, and the new series of future meetings is removed. Its new Zoom meeting is not deleted: it stays listed under Meetings Created by Calendar, where you can delete it. Attendees and their replies stay as they are now.")
    : _ ("The series is restored as it was before the split, and the new series of future meetings is removed. Attendees and their replies stay as they are now.");
  AdwDialog *dialog = adw_alert_dialog_new (finish ? _ ("Finish Split?") : _ ("Undo Split?"),
    finish ? _ ("The series is split as planned, overwriting the change made elsewhere. Attendees and their replies stay as they are now.")
           : undo_body);
  adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog), "cancel", _ ("_Cancel"),
                                  "confirm", finish ? _ ("_Finish Split") : _ ("_Undo Split"), NULL);
  adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog), "confirm", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "cancel");
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "cancel");
  SplitConfirmation *confirmation = g_new0 (SplitConfirmation, 1);
  g_weak_ref_init (&confirmation->settings, self);
  confirmation->uuid = g_strdup (uuid);
  confirmation->choice = choice;
  confirmation->op = op ? g_object_ref (op) : NULL;
  confirmation->version = op ? op->version : 0;
  confirmation->cancellable = g_cancellable_new ();
  confirmation->unmap_handler = g_signal_connect_object (dialog, "unmap", G_CALLBACK (g_cancellable_cancel), confirmation->cancellable, G_CONNECT_SWAPPED);
  confirmation->response_handler = g_signal_connect (dialog, "response", G_CALLBACK (on_split_dialog_responded), confirmation);
  adw_alert_dialog_choose (ADW_ALERT_DIALOG (dialog), GTK_WIDGET (self), confirmation->cancellable, on_split_confirmed, confirmation);
}
static void
on_outcome_resolved (GObject *source, GAsyncResult *result, gpointer data)
{
  SettingsRequest *request = data;
  g_autoptr (GError) error = NULL;
  gboolean resolved = gcal_conference_manager_resolve_outcome_finish (GCAL_CONFERENCE_MANAGER (source), result, &error);
  g_autoptr (GcalConferenceSettings) self = g_weak_ref_get (&request->settings);
  if (self)
    {
      set_busy (self, FALSE);
      if (!resolved)
        gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Choice Not Saved"),
               _ ("Your choice could not be saved. Review the event in its calendar and try again."));
      /* A choice that lapsed (the original was found) leaves the entry. */
      on_connections_changed (self);
    }
  request_free (request);
}
typedef struct
{
  GWeakRef settings;
  char *uuid;
  GcalConferenceOutcomeChoice choice;
} OutcomeConfirmation;
static void
outcome_confirmation_free (OutcomeConfirmation *confirmation)
{
  g_weak_ref_clear (&confirmation->settings);
  g_free (confirmation->uuid);
  g_free (confirmation);
}
static void
on_outcome_confirmed (GObject *source, GAsyncResult *result, gpointer data)
{
  OutcomeConfirmation *confirmation = data;
  const char *response = adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);
  g_autoptr (GcalConferenceSettings) self = g_weak_ref_get (&confirmation->settings);
  /* Cancelled, or the settings went meanwhile: nothing is recorded. */
  if (self && self->manager && !self->busy && !g_strcmp0 (response, "confirm"))
    {
      SettingsRequest *request = request_new (self, NULL, confirmation->uuid);
      gcal_conference_manager_resolve_outcome_async (request->manager, request->uuid, confirmation->choice, self->cancellable,
                                                     on_outcome_resolved, request);
    }
  outcome_confirmation_free (confirmation);
}
/* The words for a change only the user can settle (#34), by its kind: one
 * answer each way, confirmed by a dialog. */
typedef struct
{
  const char *row, *title, *body, *button;
  AdwResponseAppearance appearance;
} OutcomeAnswer;
typedef struct
{
  /* Nothing could be proven; the original was found (#35). */
  const char *subtitle, *found_subtitle;
  OutcomeAnswer applied, not_applied;
} OutcomeWords;
static const OutcomeWords move_outcome = {
  N_ ("The event was moved, but its original calendar cannot confirm that the original was removed. Check that calendar, then choose what happened."),
  N_ ("The event is in both calendars: the original was not removed when it was moved. Keep the meeting with the original. You can then delete the copy in the other calendar; the meeting is not deleted with it."),
  { N_ ("Original Is Gone: Keep Meeting With Moved Event…"), N_ ("Keep Meeting With Moved Event?"),
    N_ ("Choose this only if the original event is no longer in its calendar. The meeting is kept with the moved event, and the original is no longer tracked."),
    N_ ("_Keep With Moved Event"), ADW_RESPONSE_SUGGESTED },
  { N_ ("Original Still Exists: Keep Meeting With It…"), N_ ("Keep Meeting With Original Event?"),
    N_ ("The move is treated as not done. The meeting is kept with the original event and is not deleted. A copy of the event in the other calendar keeps its link, but Calendar no longer manages the meeting from it."),
    N_ ("_Keep With Original"), ADW_RESPONSE_SUGGESTED },
};
/* A whole removal of an event with its recorded meeting (#33). Deleting the
 * meeting cannot be undone. */
static const OutcomeWords removal_outcome = {
  N_ ("The event’s deletion could not be confirmed: its calendar cannot tell whether the event is gone. Check that calendar, then choose what happened."),
  N_ ("The event was not deleted: it is still in its calendar. Keep its meeting with it."),
  { N_ ("Event Is Gone: Delete Its Meeting…"), N_ ("Delete Meeting?"),
    N_ ("Choose this only if the event is no longer in its calendar. The meeting is deleted, and any link to it stops working. This cannot be undone."),
    N_ ("_Delete Meeting"), ADW_RESPONSE_DESTRUCTIVE },
  { N_ ("Event Still Exists: Keep Its Meeting…"), N_ ("Keep Meeting?"),
    N_ ("The deletion is treated as not done. The meeting is kept with the event and is not deleted."),
    N_ ("_Keep Meeting"), ADW_RESPONSE_SUGGESTED },
};
/* A split being undone whose later meetings a server calendar no longer
 * shows, without proof they are gone (#45). "They still exist" is never an
 * answer: undo removes them itself once they are found. */
static const OutcomeWords split_undo_outcome = {
  N_ ("The split is being undone, but its calendar cannot confirm that the later meetings were removed. Check that calendar, then retry or finish the undo."),
  NULL,
  { N_ ("Later Meetings Are Gone: Finish Undo…"), N_ ("Finish Undo?"),
    N_ ("Choose this only if the later meetings are no longer in their calendar. Calendar ends the undo; if they still exist, delete them there. Their meeting stays listed for cleanup."),
    N_ ("_Finish Undo"), ADW_RESPONSE_SUGGESTED },
  { NULL },
};
/* Moves that changed their room (#36). "Original is gone" commits the new
 * room and attempts to delete the old one, if any; "it still exists" keeps
 * the old one with the original and records the new one for the copy. */
static const OutcomeWords room_replaced_outcome = {
  N_ ("The event was moved with a new meeting, but its original calendar cannot confirm that the original was removed. Check that calendar, then choose what happened."),
  N_ ("The event is in both calendars: the original was not removed when it was moved. The original keeps its meeting, and the copy in the other calendar keeps its new one."),
  { N_ ("Original Is Gone: Finish Move…"), N_ ("Finish Move?"),
    N_ ("Choose this only if the original event is no longer in its calendar. The moved event keeps its new meeting. Calendar attempts to delete the original meeting; if its host cannot delete it, that link may continue working. This cannot be undone."),
    N_ ("_Finish Move"), ADW_RESPONSE_DESTRUCTIVE },
  { N_ ("Original Still Exists: Keep Both Meetings…"), N_ ("Keep Both Meetings?"),
    N_ ("The move is treated as not done. The original event keeps its meeting. The copy in the other calendar keeps its new meeting; deleting that copy deletes its meeting. No meeting is deleted now."),
    N_ ("_Keep Both"), ADW_RESPONSE_SUGGESTED },
};
static const OutcomeWords room_dropped_outcome = {
  N_ ("The event was moved without its meeting, but its original calendar cannot confirm that the original was removed. Check that calendar, then choose what happened."),
  N_ ("The event is in both calendars: the original was not removed when it was moved. Keep the meeting with the original. The copy in the other calendar has no meeting."),
  { N_ ("Original Is Gone: Finish Move…"), N_ ("Finish Move?"),
    N_ ("Choose this only if the original event is no longer in its calendar. The moved event has no meeting. Calendar attempts to delete the original meeting; if its host cannot delete it, that link may continue working. This cannot be undone."),
    N_ ("_Finish Move"), ADW_RESPONSE_DESTRUCTIVE },
  { N_ ("Original Still Exists: Keep Meeting With It…"), N_ ("Keep Meeting With Original Event?"),
    N_ ("The move is treated as not done. The meeting is kept with the original event and is not deleted. The copy in the other calendar has no meeting."),
    N_ ("_Keep With Original"), ADW_RESPONSE_SUGGESTED },
};
static const OutcomeWords room_added_outcome = {
  N_ ("The event was moved and given a meeting, but its original calendar cannot confirm that the original was removed. Check that calendar, then choose what happened."),
  N_ ("The event is in both calendars: the original was not removed when it was moved. The original has no meeting, and the copy in the other calendar keeps the new one."),
  { N_ ("Original Is Gone: Keep Meeting With Moved Event…"), N_ ("Keep Meeting With Moved Event?"),
    N_ ("Choose this only if the original event is no longer in its calendar. The new meeting is kept with the moved event. No meeting is deleted."),
    N_ ("_Keep With Moved Event"), ADW_RESPONSE_SUGGESTED },
  { N_ ("Original Still Exists: Keep Meeting With Copy…"), N_ ("Keep Meeting With Copy?"),
    N_ ("The move is treated as not done. The original event has no meeting. The copy in the other calendar keeps the new meeting; deleting that copy deletes it."),
    N_ ("_Keep With Copy"), ADW_RESPONSE_SUGGESTED },
};
/* #38: removing occurrences, or an event Calendar holds no meeting for, deletes
 * no meeting either way; nothing is destructive. */
static const OutcomeWords occurrence_removal_outcome = {
  N_ ("This occurrence’s deletion could not be confirmed: its calendar cannot tell whether it is gone. Check that calendar, then choose what happened. No meeting is deleted either way."),
  N_ ("This occurrence was not deleted: it is still in its calendar."),
  { N_ ("Occurrence Is Gone: Mark It Deleted…"), N_ ("Mark Occurrence Deleted?"),
    N_ ("Choose this only if the occurrence is no longer in its calendar. Nothing is sent and no meeting is deleted."),
    N_ ("_Mark Deleted"), ADW_RESPONSE_SUGGESTED },
  { N_ ("Occurrence Still Exists: Keep It…"), N_ ("Keep Occurrence?"),
    N_ ("The deletion is treated as not done. Nothing is sent and no meeting is deleted. You can delete the occurrence again."),
    N_ ("_Keep Occurrence"), ADW_RESPONSE_SUGGESTED },
};
static const OutcomeWords future_removal_outcome = {
  N_ ("The deletion of this and later occurrences could not be confirmed: their calendar cannot tell whether they are gone. Check that calendar, then choose what happened. No meeting is deleted either way."),
  N_ ("This and later occurrences were not deleted: at least one of them is still in its calendar."),
  { N_ ("Later Occurrences Are Gone: Mark Them Deleted…"), N_ ("Mark Occurrences Deleted?"),
    N_ ("Choose this only if this and later occurrences are no longer in their calendar. Nothing is sent and no meeting is deleted."),
    N_ ("_Mark Deleted"), ADW_RESPONSE_SUGGESTED },
  { N_ ("Later Occurrences Still Exist: Keep Them…"), N_ ("Keep Occurrences?"),
    N_ ("The deletion is treated as not done. Nothing is sent and no meeting is deleted. You can delete these occurrences again."),
    N_ ("_Keep Occurrences"), ADW_RESPONSE_SUGGESTED },
};
static const OutcomeWords event_removal_outcome = {
  N_ ("The event’s deletion could not be confirmed: its calendar cannot tell whether the event is gone. Check that calendar, then choose what happened."),
  N_ ("The event was not deleted: it is still in its calendar."),
  { N_ ("Event Is Gone: Mark It Deleted…"), N_ ("Mark Event Deleted?"),
    N_ ("Choose this only if the event is no longer in its calendar. Nothing is sent."),
    N_ ("_Mark Deleted"), ADW_RESPONSE_SUGGESTED },
  { N_ ("Event Still Exists: Keep It…"), N_ ("Keep Event?"),
    N_ ("The deletion is treated as not done. Nothing is sent. You can delete the event again."),
    N_ ("_Keep Event"), ADW_RESPONSE_SUGGESTED },
};
static const OutcomeWords *
outcome_words (GcalConferenceOperation *op)
{
  /* Split Undo has its own single answer (#45). */
  if (op->split_series)
    return &split_undo_outcome;
  if (op->removing)
    {
      if (op->recurrence_id && *op->recurrence_id)
        return op->mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE ? &future_removal_outcome : &occurrence_removal_outcome;
      /* Only a meeting recorded for the event is deleted with it. */
      return op->previous_resource ? &removal_outcome : &event_removal_outcome;
    }
  /* A move with no room on either side changed none. */
  if (!gcal_conference_operation_changes_room (op) || (!op->resource && !op->previous_resource))
    return &move_outcome;
  if (!op->resource)
    return &room_dropped_outcome;
  return op->previous_resource ? &room_replaced_outcome : &room_added_outcome;
}
/* Say what happened to a change Calendar cannot prove (#34), once the user
 * confirms: only they can tell, and the meeting follows their word. */
static void
on_outcome_choice (AdwButtonRow *row, GcalConferenceSettings *self)
{
  if (self->busy)
    return;
  GcalConferenceOutcomeChoice choice = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (row), "outcome-choice"));
  const OutcomeWords *words = g_object_get_data (G_OBJECT (row), "outcome-words");
  const OutcomeAnswer *answer = choice == GCAL_CONFERENCE_OUTCOME_APPLIED ? &words->applied : &words->not_applied;
  AdwDialog *dialog = adw_alert_dialog_new (_ (answer->title), _ (answer->body));
  adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog), "cancel", _ ("_Cancel"), "confirm", _ (answer->button), NULL);
  adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog), "confirm", answer->appearance);
  adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "cancel");
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "cancel");
  OutcomeConfirmation *confirmation = g_new0 (OutcomeConfirmation, 1);
  g_weak_ref_init (&confirmation->settings, self);
  confirmation->uuid = g_strdup (g_object_get_data (G_OBJECT (row), "outcome-uuid"));
  confirmation->choice = choice;
  adw_alert_dialog_choose (ADW_ALERT_DIALOG (dialog), GTK_WIDGET (self), NULL, on_outcome_confirmed, confirmation);
}
/* What a split waiting for the user's choice says, for the @offers it has;
 * after a choice that @lapsed, that it changed again. */
static char *
split_choice_description (guint offers, gboolean lapsed)
{
  gboolean finish = offers & GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_FINISH);
  gboolean undo = offers & GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_UNDO);
  const char *text = finish && undo
    ? _ ("This series was changed elsewhere while it was being split. Finish the split, which overwrites that change, or undo it, which restores the series as it was. Attendees and their replies stay as they are now.")
    : finish
    ? _ ("This series was changed elsewhere while it was being split. Finish the split, which overwrites that change. Attendees and their replies stay as they are now.")
    : _ ("This series was changed elsewhere while it was being split. Undo the split, which restores the series as it was. Attendees and their replies stay as they are now.");
  if (!lapsed)
    return g_strdup (text);
  return g_strdup_printf ("%s %s", text, _ ("The series changed again after your last choice. Choose again."));
}
static const char *
operation_description (GcalConferenceOperation *op)
{
  if (op->rezone_intent && !op->rezone_pending && op->state == GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION)
    {
      if (op->reason == GCAL_CONFERENCE_ERROR_REMOTE_FAILURE)
        return _ ("The calendar change could not be confirmed, and its future meetings may show at the wrong time. Connect to the calendar, then retry.");
      return _ ("The calendar change could not be confirmed, and its future meetings may show at the wrong time. Retry to check them again.");
    }
  /* #19: the split is saved, but its future meetings run in UTC for now. */
  if (op->rezone_pending)
    {
      if (op->reason == GCAL_CONFERENCE_ERROR_UNSUPPORTED)
        return _ ("The series was split, but the time zone of its future meetings could not be restored safely, so they may show at the wrong time. Check them in the calendar, or cancel to keep them as they are.");
      if (op->reason == GCAL_CONFERENCE_ERROR_REMOTE_FAILURE)
        return _ ("The series was split, but its future meetings may show at the wrong time until their time zone is restored. Connect to the calendar, then retry, or cancel to keep them as they are.");
      if (op->reason == GCAL_CONFERENCE_ERROR_CONFLICT)
        return _ ("The series was split, but its future meetings changed elsewhere before their time zone was restored. Retry to check them again, or cancel to keep them as they are.");
      return _ ("The series was split, but the time zone of its future meetings could not be restored, so they may show at the wrong time. Retry, or cancel to keep them as they are.");
    }
  if (op->split_series)
    {
      if (op->calendar_committed)
        return op->split_source_removed
          ? _ ("The future series has been saved and the original series removed. Conference cleanup is pending.")
          : _ ("Both series have been saved. Conference cleanup is pending.");
      if (op->split_future_committed)
        return _ ("The future series has been saved, but the split is not finished. Check its status before making another change.");
      if (op->state == GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN ||
          (op->has_resume_state && op->resume_state == GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN))
        return _ ("The calendar split could not be confirmed. Check its status before creating or deleting any of these meetings.");
      if (op->state == GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN ||
          (op->has_resume_state && op->resume_state == GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN))
        return _ ("The new conference could not be confirmed. Check the conference service before creating another meeting.");
      return _ ("A change to this and future meetings is pending. Check its status to continue, or cancel the pending save if that action is available.");
    }
  if (op->cleanup_only)
    return _ ("Explicit Zoom cleanup is pending. The calendar has not been changed. Retry uses only the recorded meeting and original host identity.");
  if (op->reason == GCAL_CONFERENCE_ERROR_AUTH_REQUIRED)
    return _ ("Reconnect the original conference identity to finish this operation. Existing event links remain available.");
  if (op->calendar_committed)
    return op->removing ? _ ("The event was deleted. Conference cleanup is pending.") : _ ("The event was saved. Conference cleanup is pending.");
  if (op->remote_update_attempted && !op->remote_updated)
    return _ ("The conference may have changed, but the event save is unconfirmed. Review the event and conference before making another change.");
  GcalConferenceOperationState state = op->state;
  if (state == GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION && op->has_resume_state)
    state = op->resume_state;
  if (state == GCAL_CONFERENCE_OPERATION_CREATING || state == GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN)
    return _ ("Conference creation could not be confirmed. Check your conference service before creating another meeting.");
  if (state == GCAL_CONFERENCE_OPERATION_SAVING || state == GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN)
    return _ ("The calendar change could not be confirmed. Check its status before making another change.");
  if (state == GCAL_CONFERENCE_OPERATION_REMOTE_READY)
    return _ ("Conference details are ready. Retry the event save or cancel the pending save.");
  if (op->reason == GCAL_CONFERENCE_ERROR_CONFLICT)
    return _ ("The event or conference has changed. Review it before retrying this operation.");
  return _ ("A calendar change is pending. Make sure the original calendar account is available, then check its status.");
}
static void
on_pending_state_changed (GcalConferenceSettings *self)
{
  on_connections_changed (self);
}
static gboolean
operation_has_join (GcalConferenceOperation *op)
{
  GcalConferenceResource *resource = op->resource ? op->resource : op->previous_resource;
  return resource && gcal_conference_event_validate_join_uri (resource->provider_id, resource->join_uri);
}
/* Rewrites an operation row's changing parts; the row itself (and whether it is expanded) stays. */
static void
update_pending_row (GcalConferenceSettings *self, GtkWidget *row, GcalConferenceOperation *op)
{
  guint offers = self->manager ? gcal_conference_manager_get_split_choices (self->manager, op->uuid) : 0;
  g_autofree char *choice_text = offers ? split_choice_description (offers, op->split_choice_lapsed) : NULL;
  guint outcome = self->manager ? gcal_conference_manager_get_outcome_choices (self->manager, op->uuid) : 0;
  gboolean found = outcome == GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED);
  adw_expander_row_set_subtitle (ADW_EXPANDER_ROW (row), offers ? choice_text
                                 : found ? _ (outcome_words (op)->found_subtitle)
                                 : outcome ? _ (outcome_words (op)->subtitle)
                                 : operation_description (op));
  /* Only the answers on offer: a found copy is never "gone" (#35). */
  const char *keys[] = { "applied-row", "not-applied-row" };
  for (guint k = 0; k < G_N_ELEMENTS (keys); k++)
    {
      GtkWidget *answer = g_object_get_data (G_OBJECT (row), keys[k]);
      if (answer)
        gtk_widget_set_visible (answer, outcome & GCAL_CONFERENCE_OUTCOME_OFFERS (k ? GCAL_CONFERENCE_OUTCOME_NOT_APPLIED : GCAL_CONFERENCE_OUTCOME_APPLIED));
    }
  /* Only the choices on offer; they change when one lapses. */
  gtk_widget_set_visible (g_object_get_data (G_OBJECT (row), "finish-row"), offers & GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_FINISH));
  gtk_widget_set_visible (g_object_get_data (G_OBJECT (row), "undo-row"), offers & GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_UNDO));
  gtk_widget_set_sensitive (g_object_get_data (G_OBJECT (row), "retry-row"), op->state != GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION || op->has_resume_state);
  gtk_widget_set_sensitive (g_object_get_data (G_OBJECT (row), "cancel-row"), gcal_conference_manager_can_cancel_operation (self->manager, op->uuid));
  /* The record's join link can appear, change or go while the row stays; only a link
   * that passes the join-link check is ever shown. */
  gboolean has_join = operation_has_join (op);
  if (has_join)
    {
      GtkWidget *join = g_object_get_data (G_OBJECT (row), "join-button");
      GcalConferenceResource *resource = op->resource ? op->resource : op->previous_resource;
      if (g_strcmp0 (gtk_link_button_get_uri (GTK_LINK_BUTTON (join)), resource->join_uri))
        gtk_link_button_set_uri (GTK_LINK_BUTTON (join), resource->join_uri);
    }
  gtk_widget_set_visible (g_object_get_data (G_OBJECT (row), "join-row"), has_join);
}
static void
rebuild_pending (GcalConferenceSettings *self)
{
  for (guint i = 0; i < self->watched_operations->len; i++)
    g_signal_handlers_disconnect_by_func (g_ptr_array_index (self->watched_operations, i), on_pending_state_changed, self);
  g_ptr_array_set_size (self->watched_operations, 0);
  gcal_conference_ui_clear_rows (self->attention_group, self->pending_rows);
  GListModel *pending = self->manager ? gcal_conference_manager_get_pending_operations (self->manager) : NULL;
  for (guint i = 0; pending && i < g_list_model_get_n_items (pending); i++)
    {
      g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (pending, i);
      g_ptr_array_add (self->watched_operations, g_object_ref (op));
      g_signal_connect_object (op, "notify::state", G_CALLBACK (on_pending_state_changed), self, G_CONNECT_SWAPPED);
      g_autoptr (ECalComponent) component = op->desired_ics ? e_cal_component_new_from_string (op->desired_ics) : NULL;
      ECalComponentText *summary = component ? e_cal_component_get_summary (component) : NULL;
      GtkWidget *row = adw_expander_row_new ();
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), summary && e_cal_component_text_get_value (summary) ? e_cal_component_text_get_value (summary) : _ ("Calendar Change"));
      if (summary)
        e_cal_component_text_free (summary);
      g_object_set (row, "subtitle-lines", 0, NULL);
      g_object_set_data_full (G_OBJECT (row), "operation-uuid", g_strdup (op->uuid), g_free);
      GtkWidget *retry = adw_button_row_new ();
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (retry), _ ("Check Status / Retry…"));
      g_object_set_data_full (G_OBJECT (retry), "operation-uuid", g_strdup (op->uuid), g_free);
      g_signal_connect_object (retry, "activated", G_CALLBACK (on_pending_action), self, 0);
      adw_expander_row_add_row (ADW_EXPANDER_ROW (row), retry);
      g_object_set_data (G_OBJECT (row), "retry-row", retry);
      GtkWidget *cancel = adw_button_row_new ();
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (cancel), _ ("Cancel Pending Save"));
      g_object_set_data_full (G_OBJECT (cancel), "operation-uuid", g_strdup (op->uuid), g_free);
      g_object_set_data (G_OBJECT (cancel), "cancel-staged", GINT_TO_POINTER (TRUE));
      g_signal_connect_object (cancel, "activated", G_CALLBACK (on_pending_action), self, 0);
      adw_expander_row_add_row (ADW_EXPANDER_ROW (row), cancel);
      g_object_set_data (G_OBJECT (row), "cancel-row", cancel);
      /* A split waiting for the user's choice; shown by update_pending_row. */
      const struct { GcalConferenceSplitChoice choice; const char *title, *key; } choices[] = {
        { GCAL_CONFERENCE_SPLIT_FINISH, N_ ("Finish Split (Overwrite Other Changes)"), "finish-row" },
        { GCAL_CONFERENCE_SPLIT_UNDO, N_ ("Undo Split"), "undo-row" },
      };
      for (guint c = 0; c < G_N_ELEMENTS (choices); c++)
        {
          GtkWidget *choice = adw_button_row_new ();
          adw_preferences_row_set_title (ADW_PREFERENCES_ROW (choice), _ (choices[c].title));
          g_object_set_data_full (G_OBJECT (choice), "split-uuid", g_strdup (op->uuid), g_free);
          g_object_set_data (G_OBJECT (choice), "split-choice", GUINT_TO_POINTER (choices[c].choice));
          g_signal_connect_object (choice, "activated", G_CALLBACK (on_split_choice), self, 0);
          /* Either overwrites something in the calendar. */
          gtk_widget_add_css_class (choice, "destructive-action");
          gtk_widget_set_visible (choice, FALSE);
          adw_expander_row_add_row (ADW_EXPANDER_ROW (row), choice);
          g_object_set_data (G_OBJECT (row), choices[c].key, choice);
        }
      /* A change only the user can settle (#34); shown by update_pending_row. */
      const OutcomeWords *words = outcome_words (op);
      const struct { GcalConferenceOutcomeChoice choice; const char *title, *key; } outcomes[] = {
        { GCAL_CONFERENCE_OUTCOME_APPLIED, words->applied.row, "applied-row" },
        { GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, words->not_applied.row, "not-applied-row" },
      };
      for (guint c = 0; c < G_N_ELEMENTS (outcomes); c++)
        {
          /* An answer these words never offer has no row. */
          if (!outcomes[c].title) continue;
          GtkWidget *choice = adw_button_row_new ();
          adw_preferences_row_set_title (ADW_PREFERENCES_ROW (choice), _ (outcomes[c].title));
          g_object_set_data_full (G_OBJECT (choice), "outcome-uuid", g_strdup (op->uuid), g_free);
          g_object_set_data (G_OBJECT (choice), "outcome-choice", GUINT_TO_POINTER (outcomes[c].choice));
          g_object_set_data (G_OBJECT (choice), "outcome-words", (gpointer) words);
          g_signal_connect_object (choice, "activated", G_CALLBACK (on_outcome_choice), self, 0);
          gtk_widget_set_visible (choice, FALSE);
          adw_expander_row_add_row (ADW_EXPANDER_ROW (row), choice);
          g_object_set_data (G_OBJECT (row), outcomes[c].key, choice);
        }
      /* Shown and pointed at the conference by update_pending_row. */
      GtkWidget *join_row = adw_action_row_new ();
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (join_row), _ ("Existing Conference"));
      GtkWidget *join = gtk_link_button_new_with_label ("about:blank", _ ("Open Conference"));
      gtk_widget_set_valign (join, GTK_ALIGN_CENTER);
      adw_action_row_add_suffix (ADW_ACTION_ROW (join_row), join);
      gtk_widget_set_visible (join_row, FALSE);
      adw_expander_row_add_row (ADW_EXPANDER_ROW (row), join_row);
      g_object_set_data (G_OBJECT (row), "join-row", join_row);
      g_object_set_data (G_OBJECT (row), "join-button", join);
      update_pending_row (self, row, op);
      gcal_conference_ui_add_row (self->attention_group, self->pending_rows, row);
    }
  gtk_widget_set_visible (GTK_WIDGET (self->attention_group), self->pending_rows->len > 0);
}
/* Needs Attention is rebuilt only when the set of operations changes; otherwise each
 * row is updated in place so an expanded row stays expanded. */
static void
refresh_pending (GcalConferenceSettings *self)
{
  GListModel *pending = self->manager ? gcal_conference_manager_get_pending_operations (self->manager) : NULL;
  guint n = pending ? g_list_model_get_n_items (pending) : 0;
  gboolean same = n == self->pending_rows->len;
  for (guint i = 0; same && i < n; i++)
    {
      g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (pending, i);
      GObject *row = g_ptr_array_index (self->pending_rows, i);
      same = op == g_ptr_array_index (self->watched_operations, i) &&
             !g_strcmp0 (op->uuid, g_object_get_data (row, "operation-uuid"));
    }
  if (!same)
    {
      rebuild_pending (self);
      return;
    }
  for (guint i = 0; i < n; i++)
    update_pending_row (self, g_ptr_array_index (self->pending_rows, i), g_ptr_array_index (self->watched_operations, i));
}
static void
set_identity_data (GtkWidget *widget, GcalConferenceConnection *connection)
{
  g_object_set_data_full (G_OBJECT (widget), "provider-id", g_strdup (gcal_conference_connection_get_provider (connection)), g_free);
  g_object_set_data_full (G_OBJECT (widget), "connection-uuid", g_strdup (gcal_conference_connection_get_uuid (connection)), g_free);
}
static char *
dup_used_with (GcalConferenceSettings *self, const char *uuid)
{
  g_autoptr (GPtrArray) keys = g_ptr_array_new_with_free_func (g_free);
  g_autoptr (GPtrArray) names = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; self->calendars && i < g_list_model_get_n_items (self->calendars); i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (self->calendars, i);
      g_autofree char *key = gcal_conference_manager_dup_account_key (self->manager, calendar, NULL);
      if (!key || g_ptr_array_find_with_equal_func (keys, key, g_str_equal, NULL) || !gcal_conference_ui_is_assigned_to (self->manager, key, uuid))
        continue;
      g_autofree char *name = gcal_conference_manager_dup_account_name (self->manager, calendar);
      g_ptr_array_add (names, g_strdup (name && *name ? name : _ ("Calendar Account")));
      g_ptr_array_add (keys, g_steal_pointer (&key));
    }
  if (!names->len)
    return g_strdup (_ ("not used with any calendar"));
  g_ptr_array_add (names, NULL);
  g_autofree char *joined = g_strjoinv (", ", (char **) names->pdata);
  return g_strdup_printf (_ ("used with %s"), joined);
}
/* The title box (title and subtitle) of an action row, so warnings read as further
 * subtitle lines rather than suffixes that crowd the row. */
static GtkWidget *
find_title_box (GtkWidget *widget)
{
  if (GTK_IS_BOX (widget) && gtk_widget_has_css_class (widget, "title"))
    return widget;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *found = find_title_box (child);
      if (found)
        return found;
    }
  return NULL;
}
static GtkWidget *
add_warning_line (GtkWidget *row, GtkWidget *title_box)
{
  GtkWidget *label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_wrap (GTK_LABEL (label), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (label), PANGO_WRAP_WORD_CHAR);
  gtk_widget_add_css_class (label, "subtitle");
  gtk_widget_add_css_class (label, "warning");
  gtk_widget_set_visible (label, FALSE);
  if (title_box)
    gtk_box_append (GTK_BOX (title_box), label);
  else
    {
      gtk_widget_set_valign (label, GTK_ALIGN_CENTER);
      adw_action_row_add_suffix (ADW_ACTION_ROW (row), label);
    }
  return label;
}
static void
set_warning_line (GtkWidget *label, const char *text)
{
  gtk_label_set_text (GTK_LABEL (label), text ? text : "");
  gtk_widget_set_visible (label, text != NULL);
}
/* Sign-in status and leftover meetings, from results already known; never triggers deletion. */
static void
update_account_warnings (GcalConferenceSettings *self, GtkWidget *row, GcalConferenceConnection *connection)
{
  const char *uuid = gcal_conference_connection_get_uuid (connection);
  const char *sign_in = gcal_conference_account_needs_sign_in (self->manager, connection) ? _ ("Sign in needed") : NULL;
  set_warning_line (g_object_get_data (G_OBJECT (row), "sign-in-warning"), sign_in);
  /* Only meetings the calendars were asked about and did not return; unreachable checks stay silent here. */
  GcalConferenceMeetings *meetings = g_hash_table_lookup (self->meetings, uuid);
  g_autofree char *warning = meetings ? gcal_conference_meetings_dup_missing_text (meetings) : NULL;
  set_warning_line (g_object_get_data (G_OBJECT (row), "leftover-warning"), warning);
  /* The visible lines, in the order shown. */
  g_autofree char *description = sign_in && warning ? g_strdup_printf ("%s\n%s", sign_in, warning) : g_strdup (sign_in ? sign_in : warning);
  gcal_conference_ui_set_warning_description (row, description);
}
static void
update_account_row (GcalConferenceSettings *self, GtkWidget *row, GcalConferenceConnection *connection)
{
  g_autofree char *used_with = dup_used_with (self, gcal_conference_connection_get_uuid (connection));
  const char *email = gcal_conference_connection_get_email (connection);
  g_autofree char *subtitle = email && *email ? g_strdup_printf (_ ("%s · %s"), email, used_with) : g_strdup (used_with);
  adw_action_row_set_subtitle (ADW_ACTION_ROW (row), subtitle);
  update_account_warnings (self, row, connection);
}
static void
on_account_row_activated (AdwActionRow *row, GcalConferenceSettings *self)
{
  const char *uuid = g_object_get_data (G_OBJECT (row), "connection-uuid");
  for (guint i = 0; self->manager && self->connections && i < g_list_model_get_n_items (self->connections); i++)
    {
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (self->connections, i);
      if (g_strcmp0 (gcal_conference_connection_get_uuid (connection), uuid))
        continue;
      adw_preferences_dialog_push_subpage (ADW_PREFERENCES_DIALOG (self), ADW_NAVIGATION_PAGE (gcal_conference_account_page_new (self->manager, connection, g_hash_table_lookup (self->meetings, uuid))));
      return;
    }
}
/* One status model per Zoom identity, created when the identity first shows
 * up. Creating it checks each recorded meeting once; nothing is ever deleted. */
static void
pump_checks (GcalConferenceSettings *self)
{
  if (!self->check_queue)
    return;
  GcalConferenceMeetings *active = self->checking ? g_hash_table_lookup (self->meetings, self->checking) : NULL;
  if (active && gcal_conference_meetings_is_busy (active))
    return;
  g_clear_pointer (&self->checking, g_free);
  while (self->check_queue->len)
    {
      g_autofree char *uuid = g_ptr_array_steal_index (self->check_queue, 0);
      GcalConferenceMeetings *next = g_hash_table_lookup (self->meetings, uuid);
      if (!next)
        continue;
      /* check_all emits "changed" while it starts, which pumps again: mark this identity active first. */
      self->checking = g_steal_pointer (&uuid);
      gcal_conference_meetings_check_all (next);
      if (self->checking && gcal_conference_meetings_is_busy (next))
        return;
      g_clear_pointer (&self->checking, g_free);
    }
}
static void
update_all_account_warnings (GcalConferenceSettings *self)
{
  for (guint i = 0; self->manager && self->connections && i < self->account_list_rows->len && i < g_list_model_get_n_items (self->connections); i++)
    {
      GtkWidget *row = g_ptr_array_index (self->account_list_rows, i);
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (self->connections, i);
      if (!g_strcmp0 (gcal_conference_connection_get_uuid (connection), g_object_get_data (G_OBJECT (row), "connection-uuid")))
        update_account_warnings (self, row, connection);
    }
}
/* A check finished or started: only the accounts' warning lines can change. */
static void
on_meetings_changed (GcalConferenceSettings *self)
{
  pump_checks (self);
  update_all_account_warnings (self);
}
static void
update_meetings_models (GcalConferenceSettings *self)
{
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init (&iter, self->meetings);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      gboolean found = FALSE;
      for (guint i = 0; self->connections && !found && i < g_list_model_get_n_items (self->connections); i++)
        {
          g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (self->connections, i);
          found = !g_strcmp0 (gcal_conference_connection_get_uuid (connection), key);
        }
      if (!found)
        {
          gcal_conference_meetings_cancel (GCAL_CONFERENCE_MEETINGS (value));
          g_hash_table_iter_remove (&iter);
        }
    }
  for (guint i = 0; self->manager && self->connections && i < g_list_model_get_n_items (self->connections); i++)
    {
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (self->connections, i);
      const char *uuid = gcal_conference_connection_get_uuid (connection);
      if (g_strcmp0 (gcal_conference_connection_get_provider (connection), "zoom") || g_hash_table_contains (self->meetings, uuid))
        continue;
      GcalConferenceMeetings *meetings = gcal_conference_meetings_new (self->manager, uuid);
      g_hash_table_insert (self->meetings, g_strdup (uuid), meetings);
      g_signal_connect_object (meetings, "changed", G_CALLBACK (on_meetings_changed), self, G_CONNECT_SWAPPED);
      g_ptr_array_add (self->check_queue, g_strdup (uuid));
    }
  pump_checks (self);
}
static gboolean
provider_has_identity (GcalConferenceSettings *self,
                       const char             *provider_id)
{
  if (!self->connections)
    return FALSE;

  for (guint i = 0; i < g_list_model_get_n_items (self->connections); i++)
    {
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (self->connections, i);
      if (g_strcmp0 (gcal_conference_connection_get_provider (connection), provider_id) == 0)
        return TRUE;
    }

  return FALSE;
}
static char *
connect_row_subtitle (GcalConferenceSettings *self,
                      const char             *provider_id,
                      GcalConferenceProvider *provider,
                      gboolean                enabled,
                      gboolean                hosting)
{
  if (provider && GCAL_IS_CONFERENCE_CALENDAR_SERVICE (provider))
    return g_strdup (hosting ? _ ("Uses the selected calendar’s Google or Microsoft sign-in from Online Accounts.")
                             : _ ("Workstation sign-in is available. Meeting creation is awaiting verification."));

  /* Signing in again on the same service row adds another account, so say so
   * once the first identity exists. */
  if (enabled && hosting && provider_has_identity (self, provider_id))
    return g_strdup_printf (_ ("Connect another %s account"),
                            gcal_conference_ui_provider_name (provider_id));

  return g_strdup (enabled
                     ? (hosting ? _ ("Connect a verified conference identity")
                                : _ ("Sign-in is available. Meeting creation is not available yet."))
                     : (g_str_equal (CONFERENCE_AUTH_MODE, "local")
                          ? _ ("Local sign-in for this service is not available yet.")
                          : _ ("This service is not enabled in this build of Calendar.")));
}
static void
update_connect_rows (GcalConferenceSettings *self)
{
  if (!self->manager || !self->service_rows)
    return;

  for (guint i = 0; i < self->service_rows->len; i++)
    {
      GtkWidget *row = g_ptr_array_index (self->service_rows, i);
      const char *provider_id = g_object_get_data (G_OBJECT (row), "provider-id");

      if (!provider_id)
        continue;

      GcalConferenceProvider *provider = gcal_conference_manager_get_provider (self->manager, provider_id);
      g_autofree char *subtitle = connect_row_subtitle (self,
                                                        provider_id,
                                                        provider,
                                                        gcal_conference_manager_can_connect (self->manager, provider_id),
                                                        provider && (gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_CREATE));
      adw_action_row_set_subtitle (ADW_ACTION_ROW (row), subtitle);
    }
}
static void
rebuild_your_accounts (GcalConferenceSettings *self)
{
  gcal_conference_ui_clear_rows (self->accounts_group, self->account_list_rows);
  for (guint i = 0; self->manager && self->connections && i < g_list_model_get_n_items (self->connections); i++)
    {
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (self->connections, i);
      GtkWidget *row = adw_action_row_new ();
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), gcal_conference_ui_provider_name (gcal_conference_connection_get_provider (connection)));
      adw_action_row_set_subtitle_lines (ADW_ACTION_ROW (row), 0);
      adw_action_row_add_prefix (ADW_ACTION_ROW (row), gtk_image_new_from_icon_name ("camera-video-symbolic"));
      GtkWidget *title_box = find_title_box (row);
      GtkWidget *sign_in = add_warning_line (row, title_box);
      GtkWidget *leftover = add_warning_line (row, title_box);
      g_object_set_data (G_OBJECT (row), "sign-in-warning", sign_in);
      g_object_set_data (G_OBJECT (row), "leftover-warning", leftover);
      adw_action_row_add_suffix (ADW_ACTION_ROW (row), gtk_image_new_from_icon_name ("go-next-symbolic"));
      gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
      set_identity_data (row, connection);
      g_signal_connect_object (row, "activated", G_CALLBACK (on_account_row_activated), self, 0);
      update_account_row (self, row, connection);
      gcal_conference_ui_add_row (self->accounts_group, self->account_list_rows, row);
    }
  gtk_widget_set_visible (GTK_WIDGET (self->accounts_group), self->account_list_rows->len > 0);
}
/* Your Accounts is rebuilt only when the set of identities changes; otherwise each
 * row's text is updated in place. */
static void
refresh_your_accounts (GcalConferenceSettings *self)
{
  update_connect_rows (self);
  update_meetings_models (self);
  guint n = self->manager && self->connections ? g_list_model_get_n_items (self->connections) : 0;
  gboolean same = n == self->account_list_rows->len;
  for (guint i = 0; same && i < n; i++)
    {
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (self->connections, i);
      same = !g_strcmp0 (gcal_conference_connection_get_uuid (connection), g_object_get_data (g_ptr_array_index (self->account_list_rows, i), "connection-uuid"));
    }
  if (!same)
    {
      rebuild_your_accounts (self);
      return;
    }
  for (guint i = 0; i < n; i++)
    {
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (self->connections, i);
      update_account_row (self, g_ptr_array_index (self->account_list_rows, i), connection);
    }
}
static gboolean
refresh_connections_idle (gpointer data)
{
  GcalConferenceSettings *self = data;
  self->refresh_source = 0;
  refresh_your_accounts (self);
  refresh_pending (self);
  return G_SOURCE_REMOVE;
}
static void
on_connections_changed (GcalConferenceSettings *self)
{
  /* Store writes can happen inside a switch's notify handler. Rebuilding its
   * parent immediately destroys the switch while GTK still updates it. */
  if (!self->refresh_source)
    self->refresh_source = g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, refresh_connections_idle, g_object_ref (self), g_object_unref);
}
static void
on_calendars_changed (GcalConferenceSettings *self)
{
  refresh_your_accounts (self);
}
static void
on_closed (GcalConferenceSettings *self)
{
  g_clear_handle_id (&self->refresh_source, g_source_remove);
  if (self->cancellable)
    g_cancellable_cancel (self->cancellable);
}
static void
gcal_conference_settings_dispose (GObject *object)
{
  GcalConferenceSettings *self = GCAL_CONFERENCE_SETTINGS (object);
  g_clear_handle_id (&self->refresh_source, g_source_remove);
  if (self->cancellable)
    g_cancellable_cancel (self->cancellable);
  if (self->manager)
    g_signal_handlers_disconnect_by_func (gcal_conference_manager_get_pending_operations (self->manager), on_pending_state_changed, self);
  if (self->watched_operations)
    for (guint i = 0; i < self->watched_operations->len; i++)
      g_signal_handlers_disconnect_by_func (g_ptr_array_index (self->watched_operations, i), on_pending_state_changed, self);
  g_clear_pointer (&self->watched_operations, g_ptr_array_unref);
  g_clear_pointer (&self->pending_rows, g_ptr_array_unref);
  g_clear_pointer (&self->account_list_rows, g_ptr_array_unref);
  if (self->manager)
    g_signal_handlers_disconnect_by_func (gcal_conference_manager_get_store (self->manager), on_connections_changed, self);
  if (self->calendars)
    g_signal_handlers_disconnect_by_func (self->calendars, on_calendars_changed, self);
  if (self->meetings)
    {
      GHashTableIter iter;
      gpointer meetings;
      g_hash_table_iter_init (&iter, self->meetings);
      while (g_hash_table_iter_next (&iter, NULL, &meetings))
        gcal_conference_meetings_cancel (meetings);
    }
  g_clear_pointer (&self->meetings, g_hash_table_unref);
  g_clear_pointer (&self->check_queue, g_ptr_array_unref);
  g_clear_pointer (&self->checking, g_free);
  g_clear_object (&self->connections);
  g_clear_object (&self->calendars);
  g_clear_object (&self->manager);
  g_clear_object (&self->cancellable);
  g_clear_pointer (&self->service_rows, g_ptr_array_unref);
  gtk_widget_dispose_template (GTK_WIDGET (self), GCAL_TYPE_CONFERENCE_SETTINGS);
  G_OBJECT_CLASS (gcal_conference_settings_parent_class)->dispose (object);
}
static void
gcal_conference_settings_class_init (GcalConferenceSettingsClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  object_class->dispose = gcal_conference_settings_dispose;
  gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/calendar/ui/gui/gcal-conference-settings.ui");
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSettings, status_group);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSettings, connect_group);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSettings, accounts_group);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSettings, attention_group);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSettings, status_row);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSettings, signin_group);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSettings, signin_row);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSettings, signin_cancel);
}
static void
gcal_conference_settings_init (GcalConferenceSettings *self)
{
  self->pending_rows = g_ptr_array_new_with_free_func (g_object_unref);
  self->account_list_rows = g_ptr_array_new_with_free_func (g_object_unref);
  self->watched_operations = g_ptr_array_new_with_free_func (g_object_unref);
  self->service_rows = g_ptr_array_new_with_free_func (g_object_unref);
  self->check_queue = g_ptr_array_new_with_free_func (g_free);
  self->meetings = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  gtk_widget_init_template (GTK_WIDGET (self));
  g_signal_connect_swapped (self->signin_cancel, "clicked", G_CALLBACK (on_signin_cancel), self);
  g_signal_connect (self, "closed", G_CALLBACK (on_closed), NULL);
}
GtkWidget *
gcal_conference_settings_new (GcalConferenceManager *manager)
{
  GcalConferenceSettings *self = g_object_new (GCAL_TYPE_CONFERENCE_SETTINGS, NULL);
  if (!manager)
    {
      show_unavailable (self, _ ("Conference Settings Unavailable"), _ ("Secure local settings could not be opened. Ordinary calendar events remain available."));
      set_busy (self, FALSE);
      return GTK_WIDGET (self);
    }
  self->manager = g_object_ref (manager);
  self->connections = gcal_conference_store_list_all_connections (gcal_conference_manager_get_store (manager), NULL);
  if (!self->connections)
    {
      show_unavailable (self, _ ("Conference Settings Unavailable"), _ ("Connection identities could not be loaded. Close Settings and try again."));
      g_clear_object (&self->manager);
      set_busy (self, FALSE);
      return GTK_WIDGET (self);
    }
  GtkBoolFilter *writable = gtk_bool_filter_new (gtk_property_expression_new (GCAL_TYPE_CALENDAR, NULL, "read-only"));
  gtk_bool_filter_set_invert (writable, TRUE);
  GtkFilterListModel *calendars = gtk_filter_list_model_new (g_object_ref (gcal_conference_manager_get_calendars (manager)), GTK_FILTER (writable));
  gtk_filter_list_model_set_watch_items (calendars, TRUE);
  self->calendars = G_LIST_MODEL (calendars);
  g_signal_connect_object (gcal_conference_manager_get_store (manager), "changed", G_CALLBACK (on_connections_changed), self, G_CONNECT_SWAPPED);
  g_signal_connect_object (self->calendars, "items-changed", G_CALLBACK (on_calendars_changed), self, G_CONNECT_SWAPPED);
  const char *id;
  for (guint i = 0; (id = gcal_conference_ui_provider_id (i)); i++)
    {
      gboolean enabled = gcal_conference_manager_can_connect (manager, id);
      GtkWidget *row = adw_action_row_new ();
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), gcal_conference_ui_provider_name (id));
      GcalConferenceProvider *provider = gcal_conference_manager_get_provider (manager, id);
      gboolean hosting = provider && (gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_CREATE);
      g_autofree char *subtitle = connect_row_subtitle (self, id, provider, enabled, hosting);
      adw_action_row_set_subtitle (ADW_ACTION_ROW (row), subtitle);
      adw_action_row_set_subtitle_lines (ADW_ACTION_ROW (row), 0);
      GtkWidget *icon = gtk_image_new_from_icon_name ("camera-video-symbolic");
      adw_action_row_add_prefix (ADW_ACTION_ROW (row), icon);
      gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), enabled);
      if (enabled)
        {
          g_object_set_data_full (G_OBJECT (row), "provider-id", g_strdup (id), g_free);
          g_signal_connect_object (row, "activated", G_CALLBACK (on_connect_row_activated), self, 0);
        }
      else
        {
          GtkWidget *tag = gtk_label_new (_ ("Not available yet"));
          gtk_widget_add_css_class (tag, "dim-label");
          gtk_widget_set_valign (tag, GTK_ALIGN_CENTER);
          adw_action_row_add_suffix (ADW_ACTION_ROW (row), tag);
        }
      gcal_conference_ui_add_row (self->connect_group, self->service_rows, row);
    }
  g_signal_connect_object (gcal_conference_manager_get_pending_operations (manager), "items-changed", G_CALLBACK (on_pending_state_changed), self, G_CONNECT_SWAPPED);
  refresh_your_accounts (self);
  rebuild_pending (self);
  set_busy (self, FALSE);
  return GTK_WIDGET (self);
}
