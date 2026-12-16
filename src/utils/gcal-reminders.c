/* gcal-reminders.c
 *
 * Event reminders as desktop notifications you can snooze from the notification itself, like
 * macOS Calendar (gnome-calendar-zoom). This replaces evolution-data-server's reminder daemon
 * (evolution-alarm-notify), whose reminders open a separate window.
 *
 * The reminders come from libecal's EReminderWatcher, which watches every enabled calendar,
 * keeps the snoozed and missed reminders across restarts, and says when one is due. Each due
 * reminder becomes one notification with:
 *
 *   Snooze 10 min   app.reminder-snooze ((sx) key, when)
 *   Join            app.reminder-join (s key) -- only with a meeting link
 *   Dismiss         app.reminder-dismiss (s key)
 *   (clicking it)   app.reminder-open (s key)
 *
 * "when" is an absolute time (Unix seconds), a number of seconds from now (below 10^9), or 0
 * for when the event starts, or -300 for five minutes before start. The extension turns the
 * Snooze button into a menu of times inside the notification and calls the same action.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "GcalReminders"

#include "gcal-reminders.h"

#include "config.h"
#include "gcal-application.h"
#include "gcal-calendar-write.h"
#include "gcal-conference-event.h"
#include "gcal-conference-series-split.h"
#include "gcal-context.h"
#include "gcal-reminder-utils.h"
#include "gcal-utils.h"

#include <glib/gi18n.h>
#include <libecal/libecal.h>

#define DEFAULT_SNOOZE_S (10 * 60)
#define ABSOLUTE_AFTER 1000000000

struct _GcalReminders
{
  GObject parent_instance;

  GApplication *application; /* not owned */
  EReminderWatcher *watcher;
  GSettings *settings; /* muted-notification-sources */
  GCancellable *cancellable;
  guint refresh_timer;
  guint missed_timer;
  gboolean weak_application;
  guint generation;
  GHashTable *revisions;
  GHashTable *shown; /* key -> EReminderData */
  GHashTable *checking; /* key -> ReminderCheck* (unowned) */
};

G_DEFINE_FINAL_TYPE (GcalReminders, gcal_reminders, G_TYPE_OBJECT)

/* --- describing a reminder --------------------------------------------------------------- */

/* A stable id for one reminder of one occurrence. */
static gchar *
reminder_key (const EReminderData *rd)
{
  ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (rd);
  ECalComponent *component = e_reminder_data_get_component (rd);
  g_autofree gchar *rid = component ? e_cal_component_get_recurid_as_string (component) : NULL;
  g_autofree gchar *raw = NULL;
  g_autofree gchar *sum = NULL;

  g_autoptr (GVariant) identity = g_variant_ref_sink (g_variant_new ("(ssssx)",
                                                                     e_reminder_data_get_source_uid (rd), component ? e_cal_component_get_uid (component) : "",
                                                                     rid ? rid : "", instance ? e_cal_component_alarm_instance_get_uid (instance) : "",
                                                                     instance ? (gint64) e_cal_component_alarm_instance_get_occur_start (instance) : 0));
  raw = g_variant_print (identity, TRUE);
  sum = g_compute_checksum_for_string (G_CHECKSUM_SHA1, raw, -1);
  return g_strdup_printf ("reminder-%.16s", sum);
}

static gchar *
format_clock (GDateTime *time)
{
  GApplication *app = g_application_get_default ();
  GcalContext *context = app && GCAL_IS_APPLICATION (app) ? gcal_application_get_context (GCAL_APPLICATION (app)) : NULL;

  if (context && gcal_context_get_time_format (context) == GCAL_TIME_FORMAT_24H)
    return g_date_time_format (time, "%R");
  return g_date_time_format (time, "%-l:%M %p");
}

/* "In 10 minutes · 3:00 – 3:30 PM" */
static gchar *
describe_when (const EReminderData *rd)
{
  ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (rd);
  g_autoptr (GDateTime) start = NULL;
  g_autoptr (GDateTime) end = NULL;
  g_autofree gchar *relative = NULL;
  g_autofree gchar *from = NULL;
  g_autofree gchar *to = NULL;
  gint64 now = g_get_real_time () / G_USEC_PER_SEC;
  gint64 diff;
  gint64 minutes;

  if (!instance)
    return g_strdup ("");

  start = gcal_reminder_datetime (e_cal_component_alarm_instance_get_occur_start (instance));
  end = gcal_reminder_datetime (e_cal_component_alarm_instance_get_occur_end (instance));
  diff = e_cal_component_alarm_instance_get_occur_start (instance) - now;
  minutes = diff >= 0 ? (diff + 30) / 60 : (diff - 30) / 60;

  if (minutes > 0)
    relative = g_strdup_printf (g_dngettext (NULL, "In %d minute", "In %d minutes", minutes), (gint) minutes);
  else if (minutes == 0)
    relative = g_strdup (_ ("Now"));
  else
    relative = g_strdup_printf (g_dngettext (NULL, "Started %d minute ago", "Started %d minutes ago", -minutes), (gint) -minutes);

  from = format_clock (start);
  to = format_clock (end);
  return g_strdup_printf ("%s · %s – %s", relative, from, to);
}

/* A Zoom/Meet/Teams link to join, from the location or the notes. */
static gchar *
find_meeting_url (ECalComponent *component)
{
  return gcal_conference_component_dup_join_uri (component);
}

/* --- notifications ----------------------------------------------------------------------- */

/* A calendar can be shown without its reminders turning into desktop
 * notifications. EDS has no per-source alarm switch, so the choice lives in
 * our own settings as a list of source UIDs. */
static gboolean
is_source_muted (GcalReminders *self,
                 const gchar   *source_uid)
{
  g_auto (GStrv) muted = NULL;

  if (!self->settings || !source_uid)
    return FALSE;

  muted = g_settings_get_strv (self->settings, "muted-notification-sources");
  return muted && g_strv_contains ((const gchar * const *) muted, source_uid);
}

static void
deliver_reminder (GcalReminders *self,
                  const EReminderData *rd)
{
  ECalComponent *component = e_reminder_data_get_component (rd);
  g_autoptr (GNotification) notification = NULL;
  ECalComponentText *summary = NULL;
  g_autofree gchar *key = reminder_key (rd);
  g_autofree gchar *when = describe_when (rd);
  g_autofree gchar *location = NULL;
  g_autofree gchar *url = NULL;
  g_autofree gchar *body = NULL;
  g_autoptr (GIcon) icon = g_themed_icon_new (APPLICATION_ID);
  const gchar *title = NULL;
  g_autofree gchar *owned_title = NULL;

  if (!component || !self->application)
    return;

  /* Both the trigger and the watcher-change paths deliver here, so one filter
   * keeps muted calendars silent in every case. */
  if (is_source_muted (self, e_reminder_data_get_source_uid (rd)))
    {
      g_debug ("Reminder for a muted calendar skipped");
      return;
    }

  summary = e_cal_component_dup_summary_for_locale (component, NULL);
  if (summary)
    title = e_cal_component_text_get_value (summary);
  if (!title || !*title)
    title = _ ("Untitled event");
  title = owned_title = g_strdup (title);
  g_clear_pointer (&summary, e_cal_component_text_free);

  url = find_meeting_url (component);
  location = e_cal_component_get_location (component);
  if (location)
    g_strstrip (location);
  if (location && *location && !g_str_has_prefix (location, "http"))
    body = g_strdup_printf ("%s\n%s", when, location);
  else
    body = g_steal_pointer (&when);

  notification = g_notification_new (title);
  g_notification_set_body (notification, body);
  g_notification_set_icon (notification, icon);
  g_notification_set_priority (notification, G_NOTIFICATION_PRIORITY_HIGH);
  g_notification_set_category (notification, "x-gnome.calendar.reminder");
  g_notification_set_default_action_and_target (notification, "app.reminder-open", "s", key);
  g_notification_add_button_with_target (notification, _ ("Snooze 10 min"), "app.reminder-snooze",
                                         "(sx)", key, (gint64) DEFAULT_SNOOZE_S);
  if (url)
    g_notification_add_button_with_target (notification, _ ("Join"), "app.reminder-join", "s", key);
  g_notification_add_button_with_target (notification, _ ("Dismiss"), "app.reminder-dismiss", "s", key);

  g_hash_table_replace (self->shown, g_strdup (key), e_reminder_data_copy (rd));
  g_application_send_notification (self->application, key, notification);
  g_debug ("Reminder delivered");
}

static void
forget (GcalReminders *self,
        const gchar *key)
{
  guint revision = GPOINTER_TO_UINT (g_hash_table_lookup (self->revisions, key));
  g_hash_table_replace (self->revisions, g_strdup (key), GUINT_TO_POINTER (revision + 1));
  if (self->application)
    g_application_withdraw_notification (self->application, key);
  g_hash_table_remove (self->shown, key);
}

/* The reminder behind @key: shown by this run, or from the watcher's saved lists (the app may
 * just have been started by a click on a notification from an earlier run). */
static EReminderData *
lookup (GcalReminders *self,
        const gchar *key)
{
  if (!self->application)
    return NULL;
  EReminderData *rd = g_hash_table_lookup (self->shown, key);
  GSList *lists[2], *l;
  EReminderData *found = NULL;

  if (rd)
    return e_reminder_data_copy (rd);

  lists[0] = e_reminder_watcher_dup_past (self->watcher);
  lists[1] = e_reminder_watcher_dup_snoozed (self->watcher);
  for (guint i = 0; i < 2; i++)
    for (l = lists[i]; l && !found; l = l->next)
      {
        g_autofree gchar *k = reminder_key (l->data);

        if (g_str_equal (k, key))
          found = e_reminder_data_copy (l->data);
      }
  g_slist_free_full (lists[0], e_reminder_data_free);
  g_slist_free_full (lists[1], e_reminder_data_free);

  return found;
}

static void
on_dismissed_cb (GObject *source,
                 GAsyncResult *result,
                 gpointer user_data)
{
  g_autoptr (GError) error = NULL;

  if (!e_reminder_watcher_dismiss_finish (E_REMINDER_WATCHER (source), result, &error) && error)
    g_warning ("Could not dismiss a reminder: %s", error->message);
}

static void
dismiss (GcalReminders *self,
         const gchar *key);

typedef enum
{
  REMINDER_SHOW,
  REMINDER_RECHECK
} ReminderAction;
typedef struct
{
  EReminderData *rd;
  ECalClient *client;
  ReminderAction action;
  gint64 when;
  guint generation;
  guint revision;
} ReminderCheck;

static void
reminder_check_free (ReminderCheck *check)
{
  e_reminder_data_free (check->rd);
  g_clear_object (&check->client);
  g_free (check);
}

static gchar *
reminder_rid (const EReminderData *rd)
{
  ECalComponent *component = e_reminder_data_get_component (rd);
  g_autofree gchar *rid = component ? e_cal_component_get_recurid_as_string (component) : NULL;
  ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (rd);
  return rid ? g_steal_pointer (&rid) : g_strdup (instance ? e_cal_component_alarm_instance_get_rid (instance) : NULL);
}

/* Snooze belongs to one calendar event occurrence, not one VALARM. In
 * particular, coincident meetings and the next recurring occurrence are separate. */
static gboolean
same_occurrence (const EReminderData *a,
                 const EReminderData *b)
{
  ECalComponent *ac = e_reminder_data_get_component (a);
  ECalComponent *bc = e_reminder_data_get_component (b);
  ECalComponentAlarmInstance *ai = e_reminder_data_get_instance (a);
  ECalComponentAlarmInstance *bi = e_reminder_data_get_instance (b);
  g_autofree gchar *arid = reminder_rid (a);
  g_autofree gchar *brid = reminder_rid (b);

  if (!ac || !bc || !ai || !bi || !e_cal_component_get_uid (ac) ||
      g_strcmp0 (e_reminder_data_get_source_uid (a), e_reminder_data_get_source_uid (b)) != 0 ||
      g_strcmp0 (e_cal_component_get_uid (ac), e_cal_component_get_uid (bc)) != 0)
    return FALSE;
  if (arid && *arid && brid && *brid)
    return g_str_equal (arid, brid);
  return e_cal_component_alarm_instance_get_occur_start (ai) ==
         e_cal_component_alarm_instance_get_occur_start (bi);
}

/* The watcher's snoozed list is persisted by EDS, so the event-wide snooze
 * survives Calendar restarts without introducing a second reminder database. */
static gint64
occurrence_snoozed_until (GcalReminders *self,
                          const EReminderData *rd)
{
  GSList *snoozed = e_reminder_watcher_dup_snoozed (self->watcher);
  gint64 until = 0;

  for (GSList *l = snoozed; l; l = l->next)
    if (same_occurrence (rd, l->data))
      until = MAX (until, e_cal_component_alarm_instance_get_time (e_reminder_data_get_instance (l->data)));
  g_slist_free_full (snoozed, e_reminder_data_free);
  return until;
}

static gboolean
occurrence_is_shown (GcalReminders *self,
                     const EReminderData *rd)
{
  GHashTableIter iter;
  gpointer value;

  g_hash_table_iter_init (&iter, self->shown);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    if (same_occurrence (rd, value))
      return TRUE;
  return FALSE;
}

static GHashTable *
collect_occurrence_reminders (GcalReminders *self,
                              const EReminderData *rd)
{
  g_autoptr (GHashTable) records = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, e_reminder_data_free);
  GSList *lists[] = { e_reminder_watcher_dup_past (self->watcher), e_reminder_watcher_dup_snoozed (self->watcher) };
  GHashTableIter iter;
  gpointer key, value;

  g_hash_table_insert (records, reminder_key (rd), e_reminder_data_copy (rd));
  g_hash_table_iter_init (&iter, self->shown);
  while (g_hash_table_iter_next (&iter, &key, &value))
    if (same_occurrence (rd, value))
      g_hash_table_replace (records, g_strdup (key), e_reminder_data_copy (value));
  for (guint i = 0; i < G_N_ELEMENTS (lists); i++)
    {
      for (GSList *l = lists[i]; l; l = l->next)
        if (same_occurrence (rd, l->data))
          g_hash_table_replace (records, reminder_key (l->data), e_reminder_data_copy (l->data));
      g_slist_free_full (lists[i], e_reminder_data_free);
    }
  return g_steal_pointer (&records);
}

static void
snooze_occurrence (GcalReminders *self,
                   const EReminderData *rd,
                   gint64 until)
{
  g_autoptr (GHashTable) records = collect_occurrence_reminders (self, rd);
  GHashTableIter iter;
  gpointer key, value;

  g_hash_table_iter_init (&iter, records);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      e_reminder_watcher_snooze (self->watcher, value, until);
      forget (self, key);
    }
}

static gboolean is_series_copy (const EReminderData *series, const EReminderData *copy);

/* A copy of a fixed-time series reminder stays in the watcher's past list:
 * dismissing it through EDS would write the override on CalDAV. When the user
 * dismisses the series' reminder, its copies are withdrawn here and recorded,
 * each with its trigger time, so a later or changed reminder still fires. */
static gchar *
copy_entry (const EReminderData *rd)
{
  ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (rd);
  g_autofree gchar *key = reminder_key (rd);
  return g_strdup_printf ("%s@%" G_GINT64_FORMAT, key, instance ? (gint64) e_cal_component_alarm_instance_get_time (instance) : 0);
}

static gboolean
copy_dismissed (GcalReminders *self, const EReminderData *rd)
{
  g_auto (GStrv) entries = self->settings ? g_settings_get_strv (self->settings, "dismissed-reminder-copies") : NULL;
  g_autofree gchar *entry = entries && *entries ? copy_entry (rd) : NULL;
  return entry && g_strv_contains ((const gchar * const *) entries, entry);
}

static void
dismiss_copies (GcalReminders *self, const EReminderData *series)
{
  g_autoptr (GHashTable) copies = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, e_reminder_data_free);
  GSList *lists[] = { e_reminder_watcher_dup_past (self->watcher), e_reminder_watcher_dup_snoozed (self->watcher) };
  GHashTableIter iter;
  gpointer key, value;

  /* A copy on screen is one still due, in the past list. A copy the user
   * snoozed on its own waits in the snoozed list, recorded with the time its
   * snooze fires, which is the time it comes back with. */
  for (guint i = 0; i < G_N_ELEMENTS (lists); i++)
    {
      for (GSList *l = lists[i]; l; l = l->next)
        if (is_series_copy (series, l->data))
          g_hash_table_replace (copies, reminder_key (l->data), e_reminder_data_copy (l->data));
      g_slist_free_full (lists[i], e_reminder_data_free);
    }
  if (!g_hash_table_size (copies))
    return;

  g_auto (GStrv) entries = self->settings ? g_settings_get_strv (self->settings, "dismissed-reminder-copies") : NULL;
  g_autoptr (GStrvBuilder) builder = g_strv_builder_new ();
  if (entries)
    g_strv_builder_addv (builder, (const gchar **) entries);
  g_hash_table_iter_init (&iter, copies);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      g_autofree gchar *entry = copy_entry (value);
      if (!entries || !g_strv_contains ((const gchar * const *) entries, entry))
        g_strv_builder_add (builder, entry);
      if (g_hash_table_contains (self->shown, key))
        forget (self, key);
    }
  g_auto (GStrv) updated = g_strv_builder_end (builder);
  if (self->settings)
    g_settings_set_strv (self->settings, "dismissed-reminder-copies", (const gchar * const *) updated);
}

/* An entry lasts while its copy is still a past or snoozed reminder of a
 * meeting not over; the paths that show reminders skip any other. */
static void
prune_dismissed_copies (GcalReminders *self)
{
  g_auto (GStrv) entries = self->settings ? g_settings_get_strv (self->settings, "dismissed-reminder-copies") : NULL;
  if (!entries || !*entries)
    return;
  g_autoptr (GHashTable) live = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  GSList *lists[] = { e_reminder_watcher_dup_past (self->watcher), e_reminder_watcher_dup_snoozed (self->watcher) };
  gint64 now = g_get_real_time () / G_USEC_PER_SEC;
  for (guint i = 0; i < G_N_ELEMENTS (lists); i++)
    {
      for (GSList *l = lists[i]; l; l = l->next)
        {
          ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (l->data);
          if (instance && e_cal_component_alarm_instance_get_occur_end (instance) > now)
            g_hash_table_add (live, copy_entry (l->data));
        }
      g_slist_free_full (lists[i], e_reminder_data_free);
    }
  g_autoptr (GStrvBuilder) builder = g_strv_builder_new ();
  guint kept = 0;
  for (guint i = 0; entries[i]; i++)
    if (g_hash_table_contains (live, entries[i]))
      {
        g_strv_builder_add (builder, entries[i]);
        kept++;
      }
  if (kept == g_strv_length (entries))
    return;
  g_auto (GStrv) updated = g_strv_builder_end (builder);
  g_settings_set_strv (self->settings, "dismissed-reminder-copies", (const gchar * const *) updated);
}

static void
dismiss (GcalReminders *self,
         const gchar *key)
{
  EReminderData *rd = lookup (self, key);

  if (rd)
    {
      g_autoptr (GHashTable) records = collect_occurrence_reminders (self, rd);
      GHashTableIter iter;
      gpointer record_key, value;

      g_hash_table_iter_init (&iter, records);
      while (g_hash_table_iter_next (&iter, &record_key, &value))
        {
          forget (self, record_key);
          dismiss_copies (self, value);
          e_reminder_watcher_dismiss (self->watcher, value, NULL, on_dismissed_cb, NULL);
        }
      e_reminder_data_free (rd);
    }
  else
    forget (self, key);
}

static gboolean
reminds (ICalComponent *event, const gchar *email)
{
  return i_cal_component_get_status (event) != I_CAL_STATUS_CANCELLED &&
         gcal_reminder_get_response (event, email) != I_CAL_PARTSTAT_DECLINED;
}

/* What a reminder check found: a series copy reminds only while the series'
 * own reminder is neither shown nor snoozed. */
enum
{
  REMINDER_BLOCKED,
  REMINDER_ALLOWED,
  REMINDER_SERIES_COPY,
};

/* Whether @copy, an override's reminder, is a copy of @series, the series'
 * own fixed-time reminder: the same definition, both ways. */
static gboolean
is_series_copy (const EReminderData *series, const EReminderData *copy)
{
  ECalComponent *series_component = e_reminder_data_get_component (series);
  ECalComponent *copy_component = e_reminder_data_get_component (copy);
  ECalComponentAlarmInstance *series_instance = e_reminder_data_get_instance (series);
  ECalComponentAlarmInstance *copy_instance = e_reminder_data_get_instance (copy);

  return series_component && copy_component && series_instance && copy_instance &&
         !e_cal_component_is_instance (series_component) && e_cal_component_is_instance (copy_component) &&
         !g_strcmp0 (e_reminder_data_get_source_uid (series), e_reminder_data_get_source_uid (copy)) &&
         !g_strcmp0 (e_cal_component_get_uid (series_component), e_cal_component_get_uid (copy_component)) &&
         gcal_conference_series_split_keeps_fixed_alarm (series_component, copy_component,
                                                         e_cal_component_alarm_instance_get_uid (copy_instance)) &&
         gcal_conference_series_split_keeps_fixed_alarm (copy_component, series_component,
                                                         e_cal_component_alarm_instance_get_uid (series_instance));
}

/* Whether the reminder @copy repeats is on screen or snoozed. Absent, it may
 * never have been shown (Calendar started after it, or its check failed), so
 * the copy is the one that reminds. */
static gboolean
series_reminder_present (GcalReminders *self, const EReminderData *copy)
{
  GSList *snoozed = e_reminder_watcher_dup_snoozed (self->watcher);
  gboolean present = FALSE;
  GHashTableIter iter;
  gpointer value;

  g_hash_table_iter_init (&iter, self->shown);
  while (!present && g_hash_table_iter_next (&iter, NULL, &value))
    present = is_series_copy (value, copy);
  for (GSList *l = snoozed; l && !present; l = l->next)
    present = is_series_copy (l->data, copy);
  g_slist_free_full (snoozed, e_reminder_data_free);
  return present;
}

/* EDS fires a fixed-time reminder once per stored object, so an override that
 * kept the series' copy of one reminds a second time at the same moment. Such
 * a copy is withdrawn here, never dismissed through EDS (on CalDAV that writes
 * the override), and only while the series' reminder is present; when in
 * doubt it stays, as a reminder may come twice but must never be lost. */
static gboolean
repeats_series_reminder (ECalClient *client, const EReminderData *rd, const gchar *email, GCancellable *cancellable)
{
  ECalComponent *component = e_reminder_data_get_component (rd);
  ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (rd);
  g_autoptr (ICalComponent) series = NULL;
  g_autoptr (ICalComponent) master = NULL;
  g_autoptr (ECalComponent) master_component = NULL;

  /* Only a fixed-time reminder needs the series: compared with its own
   * event, a reminder matches exactly when it is fixed-time. */
  if (!component || !instance || !e_cal_component_is_instance (component) ||
      !gcal_conference_series_split_keeps_fixed_alarm (component, component, e_cal_component_alarm_instance_get_uid (instance)))
    return FALSE;
  series = i_cal_component_clone (e_cal_component_get_icalcomponent (component));
  e_cal_util_component_remove_property_by_kind (series, I_CAL_RECURRENCEID_PROPERTY, TRUE);
  if (!gcal_reminder_lookup_current (client, series, &master, cancellable, NULL) ||
      e_cal_util_component_is_instance (master) || !reminds (master, email))
    return FALSE;
  master_component = e_cal_component_new_from_icalcomponent (g_steal_pointer (&master));
  return master_component &&
         gcal_conference_series_split_keeps_fixed_alarm (master_component, component,
                                                         e_cal_component_alarm_instance_get_uid (instance));
}

/* Whether the occurrence @rd reminds of has ended, as recheck_saved_cb() and
 * show_missed_cb() decide whether to show it again. */
static gboolean
occurrence_over (const EReminderData *rd)
{
  ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (rd);
  return !instance || e_cal_component_alarm_instance_get_occur_end (instance) <= g_get_real_time () / G_USEC_PER_SEC;
}

static void
check_reminder_thread (GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
  ReminderCheck *check = task_data;
  ECalComponent *component = e_reminder_data_get_component (check->rd);
  g_autoptr (ICalComponent) latest = NULL;
  g_autoptr (ICalComponent) requested = component ? i_cal_component_clone (e_cal_component_get_icalcomponent (component)) : NULL;
  g_autofree gchar *email = NULL;
  g_autoptr (GError) error = NULL;

  if (g_task_return_error_if_cancelled (task))
    return;

  email = gcal_reminder_dup_account_email (check->client);
  if (!requested)
    {
      g_task_return_int (task, 0);
      return;
    }
  if (!e_cal_util_component_is_instance (requested))
    {
      g_autofree gchar *rid = reminder_rid (check->rd);
      if (rid && *rid)
        {
          g_autoptr (ICalTime) occurrence = i_cal_time_new_from_string (rid);
          if (occurrence && !i_cal_time_is_null_time (occurrence))
            {
              i_cal_component_set_recurrenceid (requested, occurrence);
              g_autoptr (ICalProperty) start = i_cal_component_get_first_property (requested, I_CAL_DTSTART_PROPERTY);
              g_autoptr (ICalProperty) recur = i_cal_component_get_first_property (requested, I_CAL_RECURRENCEID_PROPERTY);
              g_autoptr (ICalParameter) tzid = start ? i_cal_property_get_first_parameter (start, I_CAL_TZID_PARAMETER) : NULL;
              if (tzid && recur && !i_cal_time_is_utc (occurrence) && !i_cal_time_is_date (occurrence))
                {
                  /* Parameters belong to one libical property. Reusing DTSTART's
                   * TZID here would make component cleanup free it twice. */
                  g_autoptr (ICalParameter) occurrence_zone = i_cal_parameter_clone (tzid);
                  i_cal_property_set_parameter (recur, occurrence_zone);
                }
            }
        }
    }
  gboolean asked_online = e_client_is_online (E_CLIENT (check->client));
  if (!gcal_reminder_lookup_current (check->client, requested, &latest, cancellable, &error))
    {
      /* Only a local calendar's miss proves the meeting is gone. A server
       * calendar answers OBJECT_NOT_FOUND from its cache when offline or after
       * a failed read, so until the occurrence ends such a miss keeps the
       * reminder due, as any failed lookup does: dismissing would lose it for
       * good. Once the occurrence is over nothing is left to remind of, and
       * EDS keeps a past reminder until it is dismissed: a miss while online
       * throughout drops it, or a meeting deleted on the server would be
       * fetched again on every refresh, forever. Offline, the miss costs
       * nothing and waits for the calendar to be online. */
      gboolean online = asked_online && e_client_is_online (E_CLIENT (check->client));
      if (g_error_matches (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND) &&
          (gcal_calendar_write_source_absence_is_authoritative (e_client_get_source (E_CLIENT (check->client))) ||
           (online && occurrence_over (check->rd))))
        g_task_return_int (task, REMINDER_BLOCKED);
      else
        g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  if (!reminds (latest, email))
    g_task_return_int (task, REMINDER_BLOCKED);
  else
    g_task_return_int (task, repeats_series_reminder (check->client, check->rd, email, cancellable) ? REMINDER_SERIES_COPY
                                                                                                    : REMINDER_ALLOWED);
}

static void
on_reminder_checked (GObject *source, GAsyncResult *result, gpointer user_data)
{
  GcalReminders *self = GCAL_REMINDERS (source);
  ReminderCheck *check = g_task_get_task_data (G_TASK (result));
  g_autofree gchar *key = reminder_key (check->rd);
  g_autoptr (GError) error = NULL;
  gint allowed = g_task_propagate_int (G_TASK (result), &error);

  if (self->checking && g_hash_table_lookup (self->checking, key) == check)
    g_hash_table_remove (self->checking, key);
  if (!self->application || error || check->generation != self->generation)
    return;
  if (check->revision != GPOINTER_TO_UINT (g_hash_table_lookup (self->revisions, key)))
    return;
  if (allowed == REMINDER_SERIES_COPY)
    {
      if (series_reminder_present (self, check->rd) || copy_dismissed (self, check->rd))
        {
          if (g_hash_table_contains (self->shown, key))
            forget (self, key);
          return;
        }
      allowed = REMINDER_ALLOWED;
    }
  if (allowed == REMINDER_BLOCKED)
    {
      forget (self, key);
      e_reminder_watcher_dismiss (self->watcher, check->rd, NULL, on_dismissed_cb, NULL);
    }
  else if (check->action == REMINDER_SHOW)
    {
      gint64 until = occurrence_snoozed_until (self, check->rd);
      if (until > g_get_real_time () / G_USEC_PER_SEC)
        {
          e_reminder_watcher_snooze (self->watcher, check->rd, until);
          forget (self, key);
          return;
        }
      if (occurrence_is_shown (self, check->rd))
        return;
      /* The asynchronous lookup may finish after a user dismissed or snoozed
       * the reminder in another process. Only a still-due reminder may appear. */
      GSList *past = e_reminder_watcher_dup_past (self->watcher);
      gboolean still_due = FALSE;
      for (GSList *l = past; l && !still_due; l = l->next)
        {
          g_autofree gchar *candidate = reminder_key (l->data);
          still_due = g_str_equal (key, candidate);
        }
      g_slist_free_full (past, e_reminder_data_free);
      if (still_due)
        deliver_reminder (self, check->rd);
      /* A copy whose check finished first is on screen: the series' reminder
       * now stands for both. */
      if (still_due && g_hash_table_contains (self->shown, key))
        {
          g_autoptr (GPtrArray) copies = g_ptr_array_new_with_free_func (g_free);
          GHashTableIter iter;
          gpointer shown_key, value;
          g_hash_table_iter_init (&iter, self->shown);
          while (g_hash_table_iter_next (&iter, &shown_key, &value))
            if (is_series_copy (check->rd, value))
              g_ptr_array_add (copies, g_strdup (shown_key));
          for (guint i = 0; i < copies->len; i++)
            forget (self, g_ptr_array_index (copies, i));
        }
    }
}

static void
queue_reminder_check (GcalReminders *self, const EReminderData *rd, ReminderAction action, gint64 when)
{
  g_autofree gchar *key = NULL;

  if (!self->application)
    return;
  key = reminder_key (rd);
  if (action == REMINDER_SHOW)
    {
      gint64 until = occurrence_snoozed_until (self, rd);
      if (until > g_get_real_time () / G_USEC_PER_SEC)
        {
          e_reminder_watcher_snooze (self->watcher, rd, until);
          forget (self, key);
          return;
        }
    }
  if (self->checking && g_hash_table_contains (self->checking, key))
    return;
  ECalClient *client = e_reminder_watcher_ref_opened_client (self->watcher, e_reminder_data_get_source_uid (rd));
  if (!client)
    return; /* Retry after the watcher has opened the account. */
  ReminderCheck *check = g_new0 (ReminderCheck, 1);
  check->rd = e_reminder_data_copy (rd);
  check->client = client;
  check->action = action;
  check->when = when;
  check->generation = self->generation;
  check->revision = GPOINTER_TO_UINT (g_hash_table_lookup (self->revisions, key));
  if (self->checking)
    g_hash_table_replace (self->checking, g_strdup (key), check);
  g_autoptr (GTask) task = g_task_new (self, self->cancellable, on_reminder_checked, NULL);
  g_task_set_task_data (task, check, (GDestroyNotify) reminder_check_free);
  g_task_run_in_thread (task, check_reminder_thread);
}

static void
show_reminder (GcalReminders *self, const EReminderData *rd)
{
  queue_reminder_check (self, rd, REMINDER_SHOW, 0);
}

static ICalTimezone *
reminder_default_ical_timezone (void)
{
  g_autoptr (GTimeZone) local = gcal_util_get_app_timezone_or_local ();
  ICalTimezone *zone = local ? gcal_timezone_to_icaltimezone (local) : NULL;
  return zone ?: i_cal_timezone_get_utc_timezone ();
}

static ICalTimezone *
component_property_timezone (ECalComponent    *component,
                             ICalPropertyKind  kind,
                             ICalTimezone     *fallback)
{
  ICalComponent *ical = component ? e_cal_component_get_icalcomponent (component) : NULL;
  g_autoptr (ICalProperty) prop = ical ? i_cal_component_get_first_property (ical, kind) : NULL;
  g_autoptr (ICalParameter) tzid_param = prop ? i_cal_property_get_first_parameter (prop, I_CAL_TZID_PARAMETER) : NULL;
  ICalTimezone *zone = NULL;

  if (tzid_param)
    {
      const gchar *tzid = i_cal_parameter_get_tzid (tzid_param);
      if (g_strcmp0 (tzid, "UTC") == 0)
        zone = i_cal_timezone_get_utc_timezone ();
      else
        {
          zone = i_cal_timezone_get_builtin_timezone (tzid);
          if (!zone)
            zone = i_cal_timezone_get_builtin_timezone_from_tzid (tzid);
        }
    }

  return zone ?: fallback;
}

static gboolean
reminder_matches_withdraw (const EReminderData   *rd,
                           const gchar           *rid,
                           ICalTime              *target_time,
                           gboolean               target_is_date,
                           gint64                 target_start,
                           ICalTimezone          *default_zone,
                           GcalRecurrenceModType  mod)
{
  ECalComponent *component = e_reminder_data_get_component (rd);
  ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (rd);
  g_autofree gchar *candidate_rid = reminder_rid (rd);
  g_autoptr (ICalTime) candidate_time = (candidate_rid && *candidate_rid) ? i_cal_time_new_from_string (candidate_rid) : NULL;
  gboolean candidate_valid = candidate_time && !i_cal_time_is_null_time (candidate_time);
  gboolean candidate_is_date = candidate_valid && i_cal_time_is_date (candidate_time);
  gint64 candidate_occur_start = instance ? (gint64) e_cal_component_alarm_instance_get_occur_start (instance) : 0;
  gint64 candidate_rid_start = 0;

  if (mod == GCAL_RECURRENCE_MOD_ALL)
    return TRUE;

  if (candidate_valid && !candidate_is_date)
    {
      ICalTimezone *zone = i_cal_time_is_utc (candidate_time)
                         ? i_cal_timezone_get_utc_timezone ()
                         : component_property_timezone (component,
                                                        e_cal_component_is_instance (component) ? I_CAL_RECURRENCEID_PROPERTY : I_CAL_DTSTART_PROPERTY,
                                                        default_zone);
      candidate_rid_start = (gint64) i_cal_time_as_timet_with_zone (candidate_time, zone);
    }

  if (mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE)
    {
      if (target_is_date && candidate_is_date)
        return i_cal_time_compare_date_only (candidate_time, target_time) >= 0;
      if (target_start > 0)
        {
          if (candidate_occur_start > 0)
            return candidate_occur_start >= target_start;
          if (candidate_rid_start > 0)
            return candidate_rid_start >= target_start;
        }
      return !rid || !*rid;
    }

  if ((!rid || !*rid) && target_start <= 0)
    return !candidate_rid || !*candidate_rid;
  if (target_is_date && candidate_is_date)
    return i_cal_time_compare_date_only (candidate_time, target_time) == 0;
  if (target_start > 0)
    {
      if (candidate_rid_start > 0)
        return candidate_rid_start == target_start;
      if (candidate_occur_start > 0)
        return candidate_occur_start == target_start;
    }
  return g_strcmp0 (rid, candidate_rid) == 0;
}

void
gcal_reminders_withdraw_event (GApplication          *application,
                               const gchar           *source_uid,
                               const gchar           *uid,
                               const gchar           *rid,
                               gint64                 occur_start,
                               GcalRecurrenceModType  mod)
{
  GcalReminders *self = application ? g_object_get_data (G_OBJECT (application), "gcal-reminders") : NULL;
  ICalTimezone *default_zone;
  g_autoptr (ICalTime) target_time = NULL;
  gboolean target_is_date = FALSE;
  gint64 target_start = occur_start;

  if (!self)
    return;
  self->generation++; /* Invalidate accepted snapshots fetched before this decline. */

  default_zone = reminder_default_ical_timezone ();
  if (rid && *rid)
    {
      target_time = i_cal_time_new_from_string (rid);
      if (target_time && !i_cal_time_is_null_time (target_time))
        {
          target_is_date = i_cal_time_is_date (target_time);
          if (target_start <= 0)
            {
              ICalTimezone *zone = target_is_date ? default_zone
                                 : i_cal_time_is_utc (target_time) ? i_cal_timezone_get_utc_timezone ()
                                 : default_zone;
              target_start = (gint64) i_cal_time_as_timet_with_zone (target_time, zone);
            }
        }
    }

  g_autoptr (GHashTable) records = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, e_reminder_data_free);
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init (&iter, self->shown);
  while (g_hash_table_iter_next (&iter, &key, &value))
    g_hash_table_replace (records, g_strdup (key), e_reminder_data_copy (value));
  GSList *lists[] = { e_reminder_watcher_dup_past (self->watcher), e_reminder_watcher_dup_snoozed (self->watcher) };
  for (guint i = 0; i < G_N_ELEMENTS (lists); i++)
    {
      for (GSList *l = lists[i]; l; l = l->next)
        g_hash_table_replace (records, reminder_key (l->data), e_reminder_data_copy (l->data));
      g_slist_free_full (lists[i], e_reminder_data_free);
    }
  g_hash_table_iter_init (&iter, records);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      EReminderData *rd = value;
      ECalComponent *component = e_reminder_data_get_component (rd);
      if (component && g_strcmp0 (source_uid, e_reminder_data_get_source_uid (rd)) == 0 &&
          g_strcmp0 (uid, e_cal_component_get_uid (component)) == 0 &&
          reminder_matches_withdraw (rd, rid, target_time, target_is_date, target_start, default_zone, mod))
        {
          forget (self, key);
          e_reminder_watcher_dismiss (self->watcher, rd, NULL, on_dismissed_cb, NULL);
        }
    }
}

/* --- actions ----------------------------------------------------------------------------- */

static void
on_snooze_action (GSimpleAction *action,
                  GVariant *parameter,
                  gpointer user_data)
{
  GcalReminders *self = user_data;
  gint64 now = g_get_real_time () / G_USEC_PER_SEC;
  const gchar *key;
  EReminderData *rd;
  gint64 when;

  g_variant_get (parameter, "(&sx)", &key, &when);

  rd = lookup (self, key);
  if (!rd)
    {
      forget (self, key);
      return;
    }

  if (when > 0 && when < ABSOLUTE_AFTER)
    when += now;
  if (when == 0 || when == -5 * 60)
    {
      ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (rd);

      when = instance ? e_cal_component_alarm_instance_get_occur_start (instance) + when : 0;
    }
  /* Do not silently replace a requested time by a different delay. */
  if (when <= now)
    {
      g_autoptr (GNotification) error = g_notification_new (_ ("Snooze time has passed"));
      g_notification_set_body (error, _ ("Choose a time in the future, such as 5 or 10 minutes from now."));
      g_application_send_notification (self->application, "calendar-snooze-error", error);
      e_reminder_data_free (rd);
      return;
    }

  g_debug ("Snoozing %s for %" G_GINT64_FORMAT " s", key, when - now);
  /* Saving a local snooze must not depend on a network lookup or the account
   * already being open. Revalidate eligibility in the background and on delivery. */
  snooze_occurrence (self, rd, when);
  queue_reminder_check (self, rd, REMINDER_RECHECK, 0);
  e_reminder_data_free (rd);
}

static void
on_dismiss_action (GSimpleAction *action,
                   GVariant *parameter,
                   gpointer user_data)
{
  dismiss (user_data, g_variant_get_string (parameter, NULL));
}

static void
on_join_action (GSimpleAction *action,
                GVariant *parameter,
                gpointer user_data)
{
  GcalReminders *self = user_data;
  const gchar *key = g_variant_get_string (parameter, NULL);
  EReminderData *rd = lookup (self, key);
  g_autofree gchar *url = NULL;

  if (rd && e_reminder_data_get_component (rd))
    url = find_meeting_url (e_reminder_data_get_component (rd));
  if (url)
    {
      g_autoptr (GtkUriLauncher) launcher = gtk_uri_launcher_new (url);
      gtk_uri_launcher_launch (launcher, NULL, NULL, NULL, NULL);
    }

  g_clear_pointer (&rd, e_reminder_data_free);
  dismiss (self, key);
}

static void
on_open_action (GSimpleAction *action,
                GVariant *parameter,
                gpointer user_data)
{
  GcalReminders *self = user_data;
  const gchar *key = g_variant_get_string (parameter, NULL);
  EReminderData *rd = lookup (self, key);
  ECalComponent *component = rd ? e_reminder_data_get_component (rd) : NULL;
  g_autofree gchar *uuid = NULL;

  /* The window may not exist yet when Calendar only runs for reminders. */
  g_application_activate (self->application);

  if (component)
    {
      g_autofree gchar *rid = reminder_rid (rd);

      uuid = rid && *rid ? g_strdup_printf ("%s:%s:%s", e_reminder_data_get_source_uid (rd), e_cal_component_get_uid (component), rid)
                         : g_strdup_printf ("%s:%s", e_reminder_data_get_source_uid (rd), e_cal_component_get_uid (component));
      g_action_group_activate_action (G_ACTION_GROUP (self->application), "open-event", g_variant_new_string (uuid));
    }

  g_clear_pointer (&rd, e_reminder_data_free);
  dismiss (self, key);
}

/* --- the watcher ------------------------------------------------------------------------- */

static void
on_triggered_cb (EReminderWatcher *watcher,
                 const GSList *reminders,
                 gboolean snoozed,
                 GcalReminders *self)
{
  for (const GSList *l = reminders; l; l = l->next)
    show_reminder (self, l->data);
}

static void recheck_saved (GcalReminders *self);

/* Dismissed or snoozed elsewhere: take the notification down. */
static void
on_changed_cb (EReminderWatcher *watcher,
               GcalReminders *self)
{
  g_autoptr (GHashTable) past = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GPtrArray) gone = g_ptr_array_new_with_free_func (g_free);
  GSList *list = e_reminder_watcher_dup_past (watcher);
  GHashTableIter iter;
  const gchar *key;

  for (GSList *l = list; l; l = l->next)
    g_hash_table_add (past, reminder_key (l->data));
  g_slist_free_full (list, e_reminder_data_free);

  g_hash_table_iter_init (&iter, self->shown);
  while (g_hash_table_iter_next (&iter, (gpointer *) &key, NULL))
    if (!g_hash_table_contains (past, key))
      g_ptr_array_add (gone, g_strdup (key));

  for (guint i = 0; i < gone->len; i++)
    forget (self, g_ptr_array_index (gone, i));
  prune_dismissed_copies (self);
  recheck_saved (self);
}

/* Muting a calendar takes down the notifications it already sent. Unmuted
 * calendars need no action: their next trigger or watcher change delivers. */
static void
on_muted_notification_sources_changed_cb (GSettings    *settings,
                                          const gchar  *key,
                                          GcalReminders *self)
{
  g_autoptr (GPtrArray) keys = g_ptr_array_new_with_free_func (g_free);
  g_auto (GStrv) muted = NULL;
  GHashTableIter iter;
  gpointer shown_key, value;

  if (!self->application || !self->settings)
    return;

  /* Read the list once: one lookup for the whole set of tracked reminders. */
  muted = g_settings_get_strv (self->settings, "muted-notification-sources");

  g_hash_table_iter_init (&iter, self->shown);
  while (g_hash_table_iter_next (&iter, &shown_key, &value))
    {
      const gchar *source_uid = e_reminder_data_get_source_uid (value);

      if (muted && source_uid &&
          g_strv_contains ((const gchar * const *) muted, source_uid))
        g_ptr_array_add (keys, g_strdup (shown_key));
    }

  for (guint i = 0; i < keys->len; i++)
    forget (self, g_ptr_array_index (keys, i));
}

/* Reminders that went off while Calendar wasn't running, for events not over yet. */
static gboolean
show_missed_cb (gpointer user_data)
{
  GcalReminders *self = user_data;
  self->missed_timer = 0;
  if (!self->application)
    return G_SOURCE_REMOVE;
  gint64 now = g_get_real_time () / G_USEC_PER_SEC;
  GSList *past = e_reminder_watcher_dup_past (self->watcher);

  for (GSList *l = past; l; l = l->next)
    {
      ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (l->data);

      if (instance && e_cal_component_alarm_instance_get_occur_end (instance) > now)
        show_reminder (self, l->data);
    }
  g_slist_free_full (past, e_reminder_data_free);

  return G_SOURCE_REMOVE;
}

static void
recheck_saved (GcalReminders *self)
{
  g_autoptr (GHashTable) seen = NULL;
  GSList *lists[2];
  gint64 now;
  GHashTableIter iter;
  gpointer key, value;

  if (!self->application)
    return;

  seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  lists[0] = e_reminder_watcher_dup_past (self->watcher);
  lists[1] = e_reminder_watcher_dup_snoozed (self->watcher);
  now = g_get_real_time () / G_USEC_PER_SEC;
  for (guint i = 0; i < G_N_ELEMENTS (lists); i++)
    {
      for (GSList *l = lists[i]; l; l = l->next)
        {
          ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (l->data);
          gchar *k = reminder_key (l->data);

          if (g_hash_table_add (seen, k))
            {
              if (i == 0 && instance && e_cal_component_alarm_instance_get_occur_end (instance) > now)
                queue_reminder_check (self, l->data, REMINDER_SHOW, 0);
              else
                queue_reminder_check (self, l->data, REMINDER_RECHECK, 0);
            }
        }
      g_slist_free_full (lists[i], e_reminder_data_free);
    }
  g_hash_table_iter_init (&iter, self->shown);
  while (g_hash_table_iter_next (&iter, &key, &value))
    if (!g_hash_table_contains (seen, key))
      queue_reminder_check (self, value, REMINDER_RECHECK, 0);
}

static gboolean
recheck_saved_cb (gpointer user_data)
{
  GcalReminders *self = user_data;
  if (!self->application)
    {
      self->refresh_timer = 0;
      return G_SOURCE_REMOVE;
    }
  recheck_saved (self);
  return G_SOURCE_CONTINUE;
}

static void
gcal_reminders_finalize (GObject *object)
{
  GcalReminders *self = GCAL_REMINDERS (object);

  if (self->weak_application)
    gcal_reminders_stop (self);
  if (self->cancellable)
    g_cancellable_cancel (self->cancellable);
  if (self->refresh_timer)
    g_source_remove (self->refresh_timer);
  g_clear_object (&self->cancellable);
  g_clear_object (&self->watcher);
  g_clear_object (&self->settings);
  g_clear_pointer (&self->checking, g_hash_table_unref);
  g_clear_pointer (&self->shown, g_hash_table_unref);
  g_clear_pointer (&self->revisions, g_hash_table_unref);

  G_OBJECT_CLASS (gcal_reminders_parent_class)->finalize (object);
}

static void
gcal_reminders_class_init (GcalRemindersClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = gcal_reminders_finalize;
}

static void
gcal_reminders_init (GcalReminders *self)
{
  self->cancellable = g_cancellable_new ();
  self->revisions = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->shown = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, e_reminder_data_free);
  self->checking = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
}

static void
update_reminder_timezone (GcalReminders *self, GTimeZone *timezone)
{
  ICalTimezone *zone = gcal_timezone_to_icaltimezone (timezone);
  if (zone)
    e_reminder_watcher_set_default_zone (self->watcher, zone);
}

static void
on_context_timezone_changed (GcalContext *context, GParamSpec *pspec, GcalReminders *self)
{
  update_reminder_timezone (self, gcal_context_get_timezone (context));
}

/**
 * gcal_reminders_new:
 * @application: the application: it sends the notifications and gets the reminder-* actions
 *
 * Starts watching every enabled calendar for reminders.
 *
 * Returns: (transfer full) (nullable): the reminders, or %NULL without calendar data access
 */
GcalReminders *
gcal_reminders_new (GApplication *application)
{
  const GActionEntry entries[] = {
    { "reminder-snooze", on_snooze_action, "(sx)" },
    { "reminder-dismiss", on_dismiss_action, "s" },
    { "reminder-join", on_join_action, "s" },
    { "reminder-open", on_open_action, "s" },
  };
  g_autoptr (ESourceRegistry) registry = NULL;
  g_autoptr (GTimeZone) local = gcal_util_get_app_timezone_or_local ();
  g_autoptr (GError) error = NULL;
  GcalContext *context;
  GSettings *settings;
  GcalReminders *self;

  /* Synchronous: a click on an earlier reminder may have started Calendar, and its action
   * comes right after startup. */
  registry = e_source_registry_new_sync (NULL, &error);
  if (!registry)
    {
      g_warning ("No reminders: %s", error->message);
      return NULL;
    }

  self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  self->application = application;
  self->weak_application = TRUE;
  g_object_add_weak_pointer (G_OBJECT (application), (gpointer *) &self->application);
  g_object_set_data (G_OBJECT (application), "gcal-reminders", self);
  self->watcher = e_reminder_watcher_new (registry);

  update_reminder_timezone (self, local);
  context = gcal_application_get_context (GCAL_APPLICATION (application));
  if (context)
    g_signal_connect_object (context, "notify::timezone",
                             G_CALLBACK (on_context_timezone_changed), self, 0);

  /* Muting is a per-machine preference, so it lives in our settings rather
   * than in the EDS source. */
  settings = context ? gcal_context_get_settings (context) : NULL;
  if (settings)
    {
      self->settings = g_object_ref (settings);
      g_signal_connect_object (self->settings, "changed::muted-notification-sources",
                               G_CALLBACK (on_muted_notification_sources_changed_cb), self, 0);
    }

  g_signal_connect_object (self->watcher, "triggered", G_CALLBACK (on_triggered_cb), self, 0);
  g_signal_connect_object (self->watcher, "changed", G_CALLBACK (on_changed_cb), self, 0);

  g_action_map_add_action_entries (G_ACTION_MAP (application), entries, G_N_ELEMENTS (entries), self);

  self->missed_timer = g_timeout_add_seconds_full (G_PRIORITY_DEFAULT, 5, show_missed_cb, g_object_ref (self), g_object_unref);
  /* Muted calendars still go through this recheck: muting filters delivery, not
   * the watcher state, so snooze and dismissal stay correct without notifying. */
  self->refresh_timer = g_timeout_add_seconds (15, recheck_saved_cb, self);

  return self;
}

void
gcal_reminders_stop (GcalReminders *self)
{
  self->generation++;
  if (self->application && self->weak_application)
    {
      if (g_object_get_data (G_OBJECT (self->application), "gcal-reminders") == self)
        {
          const char *actions[] = { "reminder-snooze", "reminder-dismiss", "reminder-join", "reminder-open" };
          g_object_set_data (G_OBJECT (self->application), "gcal-reminders", NULL);
          for (guint i = 0; i < G_N_ELEMENTS (actions); i++)
            g_action_map_remove_action (G_ACTION_MAP (self->application), actions[i]);
        }
      g_object_remove_weak_pointer (G_OBJECT (self->application), (gpointer *) &self->application);
    }
  self->application = NULL;
  self->weak_application = FALSE;
  if (self->missed_timer)
    {
      g_source_remove (self->missed_timer);
      self->missed_timer = 0;
    }
  if (self->refresh_timer)
    {
      g_source_remove (self->refresh_timer);
      self->refresh_timer = 0;
    }
  if (self->cancellable)
    {
      g_cancellable_cancel (self->cancellable);
      g_clear_object (&self->cancellable);
    }
  if (self->watcher)
    g_signal_handlers_disconnect_by_data (self->watcher, self);
  g_clear_object (&self->watcher);
  if (self->checking)
    g_hash_table_remove_all (self->checking);
  g_hash_table_remove_all (self->shown);
}
