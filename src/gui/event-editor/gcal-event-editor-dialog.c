/* gcal-ediat-dialog.c
 *
 * Copyright (C) 2015 Erick Pérez Castellanos <erickpc@gnome.org>
 *
 * gnome-calendar is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * gnome-calendar is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program.  If not, see <http://www.gnu.org/licenses/>.
 */
#include "config.h"

#define G_LOG_DOMAIN "GcalEventEditorDialog"

#include "gcal-attendee-details-page.h"
#include "gcal-attendees-section.h"
#include "gcal-application-lifetime.h"
#include "gcal-calendar-combo-row.h"
#include "gcal-context.h"
#include "gcal-conference-manager.h"
#include "gcal-conference-section.h"
#include "gcal-debug.h"
#include "gcal-event-attendee.h"
#include "gcal-event-organizer.h"
#include "gcal-event-save.h"
#include "gcal-event-editor-dialog.h"
#include "gcal-event-editor-section.h"
#include "gcal-event.h"
#include "gcal-notes-section.h"
#include "gcal-reminders-section.h"
#include "gcal-schedule-section.h"
#include "gcal-summary-section.h"
#include "gcal-utils.h"
#include "gcal-window.h"

#include <adwaita.h>
#include <glib/gi18n.h>
#include <gtk/gtk.h>
#include <libecal/libecal.h>

/**
 * SECTION:gcal-event-editor-dialog
 * @short_description: Event editor dialog
 * @title:GcalEventEditorDialog
 * @image:gcal-event-editor-dialog.png
 *
 * #GcalEventEditorDialog is the event editor dialog of GNOME Calendar. It
 * allows the user to change the various aspects of the events, as
 * well as managing alarms.
 */

struct _GcalEventEditorDialog
{
  AdwDialog               parent;

  GcalCalendarComboRow     *calendar_combo_row;
  GtkWidget                *cancel_button;
  GtkWidget                *delete_group;
  GtkWidget                *done_button;
  GcalEventEditorSection   *summary_section;
  GcalScheduleSection      *schedule_section;
  GcalEventEditorSection   *attendees_section;
  GcalConferenceSection *conference_section;
  GtkWidget *editor_page;
  AdwBanner *save_banner;
  char *save_banner_detail; /* shown by the banner's Details button, or NULL */
  GcalManager *calendar_manager;
  GcalConferenceManager *conference_manager;
  GCancellable *save_cancellable;
  guint64 generation;
  gboolean loading;
  gboolean invitation_modified;
  GcalCalendar *invitation_verified_calendar;
  guint64 invitation_target_generation, invitation_verified_generation;
  GtkWidget                *nav_view;
  GtkWidget                *main_page;
  GtkWidget                *attendee_details_page;

  GcalEvent          *event;
  GcalEvent          *edited_event;

  GListStore         *read_only_calendar_model;
  GListModel         *attendees_model;

  /* flags */
  gboolean          event_is_new;
  gboolean          writable;
  gboolean          saving;
  /* A confirmed save that cannot be retried from the current editor state. */
  gboolean          save_locked;
};

G_DEFINE_TYPE (GcalEventEditorDialog, gcal_event_editor_dialog, ADW_TYPE_DIALOG)

enum
{
  PROP_0,
  PROP_EVENT,
  PROP_WRITABLE,
  N_PROPS
};

enum
{
  REMOVE_EVENT,
  VALIDATION_REQUESTED,
  NUM_SIGNALS,
};

static guint signals[NUM_SIGNALS] = { 0, };
static GParamSpec* properties[N_PROPS] = { NULL, };

static void          on_ask_recurrence_response_save_cb          (GcalEvent          *event,
                                                                  GcalRecurrenceModType mod_type,
                                                                  gpointer              user_data);


/*
 * Auxiliary methods
 */

static void set_saving (GcalEventEditorDialog *self, gboolean saving);

static gboolean
valid_event_interval (GcalEvent *event)
{
  if (!event) return FALSE;
  GDateTime *start = gcal_event_get_date_start (event), *end = gcal_event_get_date_end (event);
  return start && end && g_date_time_compare (end, start) > 0;
}

static void
validate (GcalEventEditorDialog *self)
{
  const char *event_name;

  event_name = self->edited_event ? gcal_event_get_summary (self->edited_event) : NULL;

  gtk_widget_action_set_enabled (GTK_WIDGET (self), "event-editor.save", self->edited_event && !self->saving &&
    !self->save_locked &&
    (!self->writable || gcal_util_is_valid_event_name (event_name)));
}

static void
set_writable (GcalEventEditorDialog *self,
              gboolean               writable)
{
  if (self->writable == writable)
    return;

  gtk_button_set_label (GTK_BUTTON (self->done_button), writable ? _("_Save") : _("_Done"));

  self->writable = writable;

  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_WRITABLE]);
}

static void
set_saving (GcalEventEditorDialog *self, gboolean saving)
{
  self->saving = saving;
  if (saving) adw_dialog_set_focus (ADW_DIALOG (self), self->done_button);
  if (self->editor_page) gtk_widget_set_sensitive (self->editor_page, !saving);
  if (self->conference_section) gcal_conference_section_set_busy (self->conference_section, saving);
  gtk_button_set_label (GTK_BUTTON (self->done_button), saving ? _("Saving…") : self->writable ? _("_Save") : _("_Done"));
  validate (self);
}

/* #64: a save that did not happen, or did not finish as asked, must say so
 * where the user is looking. Section messages sit far down a scrolled page;
 * the banner under the header bar is always in view. @not_saved says that
 * nothing was saved: the banner then leads with "Not saved", unless
 * @message says so itself (#66). A revealed banner is also announced (#66),
 * so a screen reader hears the refusal it would otherwise never reach. */
static void
show_save_banner (GcalEventEditorDialog *self, const char *message, const char *detail, gboolean not_saved)
{
  g_autofree char *title = NULL;
  if (message && not_saved)
    {
      /* Translators: shown above an event editor when its event was not saved; %s says why. */
      title = g_strdup_printf (_("Not saved: %s"), message);
    }
  else if (message)
    {
      title = g_strdup (message);
    }
  if (title)
    adw_banner_set_title (self->save_banner, title);
  /* Only a message with a detail gets the Details button. */
  g_free (self->save_banner_detail);
  self->save_banner_detail = g_strdup (detail);
  adw_banner_set_button_label (self->save_banner, detail ? _("Details") : NULL);
  adw_banner_set_revealed (self->save_banner, message != NULL);
  if (title)
    gtk_accessible_announce (GTK_ACCESSIBLE (self->save_banner), title, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH);
}

/* The conference group keeps its sentence next to the service it is about. */
static void
show_save_message (GcalEventEditorDialog *self, const char *message, gboolean not_saved)
{
  gcal_conference_section_show_message (self->conference_section, message);
  show_save_banner (self, message, NULL, not_saved);
}

/* A long explanation: the banner carries the one-line @summary and a Details
 * button for @detail; the conference group keeps both sentences together. */
static void
show_save_message_detailed (GcalEventEditorDialog *self, const char *summary, const char *detail, gboolean not_saved)
{
  g_autofree char *full = g_strdup_printf ("%s %s", summary, detail);

  gcal_conference_section_show_message (self->conference_section, full);
  show_save_banner (self, summary, detail, not_saved);
}

static void
on_save_banner_details_clicked_cb (GcalEventEditorDialog *self)
{
  AdwDialog *dialog;

  if (!self->save_banner_detail)
    return;

  dialog = adw_alert_dialog_new (_("Save Details"), self->save_banner_detail);
  adw_alert_dialog_add_response (ADW_ALERT_DIALOG (dialog), "close", _("_Close"));
  adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "close");
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "close");
  adw_dialog_present (dialog, GTK_WIDGET (self));
}

static void
set_event (GcalEventEditorDialog *self,
           GcalEvent             *event,
           gboolean               new_event)
{

  g_autoptr (GdkPaintable) paintable = NULL;
  GcalCalendar *calendar;

  GCAL_ENTRY;
  self->generation++;
  self->save_locked = FALSE;
  self->loading = TRUE;
  self->invitation_modified = FALSE;
  self->invitation_target_generation++;
  g_clear_object (&self->invitation_verified_calendar);
  if (self->save_cancellable) g_cancellable_cancel (self->save_cancellable);
  g_clear_object (&self->save_cancellable);
  set_saving (self, FALSE);
  adw_banner_set_revealed (self->save_banner, FALSE);

  if (self->nav_view && self->main_page)
    adw_navigation_view_pop_to_page (ADW_NAVIGATION_VIEW (self->nav_view),
                                     ADW_NAVIGATION_PAGE (self->main_page));

  self->attendees_model = NULL;
  if (self->attendee_details_page)
    gcal_attendee_details_page_set_attendees (GCAL_ATTENDEE_DETAILS_PAGE (self->attendee_details_page), NULL);

  g_clear_pointer (&self->edited_event, g_object_unref);

  g_set_object (&self->event, event);

  if (!event)
    {
      gcal_conference_section_load_event (self->conference_section, self->conference_manager, NULL, FALSE, FALSE);
      self->loading = FALSE;
      GCAL_RETURN ();
    }

  self->edited_event = gcal_event_new_from_event (self->event);

  calendar = gcal_event_get_calendar (self->edited_event);

  /* dialog's title */
  if (new_event)
    adw_navigation_page_set_title (ADW_NAVIGATION_PAGE (self->main_page), _("New Event"));
  else if (gcal_calendar_is_read_only (calendar))
    adw_navigation_page_set_title (ADW_NAVIGATION_PAGE (self->main_page), _("Event Details"));
  else
    adw_navigation_page_set_title (ADW_NAVIGATION_PAGE (self->main_page), _("Edit Event"));

  g_list_store_remove_all (self->read_only_calendar_model);
  if (gcal_calendar_is_read_only (calendar))
    g_list_store_append (self->read_only_calendar_model, calendar);

  gcal_calendar_combo_row_set_calendar (self->calendar_combo_row, calendar);

  set_writable (self, !gcal_calendar_is_read_only (calendar));
  gboolean has_participants = gcal_event_get_organizer (self->edited_event) != NULL;
  gtk_widget_set_visible (GTK_WIDGET (self->attendees_section), self->writable || has_participants);

  gtk_widget_set_visible (self->cancel_button, self->writable);

  self->event_is_new = new_event;
  gtk_widget_set_visible (self->delete_group, !new_event && self->writable);

  /* fill attendees list */
  self->attendees_model = gcal_event_get_attendees (self->edited_event);

  gcal_conference_section_load_event (self->conference_section, self->conference_manager, self->edited_event, new_event, self->writable);
  self->loading = FALSE;
  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_EVENT]);

  GCAL_EXIT;
}

static void
clear_and_hide_dialog (GcalEventEditorDialog *self)
{
  set_event (self, NULL, FALSE);
  adw_dialog_close (ADW_DIALOG (self));
}

static char *
calendar_account_name (GcalCalendar *calendar, gpointer data)
{
  return gcal_conference_manager_dup_account_name (data, calendar);
}

static void
set_up_context (GcalEventEditorDialog *self)
{
  g_autoptr (GtkFlattenListModel) flatten_model = NULL;
  g_autoptr (GListModel) writable_calendars = NULL;
  g_autoptr (GListStore) all_calendars = NULL;
  GcalContext *context;
  GcalManager *manager;

  GCAL_ENTRY;

  g_assert (GCAL_IS_EVENT_EDITOR_DIALOG (self));

  context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);
  manager = gcal_context_get_manager (context);
  self->calendar_manager = g_object_ref (manager);
  GcalConferenceManager *conference_manager = gcal_context_get_conference_manager (context);
  self->conference_manager = conference_manager ? g_object_ref (conference_manager) : NULL;
  if (conference_manager)
    gcal_calendar_combo_row_set_account_name_func (self->calendar_combo_row, calendar_account_name,
                                                  g_object_ref (conference_manager), g_object_unref);
  writable_calendars = gcal_util_create_writable_calendars_model (manager);

  self->read_only_calendar_model = g_list_store_new (GCAL_TYPE_CALENDAR);

  all_calendars = g_list_store_new (G_TYPE_LIST_MODEL);
  g_list_store_append (all_calendars, self->read_only_calendar_model);
  g_list_store_append (all_calendars, writable_calendars);

  flatten_model = gtk_flatten_list_model_new (G_LIST_MODEL (g_steal_pointer (&all_calendars)));

  adw_combo_row_set_model (ADW_COMBO_ROW (self->calendar_combo_row), G_LIST_MODEL (flatten_model));

  GCAL_EXIT;
}

typedef struct
{
  GWeakRef editor;
  guint64 generation;
  GcalManager *calendar_manager;
  GcalConferenceManager *conference_manager;
  GcalEvent *original, *edited;
  GcalCalendar *target;
  GcalConferenceChoice *choice;
  GCancellable *cancellable;
  GcalRecurrenceModType mod;
  gboolean is_new;
  /* Only the series' room can send this save's invitations, and it does so
   * only for All Future Events (#65): checked once the scope is chosen. */
  gboolean series_delivery;
  /* A plain save's split left its new series in UTC (#47). */
  gboolean future_left_in_utc;
  GApplication *application;
} EditorSave;

static void
editor_save_free (EditorSave *save)
{
  g_weak_ref_clear (&save->editor);
  g_clear_object (&save->calendar_manager); g_clear_object (&save->conference_manager);
  g_clear_object (&save->original); g_clear_object (&save->edited); g_clear_object (&save->target);
  g_clear_object (&save->cancellable); g_clear_pointer (&save->choice, gcal_conference_choice_free);
  if (save->application) gcal_application_operation_release (save->application);
  g_free (save);
}
static GcalEventEditorDialog *
editor_save_get_current (EditorSave *save)
{
  GcalEventEditorDialog *self = g_weak_ref_get (&save->editor);
  if (self && (self->generation != save->generation || !self->edited_event)) g_clear_object (&self);
  return self;
}
/* Nothing was saved. @stated says @message already says so ("… was not
 * saved"), so the banner shows it without its own "Not saved" (#66). */
static void
editor_save_failed (EditorSave *save, const char *message, gboolean stated)
{
  g_autoptr (GcalEventEditorDialog) self = editor_save_get_current (save);
  if (self)
    {
      set_saving (self, FALSE);
      show_save_message (self, message, !stated);
    }
  editor_save_free (save);
}
/* As editor_save_failed(), with a one-line @summary in the banner and the rest
 * of the explanation, @detail, behind its Details button. */
static void
editor_save_failed_detailed (EditorSave *save, const char *summary, const char *detail)
{
  g_autoptr (GcalEventEditorDialog) self = editor_save_get_current (save);
  if (self)
    {
      set_saving (self, FALSE);
      show_save_message_detailed (self, summary, detail, TRUE);
    }
  editor_save_free (save);
}
/* Keep the Calendar window alive across the dialog's close. A floating
 * editor can have its own root, so follow its transient parent first. */
static GtkWindow *
editor_calendar_window (GcalEventEditorDialog *self, GApplication *application)
{
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  for (GtkWindow *window = GTK_IS_WINDOW (root) ? GTK_WINDOW (root) : NULL;
       window;
       window = gtk_window_get_transient_for (window))
    if (GCAL_IS_WINDOW (window))
      return g_object_ref (window);

  if (GTK_IS_APPLICATION (application))
    for (GList *item = gtk_application_get_windows (GTK_APPLICATION (application)); item; item = item->next)
      if (GCAL_IS_WINDOW (item->data))
        return g_object_ref (item->data);

  return NULL;
}
static void
editor_save_completed (EditorSave *save, GcalConferenceOperation *operation, gboolean confirmed)
{
  g_autoptr (GcalEventEditorDialog) self = editor_save_get_current (save);
  if (!self) { editor_save_free (save); return; }
  if (confirmed)
    {
      if (save->is_new) gcal_manager_set_default_calendar (save->calendar_manager, save->target);
      if (!operation || operation->state == GCAL_CONFERENCE_OPERATION_DONE || operation->state == GCAL_CONFERENCE_OPERATION_COMMITTED)
        {
          gboolean warn_utc = !operation && save->future_left_in_utc;
          const char *warning_summary = _("The series was split, but its future meetings are in UTC.");
          const char *warning_detail = _("They will move by an hour at the next clock change. Open the first of them and set its time zone.");
          g_autofree char *warning = g_strdup_printf ("%s %s", warning_summary, warning_detail);
          g_autoptr (GtkWindow) window = warn_utc ? editor_calendar_window (self, save->application) : NULL;
          if (warn_utc && !window)
            self->save_locked = TRUE;
          set_saving (self, FALSE);
          if (warn_utc && !window)
            {
              /* A confirmed split cannot be saved again from the old event. */
              gtk_widget_set_sensitive (self->editor_page, FALSE);
              gtk_widget_action_set_enabled (GTK_WIDGET (self), "event-editor.save", FALSE);
              show_save_message_detailed (self, warning_summary, warning_detail, FALSE);
            }
          else
            {
              clear_and_hide_dialog (self);
              if (window) gcal_window_show_toast (window, warning);
            }
        }
      else
        {
          /* The calendar has already saved: reload the confirmed snapshot and
           * server UID before allowing any further edit. Never retry as create. */
          g_autoptr (ECalComponent) component = e_cal_component_new_from_string (operation->desired_ics);
          if (component && operation->saved_event_uid) e_cal_component_set_uid (component, operation->saved_event_uid);
          g_autoptr (GcalEvent) saved = component ? gcal_event_new (save->target, component, NULL) : NULL;
          if (saved) set_event (self, saved, FALSE);
          else
            {
              self->save_locked = TRUE;
              set_saving (self, FALSE);
              gtk_widget_set_sensitive (self->editor_page, FALSE);
              gtk_widget_action_set_enabled (GTK_WIDGET (self), "event-editor.save", FALSE);
            }
          if (operation->rezone_pending)
            show_save_message_detailed (self, _("The series was split, but its future meetings may show at the wrong time."),
                                        _("Restore their time zone in Settings."), FALSE);
          else
            show_save_message (self, _("The event was saved. Conference cleanup needs attention in Settings."), FALSE);
        }
    }
  else
    {
      set_saving (self, FALSE);
      show_save_message (self,
        _("The save could not be confirmed. Your changes are still here. Open connection settings to resolve the pending operation."), FALSE);
    }
  editor_save_free (save);
}
static void
on_saved (GObject *source, GAsyncResult *result, gpointer data)
{
  EditorSave *save = data;
  g_autoptr (GError) error = NULL;
  gboolean committed = FALSE;
  g_autoptr (GcalConferenceOperation) operation = gcal_event_save_finish (result, &committed, &error);
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    { editor_save_free (save); return; }
  if (!error)
    {
      save->future_left_in_utc = gcal_event_save_left_future_in_utc (result);
      editor_save_completed (save, operation, committed);
      return;
    }
  gboolean recurring = gcal_event_has_recurrence (save->edited) ||
    e_cal_util_component_is_instance (e_cal_component_get_icalcomponent (gcal_event_get_component (save->edited)));
  /* A confirmed refusal whose check is known (#59): a fixed sentence, never
   * the provider's text. Any other refusal keeps the generic message. */
  const char *refused = gcal_conference_refusal_get_message (gcal_conference_result_get_refusal (result, error));
  /* The offline sentences say which change "was not saved" (#66). */
  if (g_error_matches (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE))
    editor_save_failed (save, error->message, TRUE);
  else if (g_error_matches (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_SERIES) ||
           g_error_matches (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_NO_CONFERENCING))
    editor_save_failed (save, error->message, FALSE);
  /* Since #77 a one-off event's save can be refused as changed elsewhere too. */
  else if (g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT))
    editor_save_failed (save, recurring
                        ? _("This repeating event was changed elsewhere. Close it and open it again to see the changes. Your changes are still here.")
                        : _("This event was changed elsewhere. Close it and open it again to see the changes. Your changes are still here."), FALSE);
  else if (!save->conference_manager)
    {
      if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))
        editor_save_failed (save, _ ("Moving recurring events between calendars is not supported yet. Keep this event in its current calendar."), FALSE);
      else
        editor_save_completed (save, NULL, FALSE);
    }
  else if (g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED) && save->original &&
           gcal_event_get_calendar (save->original) != save->target && recurring)
    editor_save_failed (save, _ ("Moving recurring events between calendars is not supported yet. Keep this event in its current calendar."), FALSE);
  else if (refused)
    editor_save_failed (save, refused, FALSE);
  else if (g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED))
    editor_save_failed (save, _("Sign in to this conference connection in Settings, then save again."), FALSE);
  else
    editor_save_failed (save, _("The event could not be saved. Check the calendar account and conference connection. Your changes are still here."), TRUE);
}
/* Neither the calendar nor the chosen conference service can send the
 * guests this change, whatever its scope. */
static const char *
no_invitation_route_message (void)
{
  return _("This calendar cannot send meeting invitations. Choose an account with server scheduling or a supported calendar conferencing service.");
}
/* The shared save decides the recurring scope against the stored series and
 * settles SEQUENCE; see gcal-event-save.h. */
static void
editor_save_dispatch (EditorSave *save)
{
  g_autoptr (GcalEventEditorDialog) self = editor_save_get_current (save);
  if (!self || g_cancellable_is_cancelled (save->cancellable)) { editor_save_free (save); return; }
  /* The manager saves All Future Events of a series with a room through its
   * calendar service: a split inserts the future half, the first meeting
   * updates the whole series. This Event and All Events of a meeting are
   * calendar-only writes, which this calendar cannot send (#65), so the
   * refusal says what can (#66). All Future Events is not the same change:
   * from this meeting it also changes every later one, and only from the
   * first meeting does it cover the whole series. */
  if (save->series_delivery && save->mod != GCAL_RECURRENCE_MOD_THIS_AND_FUTURE)
    {
      editor_save_failed_detailed (save, save->mod == GCAL_RECURRENCE_MOD_THIS_ONLY
        ? _("Guests can’t be sent a change to this meeting alone.")
        : _("Guests can be sent a change to the whole series only from its first meeting."),
        save->mod == GCAL_RECURRENCE_MOD_THIS_ONLY
        ? _("To change this meeting and the ones after it, save again and choose All Future Events. Your changes are still here.")
        : _("Open the first meeting and save with All Future Events. Your changes are still here."));
      return;
    }
  gcal_event_save_async (save->calendar_manager, save->conference_manager, save->original, save->edited,
    save->target, save->choice, save->mod, save->cancellable, on_saved, save);
}
static void
on_ask_recurrence_response_save_cb (GcalEvent *event, GcalRecurrenceModType mod, gpointer data)
{
  EditorSave *save = data;
  g_autoptr (GcalEventEditorDialog) self = editor_save_get_current (save);
  if (!self) { editor_save_free (save); return; }
  if (mod == GCAL_RECURRENCE_MOD_NONE)
    { set_saving (self, FALSE); editor_save_free (save); return; }
  save->mod = mod;
  editor_save_dispatch (save);
}
static void
editor_save_ask_recurrence (EditorSave *save)
{
  g_autoptr (GcalEventEditorDialog) self = editor_save_get_current (save);
  if (!self) { editor_save_free (save); return; }
  if (save->original && gcal_event_has_recurrence (save->original) && gcal_event_has_recurrence (save->edited))
    gcal_util_ask_recurrence_modification_type (GTK_WIDGET (self), save->edited, FALSE,
      on_ask_recurrence_response_save_cb, save);
  else
    {
      gboolean original_series = save->original && gcal_event_has_recurrence (save->original);
      gboolean edited_series = gcal_event_has_recurrence (save->edited);
      gboolean original_instance = save->original && e_cal_util_component_is_instance (
        e_cal_component_get_icalcomponent (gcal_event_get_component (save->original)));
      gboolean edited_instance = e_cal_util_component_is_instance (
        e_cal_component_get_icalcomponent (gcal_event_get_component (save->edited)));
      if (original_instance && !edited_instance)
        {
          /* The schedule widget clears RID along with recurrence. Preserve the
           * original occurrence identity instead of accidentally writing a master. */
          ECalComponentRange *rid = e_cal_component_get_recurid (gcal_event_get_component (save->original));
          e_cal_component_set_recurid (gcal_event_get_component (save->edited), rid);
          e_cal_component_abort_sequence (gcal_event_get_component (save->edited));
          e_cal_component_range_free (rid);
          g_autoptr (GcalEvent) occurrence = gcal_event_new (gcal_event_get_calendar (save->edited),
            gcal_event_get_component (save->edited), NULL);
          g_set_object (&save->edited, occurrence);
        }
      /* A new master and an explicit recurrence conversion of a master act on
       * the whole event. An occurrence retains its UID/RID and local scope. */
      if (!original_instance && !edited_instance &&
          ((!save->original && edited_series) || (save->original && original_series != edited_series)))
        save->mod = GCAL_RECURRENCE_MOD_ALL;
      editor_save_dispatch (save);
    }
}
static void
on_replace_confirmation (GObject *source, GAsyncResult *result, gpointer data)
{
  EditorSave *save = data;
  const char *response = adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);
  g_autoptr (GcalEventEditorDialog) self = editor_save_get_current (save);
  if (!self) { editor_save_free (save); return; }
  if (g_strcmp0 (response, "replace"))
    { set_saving (self, FALSE); editor_save_free (save); return; }
  save->choice->replace_external = TRUE;
  editor_save_ask_recurrence (save);
}
static gboolean save_event (GcalEventEditorDialog *self, GcalCalendar *calendar);

typedef struct
{
  GWeakRef editor;
  GcalCalendar *calendar;
  guint64 generation, target_generation;
  gboolean participants_changed;
} InvitationPreparation;

static void
on_invitation_identity (GObject *source, GAsyncResult *result, gpointer data)
{
  InvitationPreparation *request = data;
  g_autoptr (GError) error = NULL;
  g_autofree char *email = NULL;
  gboolean success = e_client_get_backend_property_finish (E_CLIENT (source), result, &email, &error);
  g_autoptr (GcalEventEditorDialog) self = g_weak_ref_get (&request->editor);
  if (self && self->generation == request->generation)
    {
      set_saving (self, FALSE);
      if (self->invitation_target_generation != request->target_generation ||
          gcal_calendar_combo_row_get_calendar (self->calendar_combo_row) != request->calendar)
        show_save_message (self, _("The calendar changed. Review the participants before saving again."), TRUE);
      else if (!success || !email || !*email)
        show_save_message (self, _("The calendar’s organizer identity could not be verified. No invitation was sent."), TRUE);
      else
        {
          GcalEventOrganizer *organizer = self->event ? gcal_event_get_organizer (self->event) : NULL;
          gboolean existing_invitation = !self->event_is_new && self->event &&
            e_cal_component_has_attendees (gcal_event_get_component (self->event));
          gboolean apply_participants = request->participants_changed ||
            (!existing_invitation && self->invitation_modified);
          if (existing_invitation && (!organizer ||
              !e_cal_util_email_addresses_equal (email, gcal_event_organizer_get_uri (organizer)) ||
              (gcal_event_organizer_get_sent_by (organizer) && *gcal_event_organizer_get_sent_by (organizer))))
            show_save_message (self, _("Only the original organizer can update meeting invitations. Your changes are still here."), TRUE);
          else
            {
              /* Clear any draft ORGANIZER stamped by an earlier failed save on a
               * different calendar when the original event had no organizer. */
              if (apply_participants && !existing_invitation && self->invitation_modified && !organizer)
                gcal_event_clear_organizer (self->edited_event);
              if (apply_participants &&
                  !gcal_attendees_section_apply (GCAL_ATTENDEES_SECTION (self->attendees_section), email, &error))
                show_save_message (self, error->message, TRUE);
              else
                {
                  if (apply_participants) self->invitation_modified = TRUE;
                  g_set_object (&self->invitation_verified_calendar, request->calendar);
                  self->invitation_verified_generation = request->target_generation;
                  if (save_event (self, gcal_event_get_calendar (self->edited_event)))
                    clear_and_hide_dialog (self);
                }
            }
        }
    }
  g_weak_ref_clear (&request->editor);
  g_object_unref (request->calendar);
  g_free (request);
}

/* Whether the meeting @self edits belongs to a series whose own room sends
 * invitations through its calendar service. That route depends on the scope
 * the save is given: see editor_save_dispatch (#65). */
static gboolean
series_room_delivers_invitations (GcalEventEditorDialog *self)
{
  if (!self->conference_manager || !self->event ||
      !e_cal_util_component_is_instance (e_cal_component_get_icalcomponent (gcal_event_get_component (self->event))))
    return FALSE;
  g_autoptr (GcalConferenceChoice) choice = gcal_conference_section_dup_choice (self->conference_section);
  if (choice->kind != GCAL_CONFERENCE_CHOICE_KEEP)
    return FALSE;
  g_autoptr (GcalConferenceResource) own = gcal_conference_manager_dup_owned (self->conference_manager, self->event);
  if (own)
    return FALSE;
  g_autoptr (GcalConferenceResource) series = gcal_conference_manager_dup_series_owned (self->conference_manager, self->event);
  return series && (series->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT);
}

static gboolean
conference_delivers_invitations (GcalEventEditorDialog *self)
{
  if (!self->conference_manager)
    return FALSE;
  g_autoptr (GcalConferenceChoice) choice = gcal_conference_section_dup_choice (self->conference_section);
  if (choice->kind == GCAL_CONFERENCE_CHOICE_CONNECTION)
    {
      GListModel *connections = gcal_conference_section_get_connections (self->conference_section);
      for (guint i = 0; connections && i < g_list_model_get_n_items (connections); i++)
        {
          g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (connections, i);
          if (g_strcmp0 (gcal_conference_connection_get_uuid (connection), choice->connection_uuid) == 0)
            {
              GcalConferenceProvider *provider = gcal_conference_manager_get_provider (self->conference_manager, gcal_conference_connection_get_provider (connection));
              return provider && (gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT);
            }
        }
    }
  if (choice->kind == GCAL_CONFERENCE_CHOICE_KEEP && self->event)
    {
      g_autoptr (GcalConferenceResource) resource = gcal_conference_manager_dup_owned (self->conference_manager, self->event);
      return resource && (resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT);
    }
  return FALSE;
}

static gboolean
save_event (GcalEventEditorDialog *self, GcalCalendar *calendar)
{
  GcalCalendar *selected = gcal_calendar_combo_row_get_calendar (self->calendar_combo_row);
  g_autoptr (GError) error = NULL;
  if (self->saving || self->save_locked) return FALSE;
  if (!valid_event_interval (self->edited_event))
    {
      show_save_message (self, _("The event end must be after its start. Review the start and end times before saving."), TRUE);
      validate (self);
      return FALSE;
    }
  g_autoptr (GcalConferenceChoice) choice = gcal_conference_section_dup_choice (self->conference_section);
  gboolean participants_changed = gcal_attendees_section_has_changes (GCAL_ATTENDEES_SECTION (self->attendees_section));
  gboolean unchanged_meeting = !self->event_is_new && selected == calendar &&
    choice->kind == GCAL_CONFERENCE_CHOICE_KEEP &&
    gcal_event_schedule_equal (self->event, self->edited_event) &&
    gcal_event_strings_equal (self->event, self->edited_event);
  if (unchanged_meeting && !participants_changed && !self->invitation_modified &&
      gcal_event_alarms_equal (self->event, self->edited_event)) return TRUE;
  gboolean has_invitees = e_cal_component_has_attendees (gcal_event_get_component (self->edited_event)) ||
    (self->event && e_cal_component_has_attendees (gcal_event_get_component (self->event)));
  /* Alarm-only edits of received invitations remain local. Changes that can
   * send an invitation must verify the selected calendar's organizer route. */
  gboolean needs_identity = participants_changed || (has_invitees && !unchanged_meeting);
  gboolean identity_verified = self->invitation_verified_calendar == selected &&
    self->invitation_verified_generation == self->invitation_target_generation;
  ECalClient *client = selected ? gcal_calendar_get_client (selected) : NULL;
  /* Identity can be cached for this target, but its delivery route may change
   * when the chosen conference service or scheduling capability changes. */
  gboolean series_delivery = FALSE;
  if (selected && needs_identity &&
      (!client || (!e_cal_client_check_save_schedules (client) && !conference_delivers_invitations (self))))
    {
      /* A meeting of a series whose room sends invitations: whether this save
       * reaches it depends on the scope, asked below (#65). */
      series_delivery = client && series_room_delivers_invitations (self) && selected == gcal_event_get_calendar (self->event);
      if (!series_delivery)
        {
          show_save_message (self, no_invitation_route_message (), TRUE);
          return FALSE;
        }
    }
  if (selected && needs_identity && (!identity_verified || participants_changed))
    {
      InvitationPreparation *request = g_new0 (InvitationPreparation, 1);
      g_weak_ref_init (&request->editor, self);
      request->calendar = g_object_ref (selected);
      request->generation = self->generation;
      request->target_generation = self->invitation_target_generation;
      request->participants_changed = participants_changed;
      g_clear_object (&self->invitation_verified_calendar);
      g_clear_object (&self->save_cancellable);
      self->save_cancellable = g_cancellable_new ();
      /* #66: a retry takes the last refusal down while the identity is looked up. */
      show_save_message (self, NULL, FALSE);
      set_saving (self, TRUE);
      e_client_get_backend_property (E_CLIENT (client), E_CAL_BACKEND_PROPERTY_CAL_EMAIL_ADDRESS,
        self->save_cancellable, on_invitation_identity, request);
      return FALSE;
    }
  if (!selected || !gcal_conference_section_validate (self->conference_section, &error))
    {
      show_save_message (self, error ? error->message : _("Choose a calendar before saving this event."), TRUE);
      return FALSE;
    }
  EditorSave *save = g_new0 (EditorSave, 1);
  save->application = g_application_get_default ();
  if (save->application) gcal_application_operation_hold (save->application);
  g_weak_ref_init (&save->editor, self); save->generation = self->generation;
  save->calendar_manager = g_object_ref (self->calendar_manager);
  save->conference_manager = self->conference_manager ? g_object_ref (self->conference_manager) : NULL;
  save->is_new = self->event_is_new;
  save->series_delivery = series_delivery;
  save->original = self->event_is_new ? NULL : gcal_event_new_from_event (self->event);
  save->edited = gcal_event_new_from_event (self->edited_event); save->target = g_object_ref (selected);
  save->choice = g_steal_pointer (&choice); save->mod = GCAL_RECURRENCE_MOD_THIS_ONLY;
  g_clear_object (&self->save_cancellable); self->save_cancellable = g_cancellable_new ();
  save->cancellable = g_object_ref (self->save_cancellable);
  show_save_message (self, NULL, FALSE);
  set_saving (self, TRUE);
  if (gcal_conference_section_needs_external_confirmation (self->conference_section))
    {
      AdwDialog *dialog = adw_alert_dialog_new (_("Replace the Existing Conference Link?"),
        _("The new conference link will be added to this event. Your notes and the original meeting will be kept."));
      adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog), "cancel", _("_Cancel"), "replace", _("_Replace Link"), NULL);
      adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog), "replace", ADW_RESPONSE_DESTRUCTIVE);
      adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "cancel");
      adw_alert_dialog_choose (ADW_ALERT_DIALOG (dialog), GTK_WIDGET (self), save->cancellable, on_replace_confirmation, save);
    }
  else editor_save_ask_recurrence (save);
  return FALSE;
}


/*
 * Callbacks
 */

static void
on_event_editor_save_action_activated_cb (GtkWidget  *widget,
                                          const char *action_name,
                                          GVariant   *param)
{
  GcalEventEditorDialog *self = GCAL_EVENT_EDITOR_DIALOG (widget);
  if (self->saving || self->save_locked || !self->edited_event) return;
  if (self->writable)
    {
      /* Keyboard Save can run while a typed date/time still has focus. Commit
       * that entry before refreshing other schedule controls or taking a snapshot. */
      adw_dialog_set_focus (ADW_DIALOG (self), self->done_button);
      if (!gcal_schedule_section_commit (self->schedule_section))
        {
          show_save_banner (self, _("Enter a valid start and end, with the end after the start."), NULL, TRUE);
          validate (self);
          return;
        }
    }
  GcalCalendar *calendar = gcal_event_get_calendar (self->edited_event);

  if (gcal_calendar_is_read_only (calendar) || save_event (self, calendar))
    clear_and_hide_dialog (self);
}

static void
on_show_attendees_detail_page_action_activated_cb (GtkWidget  *widget,
                                                   const char *action_name,
                                                   GVariant   *param)
{
  GcalEventEditorDialog *self = GCAL_EVENT_EDITOR_DIALOG (widget);

  if (!self->attendees_model)
    return;

  gcal_attendee_details_page_set_attendees (GCAL_ATTENDEE_DETAILS_PAGE (self->attendee_details_page),
                                            self->attendees_model);

  gcal_attendee_details_page_set_type_filter (GCAL_ATTENDEE_DETAILS_PAGE (self->attendee_details_page),
                                              g_variant_get_uint32 (param));

  if (adw_navigation_view_get_visible_page (ADW_NAVIGATION_VIEW (self->nav_view)) != ADW_NAVIGATION_PAGE (self->attendee_details_page))
    adw_navigation_view_push (ADW_NAVIGATION_VIEW (self->nav_view),
                              ADW_NAVIGATION_PAGE (self->attendee_details_page));
}

static void
on_cancel_button_clicked_cb (GtkButton             *button,
                             GcalEventEditorDialog *self)
{
  GCAL_ENTRY;

  clear_and_hide_dialog (self);

  GCAL_EXIT;
}

static void
on_ask_recurrence_response_delete_cb (GcalEvent             *event,
                                      GcalRecurrenceModType  mod_type,
                                      gpointer               user_data)
{
  GcalEventEditorDialog *self = GCAL_EVENT_EDITOR_DIALOG (user_data);

  if (mod_type == GCAL_RECURRENCE_MOD_NONE)
    return;

  g_signal_emit (self, signals[REMOVE_EVENT], 0, event, mod_type);
  clear_and_hide_dialog (self);
}

static void
on_delete_row_activated_cb (AdwButtonRow          *button,
                            GcalEventEditorDialog *self)
{
  GcalRecurrenceModType mod = GCAL_RECURRENCE_MOD_THIS_ONLY;

  GCAL_ENTRY;

  if (gcal_event_has_recurrence (self->edited_event))
    {
      gcal_util_ask_recurrence_modification_type (GTK_WIDGET (self),
                                                  self->edited_event,
                                                  TRUE,
                                                  on_ask_recurrence_response_delete_cb,
                                                  self);
    }
  else
    {
      g_signal_emit (self, signals[REMOVE_EVENT], 0, self->edited_event, mod);
      clear_and_hide_dialog (self);
    }

  GCAL_EXIT;
}


static void
on_validation_requested_cb (GcalEventEditorDialog *self)
{
  validate (self);
}


/*
 * Gobject overrides
 */

static void
gcal_event_editor_dialog_finalize (GObject *object)
{
  GcalEventEditorDialog *self;

  GCAL_ENTRY;

  self = GCAL_EVENT_EDITOR_DIALOG (object);

  if (self->save_cancellable) g_cancellable_cancel (self->save_cancellable);
  g_clear_object (&self->save_cancellable);
  g_clear_object (&self->invitation_verified_calendar);
  g_clear_pointer (&self->save_banner_detail, g_free);
  g_clear_object (&self->calendar_manager);
  g_clear_object (&self->conference_manager);
  g_clear_object (&self->read_only_calendar_model);
  g_clear_object (&self->event);

  g_clear_pointer (&self->edited_event, g_object_unref);

  self->attendees_model = NULL; /* not owned */

  G_OBJECT_CLASS (gcal_event_editor_dialog_parent_class)->finalize (object);

  GCAL_EXIT;
}

static void
gcal_event_editor_dialog_get_property (GObject    *object,
                                       guint       prop_id,
                                       GValue     *value,
                                       GParamSpec *pspec)
{
  GcalEventEditorDialog *self = GCAL_EVENT_EDITOR_DIALOG (object);

  switch (prop_id)
    {
    case PROP_EVENT:
      g_value_set_object (value, gcal_event_editor_dialog_get_event (self));
      break;

    case PROP_WRITABLE:
      g_value_set_boolean (value, self->writable);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
gcal_event_editor_dialog_set_property (GObject      *object,
                                       guint         prop_id,
                                       const GValue *value,
                                       GParamSpec   *pspec)
{
  GcalEventEditorDialog *self = GCAL_EVENT_EDITOR_DIALOG (object);

  switch (prop_id)
    {
    case PROP_WRITABLE:
      set_writable (self, g_value_get_boolean (value));
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
gcal_event_editor_dialog_class_init (GcalEventEditorDialogClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  g_type_ensure (GCAL_TYPE_CALENDAR_COMBO_ROW);
  g_type_ensure (GCAL_TYPE_CONFERENCE_SECTION);
  g_type_ensure (GCAL_TYPE_NOTES_SECTION);
  g_type_ensure (GCAL_TYPE_REMINDERS_SECTION);
  g_type_ensure (GCAL_TYPE_SCHEDULE_SECTION);
  g_type_ensure (GCAL_TYPE_SUMMARY_SECTION);
  g_type_ensure (GCAL_TYPE_ATTENDEES_SECTION);
  g_type_ensure (GCAL_TYPE_ATTENDEE_DETAILS_PAGE);

  object_class->finalize = gcal_event_editor_dialog_finalize;
  object_class->get_property = gcal_event_editor_dialog_get_property;
  object_class->set_property = gcal_event_editor_dialog_set_property;

  signals[REMOVE_EVENT] = g_signal_new ("remove-event",
                                        GCAL_TYPE_EVENT_EDITOR_DIALOG,
                                        G_SIGNAL_RUN_FIRST,
                                        0, NULL, NULL, NULL,
                                        G_TYPE_NONE,
                                        2,
                                        GCAL_TYPE_EVENT,
                                        G_TYPE_INT);

  /**
   * GcalEventEditorDialog::validation-requested:
   *
   * Emitted when a [class@Gcal.EventEditorSection] requests to validate the event.
   */
  signals[VALIDATION_REQUESTED] =
      g_signal_new ("validation-requested",
                    GCAL_TYPE_EVENT_EDITOR_DIALOG,
                    G_SIGNAL_RUN_FIRST,
                    0, NULL, NULL, NULL,
                    G_TYPE_NONE,
                    0, NULL);

  /**
   * GcalEventEditorDialog::event:
   *
   * The #GcalEvent being edited.
   */
  properties[PROP_EVENT] = g_param_spec_object ("event",
                                                "event of the dialog",
                                                "The event being edited",
                                                GCAL_TYPE_EVENT,
                                                G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

  /**
   * GcalEventEditorDialog::writable:
   *
   * Whether the current event can be edited or not.
   */
  properties[PROP_WRITABLE] = g_param_spec_boolean ("writable",
                                                    "Whether the current event can be edited",
                                                    "Whether the current event can be edited or not",
                                                    FALSE,
                                                    G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, N_PROPS, properties);

  gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/calendar/ui/event-editor/gcal-event-editor-dialog.ui");

  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, calendar_combo_row);
  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, conference_section);
  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, editor_page);
  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, save_banner);
  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, cancel_button);
  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, delete_group);
  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, done_button);
  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, attendees_section);
  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, summary_section);
  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, schedule_section);
  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, nav_view);
  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, main_page);
  gtk_widget_class_bind_template_child (widget_class, GcalEventEditorDialog, attendee_details_page);

  /* callbacks */
  gtk_widget_class_bind_template_callback (widget_class, on_cancel_button_clicked_cb);
  gtk_widget_class_bind_template_callback (widget_class, on_save_banner_details_clicked_cb);
  gtk_widget_class_bind_template_callback (widget_class, on_delete_row_activated_cb);

  gtk_widget_class_install_action (widget_class, "event-editor.save", NULL, on_event_editor_save_action_activated_cb);
  gtk_widget_class_install_action (widget_class, "event-editor.show-attendees-detail-page", "u",
                                   on_show_attendees_detail_page_action_activated_cb);
}

static void
on_target_calendar_changed (GObject *object, GParamSpec *pspec, gpointer data)
{
  GcalEventEditorDialog *self = data;
  if (self->loading || !self->edited_event) return;
  self->invitation_target_generation++;
  g_clear_object (&self->invitation_verified_calendar);
  gcal_conference_section_set_target_calendar (self->conference_section, gcal_calendar_combo_row_get_calendar (self->calendar_combo_row));
}
static void
on_conference_changed (GcalConferenceSection *section, gpointer data) { validate (data); }
static void
on_conference_configure (GcalConferenceSection *section, const char *account, gpointer data)
{
  GcalEventEditorDialog *self = data;
  gtk_widget_activate_action (GTK_WIDGET (self), "win.conferencing", NULL);
}
static void
on_editor_closed (AdwDialog *dialog, gpointer data)
{
  GcalEventEditorDialog *self = GCAL_EVENT_EDITOR_DIALOG (dialog);
  if (self->edited_event)
    {
      set_event (self, NULL, FALSE);
    }
  else
    {
      if (self->nav_view && self->main_page)
        adw_navigation_view_pop_to_page (ADW_NAVIGATION_VIEW (self->nav_view),
                                         ADW_NAVIGATION_PAGE (self->main_page));
      self->attendees_model = NULL;
      if (self->attendee_details_page)
        gcal_attendee_details_page_set_attendees (GCAL_ATTENDEE_DETAILS_PAGE (self->attendee_details_page), NULL);
    }
}

static void
gcal_event_editor_dialog_init (GcalEventEditorDialog *self)
{
  gtk_widget_init_template (GTK_WIDGET (self));

  set_up_context (self);
  g_signal_connect_object (self->calendar_combo_row, "notify::calendar", G_CALLBACK (on_target_calendar_changed), self, 0);
  g_signal_connect_object (self->conference_section, "changed", G_CALLBACK (on_conference_changed), self, 0);
  g_signal_connect_object (self->conference_section, "configure-requested", G_CALLBACK (on_conference_configure), self, 0);
  g_signal_connect (self, "closed", G_CALLBACK (on_editor_closed), NULL);

  g_signal_connect_swapped (self, "validation-requested", G_CALLBACK (on_validation_requested_cb), self);
}

/**
 * gcal_event_editor_dialog_new:
 *
 * Creates a new #GcalEventEditorDialog
 *
 * Returns: (transfer full): a #GcalEventEditorDialog
 */
GtkWidget*
gcal_event_editor_dialog_new (void)
{
  return g_object_new (GCAL_TYPE_EVENT_EDITOR_DIALOG, NULL);
}

/**
 * gcal_event_editor_dialog_get_event:
 * @self: a #GcalEventEditorDialog
 *
 * Gets the event being edited.
 *
 * Returns: (nullable) (transfer none): the #GcalEvent being edited
 */
GcalEvent *
gcal_event_editor_dialog_get_event (GcalEventEditorDialog *self)
{
  g_assert (GCAL_IS_EVENT_EDITOR_DIALOG (self));

  return self->edited_event;
}

/**
 * gcal_event_editor_dialog_present_event: (set-property event)
 * @dialog: a #GcalDialog
 * @parent: a widget within the toplevel
 * @event: (nullable): a #GcalEvent
 * @new_event: whether to treat @event as a new event
 *
 * Updates @self to operate on @event and then presents itself.
 */
void
gcal_event_editor_dialog_present_event (GcalEventEditorDialog *self,
                                        GtkWidget             *parent,
                                        GcalEvent             *event,
                                        gboolean               new_event)
{
  g_return_if_fail (GCAL_IS_EVENT_EDITOR_DIALOG (self));

  set_event (self, event, new_event);

  adw_dialog_present (ADW_DIALOG (self), parent);

  validate (self);

  gtk_widget_grab_focus (GTK_WIDGET (self->summary_section));
}

gboolean
gcal_event_editor_dialog_is_saving (GcalEventEditorDialog *self)
{
  return self->saving;
}
