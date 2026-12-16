/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <libecal/libecal.h>

static gint mock_client_online = 0;

static gboolean
test_client_is_online (EClient *client)
{
  return g_atomic_int_get (&mock_client_online) != 0;
}

#define e_client_is_online(client) test_client_is_online (client)
#include "utils/gcal-reminders.c"
#undef e_client_is_online

static guint sent, withdrawn, dismissed, snoozed;
static ICalParameterPartstat current_status;
static gboolean lookup_failure, cancelled_current, check_timezone;
/* The lookup answers OBJECT_NOT_FOUND, as EDS does for an object it lacks;
 * it may take the client offline while it runs. Lookups are counted. */
static gboolean lookup_absent, offline_during_lookup;
static gint lookups;
static GSList *saved_past, *saved_snoozed;
static gchar *account = "me@example.org";
/* A server calendar's client, and a local calendar's ("local" backend). */
static ECalClient *test_client, *local_client;
static gchar *watcher_timezone;
static gboolean opened_client_available = TRUE;
/* The stored series a lookup without RECURRENCE-ID answers, when set. */
static gchar *stored_master;
static ICalParameterPartstat master_status;
static gboolean master_cancelled, master_lookup_failure;
static guint master_lookups;
void
__wrap_e_reminder_watcher_set_default_zone (EReminderWatcher *watcher, const ICalTimezone *zone)
{
  g_free (watcher_timezone);
  watcher_timezone = g_strdup (i_cal_timezone_get_location ((ICalTimezone *) zone));
}

void
__wrap_g_application_send_notification (GApplication *app, const gchar *id, GNotification *notification)
{
  sent++;
}
void
__wrap_g_application_withdraw_notification (GApplication *app, const gchar *id)
{
  withdrawn++;
}
gchar *
__wrap_gcal_reminder_dup_account_email (ECalClient *client)
{
  return g_strdup (account);
}
ECalClient *
__wrap_e_reminder_watcher_ref_opened_client (EReminderWatcher *watcher, const gchar *uid)
{
  return opened_client_available ? g_object_ref (test_client) : NULL;
}
GSList *
__wrap_e_reminder_watcher_dup_past (EReminderWatcher *watcher)
{
  GSList *out = NULL;
  for (GSList *l = saved_past; l; l = l->next)
    out = g_slist_append (out, e_reminder_data_copy (l->data));
  return out;
}
GSList *
__wrap_e_reminder_watcher_dup_snoozed (EReminderWatcher *watcher)
{
  GSList *out = NULL;
  for (GSList *l = saved_snoozed; l; l = l->next)
    out = g_slist_append (out, e_reminder_data_copy (l->data));
  return out;
}
static void
remove_saved_reminder (const EReminderData *rd)
{
  g_autofree gchar *key = reminder_key (rd);
  GSList **lists[] = { &saved_past, &saved_snoozed };

  for (guint i = 0; i < G_N_ELEMENTS (lists); i++)
    for (GSList *l = *lists[i], *next; l; l = next)
      {
        g_autofree gchar *candidate = reminder_key (l->data);
        next = l->next;
        if (g_str_equal (key, candidate))
          {
            e_reminder_data_free (l->data);
            *lists[i] = g_slist_delete_link (*lists[i], l);
          }
      }
}
void
__wrap_e_reminder_watcher_dismiss (EReminderWatcher *watcher, const EReminderData *rd, GCancellable *cancel, GAsyncReadyCallback cb, gpointer data)
{
  dismissed++;
  remove_saved_reminder (rd);
}
void
__wrap_e_reminder_watcher_snooze (EReminderWatcher *watcher, const EReminderData *rd, gint64 until)
{
  EReminderData *copy = e_reminder_data_copy (rd);
  snoozed++;
  remove_saved_reminder (rd);
  e_cal_component_alarm_instance_set_time (e_reminder_data_get_instance (copy), until);
  saved_snoozed = g_slist_append (saved_snoozed, copy);
}

gboolean
__wrap_gcal_reminder_lookup_current (ECalClient *client, ICalComponent *event, ICalComponent **out, GCancellable *cancel, GError **error)
{
  g_atomic_int_inc (&lookups);
  if (offline_during_lookup)
    g_atomic_int_set (&mock_client_online, 0);
  if (lookup_failure)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "Offline");
      return FALSE;
    }
  if (lookup_absent)
    {
      /* A server calendar's backend answers a cache miss so while offline, or
       * after a failed server read, exactly as for a real absence. */
      g_set_error_literal (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND, "Object not found");
      return FALSE;
    }
  g_autoptr (ICalProperty) recurrence = i_cal_component_get_first_property (event, I_CAL_RECURRENCEID_PROPERTY);
  if (stored_master && !recurrence)
    {
      master_lookups++;
      if (master_lookup_failure)
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "Offline");
          return FALSE;
        }
      *out = i_cal_component_new_from_string (stored_master);
      if (master_cancelled)
        i_cal_component_set_status (*out, I_CAL_STATUS_CANCELLED);
      gcal_reminder_set_response (*out, "me@example.org", master_status);
      return TRUE;
    }
  if (check_timezone)
    {
      g_autoptr (ICalProperty) start = i_cal_component_get_first_property (event, I_CAL_DTSTART_PROPERTY);
      g_autoptr (ICalProperty) recur = i_cal_component_get_first_property (event, I_CAL_RECURRENCEID_PROPERTY);
      g_autoptr (ICalParameter) start_zone = i_cal_property_get_first_parameter (start, I_CAL_TZID_PARAMETER);
      g_autoptr (ICalParameter) recur_zone = i_cal_property_get_first_parameter (recur, I_CAL_TZID_PARAMETER);
      g_assert_nonnull (recur_zone);
      g_assert_cmpstr (i_cal_parameter_get_tzid (start_zone), ==, "America/New_York");
      g_assert_cmpstr (i_cal_parameter_get_tzid (recur_zone), ==, "America/New_York");
      /* libical properties own their parameters. Sharing one would free it
       * twice when the reminder's temporary VEVENT is destroyed. */
      g_assert_true (i_cal_object_get_native (I_CAL_OBJECT (start_zone)) != i_cal_object_get_native (I_CAL_OBJECT (recur_zone)));
    }
  *out = i_cal_component_clone (event);
  if (cancelled_current)
    i_cal_component_set_status (*out, I_CAL_STATUS_CANCELLED);
  gcal_reminder_set_response (*out, "me@example.org", current_status);
  return TRUE;
}

static EReminderData *
reminder (const gchar *source, const gchar *rid)
{
  g_autofree gchar *ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:test@example.org\r\nSUMMARY:Review\r\n"
                                           "DTSTART:20261105T100000Z\r\nDTEND:20261105T110000Z\r\nORGANIZER:mailto:host@example.org\r\n"
                                           "ATTENDEE;PARTSTAT=ACCEPTED:mailto:me@example.org\r\n%s%s%sEND:VEVENT\r\n",
                                           rid ? "RECURRENCE-ID:" : "", rid ?: "", rid ? "\r\n" : "");
  g_autoptr (ECalComponent) comp = e_cal_component_new_from_string (ics);
  ECalComponentAlarmInstance *instance = e_cal_component_alarm_instance_new ("alarm", 1793871900, 1793872800, 1793876400);
  e_cal_component_alarm_instance_set_uid (instance, "alarm");
  e_cal_component_alarm_instance_set_occur_start (instance, 1793872800);
  e_cal_component_alarm_instance_set_occur_end (instance, 1793876400);
  EReminderData *rd = e_reminder_data_new (source, comp, instance);
  e_cal_component_alarm_instance_free (instance);
  return rd;
}

static void
validation (gconstpointer opaque)
{
  guint scenario = GPOINTER_TO_UINT (opaque);
  sent = withdrawn = dismissed = snoozed = 0;
  current_status = scenario == 0 || scenario == 3 || scenario == 9 ? I_CAL_PARTSTAT_DECLINED : I_CAL_PARTSTAT_ACCEPTED;
  lookup_failure = scenario == 2;
  /* 10: an offline server calendar cannot prove the meeting is gone; 11: a
   * local calendar can. */
  lookup_absent = scenario == 10 || scenario == 11;
  cancelled_current = scenario == 6;
  account = scenario == 4 ? "someone-else@example.org" : "me@example.org";
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  g_autoptr (GApplication) app = g_application_new ("org.example.ReminderTest", G_APPLICATION_NON_UNIQUE);
  self->application = app;
  ReminderCheck *check = g_new0 (ReminderCheck, 1);
  check->rd = reminder ("source", "20261105T100000Z");
  check->client = g_object_ref (scenario == 11 ? local_client : test_client);
  check->action = scenario == 3 ? REMINDER_RECHECK : REMINDER_SHOW;
  check->when = 2000000000;
  check->generation = self->generation;
  g_autoptr (GTask) task = g_task_new (self, NULL, NULL, NULL);
  g_task_set_task_data (task, check, (GDestroyNotify) reminder_check_free);
  if (scenario == 7)
    g_hash_table_insert (self->shown, reminder_key (check->rd), e_reminder_data_copy (check->rd));
  saved_past = g_slist_append (saved_past, e_reminder_data_copy (check->rd));
  check_reminder_thread (task, self, check, NULL);
  if (scenario == 8)
    {
      g_slist_free_full (saved_past, e_reminder_data_free);
      saved_past = NULL;
    }
  if (scenario == 5)
    self->generation++;
  on_reminder_checked (G_OBJECT (self), G_ASYNC_RESULT (task), NULL);
  g_assert_cmpuint (sent, ==, scenario == 1 || scenario == 4 ? 1 : 0);
  g_assert_cmpuint (snoozed, ==, 0);
  g_assert_cmpuint (dismissed, ==, scenario == 0 || scenario == 3 || scenario == 6 || scenario == 9 || scenario == 11 ? 1 : 0);
  /* A lookup that proves nothing leaves the due reminder with the watcher, so a
   * later check can still show it. */
  if (scenario == 2 || scenario == 10)
    g_assert_cmpuint (g_slist_length (saved_past), ==, 1);
  g_slist_free_full (saved_past, e_reminder_data_free);
  saved_past = NULL;
  lookup_absent = FALSE;
}

static void
withdraw_scope (gconstpointer opaque)
{
  gboolean series = GPOINTER_TO_UINT (opaque);
  sent = withdrawn = dismissed = 0;
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  g_autoptr (GApplication) app = g_application_new ("org.example.WithdrawTest", G_APPLICATION_NON_UNIQUE);
  self->application = app;
  g_object_set_data (G_OBJECT (app), "gcal-reminders", self);
  EReminderData *one = reminder ("source", "20261105T100000Z");
  EReminderData *two = reminder ("source", "20261106T100000Z");
  EReminderData *other = reminder ("other-source", "20261105T100000Z");
  EReminderData *records[] = { one, two, other };
  for (guint i = 0; i < 3; i++)
    {
      g_hash_table_insert (self->shown, reminder_key (records[i]), e_reminder_data_copy (records[i]));
      saved_snoozed = g_slist_append (saved_snoozed, records[i]);
    }
  gcal_reminders_withdraw_event (app, "source", "test@example.org", "20261105T100000Z", 0,
                                 series ? GCAL_RECURRENCE_MOD_ALL : GCAL_RECURRENCE_MOD_THIS_ONLY);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, series ? 1 : 2);
  g_assert_cmpuint (dismissed, ==, series ? 2 : 1);
  g_slist_free_full (saved_snoozed, e_reminder_data_free);
  saved_snoozed = NULL;
}

static void
wait_for_checks_idle (GcalReminders *self)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;

  while (g_hash_table_size (self->checking) > 0 && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  g_assert_cmpuint (g_hash_table_size (self->checking), ==, 0);
  while (g_main_context_iteration (NULL, FALSE))
    ;
}

static void
ended_past (void)
{
  current_status = I_CAL_PARTSTAT_DECLINED;
  cancelled_current = lookup_failure = FALSE;
  account = "me@example.org";
  sent = withdrawn = dismissed = 0;
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  g_autoptr (GApplication) app = g_application_new ("org.example.EndedTest", G_APPLICATION_NON_UNIQUE);
  self->application = app;
  EReminderData *rd = reminder ("source", "20261105T100000Z");
  e_cal_component_alarm_instance_set_occur_end (e_reminder_data_get_instance (rd), 1);
  saved_past = g_slist_append (NULL, rd);
  recheck_saved (self);
  wait_for_checks_idle (self);
  g_assert_cmpuint (dismissed, ==, 1);
  g_assert_cmpuint (sent, ==, 0);
  g_slist_free_full (saved_past, e_reminder_data_free);
  saved_past = NULL;
}

/* A server calendar's miss through the real refresh (recheck_saved_cb, the
 * worker thread, on_reminder_checked), for a reminder that went off and is
 * still on screen. */
enum
{
  MISS_UPCOMING_ONLINE,
  MISS_ENDED_ONLINE,
  MISS_ENDED_OFFLINE,
  MISS_ENDED_WENT_OFFLINE,
};

/* Lets the checks a refresh queued finish: each makes one lookup in a worker
 * thread, then reports back on this main context. */
static void
wait_for_lookups (GcalReminders *self, guint expected)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
  while (((guint) g_atomic_int_get (&lookups) < expected || g_hash_table_size (self->checking) > 0) &&
         g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  g_assert_cmpuint ((guint) g_atomic_int_get (&lookups), ==, expected);
  g_assert_cmpuint (g_hash_table_size (self->checking), ==, 0);
  while (g_main_context_iteration (NULL, FALSE))
    ;
}

static void
refresh_after_server_miss (gconstpointer opaque)
{
  guint scenario = GPOINTER_TO_UINT (opaque);
  gboolean dropped = scenario == MISS_ENDED_ONLINE;
  gint64 now = g_get_real_time () / G_USEC_PER_SEC;
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  g_autoptr (GApplication) app = g_application_new ("org.example.ServerMissTest", G_APPLICATION_NON_UNIQUE);
  EReminderData *rd = reminder ("source", "20261105T100000Z");
  ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (rd);

  self->application = app;
  sent = withdrawn = dismissed = snoozed = 0;
  g_atomic_int_set (&lookups, 0);
  current_status = I_CAL_PARTSTAT_ACCEPTED;
  lookup_failure = cancelled_current = FALSE;
  account = "me@example.org";
  lookup_absent = TRUE;
  offline_during_lookup = scenario == MISS_ENDED_WENT_OFFLINE;
  g_atomic_int_set (&mock_client_online, scenario != MISS_ENDED_OFFLINE ? 1 : 0);
  /* The meeting is on until an hour from now, or ended a minute ago. */
  e_cal_component_alarm_instance_set_occur_start (instance, scenario == MISS_UPCOMING_ONLINE ? now - 60 : now - 3600);
  e_cal_component_alarm_instance_set_occur_end (instance, scenario == MISS_UPCOMING_ONLINE ? now + 3600 : now - 60);
  g_hash_table_insert (self->shown, reminder_key (rd), e_reminder_data_copy (rd));
  saved_past = g_slist_append (NULL, rd);

  /* Never dropped while the meeting may still be on; once it is over, a miss
   * while online throughout ends the checks and takes the notification down.
   * Each refresh deduplicates shown against past and checks it once. */
  recheck_saved (self);
  wait_for_lookups (self, 1);
  g_assert_cmpuint (dismissed, ==, dropped ? 1 : 0);
  recheck_saved (self);
  wait_for_lookups (self, dropped ? 1 : 2);

  g_assert_cmpuint (sent, ==, 0);
  g_assert_cmpuint (dismissed, ==, dropped ? 1 : 0);
  g_assert_cmpuint (withdrawn, ==, dropped ? 1 : 0);
  g_assert_cmpuint (g_slist_length (saved_past), ==, dropped ? 0 : 1);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, dropped ? 0 : 1);

  g_slist_free_full (saved_past, e_reminder_data_free);
  saved_past = NULL;
  lookup_absent = offline_during_lookup = FALSE;
  g_atomic_int_set (&mock_client_online, 0);
}

static void
timezone_occurrence (void)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
      "BEGIN:VEVENT\r\nUID:timezone@example.org\r\n"
      "DTSTART;TZID=America/New_York:20261105T100000\r\n"
      "DTEND;TZID=America/New_York:20261105T110000\r\n"
      "RRULE:FREQ=DAILY;COUNT=5\r\nORGANIZER:mailto:host@example.org\r\n"
      "ATTENDEE;PARTSTAT=ACCEPTED:mailto:me@example.org\r\nEND:VEVENT\r\n");
  ECalComponentAlarmInstance *instance = e_cal_component_alarm_instance_new ("alarm", 1793871900, 1793872800, 1793876400);
  e_cal_component_alarm_instance_set_rid (instance, "20261106T100000");
  check_timezone = TRUE;
  lookup_failure = cancelled_current = FALSE;
  current_status = I_CAL_PARTSTAT_DECLINED;
  account = "me@example.org";
  for (guint i = 0; i < 100; i++)
    {
      g_autoptr (GTask) task = g_task_new (NULL, NULL, NULL, NULL);
      ReminderCheck check = { .rd = e_reminder_data_new ("source", component, instance), .client = test_client };
      check_reminder_thread (task, NULL, &check, NULL);
      g_autoptr (GError) error = NULL;
      g_assert_cmpint (g_task_propagate_int (task, &error), ==, 0);
      g_assert_no_error (error);
      e_reminder_data_free (check.rd);
    }
  check_timezone = FALSE;
  e_cal_component_alarm_instance_free (instance);
}

static void
reminder_follows_machine_timezone (void)
{
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  g_autoptr (GTimeZone) new_york = g_time_zone_new_identifier ("America/New_York");
  g_autoptr (GTimeZone) paris = g_time_zone_new_identifier ("Europe/Paris");
  update_reminder_timezone (self, new_york);
  g_assert_cmpstr (watcher_timezone, ==, "America/New_York");
  update_reminder_timezone (self, paris);
  g_assert_cmpstr (watcher_timezone, ==, "Europe/Paris");
  g_clear_pointer (&watcher_timezone, g_free);
}

static void
snooze_one_event_occurrence (gconstpointer data)
{
  gint64 selection = (gint64) GPOINTER_TO_INT (data);
  gint64 now = g_get_real_time () / G_USEC_PER_SEC;
  gint64 start = now + 3600;
  gint64 expected = selection > 0 ? now + selection : start + selection;
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  g_autoptr (GApplication) app = g_application_new ("org.example.EventSnoozeTest", G_APPLICATION_NON_UNIQUE);
  EReminderData *records[] = {
    reminder ("work", NULL),
    reminder ("work", NULL),
    reminder ("work", NULL),
    reminder ("work", "20261106T100000Z"),
    reminder ("personal", NULL),
  };
  g_autofree gchar *key = NULL;
  g_autoptr (GVariant) parameter = NULL;

  self->application = app;
  sent = withdrawn = dismissed = snoozed = 0;
  opened_client_available = FALSE; /* Account not opened or offline: snooze is local. */
  current_status = I_CAL_PARTSTAT_ACCEPTED;
  lookup_failure = cancelled_current = FALSE;
  e_cal_component_alarm_instance_set_uid (e_reminder_data_get_instance (records[1]), "second-alarm");
  e_cal_component_set_uid (e_reminder_data_get_component (records[2]), "double-booked@example.org");
  for (guint i = 0; i < G_N_ELEMENTS (records); i++)
    {
      ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (records[i]);
      e_cal_component_alarm_instance_set_occur_start (instance, i == 3 ? start + 86400 : start);
      e_cal_component_alarm_instance_set_occur_end (instance, i == 3 ? start + 90000 : start + 3600);
      saved_past = g_slist_append (saved_past, records[i]);
      g_hash_table_insert (self->shown, reminder_key (records[i]), e_reminder_data_copy (records[i]));
    }
  key = reminder_key (records[0]);
  parameter = g_variant_ref_sink (g_variant_new ("(sx)", key, selection));
  on_snooze_action (NULL, parameter, self);

  g_assert_cmpuint (g_slist_length (saved_snoozed), ==, 2);
  g_assert_cmpuint (g_slist_length (saved_past), ==, 3);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, 3);
  for (GSList *l = saved_snoozed; l; l = l->next)
    {
      gint64 when = e_cal_component_alarm_instance_get_time (e_reminder_data_get_instance (l->data));
      g_assert_cmpint (when, >=, expected);
      g_assert_cmpint (when, <=, expected + (selection > 0 ? 1 : 0));
      g_assert_cmpstr (e_reminder_data_get_source_uid (l->data), ==, "work");
      g_assert_cmpstr (e_cal_component_get_uid (e_reminder_data_get_component (l->data)), ==, "test@example.org");
    }

  /* Snooze ownership is in the persisted watcher data, not this object's memory. */
  g_clear_object (&self);
  self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  self->application = app;
  /* A later alarm for the same occurrence must join its existing snooze. */
  EReminderData *later = reminder ("work", NULL);
  e_cal_component_alarm_instance_set_uid (e_reminder_data_get_instance (later), "later-alarm");
  e_cal_component_alarm_instance_set_occur_start (e_reminder_data_get_instance (later), start);
  queue_reminder_check (self, later, REMINDER_SHOW, 0);
  g_assert_cmpuint (g_slist_length (saved_snoozed), ==, 3);
  g_assert_cmpint (e_cal_component_alarm_instance_get_time (e_reminder_data_get_instance (g_slist_last (saved_snoozed)->data)), ==,
                   e_cal_component_alarm_instance_get_time (e_reminder_data_get_instance (saved_snoozed->data)));
  g_assert_cmpuint (sent, ==, 0);
  e_reminder_data_free (later);
  g_slist_free_full (saved_past, e_reminder_data_free);
  saved_past = NULL;
  g_slist_free_full (saved_snoozed, e_reminder_data_free);
  saved_snoozed = NULL;
  opened_client_available = TRUE;
}

static void
deliver_checked (GcalReminders *self, EReminderData *rd)
{
  ReminderCheck *check = g_new0 (ReminderCheck, 1);
  /* No source object: on_reminder_checked() gets @self explicitly, and a task
   * that outlives this call must not pin the reminders object. */
  GTask *task = g_task_new (NULL, NULL, NULL, NULL);

  check->rd = e_reminder_data_copy (rd);
  check->client = g_object_ref (test_client);
  check->action = REMINDER_SHOW;
  check->generation = self->generation;
  check->revision = GPOINTER_TO_UINT (g_hash_table_lookup (self->revisions, reminder_key (rd)));
  g_task_set_task_data (task, check, (GDestroyNotify) reminder_check_free);
  check_reminder_thread (task, self, check, NULL);
  on_reminder_checked (G_OBJECT (self), G_ASYNC_RESULT (task), NULL);
  g_object_unref (task);
}

/* #13: EDS fires a fixed-time reminder once per stored object, so an override
 * that kept the series' copy reminds twice. The series' own reminder is the one
 * kept; a copy stays whenever the series would not remind. */
typedef enum
{
  FIXED_COPIED,           /* override kept the series' reminder: once */
  FIXED_CHANGED,          /* override moved it: the series' and the override's */
  FIXED_COPIED_AND_OWN,   /* the copy goes, the override's own fixed reminder stays */
  FIXED_OVERRIDE_ONLY,    /* only the override has one */
  FIXED_SERIES_DECLINED,  /* the user declined the series, not this meeting */
  FIXED_SERIES_CANCELLED, /* the series is cancelled, this meeting is not */
  FIXED_SERIES_UNREADABLE,
  RELATIVE_COPIED,        /* a reminder before the meeting is per meeting already */
  FIXED_LOOKUP_OVERRIDE,  /* the series lookup answers an override: not the series */
} FixedCopyCase;

#define SERIES_FIXED "BEGIN:VALARM\r\nX-EVOLUTION-ALARM-UID:series-fixed\r\nACTION:DISPLAY\r\n" \
                     "DESCRIPTION:Prepare slides\r\nTRIGGER;VALUE=DATE-TIME:20261112T090000Z\r\nEND:VALARM\r\n"
/* EDS gives every copy of an alarm its own UID. */
#define COPY_FIXED "BEGIN:VALARM\r\nX-EVOLUTION-ALARM-UID:override-fixed\r\nACTION:DISPLAY\r\n" \
                   "DESCRIPTION:Prepare slides\r\nTRIGGER;VALUE=DATE-TIME:20261112T090000Z\r\nEND:VALARM\r\n"
#define MOVED_FIXED "BEGIN:VALARM\r\nX-EVOLUTION-ALARM-UID:override-fixed\r\nACTION:DISPLAY\r\n" \
                    "DESCRIPTION:Prepare slides\r\nTRIGGER;VALUE=DATE-TIME:20261112T093000Z\r\nEND:VALARM\r\n"
#define OWN_FIXED "BEGIN:VALARM\r\nX-EVOLUTION-ALARM-UID:override-own\r\nACTION:DISPLAY\r\n" \
                  "DESCRIPTION:Book the room\r\nTRIGGER;VALUE=DATE-TIME:20261112T093000Z\r\nEND:VALARM\r\n"
#define RELATIVE(uid)"BEGIN:VALARM\r\nX-EVOLUTION-ALARM-UID:" uid "\r\nACTION:DISPLAY\r\n" \
                      "DESCRIPTION:Soon\r\nTRIGGER;RELATED=START:-PT15M\r\nEND:VALARM\r\n"

static ICalTimezone *
utc_zone (const gchar *tzid, gpointer data, GCancellable *cancellable, GError **error)
{
  return i_cal_timezone_get_utc_timezone ();
}

static void
fixed_reminder_copy (gconstpointer opaque)
{
  FixedCopyCase scenario = GPOINTER_TO_UINT (opaque);
  gboolean relative = scenario == RELATIVE_COPIED;
  const gchar *series_alarm = relative ? RELATIVE ("series-soon") : scenario == FIXED_OVERRIDE_ONLY ? "" : SERIES_FIXED;
  const gchar *override_alarm = relative ? RELATIVE ("override-soon") : scenario == FIXED_CHANGED ? MOVED_FIXED :
                                scenario == FIXED_COPIED_AND_OWN ? COPY_FIXED OWN_FIXED : COPY_FIXED;
  /* The relative case moves the meeting a day so the series' own meeting of
   * that week reminds outside the window. */
  const gchar *override_start = relative ? "20261113T100000Z" : "20261112T100000Z";
  const gchar *override_end = relative ? "20261113T110000Z" : "20261112T110000Z";
  g_autofree gchar *series = g_strdup_printf ("BEGIN:VEVENT\r\nUID:series@example.org\r\nSUMMARY:Weekly review\r\n"
                                              "DTSTART:20261105T100000Z\r\nDTEND:20261105T110000Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\n"
                                              "ORGANIZER:mailto:host@example.org\r\nATTENDEE;PARTSTAT=ACCEPTED:mailto:me@example.org\r\n"
                                              "%sEND:VEVENT\r\n", series_alarm);
  g_autofree gchar *override = g_strdup_printf ("BEGIN:VEVENT\r\nUID:series@example.org\r\nSUMMARY:Weekly review\r\n"
                                                "RECURRENCE-ID:20261112T100000Z\r\nDTSTART:%s\r\nDTEND:%s\r\n"
                                                "ORGANIZER:mailto:host@example.org\r\nATTENDEE;PARTSTAT=ACCEPTED:mailto:me@example.org\r\n"
                                                "%sEND:VEVENT\r\n", override_start, override_end, override_alarm);
  g_autoptr (ECalComponent) series_component = e_cal_component_new_from_string (series);
  g_autoptr (ECalComponent) override_component = e_cal_component_new_from_string (override);
  ECalComponent *stored[] = { series_component, override_component };
  ECalComponentAlarmAction omit[] = { -1 };
  time_t from = relative ? 1794528000 /* 2026-11-13 */ : 1794441600 /* 2026-11-12 */;
  GSList *reminders = NULL;
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  g_autoptr (GApplication) app = g_application_new ("org.example.FixedCopyTest", G_APPLICATION_NON_UNIQUE);

  sent = withdrawn = dismissed = snoozed = master_lookups = 0;
  current_status = I_CAL_PARTSTAT_ACCEPTED;
  lookup_failure = cancelled_current = FALSE;
  account = "me@example.org";
  stored_master = scenario == FIXED_LOOKUP_OVERRIDE ? override : series;
  master_status = scenario == FIXED_SERIES_DECLINED ? I_CAL_PARTSTAT_DECLINED : I_CAL_PARTSTAT_ACCEPTED;
  master_cancelled = scenario == FIXED_SERIES_CANCELLED;
  master_lookup_failure = scenario == FIXED_SERIES_UNREADABLE;
  self->application = app;

  /* What EReminderWatcher would trigger: EDS's alarms for each stored object. */
  for (guint i = 0; i < G_N_ELEMENTS (stored); i++)
    {
      ECalComponentAlarms *alarms = e_cal_util_generate_alarms_for_comp (stored[i], from, from + 86400, omit, utc_zone, NULL,
                                                                         i_cal_timezone_get_utc_timezone ());
      for (GSList *l = alarms ? e_cal_component_alarms_get_instances (alarms) : NULL; l; l = l->next)
        reminders = g_slist_append (reminders, e_reminder_data_new ("source", stored[i], l->data));
      if (alarms)
        e_cal_component_alarms_free (alarms);
    }
  /* Before the fix both stored objects remind; the window holds nothing else. */
  g_assert_cmpuint (g_slist_length (reminders), ==, scenario == FIXED_OVERRIDE_ONLY || relative ? 1 :
                                                    scenario == FIXED_COPIED_AND_OWN ? 3 : 2);
  for (GSList *l = reminders; l; l = l->next)
    saved_past = g_slist_append (saved_past, e_reminder_data_copy (l->data));
  for (GSList *l = reminders; l; l = l->next)
    deliver_checked (self, l->data);

  /* The series' reminder is withheld when the user declined or the organizer
   * cancelled it, and then the copy must remind instead. Unreadable: the
   * series' reminder waits for a retry, the copy reminds. */
  g_assert_cmpuint (sent, ==, scenario == FIXED_CHANGED || scenario == FIXED_COPIED_AND_OWN || scenario == FIXED_LOOKUP_OVERRIDE ? 2 : 1);
  /* A dropped copy is withdrawn here only: dismissing it through EDS would
   * write the override on CalDAV. Only the withheld series' reminder goes. */
  g_assert_cmpuint (dismissed, ==, scenario == FIXED_SERIES_DECLINED || scenario == FIXED_SERIES_CANCELLED ? 1 : 0);
  /* Only a fixed-time reminder needs to read the series. */
  if (relative)
    g_assert_cmpuint (master_lookups, ==, 0);

  g_slist_free_full (reminders, e_reminder_data_free);
  g_slist_free_full (saved_past, e_reminder_data_free);
  saved_past = NULL;
  stored_master = NULL;
  master_cancelled = master_lookup_failure = FALSE;
}

/* #13 review: the series' fixed reminder carries its FIRST meeting's end, so
 * paths that show only reminders of meetings not over yet skip it. Its copy
 * must then remind. Times are relative to now: the series began a week ago,
 * the override's meeting is in half an hour, and the reminder fired 10 min ago. */
typedef enum
{
  MISSED_AT_START,       /* Calendar started after the trigger */
  SERIES_CHECK_FAILED,   /* the series' check fails once, then a retry */
  COPY_CHECKED_FIRST,    /* the copy's check finishes before the series' */
  SERIES_SNOOZED,        /* the series' reminder is snoozed: its copy stays away */
  OTHER_SERIES_SHOWN,    /* another reminder of the series is on screen, not this one */
  OTHER_SOURCE_SHOWN,    /* the same reminder of the same UID, but in another calendar */
  SERIES_DISMISSED,      /* R11: the user dismisses the series' reminder */
  DISMISSED_RESTART,     /* R12: ... then Calendar starts again */
  DISMISSED_PRUNED,      /* ... then the watcher drops the copy */
  DISMISSED_ENDED,       /* ... then the copy's meeting is over */
  DISMISSED_RETRIGGERED, /* ... then the copy fires at another time */
  COPY_SNOOZED_DISMISSED, /* #16 R15: the copy was snoozed on its own, then the series' reminder is dismissed */
  DISMISSED_CHANGED,     /* #16 R18: ... then the override's reminder is changed: it is no copy any more */
} FixedCopyTiming;

static gchar *
ics_time (gint64 time)
{
  g_autoptr (GDateTime) when = g_date_time_new_from_unix_utc (time);
  return g_date_time_format (when, "%Y%m%dT%H%M%SZ");
}

static void
fixed_copy_after_trigger (gconstpointer opaque)
{
  FixedCopyTiming scenario = GPOINTER_TO_UINT (opaque);
  gint64 now = g_get_real_time () / G_USEC_PER_SEC;
  gint64 meeting = now + 1800, trigger = now - 600;
  g_autofree gchar *first = ics_time (meeting - 7 * 86400), *first_end = ics_time (meeting - 7 * 86400 + 3600);
  g_autofree gchar *start = ics_time (meeting), *end = ics_time (meeting + 3600), *at = ics_time (trigger);
  g_autofree gchar *alarm = NULL, *copy = NULL, *series = NULL, *override = NULL;
  alarm = g_strdup_printf ("BEGIN:VALARM\r\nX-EVOLUTION-ALARM-UID:series-fixed\r\nACTION:DISPLAY\r\nDESCRIPTION:Prepare slides\r\n"
                           "TRIGGER;VALUE=DATE-TIME:%s\r\nEND:VALARM\r\n", at);
  copy = g_strdup_printf ("BEGIN:VALARM\r\nX-EVOLUTION-ALARM-UID:override-fixed\r\nACTION:DISPLAY\r\nDESCRIPTION:Prepare slides\r\n"
                          "TRIGGER;VALUE=DATE-TIME:%s\r\nEND:VALARM\r\n", at);
  series = g_strdup_printf ("BEGIN:VEVENT\r\nUID:series@example.org\r\nSUMMARY:Weekly review\r\nDTSTART:%s\r\nDTEND:%s\r\n"
                            "RRULE:FREQ=WEEKLY;COUNT=4\r\nORGANIZER:mailto:host@example.org\r\n"
                            "ATTENDEE;PARTSTAT=ACCEPTED:mailto:me@example.org\r\n%s%sEND:VEVENT\r\n", first, first_end, alarm,
                            RELATIVE ("series-soon"));
  override = g_strdup_printf ("BEGIN:VEVENT\r\nUID:series@example.org\r\nSUMMARY:Weekly review\r\nRECURRENCE-ID:%s\r\n"
                              "DTSTART:%s\r\nDTEND:%s\r\nORGANIZER:mailto:host@example.org\r\n"
                              "ATTENDEE;PARTSTAT=ACCEPTED:mailto:me@example.org\r\n%sEND:VEVENT\r\n", start, start, end, copy);
  g_autoptr (ECalComponent) series_component = e_cal_component_new_from_string (series);
  g_autoptr (ECalComponent) override_component = e_cal_component_new_from_string (override);
  ECalComponent *stored[] = { series_component, override_component };
  EReminderData *fired[2] = { NULL, NULL };
  ECalComponentAlarmAction omit[] = { -1 };
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  g_autoptr (GApplication) app = g_application_new ("org.example.FixedCopyTimingTest", G_APPLICATION_NON_UNIQUE);

  sent = withdrawn = dismissed = snoozed = 0;
  current_status = master_status = I_CAL_PARTSTAT_ACCEPTED;
  lookup_failure = cancelled_current = master_cancelled = master_lookup_failure = FALSE;
  account = "me@example.org";
  stored_master = series;
  self->application = app;
  g_autoptr (GSettings) settings = g_settings_new ("org.gnome.calendar");
  guint recorded = 0, kept = 0;
  g_settings_set_strv (settings, "dismissed-reminder-copies", NULL);
  self->settings = g_object_ref (settings);
  for (guint i = 0; i < G_N_ELEMENTS (stored); i++)
    {
      ECalComponentAlarms *alarms = e_cal_util_generate_alarms_for_comp (stored[i], trigger - 60, trigger + 60, omit, utc_zone, NULL,
                                                                         i_cal_timezone_get_utc_timezone ());
      GSList *instances = alarms ? e_cal_component_alarms_get_instances (alarms) : NULL;
      g_assert_cmpuint (g_slist_length (instances), ==, 1);
      fired[i] = e_reminder_data_new ("source", stored[i], instances->data);
      saved_past = g_slist_append (saved_past, e_reminder_data_copy (fired[i]));
      e_cal_component_alarms_free (alarms);
    }
  /* The premise: only the copy belongs to a meeting that is not over. */
  g_assert_cmpint (e_cal_component_alarm_instance_get_occur_end (e_reminder_data_get_instance (fired[0])), <, now);
  g_assert_cmpint (e_cal_component_alarm_instance_get_occur_end (e_reminder_data_get_instance (fired[1])), >, now);

  switch (scenario)
    {
    case MISSED_AT_START:
      show_missed_cb (self);
      break;
    case OTHER_SERIES_SHOWN:
      {
        ECalComponentAlarmInstance *soon = e_cal_component_alarm_instance_new ("series-soon", meeting - 7 * 86400 - 900,
                                                                               meeting - 7 * 86400, meeting - 7 * 86400 + 3600);
        EReminderData *other = e_reminder_data_new ("source", series_component, soon);
        g_hash_table_insert (self->shown, reminder_key (other), other);
        e_cal_component_alarm_instance_free (soon);
        show_missed_cb (self);
      }
      break;
    case OTHER_SOURCE_SHOWN:
      {
        EReminderData *other = e_reminder_data_new ("other-source", series_component, e_reminder_data_get_instance (fired[0]));
        g_hash_table_insert (self->shown, reminder_key (other), other);
        show_missed_cb (self);
      }
      break;
    case SERIES_DISMISSED:
    case DISMISSED_RESTART:
    case DISMISSED_PRUNED:
    case DISMISSED_ENDED:
    case DISMISSED_RETRIGGERED:
    case DISMISSED_CHANGED:
      {
        g_autofree gchar *key = reminder_key (fired[0]);
        deliver_checked (self, fired[0]);
        deliver_checked (self, fired[1]);
        g_assert_cmpuint (sent, ==, 1);
        dismiss (self, key);
        /* The series' reminder only: the copy is never dismissed through EDS. */
        g_assert_cmpuint (dismissed, ==, 1);
        g_auto (GStrv) entries = g_settings_get_strv (settings, "dismissed-reminder-copies");
        recorded = kept = g_strv_length (entries);
        if (scenario == DISMISSED_RESTART)
          {
            g_clear_object (&self);
            self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
            self->application = app;
            self->settings = g_object_ref (settings);
            show_missed_cb (self);
            break;
          }
        for (GSList *l = saved_past; l; l = l->next)
          {
            ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (l->data);
            if (scenario == DISMISSED_ENDED)
              e_cal_component_alarm_instance_set_occur_end (instance, now - 1);
            else if (scenario == DISMISSED_RETRIGGERED)
              e_cal_component_alarm_instance_set_time (instance, trigger + 60);
          }
        if (scenario == DISMISSED_PRUNED)
          remove_saved_reminder (fired[1]);
        if (scenario == DISMISSED_CHANGED)
          {
            /* Same alarm UID and trigger, so the same record entry, but the
             * user changed what it says: a reminder they never dismissed. */
            g_autofree gchar *changed = g_strdup_printf ("BEGIN:VEVENT\r\nUID:series@example.org\r\nSUMMARY:Weekly review\r\n"
                                                         "RECURRENCE-ID:%s\r\nDTSTART:%s\r\nDTEND:%s\r\n"
                                                         "ORGANIZER:mailto:host@example.org\r\nATTENDEE;PARTSTAT=ACCEPTED:mailto:me@example.org\r\n"
                                                         "BEGIN:VALARM\r\nX-EVOLUTION-ALARM-UID:override-fixed\r\nACTION:DISPLAY\r\n"
                                                         "DESCRIPTION:Bring the laptop\r\nTRIGGER;VALUE=DATE-TIME:%s\r\nEND:VALARM\r\n"
                                                         "END:VEVENT\r\n", start, start, end, at);
            g_autoptr (ECalComponent) changed_component = e_cal_component_new_from_string (changed);
            EReminderData *changed_rd = e_reminder_data_new ("source", changed_component, e_reminder_data_get_instance (fired[1]));
            g_autofree gchar *old_key = reminder_key (fired[1]), *new_key = reminder_key (changed_rd);
            /* The premise: the record names the changed reminder too. */
            g_assert_cmpstr (old_key, ==, new_key);
            remove_saved_reminder (fired[1]);
            saved_past = g_slist_append (saved_past, changed_rd);
          }
        /* As the watcher signals after a dismissal. */
        on_changed_cb (NULL, self);
        g_auto (GStrv) left = g_settings_get_strv (settings, "dismissed-reminder-copies");
        kept = g_strv_length (left);
      }
      break;
    case SERIES_CHECK_FAILED:
      lookup_failure = TRUE;
      deliver_checked (self, fired[0]);
      lookup_failure = FALSE;
      deliver_checked (self, fired[1]);
      recheck_saved_cb (self);
      break;
    case COPY_CHECKED_FIRST:
      deliver_checked (self, fired[1]);
      g_assert_cmpuint (sent, ==, 1);
      deliver_checked (self, fired[0]);
      break;
    case COPY_SNOOZED_DISMISSED:
      {
        g_autofree gchar *series_key = reminder_key (fired[0]);
        g_autofree gchar *copy_key = reminder_key (fired[1]);
        g_autoptr (GVariant) parameter = g_variant_ref_sink (g_variant_new ("(sx)", copy_key, (gint64) 600));
        /* The series' check fails, so the copy reminds, and the user snoozes it. */
        lookup_failure = TRUE;
        deliver_checked (self, fired[0]);
        lookup_failure = FALSE;
        deliver_checked (self, fired[1]);
        g_assert_cmpuint (sent, ==, 1);
        on_snooze_action (NULL, parameter, self);
        g_assert_cmpuint (snoozed, ==, 1);
        g_assert_cmpuint (g_slist_length (saved_snoozed), ==, 1);
        /* The retry shows the series' reminder, which the user dismisses. */
        deliver_checked (self, fired[0]);
        g_assert_cmpuint (sent, ==, 2);
        dismiss (self, series_key);
        g_assert_cmpuint (dismissed, ==, 1);
        g_auto (GStrv) entries = g_settings_get_strv (settings, "dismissed-reminder-copies");
        recorded = g_strv_length (entries);
        /* As the watcher signals after the dismissal, the copy still snoozed. */
        on_changed_cb (NULL, self);
        wait_for_checks_idle (self);
        /* The snooze fires: the watcher moves the copy back to its past list. */
        EReminderData *woken = saved_snoozed->data;
        saved_snoozed = g_slist_delete_link (saved_snoozed, saved_snoozed);
        saved_past = g_slist_append (saved_past, woken);
        on_changed_cb (NULL, self);
        g_auto (GStrv) left = g_settings_get_strv (settings, "dismissed-reminder-copies");
        kept = g_strv_length (left);
      }
      break;
    case SERIES_SNOOZED:
      {
        g_autofree gchar *key = reminder_key (fired[0]);
        g_autoptr (GVariant) parameter = g_variant_ref_sink (g_variant_new ("(sx)", key, (gint64) 600));
        deliver_checked (self, fired[0]);
        deliver_checked (self, fired[1]);
        g_assert_cmpuint (sent, ==, 1);
        on_snooze_action (NULL, parameter, self);
        g_assert_cmpuint (snoozed, ==, 1);
        recheck_saved (self);
      }
      break;
    }
  wait_for_checks_idle (self);

  gboolean dismissal = scenario >= SERIES_DISMISSED && scenario <= DISMISSED_CHANGED;
  /* Shown again after the dismissal: a reminder the user never dismissed. */
  gboolean reminds_again = scenario == DISMISSED_RETRIGGERED || scenario == DISMISSED_CHANGED;
  /* A copy fired again at another time, or changed, is a reminder the user
   * never dismissed; a snoozed copy stays dismissed with its series. */
  g_assert_cmpuint (sent, ==, scenario == COPY_CHECKED_FIRST || scenario == COPY_SNOOZED_DISMISSED || reminds_again ? 2 : 1);
  g_assert_cmpuint (dismissed, ==, dismissal ? 1 : 0);
  /* On screen: the copy, or else the series' reminder alone (none while
   * snoozed, none once the series' reminder is dismissed). */
  g_assert_cmpuint (g_hash_table_size (self->shown), ==,
                    scenario == SERIES_SNOOZED || (dismissal && !reminds_again) ? 0 :
                    scenario == OTHER_SERIES_SHOWN || scenario == OTHER_SOURCE_SHOWN ? 2 : 1);
  if (scenario == COPY_CHECKED_FIRST)
    {
      g_autofree gchar *key = reminder_key (fired[0]);
      g_assert_cmpuint (withdrawn, ==, 1);
      g_assert_true (g_hash_table_contains (self->shown, key));
    }
  else if (scenario != SERIES_SNOOZED && (!dismissal || reminds_again))
    {
      g_autofree gchar *key = reminder_key (fired[1]);
      g_assert_true (g_hash_table_contains (self->shown, key));
    }
  /* The withdrawn copy is recorded once, and the record goes with the copy,
   * its meeting or its trigger time. */
  g_assert_cmpuint (recorded, ==, dismissal ? 1 : 0);
  g_assert_cmpuint (kept, ==, scenario == SERIES_DISMISSED || scenario == DISMISSED_RESTART ||
                              scenario == COPY_SNOOZED_DISMISSED || scenario == DISMISSED_CHANGED ? 1 : 0);

  e_reminder_data_free (fired[0]);
  e_reminder_data_free (fired[1]);
  g_slist_free_full (saved_past, e_reminder_data_free);
  saved_past = NULL;
  g_slist_free_full (saved_snoozed, e_reminder_data_free);
  saved_snoozed = NULL;
  stored_master = NULL;
  g_settings_set_strv (settings, "dismissed-reminder-copies", NULL);
}

static void
one_notification_per_occurrence (void)
{
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  g_autoptr (GApplication) app = g_application_new ("org.example.EventNotificationTest", G_APPLICATION_NON_UNIQUE);
  EReminderData *one = reminder ("work", NULL);
  EReminderData *two = reminder ("work", NULL);
  EReminderData *other = reminder ("work", NULL);
  g_autofree gchar *key = reminder_key (one);

  self->application = app;
  sent = withdrawn = dismissed = snoozed = 0;
  current_status = I_CAL_PARTSTAT_ACCEPTED;
  lookup_failure = cancelled_current = FALSE;
  account = "me@example.org";
  e_cal_component_alarm_instance_set_uid (e_reminder_data_get_instance (two), "second-alarm");
  e_cal_component_set_uid (e_reminder_data_get_component (other), "double-booked@example.org");
  saved_past = g_slist_append (saved_past, one);
  saved_past = g_slist_append (saved_past, two);
  saved_past = g_slist_append (saved_past, other);
  deliver_checked (self, one);
  deliver_checked (self, two);
  g_assert_cmpuint (sent, ==, 1);
  deliver_checked (self, other);
  g_assert_cmpuint (sent, ==, 2);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, 2);
  dismiss (self, key);
  g_assert_cmpuint (dismissed, ==, 2);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, 1);
  g_assert_cmpuint (g_slist_length (saved_past), ==, 1);
  g_assert_cmpstr (e_cal_component_get_uid (e_reminder_data_get_component (saved_past->data)), ==, "double-booked@example.org");
  g_slist_free_full (saved_past, e_reminder_data_free);
  saved_past = NULL;
}

static void
past_snooze_target_is_not_silently_replaced (void)
{
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  g_autoptr (GApplication) app = g_application_new ("org.example.PastSnoozeTest", G_APPLICATION_NON_UNIQUE);
  EReminderData *rd = reminder ("work", NULL);
  g_autofree gchar *key = reminder_key (rd);
  g_autoptr (GVariant) parameter = g_variant_ref_sink (g_variant_new ("(sx)", key, (gint64) -300));

  self->application = app;
  sent = withdrawn = dismissed = snoozed = 0;
  e_cal_component_alarm_instance_set_occur_start (e_reminder_data_get_instance (rd), 1);
  saved_past = g_slist_append (NULL, rd);
  g_hash_table_insert (self->shown, g_strdup (key), e_reminder_data_copy (rd));
  on_snooze_action (NULL, parameter, self);
  g_assert_cmpuint (snoozed, ==, 0);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, 1);
  g_assert_cmpuint (withdrawn, ==, 0);
  g_assert_cmpuint (sent, ==, 1); /* Explains why this exact time cannot be used. */
  g_slist_free_full (saved_past, e_reminder_data_free);
  saved_past = NULL;
}

static void
delimiter_ids_are_independent (void)
{
  EReminderData *a = reminder ("a|b", NULL), *b = reminder ("a", NULL);
  e_cal_component_set_uid (e_reminder_data_get_component (b), "b|test@example.org");
  g_autofree char *ka = reminder_key (a), *kb = reminder_key (b);
  g_assert_cmpstr (ka, !=, kb);
  g_assert_false (same_occurrence (a, b));
  e_reminder_data_free (a);
  e_reminder_data_free (b);
}
static void
stopping_detaches_application (void)
{
  g_autoptr (GApplication) app = g_application_new ("org.example.StopReminderTest", G_APPLICATION_NON_UNIQUE);
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  self->application = app;
  self->weak_application = TRUE;
  g_object_add_weak_pointer (G_OBJECT (app), (gpointer *) &self->application);
  g_object_set_data (G_OBJECT (app), "gcal-reminders", self);
  guint generation = self->generation;
  gcal_reminders_stop (self);
  g_assert_null (self->application);
  g_assert_null (g_object_get_data (G_OBJECT (app), "gcal-reminders"));
  g_assert_cmpuint (self->generation, >, generation);
}

static GcalReminders *
reminders_with_settings (GApplication *app,
                         GSettings    *settings)
{
  GcalReminders *self = g_object_new (GCAL_TYPE_REMINDERS, NULL);

  self->application = app;
  self->settings = g_object_ref (settings);
  g_signal_connect_object (settings, "changed::muted-notification-sources",
                           G_CALLBACK (on_muted_notification_sources_changed_cb), self, 0);
  return self;
}

static void
muted_source_sends_no_notification (void)
{
  const gchar *muted_uids[] = { "muted-source", NULL };
  g_autoptr (GApplication) app = g_application_new ("org.example.MutedSourceTest", G_APPLICATION_NON_UNIQUE);
  g_autoptr (GSettings) settings = g_settings_new ("org.gnome.calendar");
  g_autoptr (GcalReminders) self = reminders_with_settings (app, settings);
  EReminderData *muted_rd = reminder ("muted-source", NULL);
  EReminderData *other_rd = reminder ("other-source", NULL);

  sent = withdrawn = dismissed = snoozed = 0;
  current_status = I_CAL_PARTSTAT_ACCEPTED;
  lookup_failure = cancelled_current = FALSE;
  account = "me@example.org";
  g_settings_set_strv (settings, "muted-notification-sources", muted_uids);

  saved_past = g_slist_append (saved_past, e_reminder_data_copy (muted_rd));
  saved_past = g_slist_append (saved_past, e_reminder_data_copy (other_rd));

  deliver_checked (self, muted_rd);
  g_assert_cmpuint (sent, ==, 0);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, 0);

  deliver_checked (self, other_rd);
  g_assert_cmpuint (sent, ==, 1);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, 1);

  g_settings_set_strv (settings, "muted-notification-sources", NULL);
  e_reminder_data_free (muted_rd);
  e_reminder_data_free (other_rd);
  g_slist_free_full (saved_past, e_reminder_data_free);
  saved_past = NULL;
}

static void
muting_withdraws_shown_and_unmuting_resumes (void)
{
  const gchar *muted_uids[] = { "source", NULL };
  g_autoptr (GApplication) app = g_application_new ("org.example.MuteChangeTest", G_APPLICATION_NON_UNIQUE);
  g_autoptr (GSettings) settings = g_settings_new ("org.gnome.calendar");
  g_autoptr (GcalReminders) self = reminders_with_settings (app, settings);
  EReminderData *rd = reminder ("source", NULL);

  sent = withdrawn = dismissed = snoozed = 0;
  current_status = I_CAL_PARTSTAT_ACCEPTED;
  lookup_failure = cancelled_current = FALSE;
  account = "me@example.org";
  g_settings_set_strv (settings, "muted-notification-sources", NULL);

  saved_past = g_slist_append (NULL, e_reminder_data_copy (rd));
  deliver_checked (self, rd);
  g_assert_cmpuint (sent, ==, 1);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, 1);

  /* Muting the source takes down the notification already on screen. */
  g_settings_set_strv (settings, "muted-notification-sources", muted_uids);
  on_muted_notification_sources_changed_cb (settings, "muted-notification-sources", self);
  g_assert_cmpuint (withdrawn, ==, 1);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, 0);

  /* Both delivery paths remain silent while muted. */
  deliver_checked (self, rd);
  g_assert_cmpuint (sent, ==, 1);

  /* Unmuting lets the next trigger or watcher change deliver again. */
  g_settings_set_strv (settings, "muted-notification-sources", NULL);
  on_muted_notification_sources_changed_cb (settings, "muted-notification-sources", self);
  g_assert_cmpuint (withdrawn, ==, 1);
  deliver_checked (self, rd);
  g_assert_cmpuint (sent, ==, 2);

  e_reminder_data_free (rd);
  g_slist_free_full (saved_past, e_reminder_data_free);
  saved_past = NULL;
}

/* The reminders object must react to the real GSettings change signal, not
 * only when the handler is called by hand. */
static void
mute_change_signal_withdraws_shown (void)
{
  const gchar *muted_uids[] = { "source", NULL };
  g_autoptr (GApplication) app = g_application_new ("org.example.MuteSignalTest", G_APPLICATION_NON_UNIQUE);
  g_autoptr (GSettings) settings = g_settings_new ("org.gnome.calendar");
  g_autoptr (GcalReminders) self = reminders_with_settings (app, settings);
  GHashTableIter iter;
  gpointer shown_key, value;

  sent = withdrawn = dismissed = snoozed = 0;
  current_status = I_CAL_PARTSTAT_ACCEPTED;
  lookup_failure = cancelled_current = FALSE;
  account = "me@example.org";
  g_settings_set_strv (settings, "muted-notification-sources", NULL);

  saved_past = g_slist_append (saved_past, reminder ("source", NULL));
  saved_past = g_slist_append (saved_past, reminder ("other-source", NULL));
  deliver_checked (self, saved_past->data);
  deliver_checked (self, saved_past->next->data);
  g_assert_cmpuint (sent, ==, 2);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, 2);

  /* Change the setting itself so the "changed" signal does the work. */
  g_settings_set_strv (settings, "muted-notification-sources", muted_uids);
  for (gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
       withdrawn == 0 && g_get_monotonic_time () < deadline;)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }

  g_assert_cmpuint (withdrawn, ==, 1);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, 1);
  g_hash_table_iter_init (&iter, self->shown);
  g_assert_true (g_hash_table_iter_next (&iter, &shown_key, &value));
  g_assert_cmpstr (e_reminder_data_get_source_uid (value), ==, "other-source");

  g_settings_set_strv (settings, "muted-notification-sources", NULL);
  g_slist_free_full (saved_past, e_reminder_data_free);
  saved_past = NULL;
}

static void
describe_when_negative_rounding (void)
{
  gint64 now = g_get_real_time () / G_USEC_PER_SEC;
  EReminderData *rd = reminder ("source", NULL);
  ECalComponentAlarmInstance *instance = e_reminder_data_get_instance (rd);

  e_cal_component_alarm_instance_set_occur_start (instance, now - 45);
  e_cal_component_alarm_instance_set_occur_end (instance, now + 3555);
  g_autofree gchar *started_one = describe_when (rd);
  g_assert_true (g_str_has_prefix (started_one, "Started 1 minute ago"));

  e_cal_component_alarm_instance_set_occur_start (instance, now - 20);
  g_autofree gchar *just_now = describe_when (rd);
  g_assert_true (g_str_has_prefix (just_now, "Now"));

  e_cal_component_alarm_instance_set_occur_start (instance, now + 45);
  g_autofree gchar *in_one = describe_when (rd);
  g_assert_true (g_str_has_prefix (in_one, "In 1 minute"));

  e_reminder_data_free (rd);
}

static void
withdraw_normalized_and_future (void)
{
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  g_autoptr (GApplication) app = g_application_new ("org.example.WithdrawNormTest", G_APPLICATION_NON_UNIQUE);
  self->application = app;
  g_object_set_data (G_OBJECT (app), "gcal-reminders", self);
  sent = withdrawn = dismissed = 0;

  /* Zoned override at 2026-11-05 10:00 America/New_York == 2026-11-05T15:00:00Z. */
  g_autoptr (ECalComponent) ny_comp = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:ny@example.org\r\nSUMMARY:NY Sync\r\n"
    "RECURRENCE-ID;TZID=America/New_York:20261105T100000\r\n"
    "DTSTART;TZID=America/New_York:20261105T100000\r\n"
    "DTEND;TZID=America/New_York:20261105T110000\r\nEND:VEVENT\r\n");
  ECalComponentAlarmInstance *ny_inst = e_cal_component_alarm_instance_new ("a1", 1793889900, 1793890800, 1793894400);
  EReminderData *ny_rd = e_reminder_data_new ("source", ny_comp, ny_inst);
  e_cal_component_alarm_instance_free (ny_inst);
  g_hash_table_insert (self->shown, reminder_key (ny_rd), e_reminder_data_copy (ny_rd));
  saved_past = g_slist_append (saved_past, ny_rd);

  /* Withdrawing by equivalent UTC RECURRENCE-ID must match the zoned reminder. */
  gcal_reminders_withdraw_event (app, "source", "ny@example.org", "20261105T150000Z", 0, GCAL_RECURRENCE_MOD_THIS_ONLY);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, 0);
  g_assert_cmpuint (dismissed, ==, 1);

  /* THIS_AND_FUTURE removes occurrences at/after the cutoff and keeps earlier ones. */
  EReminderData *early = reminder ("source", "20261104T100000Z");
  EReminderData *at = reminder ("source", "20261105T100000Z");
  EReminderData *late = reminder ("source", "20261112T100000Z");
  e_cal_component_alarm_instance_set_occur_start (e_reminder_data_get_instance (early), 1793786400);
  e_cal_component_alarm_instance_set_occur_start (e_reminder_data_get_instance (at), 1793872800);
  e_cal_component_alarm_instance_set_occur_start (e_reminder_data_get_instance (late), 1794477600);
  EReminderData *series_rds[] = { early, at, late };
  for (guint i = 0; i < G_N_ELEMENTS (series_rds); i++)
    {
      g_hash_table_insert (self->shown, reminder_key (series_rds[i]), e_reminder_data_copy (series_rds[i]));
      saved_past = g_slist_append (saved_past, series_rds[i]);
    }
  gcal_reminders_withdraw_event (app, "source", "test@example.org", "20261105T100000Z", 1793872800,
                                 GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  g_autofree gchar *early_key = reminder_key (early);
  g_assert_cmpuint (g_hash_table_size (self->shown), ==, 1);
  g_assert_true (g_hash_table_contains (self->shown, early_key));
  g_assert_cmpuint (dismissed, ==, 3);

  g_slist_free_full (saved_past, e_reminder_data_free);
  saved_past = NULL;
}

static void
on_app_activate (GApplication *app,
                 gpointer      user_data)
{
}

static void
on_open_event_activated (GSimpleAction *action,
                         GVariant      *parameter,
                         gpointer       user_data)
{
  gchar **out = user_data;
  g_free (*out);
  *out = g_variant_dup_string (parameter, NULL);
}

static void
inflight_dedup_and_open_generated_rid (void)
{
  g_autoptr (GcalReminders) self = g_object_new (GCAL_TYPE_REMINDERS, NULL);
  g_autoptr (GApplication) app = g_application_new (NULL, G_APPLICATION_NON_UNIQUE);
  g_autofree gchar *opened_uuid = NULL;
  EReminderData *rd = reminder ("source", NULL);

  self->application = app;
  g_atomic_int_set (&lookups, 0);
  current_status = I_CAL_PARTSTAT_ACCEPTED;
  lookup_failure = cancelled_current = lookup_absent = FALSE;
  account = "me@example.org";
  e_cal_component_alarm_instance_set_rid (e_reminder_data_get_instance (rd), "20261112T100000Z");

  /* Queuing the same key twice while in flight runs only one worker lookup. */
  queue_reminder_check (self, rd, REMINDER_RECHECK, 0);
  queue_reminder_check (self, rd, REMINDER_RECHECK, 0);
  wait_for_checks_idle (self);
  g_assert_cmpint (g_atomic_int_get (&lookups), ==, 1);

  /* Direct on_changed_cb with NULL application must not zero refresh_timer. */
  self->application = NULL;
  self->refresh_timer = 42;
  on_changed_cb (NULL, self);
  g_assert_cmpuint (self->refresh_timer, ==, 42);
  self->refresh_timer = 0;

  /* on_open_action passes :rid for generated recurring occurrences. */
  g_signal_connect (app, "activate", G_CALLBACK (on_app_activate), NULL);
  g_assert_true (g_application_register (app, NULL, NULL));
  self->application = app;
  g_autoptr (GSimpleAction) open_action = g_simple_action_new ("open-event", G_VARIANT_TYPE_STRING);
  g_signal_connect (open_action, "activate", G_CALLBACK (on_open_event_activated), &opened_uuid);
  g_action_map_add_action (G_ACTION_MAP (app), G_ACTION (open_action));
  g_autofree gchar *key = reminder_key (rd);
  g_hash_table_insert (self->shown, g_strdup (key), e_reminder_data_copy (rd));
  g_autoptr (GVariant) param = g_variant_ref_sink (g_variant_new_string (key));
  on_open_action (NULL, param, self);
  g_assert_cmpstr (opened_uuid, ==, "source:test@example.org:20261112T100000Z");
  e_reminder_data_free (rd);
}

/* Unit test for the real gcal_reminder_lookup_current() in gcal-reminder-utils.c. */
static const gchar *ru_master_ics;
static const gchar *ru_override_ics;
static ICalTimezone *ru_default_zone;

static gboolean
test_ru_get_object_sync (ECalClient     *client,
                         const gchar    *uid,
                         const gchar    *rid,
                         ICalComponent **out_icalcomp,
                         GCancellable   *cancellable,
                         GError        **error)
{
  if (rid && *rid && ru_override_ics)
    {
      *out_icalcomp = i_cal_component_new_from_string (ru_override_ics);
      return TRUE;
    }
  if (rid && *rid)
    {
      g_set_error_literal (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND, "Not found");
      return FALSE;
    }
  if (ru_master_ics)
    {
      *out_icalcomp = i_cal_component_new_from_string (ru_master_ics);
      return TRUE;
    }
  g_set_error_literal (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND, "Not found");
  return FALSE;
}

static ICalTimezone *
test_ru_get_default_timezone (ECalClient *client)
{
  return ru_default_zone ?: i_cal_timezone_get_utc_timezone ();
}

ICalParameterPartstat test_ru_get_response (ICalComponent *event, const gchar *email);
gboolean test_ru_set_response (ICalComponent *event, const gchar *email, ICalParameterPartstat status);
gboolean test_ru_lookup_current (ECalClient *client, ICalComponent *event, ICalComponent **out, GCancellable *cancellable, GError **error);
gchar *test_ru_dup_account_email (ECalClient *client);
GDateTime *test_ru_datetime (gint64 seconds);

#define gcal_reminder_get_response test_ru_get_response
#define gcal_reminder_set_response test_ru_set_response
#define gcal_reminder_lookup_current test_ru_lookup_current
#define gcal_reminder_dup_account_email test_ru_dup_account_email
#define gcal_reminder_datetime test_ru_datetime
#define e_cal_client_get_object_sync test_ru_get_object_sync
#define e_cal_client_get_default_timezone test_ru_get_default_timezone
#include "utils/gcal-reminder-utils.c"
#undef gcal_reminder_get_response
#undef gcal_reminder_set_response
#undef gcal_reminder_lookup_current
#undef gcal_reminder_dup_account_email
#undef gcal_reminder_datetime
#undef e_cal_client_get_object_sync
#undef e_cal_client_get_default_timezone

static void
lookup_current_zoned_and_all_day (void)
{
  g_autoptr (ICalComponent) out = NULL;
  g_autoptr (GError) error = NULL;

  ru_default_zone = i_cal_timezone_get_builtin_timezone ("America/New_York");
  ru_override_ics = NULL;

  /* 1. Zoned recurring series validated via TZID and equivalent UTC RECURRENCE-ID. */
  ru_master_ics =
    "BEGIN:VEVENT\r\nUID:zoned@example.org\r\nSUMMARY:NY Daily\r\n"
    "DTSTART;TZID=America/New_York:20261105T100000\r\n"
    "DTEND;TZID=America/New_York:20261105T110000\r\n"
    "RRULE:FREQ=DAILY;COUNT=5\r\nEND:VEVENT\r\n";

  g_autoptr (ICalComponent) req_ny = i_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:zoned@example.org\r\n"
    "RECURRENCE-ID;TZID=America/New_York:20261106T100000\r\n"
    "DTSTART;TZID=America/New_York:20261106T100000\r\nEND:VEVENT\r\n");
  g_assert_true (test_ru_lookup_current (test_client, req_ny, &out, NULL, &error));
  g_assert_no_error (error);
  g_assert_nonnull (out);
  g_clear_object (&out);

  g_autoptr (ICalComponent) req_utc = i_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:zoned@example.org\r\n"
    "RECURRENCE-ID:20261106T150000Z\r\n"
    "DTSTART:20261106T150000Z\r\nEND:VEVENT\r\n");
  g_assert_true (test_ru_lookup_current (test_client, req_utc, &out, NULL, &error));
  g_assert_no_error (error);
  g_assert_nonnull (out);
  g_clear_object (&out);

  /* Non-member occurrence (past COUNT=5) must be rejected. */
  g_autoptr (ICalComponent) req_bad = i_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:zoned@example.org\r\n"
    "RECURRENCE-ID:20261120T150000Z\r\n"
    "DTSTART:20261120T150000Z\r\nEND:VEVENT\r\n");
  g_assert_false (test_ru_lookup_current (test_client, req_bad, &out, NULL, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  g_clear_error (&error);

  /* 2. All-day recurring series without DTEND (+1 day adjustment). */
  ru_master_ics =
    "BEGIN:VEVENT\r\nUID:allday@example.org\r\nSUMMARY:All Day\r\n"
    "DTSTART;VALUE=DATE:20261105\r\n"
    "RRULE:FREQ=DAILY;COUNT=5\r\nEND:VEVENT\r\n";
  g_autoptr (ICalComponent) req_date = i_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:allday@example.org\r\n"
    "RECURRENCE-ID;VALUE=DATE:20261106\r\n"
    "DTSTART;VALUE=DATE:20261106\r\nEND:VEVENT\r\n");
  g_assert_true (test_ru_lookup_current (test_client, req_date, &out, NULL, &error));
  g_assert_no_error (error);
  g_assert_nonnull (out);
  g_clear_object (&out);

  /* 3. VCALENDAR child override matched by normalized instant across TZID vs UTC. */
  ru_master_ics =
    "BEGIN:VCALENDAR\r\nVERSION:2.0\r\n"
    "BEGIN:VEVENT\r\nUID:zoned@example.org\r\nSUMMARY:NY Daily\r\n"
    "DTSTART;TZID=America/New_York:20261105T100000\r\n"
    "DTEND;TZID=America/New_York:20261105T110000\r\n"
    "RRULE:FREQ=DAILY;COUNT=5\r\nEND:VEVENT\r\n"
    "BEGIN:VEVENT\r\nUID:zoned@example.org\r\nSUMMARY:NY Daily\r\n"
    "RECURRENCE-ID;TZID=America/New_York:20261106T100000\r\n"
    "DTSTART;TZID=America/New_York:20261106T100000\r\n"
    "DTEND;TZID=America/New_York:20261106T110000\r\n"
    "STATUS:CANCELLED\r\nEND:VEVENT\r\n"
    "END:VCALENDAR\r\n";
  g_assert_true (test_ru_lookup_current (test_client, req_utc, &out, NULL, &error));
  g_assert_no_error (error);
  g_assert_nonnull (out);
  g_assert_cmpint (i_cal_component_get_status (out), ==, I_CAL_STATUS_CANCELLED);
  g_clear_object (&out);

  ru_master_ics = NULL;
  ru_default_zone = NULL;
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_autoptr (ESource) source = e_source_new_with_uid ("source", NULL, NULL);
  test_client = g_object_new (E_TYPE_CAL_CLIENT, "source", source, "source-type", E_CAL_CLIENT_SOURCE_TYPE_EVENTS, NULL);
  g_autoptr (ESource) local_source = e_source_new_with_uid ("local-source", NULL, NULL);
  e_source_backend_set_backend_name (e_source_get_extension (local_source, E_SOURCE_EXTENSION_CALENDAR), "local");
  local_client = g_object_new (E_TYPE_CAL_CLIENT, "source", local_source, "source-type", E_CAL_CLIENT_SOURCE_TYPE_EVENTS, NULL);
  g_test_add_data_func ("/declined-reminders/current-decline", GUINT_TO_POINTER (0), validation);
  g_test_add_data_func ("/declined-reminders/accepted", GUINT_TO_POINTER (1), validation);
  g_test_add_data_func ("/declined-reminders/failed-lookup", GUINT_TO_POINTER (2), validation);
  g_test_add_data_func ("/declined-reminders/snoozed-decline", GUINT_TO_POINTER (3), validation);
  g_test_add_data_func ("/declined-reminders/other-account", GUINT_TO_POINTER (4), validation);
  g_test_add_data_func ("/declined-reminders/stale-check", GUINT_TO_POINTER (5), validation);
  g_test_add_data_func ("/declined-reminders/cancelled", GUINT_TO_POINTER (6), validation);
  g_test_add_data_func ("/declined-reminders/no-repeat", GUINT_TO_POINTER (7), validation);
  g_test_add_data_func ("/declined-reminders/dismiss-during-check", GUINT_TO_POINTER (8), validation);
  g_test_add_data_func ("/declined-reminders/shown-declined-still-silent", GUINT_TO_POINTER (9), validation);
  g_test_add_data_func ("/declined-reminders/server-miss-keeps-reminder", GUINT_TO_POINTER (10), validation);
  g_test_add_data_func ("/declined-reminders/local-miss-dismisses", GUINT_TO_POINTER (11), validation);
  g_test_add_data_func ("/declined-reminders/withdraw-occurrence", GUINT_TO_POINTER (0), withdraw_scope);
  g_test_add_data_func ("/declined-reminders/withdraw-series", GUINT_TO_POINTER (1), withdraw_scope);
  g_test_add_func ("/declined-reminders/ended-from-previous-run", ended_past);
  g_test_add_data_func ("/reminders/server-miss/upcoming-online-kept", GUINT_TO_POINTER (MISS_UPCOMING_ONLINE), refresh_after_server_miss);
  g_test_add_data_func ("/reminders/server-miss/ended-online-dropped", GUINT_TO_POINTER (MISS_ENDED_ONLINE), refresh_after_server_miss);
  g_test_add_data_func ("/reminders/server-miss/ended-offline-kept", GUINT_TO_POINTER (MISS_ENDED_OFFLINE), refresh_after_server_miss);
  g_test_add_data_func ("/reminders/server-miss/ended-went-offline-kept", GUINT_TO_POINTER (MISS_ENDED_WENT_OFFLINE), refresh_after_server_miss);
  g_test_add_func ("/declined-reminders/timezone-occurrence-ownership", timezone_occurrence);
  g_test_add_func ("/declined-reminders/follows-machine-timezone", reminder_follows_machine_timezone);
  g_test_add_data_func ("/snooze/one-event/five-minutes", GINT_TO_POINTER (300), snooze_one_event_occurrence);
  g_test_add_data_func ("/snooze/one-event/ten-minutes", GINT_TO_POINTER (600), snooze_one_event_occurrence);
  g_test_add_data_func ("/snooze/one-event/five-before-start", GINT_TO_POINTER (-300), snooze_one_event_occurrence);
  g_test_add_data_func ("/snooze/one-event/at-start", GINT_TO_POINTER (0), snooze_one_event_occurrence);
  g_test_add_data_func ("/reminders/fixed-copy/copied", GUINT_TO_POINTER (FIXED_COPIED), fixed_reminder_copy);
  g_test_add_data_func ("/reminders/fixed-copy/changed", GUINT_TO_POINTER (FIXED_CHANGED), fixed_reminder_copy);
  g_test_add_data_func ("/reminders/fixed-copy/copied-and-own", GUINT_TO_POINTER (FIXED_COPIED_AND_OWN), fixed_reminder_copy);
  g_test_add_data_func ("/reminders/fixed-copy/override-only", GUINT_TO_POINTER (FIXED_OVERRIDE_ONLY), fixed_reminder_copy);
  g_test_add_data_func ("/reminders/fixed-copy/series-declined", GUINT_TO_POINTER (FIXED_SERIES_DECLINED), fixed_reminder_copy);
  g_test_add_data_func ("/reminders/fixed-copy/series-cancelled", GUINT_TO_POINTER (FIXED_SERIES_CANCELLED), fixed_reminder_copy);
  g_test_add_data_func ("/reminders/fixed-copy/series-unreadable", GUINT_TO_POINTER (FIXED_SERIES_UNREADABLE), fixed_reminder_copy);
  g_test_add_data_func ("/reminders/fixed-copy/relative-copied", GUINT_TO_POINTER (RELATIVE_COPIED), fixed_reminder_copy);
  g_test_add_data_func ("/reminders/fixed-copy/lookup-answers-override", GUINT_TO_POINTER (FIXED_LOOKUP_OVERRIDE), fixed_reminder_copy);
  g_test_add_data_func ("/reminders/fixed-copy/missed-at-start", GUINT_TO_POINTER (MISSED_AT_START), fixed_copy_after_trigger);
  g_test_add_data_func ("/reminders/fixed-copy/series-check-failed", GUINT_TO_POINTER (SERIES_CHECK_FAILED), fixed_copy_after_trigger);
  g_test_add_data_func ("/reminders/fixed-copy/copy-checked-first", GUINT_TO_POINTER (COPY_CHECKED_FIRST), fixed_copy_after_trigger);
  g_test_add_data_func ("/reminders/fixed-copy/series-snoozed", GUINT_TO_POINTER (SERIES_SNOOZED), fixed_copy_after_trigger);
  g_test_add_data_func ("/reminders/fixed-copy/other-series-reminder-shown", GUINT_TO_POINTER (OTHER_SERIES_SHOWN), fixed_copy_after_trigger);
  g_test_add_data_func ("/reminders/fixed-copy/other-calendar-reminder-shown", GUINT_TO_POINTER (OTHER_SOURCE_SHOWN), fixed_copy_after_trigger);
  g_test_add_data_func ("/reminders/fixed-copy/series-dismissed", GUINT_TO_POINTER (SERIES_DISMISSED), fixed_copy_after_trigger);
  g_test_add_data_func ("/reminders/fixed-copy/series-dismissed-restart", GUINT_TO_POINTER (DISMISSED_RESTART), fixed_copy_after_trigger);
  g_test_add_data_func ("/reminders/fixed-copy/series-dismissed-copy-dropped", GUINT_TO_POINTER (DISMISSED_PRUNED), fixed_copy_after_trigger);
  g_test_add_data_func ("/reminders/fixed-copy/series-dismissed-meeting-over", GUINT_TO_POINTER (DISMISSED_ENDED), fixed_copy_after_trigger);
  g_test_add_data_func ("/reminders/fixed-copy/series-dismissed-copy-retriggered", GUINT_TO_POINTER (DISMISSED_RETRIGGERED), fixed_copy_after_trigger);
  g_test_add_data_func ("/reminders/fixed-copy/snoozed-copy-dismissed-with-series", GUINT_TO_POINTER (COPY_SNOOZED_DISMISSED), fixed_copy_after_trigger);
  g_test_add_data_func ("/reminders/fixed-copy/series-dismissed-copy-changed", GUINT_TO_POINTER (DISMISSED_CHANGED), fixed_copy_after_trigger);
  g_test_add_func ("/snooze/one-notification-per-occurrence", one_notification_per_occurrence);
  g_test_add_func ("/snooze/past-target-is-not-substituted", past_snooze_target_is_not_silently_replaced);
  g_test_add_func ("/snooze/delimiter-identifiers", delimiter_ids_are_independent);
  g_test_add_func ("/reminders/stop", stopping_detaches_application);
  g_test_add_func ("/reminders/muted-source-sends-nothing", muted_source_sends_no_notification);
  g_test_add_func ("/reminders/mute-withdraws-unmute-resumes", muting_withdraws_shown_and_unmuting_resumes);
  g_test_add_func ("/reminders/mute-change-signal-withdraws", mute_change_signal_withdraws_shown);
  g_test_add_func ("/reminders/describe-when-negative-rounding", describe_when_negative_rounding);
  g_test_add_func ("/reminders/withdraw-normalized-and-future", withdraw_normalized_and_future);
  g_test_add_func ("/reminders/inflight-dedup-and-open-rid", inflight_dedup_and_open_generated_rid);
  g_test_add_func ("/reminders/lookup-current-zoned-and-all-day", lookup_current_zoned_and_all_day);
  int result = g_test_run ();
  g_object_unref (test_client);
  g_object_unref (local_client);
  return result;
}
