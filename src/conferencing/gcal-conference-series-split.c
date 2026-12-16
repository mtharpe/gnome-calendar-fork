/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-series-split.h"
#include "gcal-event.h"
#include "gcal-conference-types.h"
#include "gcal-utils.h"
#include <libical/ical.h>

#define MAX_RECURRENCE_STEPS 100000

typedef struct
{
  ECalRecurResolveTimezoneCb resolver;
  gpointer resolver_data;
  ICalTimezone *default_zone;
  const icaltimezone *source_zone, *desired_zone;
  const char *desired_tzid;
  gboolean is_date;
  gint day_shift, clock_shift;
} SplitContext;

static gboolean
unsupported (GError **error, const char *message)
{
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, message); return FALSE;
}

static icalcomponent *
native (ECalComponent *event)
{
  return i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (event)));
}

static ECalComponent *
clone_event (ECalComponent *event)
{
  return e_cal_component_new_from_icalcomponent (i_cal_component_clone (e_cal_component_get_icalcomponent (event)));
}

static ICalTimezone *
resolve_zone_object (const char *tzid, gpointer data, GCancellable *cancel, GError **error)
{
  SplitContext *context = data;
  ICalTimezone *zone = NULL;
  if (!tzid || !*tzid) zone = context->default_zone;
  else if (g_str_equal (tzid, "UTC")) zone = i_cal_timezone_get_utc_timezone ();
  else
    {
      zone = context->resolver ? context->resolver (tzid, context->resolver_data, cancel, error) : NULL;
      if (!zone && !(error && *error)) zone = i_cal_timezone_get_builtin_timezone (tzid);
      if (!zone && !(error && *error)) zone = i_cal_timezone_get_builtin_timezone_from_tzid (tzid);
    }
  if (!zone && !(error && *error)) unsupported (error, "The series timezone cannot be resolved safely");
  return zone;
}

static const icaltimezone *
resolve_zone (SplitContext *context, const char *tzid, GError **error)
{
  ICalTimezone *zone = resolve_zone_object (tzid, context, NULL, error);
  return zone ? i_cal_object_get_native (I_CAL_OBJECT (zone)) : NULL;
}

static gboolean
property_time (SplitContext *context, icalproperty *property, struct icaltimetype *out, GError **error)
{
  if (!property) return unsupported (error, "The series is missing a required date or recurrence identity");
  icalproperty_kind kind = icalproperty_isa (property);
  if (kind == ICAL_RDATE_PROPERTY)
    {
      struct icaldatetimeperiodtype date = icalproperty_get_rdate (property);
      if (!icalperiodtype_is_null_period (date.period)) return unsupported (error, "Period RDATE values cannot be split safely");
      *out = date.time;
    }
  else
    {
      icalvalue *value = icalproperty_get_value (property);
      *out = icalvalue_isa (value) == ICAL_DATE_VALUE ? icalvalue_get_date (value) : icalvalue_get_datetime (value);
    }
  if (icaltime_is_null_time (*out) || !icaltime_is_valid_time (*out) || out->year < 1 || out->year > 9999)
    return unsupported (error, "The series contains an invalid date");
  icalparameter *tz = icalproperty_get_first_parameter (property, ICAL_TZID_PARAMETER);
  const icaltimezone *zone = icaltime_is_utc (*out) ? icaltimezone_get_utc_timezone () :
    resolve_zone (context, tz ? icalparameter_get_tzid (tz) : NULL, error);
  if (!zone) return FALSE;
  icaltime_set_timezone (out, zone);
  return TRUE;
}

static gboolean
read_time (SplitContext *context, ECalComponent *event, icalproperty_kind kind, struct icaltimetype *out, GError **error)
{
  return property_time (context, icalcomponent_get_first_property (native (event), kind), out, error);
}

static char *
canonical_time (struct icaltimetype time)
{
  if (!time.is_date) time = icaltime_convert_to_zone (time, icaltimezone_get_utc_timezone ());
  return icaltime_as_ical_string_r (time);
}

static gint
compare_time (struct icaltimetype a, struct icaltimetype b)
{
  g_autofree char *x = canonical_time (a), *y = canonical_time (b);
  return g_strcmp0 (x, y);
}

static ICalTime *
glib_time (SplitContext *context, struct icaltimetype time)
{
  g_autofree char *text = icaltime_as_ical_string_r (time);
  ICalTime *result = i_cal_time_new_from_string (text);
  if (time.zone && !time.is_date)
    {
      const char *loc = icaltimezone_get_location ((icaltimezone *) time.zone);
      const char *tzid = icaltimezone_get_tzid ((icaltimezone *) time.zone);
      ICalTimezone *zone = NULL;
      if (icaltime_is_utc (time))
        zone = i_cal_timezone_get_utc_timezone ();
      else
        {
          if (loc && *loc)
            zone = resolve_zone_object (loc, context, NULL, NULL);
          if (!zone && tzid && *tzid)
            zone = resolve_zone_object (tzid, context, NULL, NULL);
        }
      if (zone) i_cal_time_set_timezone (result, zone);
    }
  return result;
}

static void
remove_properties (icalcomponent *event, icalproperty_kind kind)
{
  icalproperty *property;
  while ((property = icalcomponent_get_first_property (event, kind)))
    { icalcomponent_remove_property (event, property); icalproperty_free (property); }
}

static void
write_time (ECalComponent *event, icalproperty_kind kind, struct icaltimetype time, const char *tzid)
{
  icalcomponent *ical = native (event);
  remove_properties (ical, kind);
  icalproperty *property = kind == ICAL_DTSTART_PROPERTY ? icalproperty_new_dtstart (time) :
                           kind == ICAL_DTEND_PROPERTY ? icalproperty_new_dtend (time) :
                                                       icalproperty_new_recurrenceid (time);
  if (!time.is_date && !icaltime_is_utc (time) && tzid && *tzid)
    icalproperty_add_parameter (property, icalparameter_new_tzid (tzid));
  icalcomponent_add_property (ical, property);
}

static struct icaltimetype
transformed (SplitContext *context, struct icaltimetype old)
{
  if (old.is_date)
    { icaltime_adjust (&old, context->day_shift, 0, 0, 0); return old; }
  old = icaltime_convert_to_zone (old, (icaltimezone *) context->source_zone);
  icaltime_adjust (&old, context->day_shift, 0, 0, context->clock_shift);
  icaltime_set_timezone (&old, context->desired_zone);
  return old;
}

static gboolean
valid_wall_time (struct icaltimetype time)
{
  if (time.is_date || icaltime_is_utc (time)) return TRUE;
  struct icaltimetype utc = icaltime_convert_to_zone (time, icaltimezone_get_utc_timezone ());
  struct icaltimetype back = icaltime_convert_to_zone (utc, (icaltimezone *) time.zone);
  return time.year == back.year && time.month == back.month && time.day == back.day &&
         time.hour == back.hour && time.minute == back.minute && time.second == back.second;
}

static gint
component_order (gconstpointer a, gconstpointer b, gpointer data)
{
  ECalComponent *x = *(ECalComponent * const *) a, *y = *(ECalComponent * const *) b;
  if (!e_cal_component_is_instance (x)) return e_cal_component_is_instance (y) ? -1 : 0;
  if (!e_cal_component_is_instance (y)) return 1;
  struct icaltimetype first, second;
  if (!read_time (data, x, ICAL_RECURRENCEID_PROPERTY, &first, NULL) ||
      !read_time (data, y, ICAL_RECURRENCEID_PROPERTY, &second, NULL)) return 0;
  return compare_time (first, second);
}

static gint
civil_day (struct icaltimetype time)
{
  GDate date;
  g_date_clear (&date, 1); g_date_set_dmy (&date, time.day, time.month, time.year);
  return g_date_get_julian (&date);
}

static char *
property_text (ECalComponent *event, icalproperty_kind kind)
{
  GString *text = g_string_new (NULL);
  for (icalproperty *p = icalcomponent_get_first_property (native (event), kind); p;
       p = icalcomponent_get_next_property (native (event), kind))
    g_string_append (text, icalproperty_as_ical_string (p));
  return g_string_free (text, FALSE);
}

static void
copy_properties (ECalComponent *target, ECalComponent *source, icalproperty_kind kind)
{
  remove_properties (native (target), kind);
  for (icalproperty *p = icalcomponent_get_first_property (native (source), kind); p;
       p = icalcomponent_get_next_property (native (source), kind))
    icalcomponent_add_property (native (target), icalproperty_new_clone (p));
}

/* What a reminder does. EDS gives every copy of an alarm its own
 * X-EVOLUTION-ALARM-UID, so an inherited reminder never matches byte-wise. */
static char *
alarm_definition (icalcomponent *alarm)
{
  icalcomponent *copy = icalcomponent_new_clone (alarm);
  /* ACKNOWLEDGED is dismissal state EDS stamps on the stored alarm, not part
   * of what the user set up. */
  remove_properties (copy, ICAL_ACKNOWLEDGED_PROPERTY);
  for (icalproperty *p = icalcomponent_get_first_property (copy, ICAL_X_PROPERTY); p; )
    {
      icalproperty *next = icalcomponent_get_next_property (copy, ICAL_X_PROPERTY);
      if (!g_strcmp0 (icalproperty_get_x_name (p), "X-EVOLUTION-ALARM-UID"))
        { icalcomponent_remove_property (copy, p); icalproperty_free (p); }
      p = next;
    }
  char *serialized = icalcomponent_as_ical_string_r (copy);
  icalcomponent_free (copy);
  return serialized;
}

static char *
alarms_text (ECalComponent *event)
{
  GString *text = g_string_new (NULL);
  for (icalcomponent *alarm = icalcomponent_get_first_component (native (event), ICAL_VALARM_COMPONENT); alarm;
       alarm = icalcomponent_get_next_component (native (event), ICAL_VALARM_COMPONENT))
    {
      g_autofree char *serialized = alarm_definition (alarm);
      g_string_append (text, serialized);
    }
  return g_string_free (text, FALSE);
}

static gboolean
fixed_time_alarm (icalcomponent *alarm)
{
  icalproperty *trigger = icalcomponent_get_first_property (alarm, ICAL_TRIGGER_PROPERTY);
  return trigger && !icaltime_is_null_time (icalproperty_get_trigger (trigger).time);
}

static gboolean
has_fixed_time_alarm (ECalComponent *event)
{
  for (icalcomponent *alarm = icalcomponent_get_first_component (native (event), ICAL_VALARM_COMPONENT); alarm;
       alarm = icalcomponent_get_next_component (native (event), ICAL_VALARM_COMPONENT))
    if (fixed_time_alarm (alarm)) return TRUE;
  return FALSE;
}

/* EDS fires a fixed-time reminder once per calendar object, not per meeting.
 * When the past series keeps the source's fixed-time reminder, drop the future
 * copies of it; one the user added only to the future series stays. */
static void
drop_copied_fixed_time_alarms (ECalComponent *event, ECalComponent *source)
{
  g_autoptr (GHashTable) kept = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  for (icalcomponent *alarm = icalcomponent_get_first_component (native (source), ICAL_VALARM_COMPONENT); alarm;
       alarm = icalcomponent_get_next_component (native (source), ICAL_VALARM_COMPONENT))
    if (fixed_time_alarm (alarm)) g_hash_table_add (kept, alarm_definition (alarm));
  GSList *copies = NULL;
  for (icalcomponent *alarm = icalcomponent_get_first_component (native (event), ICAL_VALARM_COMPONENT); alarm;
       alarm = icalcomponent_get_next_component (native (event), ICAL_VALARM_COMPONENT))
    {
      g_autofree char *definition = fixed_time_alarm (alarm) ? alarm_definition (alarm) : NULL;
      if (definition && g_hash_table_contains (kept, definition)) copies = g_slist_prepend (copies, alarm);
    }
  for (GSList *l = copies; l; l = l->next)
    { icalcomponent_remove_component (native (event), l->data); icalcomponent_free (l->data); }
  g_slist_free (copies);
}

void
gcal_conference_series_split_drop_copied_fixed_alarms (ECalComponent *future, ECalComponent *past_master)
{
  g_return_if_fail (E_IS_CAL_COMPONENT (future) && E_IS_CAL_COMPONENT (past_master));
  drop_copied_fixed_time_alarms (future, past_master);
}

gboolean
gcal_conference_series_split_keeps_fixed_alarm (ECalComponent *master, ECalComponent *event, const char *alarm_uid)
{
  g_return_val_if_fail (E_IS_CAL_COMPONENT (master) && E_IS_CAL_COMPONENT (event), FALSE);
  g_autofree char *wanted = NULL;
  for (icalcomponent *alarm = icalcomponent_get_first_component (native (event), ICAL_VALARM_COMPONENT); alarm && !wanted;
       alarm = icalcomponent_get_next_component (native (event), ICAL_VALARM_COMPONENT))
    {
      icalproperty *p = icalcomponent_get_first_property (alarm, ICAL_X_PROPERTY);
      while (p && g_strcmp0 (icalproperty_get_x_name (p), "X-EVOLUTION-ALARM-UID"))
        p = icalcomponent_get_next_property (alarm, ICAL_X_PROPERTY);
      if (p && alarm_uid && !g_strcmp0 (icalproperty_get_x (p), alarm_uid) && fixed_time_alarm (alarm))
        wanted = alarm_definition (alarm);
    }
  if (!wanted)
    return FALSE;
  for (icalcomponent *alarm = icalcomponent_get_first_component (native (master), ICAL_VALARM_COMPONENT); alarm;
       alarm = icalcomponent_get_next_component (native (master), ICAL_VALARM_COMPONENT))
    {
      g_autofree char *definition = fixed_time_alarm (alarm) ? alarm_definition (alarm) : NULL;
      if (definition && g_str_equal (definition, wanted))
        return TRUE;
    }
  return FALSE;
}

static gint64
fixed_alarm_time (icalcomponent *alarm)
{
  struct icaltimetype at = icalproperty_get_trigger (icalcomponent_get_first_property (alarm, ICAL_TRIGGER_PROPERTY)).time;
  /* RFC 5545 requires UTC for an absolute trigger; read anything else as UTC. */
  return icaltime_as_timet_with_zone (at, at.zone ? at.zone : icaltimezone_get_utc_timezone ());
}

static void
add_fixed_definitions (GHashTable *set, ECalComponent *event)
{
  for (icalcomponent *alarm = icalcomponent_get_first_component (native (event), ICAL_VALARM_COMPONENT); alarm;
       alarm = icalcomponent_get_next_component (native (event), ICAL_VALARM_COMPONENT))
    if (fixed_time_alarm (alarm)) g_hash_table_add (set, alarm_definition (alarm));
}

/* The fixed-time reminders the past may give up: those the future series
 * carries, and those the user removed or replaced in this edit. */
static GHashTable *
moved_fixed_alarms (ECalComponent *const *future, guint n_future, ECalComponent *before, ECalComponent *desired)
{
  GHashTable *moved = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  for (guint i = 0; i < n_future; i++) add_fixed_definitions (moved, future[i]);
  g_autoptr (GHashTable) opened = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GHashTable) kept = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  add_fixed_definitions (opened, before); add_fixed_definitions (kept, desired);
  GHashTableIter iter; gpointer definition;
  g_hash_table_iter_init (&iter, opened);
  while (g_hash_table_iter_next (&iter, &definition, NULL))
    if (!g_hash_table_contains (kept, definition)) g_hash_table_add (moved, g_strdup (definition));
  return moved;
}

GHashTable *
gcal_conference_series_split_moved_fixed_alarms (ECalComponent *future, ECalComponent *before, ECalComponent *desired)
{
  g_return_val_if_fail (E_IS_CAL_COMPONENT (future) && E_IS_CAL_COMPONENT (before) && E_IS_CAL_COMPONENT (desired), NULL);
  return moved_fixed_alarms (&future, 1, before, desired);
}

/* A fixed-time reminder dated after the last past meeting ends belongs to the
 * future series: remove it from a past record, but only when it is in @moved.
 * One the future does not carry stays, so it is never lost. */
static gboolean
strip_fixed_time_alarms_after (ECalComponent *event, gint64 cutoff, GHashTable *moved)
{
  GSList *later = NULL;
  for (icalcomponent *alarm = icalcomponent_get_first_component (native (event), ICAL_VALARM_COMPONENT); alarm;
       alarm = icalcomponent_get_next_component (native (event), ICAL_VALARM_COMPONENT))
    if (fixed_time_alarm (alarm) && fixed_alarm_time (alarm) > cutoff)
      {
        g_autofree char *definition = alarm_definition (alarm);
        if (g_hash_table_contains (moved, definition)) later = g_slist_prepend (later, alarm);
      }
  for (GSList *l = later; l; l = l->next)
    { icalcomponent_remove_component (native (event), l->data); icalcomponent_free (l->data); }
  gboolean changed = later != NULL;
  g_slist_free (later);
  return changed;
}

gboolean
gcal_conference_series_split_strip_later_fixed_alarms (ECalComponent *past, gint64 cutoff, GHashTable *moved)
{
  g_return_val_if_fail (E_IS_CAL_COMPONENT (past) && moved, FALSE);
  return strip_fixed_time_alarms_after (past, cutoff, moved);
}

typedef struct
{
  GHashTable *overridden;
  const icaltimezone *date_zone;
  gint64 last;
  gboolean found;
} LastMeeting;

static gint64
seconds_of (struct icaltimetype time, const icaltimezone *date_zone)
{
  const icaltimezone *zone = time.is_date ? date_zone : icaltime_is_utc (time) || !time.zone ? icaltimezone_get_utc_timezone () : time.zone;
  return icaltime_as_timet_with_zone (time, zone);
}

static gboolean
record_last_meeting (ICalComponent *component, ICalTime *start, ICalTime *end, gpointer data, GCancellable *cancel, GError **error)
{
  LastMeeting *last = data;
  struct icaltimetype at = *(struct icaltimetype *) i_cal_object_get_native (I_CAL_OBJECT (start));
  struct icaltimetype until = *(struct icaltimetype *) i_cal_object_get_native (I_CAL_OBJECT (end));
  g_autofree char *rid = canonical_time (at);
  /* A stored past override replaces this generated meeting. */
  if (g_hash_table_contains (last->overridden, rid)) return TRUE;
  last->last = last->found ? MAX (last->last, seconds_of (until, last->date_zone)) : seconds_of (until, last->date_zone);
  last->found = TRUE;
  return TRUE;
}

/* When the last meeting the past series keeps ends, in UTC seconds. Cancelled
 * overrides are not meetings; *found is FALSE when no meeting is left. */
static gboolean
past_last_end (SplitContext *context, GPtrArray *past, struct icaltimetype boundary, gboolean *found, gint64 *out, GError **error)
{
  g_autoptr (GHashTable) overridden = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  LastMeeting last = { overridden, i_cal_object_get_native (I_CAL_OBJECT (context->default_zone)), 0, FALSE };
  for (guint i = 1; i < past->len; i++)
    {
      ECalComponent *override = g_ptr_array_index (past, i);
      struct icaltimetype rid, end;
      if (!read_time (context, override, ICAL_RECURRENCEID_PROPERTY, &rid, error)) return FALSE;
      g_hash_table_add (overridden, canonical_time (rid));
      if (e_cal_component_get_status (override) == I_CAL_STATUS_CANCELLED) continue;
      if (icalcomponent_get_first_property (native (override), ICAL_DTEND_PROPERTY))
        {
          if (!read_time (context, override, ICAL_DTEND_PROPERTY, &end, error)) return FALSE;
          /* Old Evolution writes an all-day DTEND equal to DTSTART; EDS
           * reads it as the whole day (e-cal-recur.c). */
          struct icaltimetype begin;
          if (end.is_date && read_time (context, override, ICAL_DTSTART_PROPERTY, &begin, NULL) && begin.is_date && !compare_time (begin, end))
            icaltime_adjust (&end, 1, 0, 0, 0);
        }
      else
        {
          /* No DTEND: the meeting lasts DURATION; without one, an all-day
           * meeting lasts its day and a timed one ends when it starts. */
          if (!read_time (context, override, ICAL_DTSTART_PROPERTY, &end, error)) return FALSE;
          icalproperty *duration = icalcomponent_get_first_property (native (override), ICAL_DURATION_PROPERTY);
          if (duration) end = icaltime_add (end, icalproperty_get_duration (duration));
          else if (end.is_date) icaltime_adjust (&end, 1, 0, 0, 0);
        }
      last.last = last.found ? MAX (last.last, seconds_of (end, last.date_zone)) : seconds_of (end, last.date_zone);
      last.found = TRUE;
    }
  ECalComponent *master = g_ptr_array_index (past, 0);
  struct icaltimetype earliest;
  if (!read_time (context, master, ICAL_DTSTART_PROPERTY, &earliest, error)) return FALSE;
  for (icalproperty *p = icalcomponent_get_first_property (native (master), ICAL_RDATE_PROPERTY); p;
       p = icalcomponent_get_next_property (native (master), ICAL_RDATE_PROPERTY))
    {
      struct icaltimetype point;
      if (!property_time (context, p, &point, error)) return FALSE;
      if (compare_time (point, earliest) < 0) earliest = point;
    }
  ICalTimezone *utc = i_cal_timezone_get_utc_timezone ();
  ICalTime *from = i_cal_time_new_from_timet_with_zone (seconds_of (earliest, last.date_zone) - 1, FALSE, utc);
  ICalTime *to = i_cal_time_new_from_timet_with_zone (seconds_of (boundary, last.date_zone), FALSE, utc);
  g_autoptr (GError) local_error = NULL;
  e_cal_recur_generate_instances_sync (e_cal_component_get_icalcomponent (master), from, to,
    record_last_meeting, &last, resolve_zone_object, context, context->default_zone, NULL, &local_error);
  g_object_unref (from); g_object_unref (to);
  if (local_error) { g_propagate_error (error, g_steal_pointer (&local_error)); return FALSE; }
  *found = last.found;
  *out = last.last;
  return TRUE;
}

static gboolean
attendee_listed (ECalComponent *event, const char *address)
{
  for (icalproperty *p = icalcomponent_get_first_property (native (event), ICAL_ATTENDEE_PROPERTY); p;
       p = icalcomponent_get_next_property (native (event), ICAL_ATTENDEE_PROPERTY))
    if (e_cal_util_email_addresses_equal (icalproperty_get_attendee (p), address)) return TRUE;
  return FALSE;
}

static gboolean
person (icalproperty *attendee)
{
  icalparameter *cutype = icalproperty_get_first_parameter (attendee, ICAL_CUTYPE_PARAMETER);
  icalparameter_cutype type = cutype ? icalparameter_get_cutype (cutype) : ICAL_CUTYPE_INDIVIDUAL;
  return type == ICAL_CUTYPE_INDIVIDUAL || type == ICAL_CUTYPE_UNKNOWN || type == ICAL_CUTYPE_NONE;
}

static gboolean
same_organizer (ECalComponent *before, ECalComponent *desired)
{
  ECalComponentOrganizer *a = e_cal_component_get_organizer (before), *b = e_cal_component_get_organizer (desired);
  /* An attendee-free event may gain its organizer; an existing one is fixed. */
  gboolean same = !a || (b && e_cal_util_email_addresses_equal (e_cal_component_organizer_get_value (a), e_cal_component_organizer_get_value (b)) &&
    !g_strcmp0 (e_cal_component_organizer_get_sentby (a) ? e_cal_component_organizer_get_sentby (a) : "",
                e_cal_component_organizer_get_sentby (b) ? e_cal_component_organizer_get_sentby (b) : ""));
  e_cal_component_organizer_free (a); e_cal_component_organizer_free (b);
  return same;
}

static void
copy_alarms (ECalComponent *target, ECalComponent *source)
{
  icalcomponent *alarm;
  while ((alarm = icalcomponent_get_first_component (native (target), ICAL_VALARM_COMPONENT)))
    {
      icalcomponent_remove_component (native (target), alarm);
      icalcomponent_free (alarm);
    }
  for (alarm = icalcomponent_get_first_component (native (source), ICAL_VALARM_COMPONENT); alarm;
       alarm = icalcomponent_get_next_component (native (source), ICAL_VALARM_COMPONENT))
    icalcomponent_add_component (native (target), icalcomponent_new_clone (alarm));
}

static gboolean
apply_metadata_delta (ECalComponent *target, ECalComponent *master, ECalComponent *before,
                      ECalComponent *desired, gboolean is_master, GError **error)
{
  const icalproperty_kind fields[] = { ICAL_SUMMARY_PROPERTY, ICAL_DESCRIPTION_PROPERTY, ICAL_LOCATION_PROPERTY,
                                      ICAL_CLASS_PROPERTY, ICAL_TRANSP_PROPERTY };
  for (guint i = 0; i < G_N_ELEMENTS (fields); i++)
    {
      g_autofree char *a = property_text (before, fields[i]), *b = property_text (desired, fields[i]);
      g_autofree char *old_master = property_text (master, fields[i]), *old_target = property_text (target, fields[i]);
      if (g_strcmp0 (a, b) && (is_master || !g_strcmp0 (old_master, old_target))) copy_properties (target, desired, fields[i]);
    }
  g_autofree char *a_alarms = alarms_text (before), *b_alarms = alarms_text (desired);
  if (g_strcmp0 (a_alarms, b_alarms))
    {
      g_autofree char *old_master_alarms = alarms_text (master);
      g_autofree char *old_target_alarms = alarms_text (target);
      if (is_master || !g_strcmp0 (old_master_alarms, old_target_alarms))
        copy_alarms (target, desired);
    }
  g_autofree char *a = property_text (before, ICAL_ATTENDEE_PROPERTY), *b = property_text (desired, ICAL_ATTENDEE_PROPERTY);
  if (g_strcmp0 (a, b))
    {
      /* libecal refuses to clone a component whose sequence needs incrementing;
       * the manager settles SEQUENCE once at save instead. */
      e_cal_component_abort_sequence (target);
      e_cal_component_abort_sequence (before);
      e_cal_component_abort_sequence (desired);
      g_autoptr (GcalEvent) dst = gcal_event_new (NULL, target, error), old = NULL, edited = NULL;
      if (!dst) return FALSE;
      old = gcal_event_new (NULL, before, error); if (!old) return FALSE;
      edited = gcal_event_new (NULL, desired, error); if (!edited) return FALSE;
      ECalComponentOrganizer *organizer = e_cal_component_get_organizer (desired);
      gboolean ok = gcal_event_apply_invitee_changes (dst, old, edited,
        organizer ? e_cal_component_organizer_get_value (organizer) : NULL, error);
      e_cal_component_organizer_free (organizer);
      if (!ok) return FALSE;
      /* gcal_event_new() deep-clones, so the invitee changes above only touched
       * `dst`. Copy them onto the component that is actually written. */
      copy_properties (target, gcal_event_get_component (dst), ICAL_ATTENDEE_PROPERTY);
      copy_properties (target, gcal_event_get_component (dst), ICAL_ORGANIZER_PROPERTY);
      /* The delta silently skips unusable addresses. A person the user added
       * must reach the future series, or the save stops for correction. */
      for (icalproperty *p = icalcomponent_get_first_property (native (desired), ICAL_ATTENDEE_PROPERTY); is_master && p;
           p = icalcomponent_get_next_property (native (desired), ICAL_ATTENDEE_PROPERTY))
        if (person (p) && !attendee_listed (before, icalproperty_get_attendee (p)) && !attendee_listed (target, icalproperty_get_attendee (p)))
          {
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Enter valid, distinct participant email addresses");
            return FALSE;
          }
    }
  return TRUE;
}

static void
add_inclusion (SplitContext *context, ECalComponent *event, struct icaltimetype time)
{
  /* An override of an inclusion date is already included: keep it once. */
  for (icalproperty *p = icalcomponent_get_first_property (native (event), ICAL_RDATE_PROPERTY); p;
       p = icalcomponent_get_next_property (native (event), ICAL_RDATE_PROPERTY))
    {
      struct icaltimetype existing;
      if (property_time (context, p, &existing, NULL) && !compare_time (existing, time)) return;
    }
  if (!time.is_date) time = icaltime_convert_to_zone (time, icaltimezone_get_utc_timezone ());
  struct icaldatetimeperiodtype inclusion = { 0 }; inclusion.time = time;
  icalcomponent_add_property (native (event), icalproperty_new_rdate (inclusion));
}

static gboolean
validate_shape (ECalComponent *event, GError **error)
{
  if (icalcomponent_count_properties (native (event), ICAL_EXRULE_PROPERTY))
    return unsupported (error, "EXRULE recurrence sets cannot be split safely");
  if (icalcomponent_count_properties (native (event), ICAL_RRULE_PROPERTY) > 1)
    return unsupported (error, "Multiple recurrence rules cannot be split safely");
  icalproperty *rid = icalcomponent_get_first_property (native (event), ICAL_RECURRENCEID_PROPERTY);
  if (rid && icalproperty_get_first_parameter (rid, ICAL_RANGE_PARAMETER))
    return unsupported (error, "Range-based overrides cannot be split safely");
  return TRUE;
}

/* The rule as EDS expands it (e-cal-recur.c): a DATE UNTIL on a timed series
 * takes the start's zone and one more day, so a meeting on the UNTIL day, by
 * its local date, is part of the series. */
static struct icalrecurrencetype
eds_rule (struct icalrecurrencetype rule, struct icaltimetype start)
{
  if (!icaltime_is_null_time (rule.until) && rule.until.is_date && !start.is_date)
    {
      rule.until.zone = start.zone;
      icaltime_adjust (&rule.until, 1, 0, 0, 0);
    }
  return rule;
}

/* Whether EDS's truncation at @rid finds no meeting of the stored @rule. */
static gboolean
truncation_misses (struct icalrecurrencetype rule, struct icaltimetype rid)
{
  icalrecur_iterator *iter = icalrecur_iterator_new (rule, rid);
  if (!iter) return TRUE;
  struct icaltimetype next = icalrecur_iterator_next (iter);
  icalrecur_iterator_free (iter);
  return icaltime_is_null_time (next);
}

gboolean
gcal_conference_series_split_timed_until (ECalComponent *master, ECalComponent *occurrence, ECalRecurResolveTimezoneCb resolver,
                                          gpointer timezone_data, ICalTimezone *default_zone)
{
  g_return_val_if_fail (E_IS_CAL_COMPONENT (master) && E_IS_CAL_COMPONENT (occurrence), FALSE);
  SplitContext context = { resolver, timezone_data, default_zone ? default_zone : i_cal_timezone_get_utc_timezone () };
  if (icalcomponent_count_properties (native (master), ICAL_RRULE_PROPERTY) != 1) return FALSE;
  icalproperty *property = icalcomponent_get_first_property (native (master), ICAL_RRULE_PROPERTY);
  struct icalrecurrencetype rule = icalproperty_get_rrule (property);
  struct icaltimetype start, rid;
  if (icaltime_is_null_time (rule.until) || !rule.until.is_date ||
      !read_time (&context, master, ICAL_DTSTART_PROPERTY, &start, NULL) || start.is_date ||
      !read_time (&context, occurrence, ICAL_RECURRENCEID_PROPERTY, &rid, NULL) || rid.is_date) return FALSE;
  /* Only a split EDS would truncate wrongly needs this; elsewhere an extra
   * write of the master could make a scheduling server notify attendees.
   * EDS truncates by iterating the stored rule from the RID it receives
   * (e-cal-util.c remove_instances): when that finds nothing, the DATE UNTIL
   * stays and the meeting shows twice. The CalDAV/Google backend uses the RID
   * as sent: UTC when EDS generated it, or in the series' zone. A backend
   * may also convert it to either. Check both forms: one extra write is
   * better than a duplicate. */
  struct icaltimetype local = icaltime_convert_to_zone (rid, (icaltimezone *) start.zone);
  struct icaltimetype utc = icaltime_convert_to_zone (rid, icaltimezone_get_utc_timezone ());
  if (!truncation_misses (rule, local) && !truncation_misses (rule, utc)) return FALSE;
  /* The last instant EDS includes is the UNTIL day's 23:59:59 local time,
   * which exists even where daylight saving skips the next midnight. A
   * floating start keeps a floating UNTIL (RFC 5545); otherwise UTC. */
  icalproperty *start_property = icalcomponent_get_first_property (native (master), ICAL_DTSTART_PROPERTY);
  struct icaltimetype raw_start = icalproperty_get_dtstart (start_property);
  gboolean floating = !icaltime_is_utc (raw_start) && !icalproperty_get_first_parameter (start_property, ICAL_TZID_PARAMETER);
  struct icaltimetype until = rule.until;
  until.is_date = 0; until.hour = 23; until.minute = 59; until.second = 59;
  if (floating) until.zone = NULL;
  else
    {
      until.zone = start.zone;
      until = icaltime_convert_to_zone (until, icaltimezone_get_utc_timezone ());
    }
  rule.until = until;
  icalproperty_set_rrule (property, rule);
  return TRUE;
}

typedef struct
{
  gint64 from, to;
  GArray *starts;
} MeetingWindow;

static gboolean
add_meeting_start (ICalComponent *component, ICalTime *start, ICalTime *end, gpointer data, GCancellable *cancel, GError **error)
{
  MeetingWindow *window = data;
  ICalTime *utc = i_cal_time_convert_to_zone (start, i_cal_timezone_get_utc_timezone ());
  gint64 at = i_cal_time_as_timet (utc);
  g_object_unref (utc);
  if (at >= window->from && at < window->to) g_array_append_val (window->starts, at);
  return TRUE;
}

static gint
compare_start (gconstpointer a, gconstpointer b)
{
  gint64 x = *(const gint64 *) a, y = *(const gint64 *) b;
  return x < y ? -1 : x > y;
}

/* The sorted UTC starts of @component's meetings in [@from, @to), or NULL. */
static GArray *
meeting_starts (SplitContext *context, ICalComponent *component, gint64 from, gint64 to)
{
  MeetingWindow window = { from, to, g_array_new (FALSE, FALSE, sizeof (gint64)) };
  ICalTimezone *utc = i_cal_timezone_get_utc_timezone ();
  ICalTime *a = i_cal_time_new_from_timet_with_zone (from, FALSE, utc), *b = i_cal_time_new_from_timet_with_zone (to, FALSE, utc);
  g_autoptr (GError) error = NULL;
  e_cal_recur_generate_instances_sync (component, a, b, add_meeting_start, &window,
    resolve_zone_object, context, context->default_zone, NULL, &error);
  g_object_unref (a); g_object_unref (b);
  if (error) { g_array_unref (window.starts); return NULL; }
  g_array_sort (window.starts, compare_start);
  return window.starts;
}

/* The same 400-day window for split simulation and later rezone checks. */
static GArray *
meeting_starts_from (SplitContext *context, ECalComponent *series, gint64 begin)
{
  return meeting_starts (context, e_cal_component_get_icalcomponent (series), begin, begin + 400 * 24 * 60 * 60);
}

static gboolean
same_starts (GArray *a, GArray *b)
{
  return a && b && a->len == b->len &&
         (a->len == 0 || !memcmp (a->data, b->data, a->len * sizeof (gint64)));
}

/* e-cal-meta-backend.c, E_CAL_OBJ_MOD_THIS_AND_FUTURE of @sent from a later
 * meeting, on the text EDS receives: there a RECURRENCE-ID with a TZID reads
 * as a floating time. Where EDS takes that time for the first meeting
 * (e_cal_util_is_first_instance), it edits the whole series instead, past
 * meetings included: east of UTC, the meeting the zone's offset after the
 * first. Returns whether EDS splits, with the truncated master and the new
 * series. */
static gboolean
meta_split (SplitContext *context, ECalComponent *master, ECalComponent *sent, ECalComponent **past, ECalComponent **future)
{
  g_autofree char *text = icalcomponent_as_ical_string_r (native (sent));
  ICalComponent *received = i_cal_component_new_from_string (text);
  if (!received) return FALSE;
  g_autoptr (ICalTime) rid = i_cal_component_get_recurrenceid (received);
  ICalProperty *dropped = i_cal_component_get_first_property (received, I_CAL_RECURRENCEID_PROPERTY);
  i_cal_component_remove_property (received, dropped);
  g_object_unref (dropped);
  *past = NULL; *future = NULL;
  if (e_cal_util_is_first_instance (master, rid, resolve_zone_object, context)) { g_object_unref (received); return FALSE; }
  *past = clone_event (master);
  g_autoptr (ICalTime) master_start = i_cal_component_get_dtstart (e_cal_component_get_icalcomponent (*past));
  ICalComponent *split = e_cal_util_split_at_instance_ex (received, rid, master_start, resolve_zone_object, context);
  *future = split ? e_cal_component_new_from_icalcomponent (split) : NULL;
  if (*future)
    e_cal_util_remove_instances_ex (e_cal_component_get_icalcomponent (*past), rid, E_CAL_OBJ_MOD_THIS_AND_FUTURE,
      resolve_zone_object, context);
  g_object_unref (received);
  return *future != NULL;
}

/* Whether the split of @master at @rid into @past and @future shows each
 * meeting once, the future series in @occurrence's zone. */
static gboolean
splits_once (SplitContext *context, ECalComponent *master, ECalComponent *occurrence, ECalComponent *past,
             ECalComponent *future, struct icaltimetype start, struct icaltimetype rid)
{
  /* The new series must start exactly where the edited meeting does, in its
   * zone: EDS sets a meeting it finds at the RECURRENCE-ID as the start,
   * which in a UTC+0 zone would leave it floating. */
  g_autofree char *future_start = property_text (future, ICAL_DTSTART_PROPERTY);
  g_autofree char *wanted_start = property_text (occurrence, ICAL_DTSTART_PROPERTY);
  if (!*future_start || g_strcmp0 (future_start, wanted_start)) return FALSE;
  /* The past keeps every earlier meeting and none from the edited one on.
   * EDS cuts the future's copy of the rule where it cuts the past's, so no
   * meeting can then be in both or in neither. A truncation that misses
   * keeps the edited meeting itself: a day past it is enough. */
  gint64 begin = icaltime_as_timet_with_zone (start, start.zone) - 24 * 60 * 60;
  gint64 boundary = icaltime_as_timet_with_zone (rid, rid.zone);
  g_autoptr (GArray) earlier = meeting_starts (context, e_cal_component_get_icalcomponent (master), begin, boundary);
  g_autoptr (GArray) kept = meeting_starts (context, e_cal_component_get_icalcomponent (past), begin, boundary + 24 * 60 * 60);
  return same_starts (earlier, kept);
}

/* EDS reads a zoned RECURRENCE-ID as a floating time, and keeps in the new
 * series only the exceptions (EXDATE, RDATE) it finds at or after it: one in
 * UTC or another zone then compares off by the zone's offset, and a series
 * meeting more than once a day, east of UTC, gets back a meeting excluded
 * just after the edited one (#15). Written in the series' zone, as wall
 * times with its TZID, they compare as the RECURRENCE-ID does: the same
 * instants, so the same meetings (EDS matches them to a zoned series' meetings
 * by wall time in any form). FALSE when one cannot be read. */
static gboolean
zone_exceptions (SplitContext *context, ECalComponent *event, const icaltimezone *zone, const char *tzid)
{
  icalproperty_kind kinds[] = { ICAL_EXDATE_PROPERTY, ICAL_RDATE_PROPERTY };
  for (guint k = 0; k < G_N_ELEMENTS (kinds); k++)
    for (icalproperty *p = icalcomponent_get_first_property (native (event), kinds[k]); p;
         p = icalcomponent_get_next_property (native (event), kinds[k]))
      {
        struct icaltimetype at;
        if (!property_time (context, p, &at, NULL)) return FALSE;
        icalparameter *own = icalproperty_get_first_parameter (p, ICAL_TZID_PARAMETER);
        /* A date, or a wall time already (floating, or in this zone). */
        if (at.is_date || (!icaltime_is_utc (at) && (!own || !g_strcmp0 (icalparameter_get_tzid (own), tzid)))) continue;
        struct icaltimetype local = icaltime_convert_to_zone (at, (icaltimezone *) zone);
        local.zone = NULL;
        if (kinds[k] == ICAL_EXDATE_PROPERTY) icalproperty_set_exdate (p, local);
        else
          {
            struct icaldatetimeperiodtype date = { local, icalperiodtype_null_period () };
            icalproperty_set_rdate (p, date);
          }
        icalproperty_remove_parameter_by_kind (p, ICAL_TZID_PARAMETER);
        icalproperty_add_parameter (p, icalparameter_new_tzid (tzid));
      }
  return TRUE;
}

static gint
compare_text (gconstpointer a, gconstpointer b)
{
  return g_strcmp0 (*(char *const *) a, *(char *const *) b);
}

static gboolean
same_texts (GPtrArray *a, GPtrArray *b)
{
  if (!a || !b || a->len != b->len) return FALSE;
  for (guint i = 0; i < a->len; i++)
    if (!g_str_equal (a->pdata[i], b->pdata[i])) return FALSE;
  return TRUE;
}

/* The sorted instants of @event's exceptions (EXDATE, RDATE), all of them or
 * those at or after @boundary, or NULL when one cannot be read. */
static GPtrArray *
exceptions_from (SplitContext *context, ECalComponent *event, const struct icaltimetype *boundary)
{
  g_autoptr (GPtrArray) found = g_ptr_array_new_with_free_func (g_free);
  icalproperty_kind kinds[] = { ICAL_EXDATE_PROPERTY, ICAL_RDATE_PROPERTY };
  for (guint k = 0; k < G_N_ELEMENTS (kinds); k++)
    for (icalproperty *p = icalcomponent_get_first_property (native (event), kinds[k]); p;
         p = icalcomponent_get_next_property (native (event), kinds[k]))
      {
        struct icaltimetype at;
        if (!property_time (context, p, &at, NULL)) return NULL;
        if (boundary && compare_time (at, *boundary) < 0) continue;
        g_autofree char *instant = canonical_time (at);
        g_ptr_array_add (found, g_strdup_printf ("%c%s", kinds[k] == ICAL_EXDATE_PROPERTY ? 'X' : 'R', instant));
      }
  g_ptr_array_sort (found, compare_text);
  return g_steal_pointer (&found);
}

static GPtrArray *
parsed_rules (ECalComponent *event, icalproperty_kind kind)
{
  g_autoptr (GPtrArray) rules = g_ptr_array_new_with_free_func (g_free);
  for (icalproperty *p = icalcomponent_get_first_property (native (event), kind); p;
       p = icalcomponent_get_next_property (native (event), kind))
    {
      struct icalrecurrencetype rule = kind == ICAL_RRULE_PROPERTY ? icalproperty_get_rrule (p) : icalproperty_get_exrule (p);
      char *text = icalrecurrencetype_as_string_r (&rule);
      if (!text) return NULL;
      g_ptr_array_add (rules, text);
    }
  g_ptr_array_sort (rules, compare_text);
  return g_steal_pointer (&rules);
}

gboolean
gcal_conference_series_split_keeps_recurrence (ECalComponent *series, ECalComponent *edit,
                                               ECalRecurResolveTimezoneCb resolver, gpointer timezone_data)
{
  g_return_val_if_fail (E_IS_CAL_COMPONENT (series) && E_IS_CAL_COMPONENT (edit), FALSE);
  const icalproperty_kind kinds[] = { ICAL_RRULE_PROPERTY, ICAL_EXRULE_PROPERTY };
  for (guint i = 0; i < G_N_ELEMENTS (kinds); i++)
    {
      g_autoptr (GPtrArray) stored = parsed_rules (series, kinds[i]);
      g_autoptr (GPtrArray) edited = parsed_rules (edit, kinds[i]);
      if (!same_texts (stored, edited))
        return FALSE;
    }

  SplitContext context = { resolver, timezone_data, i_cal_timezone_get_utc_timezone () };
  g_autoptr (GPtrArray) stored = exceptions_from (&context, series, NULL);
  g_autoptr (GPtrArray) edited = exceptions_from (&context, edit, NULL);
  return same_texts (stored, edited);
}

/* The meetings @sent's single rule has left from @rid on, counted from the
 * series' @start, or -1 when it has no COUNT. */
static gint
count_left (ECalComponent *sent, struct icaltimetype start, struct icaltimetype rid)
{
  icalproperty *property = icalcomponent_get_first_property (native (sent), ICAL_RRULE_PROPERTY);
  if (!property) return -1;
  struct icalrecurrencetype rule = icalproperty_get_rrule (property);
  if (!rule.count) return -1;
  icalrecur_iterator *iter = icalrecur_iterator_new (rule, start);
  if (!iter) return 0;
  gint before = 0;
  guint steps = 0;
  for (struct icaltimetype next = icalrecur_iterator_next (iter);
       !icaltime_is_null_time (next) && before < rule.count && compare_time (next, rid) < 0;
       next = icalrecur_iterator_next (iter))
    {
      if (++steps > MAX_RECURRENCE_STEPS)
        {
          icalrecur_iterator_free (iter);
          return -2;
        }
      before++;
    }
  icalrecur_iterator_free (iter);
  return rule.count - before;
}

/* Whether EDS's new series keeps exactly what @sent asks from the edited
 * meeting on: its exceptions from @rid, and the meetings its COUNT has left. */
static gboolean
future_keeps_rest (SplitContext *context, ECalComponent *sent, ECalComponent *future,
                   struct icaltimetype start, struct icaltimetype rid)
{
  g_autoptr (GPtrArray) wanted = exceptions_from (context, sent, &rid);
  /* All that EDS kept counts, wherever it put them. */
  g_autoptr (GPtrArray) kept = exceptions_from (context, future, NULL);
  if (!same_texts (wanted, kept)) return FALSE;
  gint left = count_left (sent, start, rid);
  if (left == -1) return TRUE;
  if (left < 0) return FALSE;
  icalproperty *property = icalcomponent_get_first_property (native (future), ICAL_RRULE_PROPERTY);
  return property && icalproperty_get_rrule (property).count == left;
}

ECalComponent *
gcal_conference_series_split_zoned_future (ECalComponent *master, ECalComponent *occurrence,
                                           ECalRecurResolveTimezoneCb resolver, gpointer timezone_data)
{
  g_return_val_if_fail (E_IS_CAL_COMPONENT (master) && E_IS_CAL_COMPONENT (occurrence), NULL);
  SplitContext context = { resolver, timezone_data, i_cal_timezone_get_utc_timezone () };
  icalproperty *start_property = icalcomponent_get_first_property (native (master), ICAL_DTSTART_PROPERTY);
  icalproperty *rid_property = icalcomponent_get_first_property (native (occurrence), ICAL_RECURRENCEID_PROPERTY);
  icalparameter *zone = start_property ? icalproperty_get_first_parameter (start_property, ICAL_TZID_PARAMETER) : NULL;
  struct icaltimetype start, rid;
  /* Only a timed series in a named zone, and a RECURRENCE-ID not yet in one. */
  if (!zone || !rid_property || icalproperty_get_first_parameter (rid_property, ICAL_TZID_PARAMETER) ||
      e_cal_component_is_instance (master) || !e_cal_component_has_recurrences (master) ||
      !read_time (&context, master, ICAL_DTSTART_PROPERTY, &start, NULL) || start.is_date ||
      !read_time (&context, occurrence, ICAL_RECURRENCEID_PROPERTY, &rid, NULL) || rid.is_date)
    return NULL;
  struct icaltimetype local = icaltime_convert_to_zone (rid, (icaltimezone *) start.zone);
  local.zone = NULL;
  g_autoptr (ECalComponent) zoned = clone_event (occurrence);
  icalproperty *replaced = icalcomponent_get_first_property (native (zoned), ICAL_RECURRENCEID_PROPERTY);
  icalcomponent_remove_property (native (zoned), replaced);
  icalproperty_free (replaced);
  icalproperty *zoned_rid = icalproperty_new_recurrenceid (local);
  icalproperty_add_parameter (zoned_rid, icalparameter_new_tzid (icalparameter_get_tzid (zone)));
  icalcomponent_add_property (native (zoned), zoned_rid);
  if (!zone_exceptions (&context, zoned, start.zone, icalparameter_get_tzid (zone))) return NULL;

  ECalComponent *past = NULL, *future = NULL;
  gboolean safe = meta_split (&context, master, zoned, &past, &future) && splits_once (&context, master, occurrence, past, future, start, rid) &&
                  future_keeps_rest (&context, occurrence, future, start, rid);
  /* The stored meetings are a reference only when the edit keeps both the
   * start and the recurrence. For a moved meeting EDS keeps the sent zoned
   * start with either form of the RECURRENCE-ID. */
  struct icaltimetype edited_start;
  if (safe && read_time (&context, occurrence, ICAL_DTSTART_PROPERTY, &edited_start, NULL) &&
      !compare_time (edited_start, rid) &&
      gcal_conference_series_split_keeps_recurrence (master, occurrence, resolver, timezone_data))
    {
      gint64 begin = icaltime_as_timet_with_zone (rid, rid.zone);
      g_autoptr (GArray) stored = meeting_starts_from (&context, master, begin);
      g_autoptr (GArray) simulated = meeting_starts_from (&context, future, begin);
      safe = same_starts (stored, simulated);
    }
  g_clear_object (&past); g_clear_object (&future);
  return safe ? g_steal_pointer (&zoned) : NULL;
}

ECalComponent *
gcal_conference_series_split_rezone_future (ECalComponent *future, const char *tzid,
                                            ECalRecurResolveTimezoneCb resolver, gpointer timezone_data)
{
  g_return_val_if_fail (E_IS_CAL_COMPONENT (future), NULL);
  SplitContext context = { resolver, timezone_data, i_cal_timezone_get_utc_timezone () };
  struct icaltimetype start, end;
  const icaltimezone *zone = tzid && *tzid ? resolve_zone (&context, tzid, NULL) : NULL;
  if (!zone || zone == icaltimezone_get_utc_timezone () ||
      !read_time (&context, future, ICAL_DTSTART_PROPERTY, &start, NULL) || start.is_date || !icaltime_is_utc (start))
    return NULL;
  gboolean has_end = icalcomponent_get_first_property (native (future), ICAL_DTEND_PROPERTY) != NULL;
  if (has_end && (!read_time (&context, future, ICAL_DTEND_PROPERTY, &end, NULL) || end.is_date))
    return NULL;
  ECalComponent *zoned = clone_event (future);
  struct icaltimetype local = icaltime_convert_to_zone (start, (icaltimezone *) zone);
  local.zone = NULL;
  write_time (zoned, ICAL_DTSTART_PROPERTY, local, tzid);
  if (has_end)
    {
      local = icaltime_convert_to_zone (end, (icaltimezone *) zone);
      local.zone = NULL;
      write_time (zoned, ICAL_DTEND_PROPERTY, local, tzid);
    }
  /* Attendees take it as newer than the UTC series they were sent. */
  e_cal_component_set_sequence (zoned, MAX (e_cal_component_get_sequence (zoned), 0) + 1);
  ICalTime *now = i_cal_time_new_current_with_zone (i_cal_timezone_get_utc_timezone ());
  e_cal_component_set_dtstamp (zoned, now);
  g_object_unref (now);
  return zoned;
}

char *
gcal_conference_series_split_meetings_from (ECalComponent *series, ICalTime *from,
                                            ECalRecurResolveTimezoneCb resolver, gpointer timezone_data)
{
  g_return_val_if_fail (E_IS_CAL_COMPONENT (series) && from, NULL);
  SplitContext context = { resolver, timezone_data, i_cal_timezone_get_utc_timezone () };
  ICalTime *utc = i_cal_time_convert_to_zone (from, i_cal_timezone_get_utc_timezone ());
  gint64 begin = i_cal_time_as_timet (utc);
  g_object_unref (utc);
  g_autoptr (GArray) starts = meeting_starts_from (&context, series, begin);
  if (!starts) return NULL;
  GString *text = g_string_new (NULL);
  for (guint i = 0; i < starts->len; i++)
    {
      g_autoptr (GDateTime) at = g_date_time_new_from_unix_utc (g_array_index (starts, gint64, i));
      g_autofree char *stamp = g_date_time_format (at, "%Y%m%dT%H%M%SZ");
      g_string_append_printf (text, "%s%s", i ? " " : "", stamp);
    }
  return g_string_free (text, FALSE);
}

char *
gcal_conference_series_split_meetings_digest (ECalComponent *series, ICalTime *from,
                                              ECalRecurResolveTimezoneCb resolver, gpointer timezone_data)
{
  g_autofree char *meetings = gcal_conference_series_split_meetings_from (series, from, resolver, timezone_data);
  if (!meetings) return NULL;
  g_autofree char *hex = g_compute_checksum_for_string (G_CHECKSUM_SHA256, meetings, -1);
  return g_strconcat ("sha256:", hex, NULL);
}

static void
starts_at (ICalComponent *component, ICalTimeSpan *span, gpointer data)
{
  gint64 *at = data;
  if (i_cal_time_span_get_start (span) == *at) *at = G_MININT64;
}

gboolean
gcal_conference_series_split_future_starts_in_utc (ECalComponent *sent)
{
  g_return_val_if_fail (E_IS_CAL_COMPONENT (sent), FALSE);
  icalproperty *start = icalcomponent_get_first_property (native (sent), ICAL_DTSTART_PROPERTY);
  icalproperty *rid = icalcomponent_get_first_property (native (sent), ICAL_RECURRENCEID_PROPERTY);
  icalproperty *rule_property = icalcomponent_get_first_property (native (sent), ICAL_RRULE_PROPERTY);
  icalparameter *tzid = start ? icalproperty_get_first_parameter (start, ICAL_TZID_PARAMETER) : NULL;
  if (!tzid || !g_strcmp0 (icalparameter_get_tzid (tzid), "UTC") || !rid || !rule_property ||
      !icaltime_is_utc (icalproperty_get_recurrenceid (rid)))
    return FALSE;
  /* A finer rule with no hours, days, months or positions names the same
   * instants in UTC: its meetings stay where they are. */
  struct icalrecurrencetype rule = icalproperty_get_rrule (rule_property);
  if (rule.freq == ICAL_NO_RECURRENCE) return FALSE;
  if (rule.freq < ICAL_DAILY_RECURRENCE &&
      rule.by_hour[0] == ICAL_RECURRENCE_ARRAY_MAX && rule.by_day[0] == ICAL_RECURRENCE_ARRAY_MAX &&
      rule.by_month_day[0] == ICAL_RECURRENCE_ARRAY_MAX && rule.by_year_day[0] == ICAL_RECURRENCE_ARRAY_MAX &&
      rule.by_week_no[0] == ICAL_RECURRENCE_ARRAY_MAX && rule.by_month[0] == ICAL_RECURRENCE_ARRAY_MAX &&
      rule.by_set_pos[0] == ICAL_RECURRENCE_ARRAY_MAX)
    return FALSE;
  /* EDS's own test (e_cal_util_split_at_instance_ex), on the text it gets. */
  g_autofree char *text = icalcomponent_as_ical_string_r (native (sent));
  ICalComponent *received = i_cal_component_new_from_string (text);
  if (!received) return FALSE;
  ICalTime *at = i_cal_component_get_recurrenceid (received);
  ICalProperty *dropped = i_cal_component_get_first_property (received, I_CAL_RECURRENCEID_PROPERTY);
  i_cal_component_remove_property (received, dropped);
  g_object_unref (dropped);
  ICalTime *from = i_cal_time_convert_to_zone (at, i_cal_timezone_get_utc_timezone ());
  ICalTime *to = i_cal_time_clone (from);
  i_cal_time_adjust (to, 0, 0, 0, 1);
  gint64 wanted = i_cal_time_as_timet (from);
  i_cal_component_foreach_recurrence (received, from, to, starts_at, &wanted);
  g_object_unref (at); g_object_unref (from); g_object_unref (to); g_object_unref (received);
  return wanted == G_MININT64;
}

static gboolean
bounded_prefix (SplitContext *context, ECalComponent *master, struct icaltimetype start,
                struct icaltimetype boundary, guint *prefix, gboolean *nominal_member, GError **error)
{
  *prefix = 0; *nominal_member = FALSE;
  icalproperty *property = icalcomponent_get_first_property (native (master), ICAL_RRULE_PROPERTY);
  if (!property) { *prefix = compare_time (start, boundary) < 0 ? 1 : 0; *nominal_member = compare_time (start, boundary) == 0; return TRUE; }
  struct icalrecurrencetype rule = icalproperty_get_rrule (property);
  if (rule.freq == ICAL_NO_RECURRENCE || (rule.count && !icaltime_is_null_time (rule.until)))
    return unsupported (error, "The recurrence rule is invalid");
  icalrecur_iterator *iter = icalrecur_iterator_new (eds_rule (rule, start), start);
  if (!iter) return unsupported (error, "The recurrence rule cannot be expanded");
  for (guint i = 0; i <= MAX_RECURRENCE_STEPS; i++)
    {
      struct icaltimetype next = icalrecur_iterator_next (iter);
      if (icaltime_is_null_time (next) || compare_time (next, boundary) >= 0)
        { *nominal_member = !icaltime_is_null_time (next) && compare_time (next, boundary) == 0; icalrecur_iterator_free (iter); return TRUE; }
      (*prefix)++;
    }
  icalrecur_iterator_free (iter);
  return unsupported (error, "The recurrence exceeds the safe planning limit");
}

static gboolean
found_instance (ICalComponent *component, ICalTime *start, ICalTime *end, gpointer data, GCancellable *cancel, GError **error)
{
  *(gboolean *) data = TRUE;
  return FALSE;
}

/* Whether the past master still yields a meeting before the boundary. With no
 * stored past override, a prefix whose every date is excluded is no history at
 * all: the chosen meeting is the series' first, so it is edited as a whole. */
static gboolean
past_has_instance (SplitContext *context, ECalComponent *past, struct icaltimetype boundary, gboolean *found, GError **error)
{
  *found = FALSE;
  struct icaltimetype earliest;
  if (!read_time (context, past, ICAL_DTSTART_PROPERTY, &earliest, error)) return FALSE;
  for (icalproperty *p = icalcomponent_get_first_property (native (past), ICAL_RDATE_PROPERTY); p;
       p = icalcomponent_get_next_property (native (past), ICAL_RDATE_PROPERTY))
    {
      struct icaltimetype point;
      if (!property_time (context, p, &point, error)) return FALSE;
      if (compare_time (point, earliest) < 0) earliest = point;
    }
  ICalTimezone *utc = i_cal_timezone_get_utc_timezone ();
  ICalTime *from = i_cal_time_new_from_timet_with_zone (icaltime_as_timet_with_zone (earliest, earliest.zone) - 1, FALSE, utc);
  ICalTime *to = i_cal_time_new_from_timet_with_zone (icaltime_as_timet_with_zone (boundary, boundary.zone), FALSE, utc);
  g_autoptr (GError) local_error = NULL;
  e_cal_recur_generate_instances_sync (e_cal_component_get_icalcomponent (past), from, to,
    found_instance, found, resolve_zone_object, context, context->default_zone, NULL, &local_error);
  g_object_unref (from); g_object_unref (to);
  if (local_error) { g_propagate_error (error, g_steal_pointer (&local_error)); return FALSE; }
  return TRUE;
}

typedef struct
{
  SplitContext *context;
  struct icaltimetype boundary;
  ECalComponent *projected;
} SelectedProjection;

static gboolean
project_selected (ICalComponent *component, ICalTime *start, ICalTime *end,
                  gpointer data, GCancellable *cancel, GError **error)
{
  SelectedProjection *probe = data;
  g_autofree char *text = i_cal_time_as_ical_string (start);
  struct icaltimetype at = icaltime_from_string (text);
  if (!icaltime_is_utc (at)) icaltime_set_timezone (&at, probe->context->source_zone);
  if (compare_time (at, probe->boundary)) return TRUE;
  /* Same projection as ECalClient add_instance_cb / Calendar's monitor. */
  probe->projected = e_cal_component_new_from_icalcomponent (i_cal_component_clone (component));
  ECalComponentDateTime *date = e_cal_component_datetime_new (start, i_cal_time_get_tzid (start));
  e_cal_component_set_dtstart (probe->projected, date);
  if (!i_cal_time_is_date (start) && i_cal_time_get_tzid (start))
    {
      ICalTimezone *utc = i_cal_timezone_get_utc_timezone ();
      ICalTime *converted = i_cal_time_convert_to_zone (start, utc);
      i_cal_time_set_timezone (converted, utc);
      e_cal_component_datetime_take_value (date, converted); e_cal_component_datetime_set_tzid (date, "UTC");
    }
  ECalComponentRange *range = e_cal_component_range_new (E_CAL_COMPONENT_RANGE_SINGLE, date);
  e_cal_component_set_recurid (probe->projected, range);
  e_cal_component_range_free (range); e_cal_component_datetime_free (date);
  date = e_cal_component_datetime_new (end, i_cal_time_get_tzid (end));
  e_cal_component_set_dtend (probe->projected, date); e_cal_component_datetime_free (date);
  return FALSE;
}

static char *
normalized_projection (SplitContext *context, ECalComponent *event, GError **error)
{
  g_autoptr (ECalComponent) copy = clone_event (event);
  if (e_cal_component_is_instance (copy))
    {
      struct icaltimetype rid;
      if (!read_time (context, copy, ICAL_RECURRENCEID_PROPERTY, &rid, error)) return NULL;
      if (!rid.is_date) rid = icaltime_convert_to_zone (rid, icaltimezone_get_utc_timezone ());
      write_time (copy, ICAL_RECURRENCEID_PROPERTY, rid, NULL);
    }
  icalcomponent_normalize (native (copy));
  return icalcomponent_as_ical_string_r (native (copy));
}

static gboolean
validate_selected (SplitContext *context, const GSList *authoritative, ECalComponent *master,
                   ECalComponent *before, struct icaltimetype boundary, GError **error)
{
  g_autoptr (ECalComponent) expected = NULL;
  for (const GSList *l = authoritative; l; l = l->next)
    if (e_cal_component_is_instance (l->data))
      {
        struct icaltimetype rid;
        if (!read_time (context, l->data, ICAL_RECURRENCEID_PROPERTY, &rid, error)) return FALSE;
        if (!compare_time (rid, boundary))
          {
            if (expected) return unsupported (error, "Duplicate selected recurrence overrides are ambiguous");
            expected = clone_event (l->data);
          }
      }
  if (!expected)
    {
      time_t anchor = icaltime_as_timet_with_zone (boundary, boundary.zone);
      ICalTime *from = i_cal_time_new_from_timet_with_zone (anchor, FALSE, i_cal_timezone_get_utc_timezone ());
      ICalTime *to = i_cal_time_new_from_timet_with_zone (anchor + 1, FALSE, i_cal_timezone_get_utc_timezone ());
      SelectedProjection probe = { context, boundary, NULL };
      g_autoptr (GError) local_error = NULL;
      e_cal_recur_generate_instances_sync (e_cal_component_get_icalcomponent (master), from, to,
        project_selected, &probe, resolve_zone_object, context, context->default_zone, NULL, &local_error);
      g_object_unref (from); g_object_unref (to);
      if (local_error) { g_propagate_error (error, g_steal_pointer (&local_error)); return FALSE; }
      expected = probe.projected;
    }
  if (expected && e_cal_component_get_status (expected) != I_CAL_STATUS_CANCELLED)
    {
      g_autofree char *actual = normalized_projection (context, expected, error);
      g_autofree char *selected = normalized_projection (context, before, error);
      if (actual && selected && g_str_equal (actual, selected)) return TRUE;
      if (error && *error) return FALSE;
    }
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT,
    "The selected occurrence changed or no longer belongs to this series");
  return FALSE;
}

static gboolean
adjust_rule (SplitContext *context, ECalComponent *future, ECalComponent *before, ECalComponent *desired, GError **error)
{
  g_autofree char *old = property_text (before, ICAL_RRULE_PROPERTY), *edited = property_text (desired, ICAL_RRULE_PROPERTY);
  gboolean changed = g_strcmp0 (old, edited) != 0;
  if (changed) copy_properties (future, desired, ICAL_RRULE_PROPERTY);
  icalproperty *property = icalcomponent_get_first_property (native (future), ICAL_RRULE_PROPERTY);
  if (!property || changed) return TRUE;
  struct icalrecurrencetype rule = icalproperty_get_rrule (property);
  const char *text = icalproperty_get_value_as_string (property);
  if ((context->day_shift || context->clock_shift) &&
      (strstr (text, "BYHOUR") || strstr (text, "BYMINUTE") || strstr (text, "BYSECOND")))
    return unsupported (error, "The recurrence has explicit time constraints that need review before moving it");
  if (!context->day_shift) return TRUE;
  gboolean weekdays[8] = { FALSE }; guint count = 0;
  for (guint i = 0; i < ICAL_BY_DAY_SIZE && rule.by_day[i] != ICAL_RECURRENCE_ARRAY_MAX; i++)
    {
      if (icalrecurrencetype_day_position (rule.by_day[i]))
        return unsupported (error, "Ordinal weekday constraints need review before moving this series");
      weekdays[icalrecurrencetype_day_day_of_week (rule.by_day[i])] = TRUE; count++;
    }
  gboolean workweek = count == 5 && !weekdays[ICAL_SUNDAY_WEEKDAY] && !weekdays[ICAL_SATURDAY_WEEKDAY];
  if ((rule.freq == ICAL_DAILY_RECURRENCE && count) || (rule.freq == ICAL_WEEKLY_RECURRENCE && workweek))
    {
      struct icaltimetype start;
      if (!read_time (context, desired, ICAL_DTSTART_PROPERTY, &start, error)) return FALSE;
      if (!weekdays[icaltime_day_of_week (start)])
        return unsupported (error, "Choose a day allowed by this recurrence or change Repeat before saving");
      return TRUE;
    }
  if (strstr (text, "BYMONTH") || strstr (text, "BYYEARDAY") || strstr (text, "BYWEEKNO") || strstr (text, "BYSETPOS"))
    return unsupported (error, "The recurrence has imported constraints that cannot follow the chosen anchor safely");
  if (rule.freq == ICAL_WEEKLY_RECURRENCE)
    {
      gint shift = (context->day_shift % 7 + 7) % 7;
      gint wkst = rule.week_start == ICAL_NO_WEEKDAY ? ICAL_MONDAY_WEEKDAY : rule.week_start;
      rule.week_start = (wkst - 1 + shift) % 7 + 1;
      for (guint i = 0; i < ICAL_BY_DAY_SIZE && rule.by_day[i] != ICAL_RECURRENCE_ARRAY_MAX; i++)
        rule.by_day[i] = (icalrecurrencetype_day_day_of_week (rule.by_day[i]) - 1 + shift) % 7 + 1;
      icalproperty_set_rrule (property, rule);
    }
  else if (count)
    return unsupported (error, "The recurrence weekday constraints cannot follow the chosen anchor safely");
  /* Plain MONTHLY/YEARLY keep their chosen frequency on the new anchor, rather
   * than translating every old month's date. COUNT remains the remaining count;
   * UNTIL remains the original inclusive cutoff. */
  return TRUE;
}

/* The future master's own start must be the first meeting its rule yields,
 * whether the rule was kept or explicitly changed. This rejects a start moved
 * past a kept UNTIL, a changed rule that excludes the chosen day, and rules
 * that would make the future series empty. */
static gboolean
validate_future_rule (SplitContext *context, ECalComponent *future, gboolean changed, GError **error)
{
  icalproperty *property = icalcomponent_get_first_property (native (future), ICAL_RRULE_PROPERTY);
  if (!property) return TRUE;
  struct icalrecurrencetype rule = icalproperty_get_rrule (property);
  if (rule.freq == ICAL_NO_RECURRENCE || (rule.count && !icaltime_is_null_time (rule.until)) || rule.count < 0 || rule.interval < 1)
    return unsupported (error, "The recurrence rule is invalid");
  if (changed && (rule.freq == ICAL_SECONDLY_RECURRENCE || rule.freq == ICAL_MINUTELY_RECURRENCE || rule.freq == ICAL_HOURLY_RECURRENCE))
    return unsupported (error, "Repeating more often than daily cannot be split safely");
  struct icaltimetype start;
  if (!read_time (context, future, ICAL_DTSTART_PROPERTY, &start, error)) return FALSE;
  /* A DATE cutoff on a timed series is left to the expansion below, which
   * reads it as EDS does. */
  if (!icaltime_is_null_time (rule.until) && rule.until.is_date == start.is_date)
    {
      struct icaltimetype until = rule.until;
      if (!until.is_date && !icaltime_is_utc (until))
        until.zone = start.zone;
      if (compare_time (until, start) < 0)
        return unsupported (error, "The chosen start is after the end of the repeat rule");
    }
  icalrecur_iterator *iter = icalrecur_iterator_new (eds_rule (rule, start), start);
  if (!iter) return unsupported (error, "The recurrence rule cannot be expanded");
  struct icaltimetype first = icalrecur_iterator_next (iter);
  icalrecur_iterator_free (iter);
  if (icaltime_is_null_time (first) || compare_time (first, start))
    return unsupported (error, "The chosen start is not a meeting of the repeat rule");
  return TRUE;
}

void
gcal_conference_series_split_free (GcalConferenceSeriesSplit *split)
{
  if (!split) return;
  g_free (split->source_uid); g_free (split->future_uid); g_free (split->boundary_rid);
  g_clear_pointer (&split->source_before, g_ptr_array_unref);
  g_clear_pointer (&split->past, g_ptr_array_unref); g_clear_pointer (&split->future, g_ptr_array_unref);
  g_clear_pointer (&split->future_rid_map, g_hash_table_unref); g_free (split);
}

GcalConferenceSeriesSplit *
gcal_conference_series_split_new (const GSList *authoritative, ECalComponent *before, ECalComponent *desired,
  const char *future_uid, ECalRecurResolveTimezoneCb resolver, gpointer timezone_data,
  ICalTimezone *default_zone, GError **error)
{
  if (!authoritative || !E_IS_CAL_COMPONENT (before) || !E_IS_CAL_COMPONENT (desired) ||
      !future_uid || !*future_uid || strpbrk (future_uid, "\r\n"))
    { unsupported (error, "Valid series snapshots and a new UID are required"); return NULL; }
  SplitContext context = { resolver, timezone_data, default_zone ? default_zone : i_cal_timezone_get_utc_timezone () };
  ECalComponent *master = NULL;
  guint masters = 0;
  const char *source_uid = e_cal_component_get_uid (before);
  if (!source_uid || g_strcmp0 (source_uid, e_cal_component_get_uid (desired)) || !g_strcmp0 (source_uid, future_uid))
    { unsupported (error, "The source and future series need distinct stable identities"); return NULL; }
  guint component_count = 0;
  for (const GSList *l = authoritative; l; l = l->next)
    {
      if (++component_count > 10000) { unsupported (error, "The series has too many overrides to plan safely"); return NULL; }
      if (!E_IS_CAL_COMPONENT (l->data) || g_strcmp0 (source_uid, e_cal_component_get_uid (l->data)) || !validate_shape (l->data, error))
        { if (!(error && *error)) unsupported (error, "The authoritative series identity changed"); return NULL; }
      if (!e_cal_component_is_instance (l->data)) { master = l->data; masters++; }
    }
  if (masters != 1 || !validate_shape (before, error) || !validate_shape (desired, error))
    { if (!(error && *error)) unsupported (error, "Exactly one series master is required"); return NULL; }
  struct icaltimetype master_start, master_end, boundary, desired_rid, desired_start, desired_end;
  if (!read_time (&context, master, ICAL_DTSTART_PROPERTY, &master_start, error) ||
      !read_time (&context, master, ICAL_DTEND_PROPERTY, &master_end, error) ||
      !read_time (&context, before, ICAL_RECURRENCEID_PROPERTY, &boundary, error) ||
      !read_time (&context, desired, ICAL_RECURRENCEID_PROPERTY, &desired_rid, error) ||
      !read_time (&context, desired, ICAL_DTSTART_PROPERTY, &desired_start, error) ||
      !read_time (&context, desired, ICAL_DTEND_PROPERTY, &desired_end, error)) return NULL;
  if (master_start.is_date != boundary.is_date || master_start.is_date != desired_start.is_date ||
      desired_start.is_date != desired_end.is_date || compare_time (boundary, desired_rid) || compare_time (desired_start, desired_end) >= 0)
    { unsupported (error, "The selected occurrence identity or time range changed incompatibly"); return NULL; }
  if (e_cal_component_get_status (desired) == I_CAL_STATUS_CANCELLED)
    { unsupported (error, "A cancelled occurrence cannot start a new future series"); return NULL; }
  if (!same_organizer (before, desired))
    { g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "The original organizer cannot be changed"); return NULL; }
  context.source_zone = master_start.zone; context.desired_zone = desired_start.zone; context.is_date = master_start.is_date;
  struct icaltimetype nominal = boundary.is_date ? boundary : icaltime_convert_to_zone (boundary, (icaltimezone *) master_start.zone);
  context.day_shift = civil_day (desired_start) - civil_day (nominal);
  context.clock_shift = desired_start.hour * 3600 + desired_start.minute * 60 + desired_start.second - nominal.hour * 3600 - nominal.minute * 60 - nominal.second;
  icalproperty *desired_property = icalcomponent_get_first_property (native (desired), ICAL_DTSTART_PROPERTY);
  icalparameter *tzid = icalproperty_get_first_parameter (desired_property, ICAL_TZID_PARAMETER);
  context.desired_tzid = tzid ? icalparameter_get_tzid (tzid) : NULL;
  const icalproperty_kind recurrence_dates[] = { ICAL_RDATE_PROPERTY, ICAL_EXDATE_PROPERTY };
  for (guint i = 0; i < G_N_ELEMENTS (recurrence_dates); i++)
    {
      if (icalcomponent_count_properties (native (master), recurrence_dates[i]) > 10000)
        { unsupported (error, "The series has too many recurrence dates to plan safely"); return NULL; }
      for (icalproperty *p = icalcomponent_get_first_property (native (master), recurrence_dates[i]); p;
           p = icalcomponent_get_next_property (native (master), recurrence_dates[i]))
        {
          struct icaltimetype point;
          if (!property_time (&context, p, &point, error) || point.is_date != boundary.is_date)
            { if (!(error && *error)) unsupported (error, "Mixed recurrence date types cannot be split safely"); return NULL; }
        }
    }
  guint prefix = 0; gboolean nominal_member = FALSE;
  if (!bounded_prefix (&context, master, master_start, nominal, &prefix, &nominal_member, error)) return NULL;
  if (!nominal_member && icalcomponent_count_properties (native (master), ICAL_RRULE_PROPERTY))
    { unsupported (error, "Choose a regular rule occurrence before splitting this imported recurrence set"); return NULL; }
  if (!validate_selected (&context, authoritative, master, before, boundary, error)) return NULL;
  for (guint i = 0; i < G_N_ELEMENTS (recurrence_dates); i++)
    {
      g_autofree char *a = property_text (before, recurrence_dates[i]), *b = property_text (desired, recurrence_dates[i]);
      if (g_strcmp0 (a, b))
        { unsupported (error, "Edit recurrence inclusion or exclusion dates separately before splitting the series"); return NULL; }
    }
  g_autoptr (GcalConferenceSeriesSplit) plan = g_new0 (GcalConferenceSeriesSplit, 1);
  plan->source_uid = g_strdup (source_uid); plan->future_uid = g_strdup (future_uid); plan->boundary_rid = canonical_time (boundary);
  plan->source_before = g_ptr_array_new_with_free_func (g_object_unref);
  plan->past = g_ptr_array_new_with_free_func (g_object_unref); plan->future = g_ptr_array_new_with_free_func (g_object_unref);
  plan->future_rid_map = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  g_ptr_array_add (plan->source_before, clone_event (master));
  g_autoptr (ECalComponent) past = clone_event (master);
  ICalTime *at = glib_time (&context, nominal), *original_start = glib_time (&context, master_start);
  ICalComponent *future_ical = e_cal_util_split_at_instance_ex (e_cal_component_get_icalcomponent (master), at, original_start, resolve_zone_object, &context);
  g_object_unref (original_start);
  g_autoptr (ECalComponent) future = future_ical ? e_cal_component_new_from_icalcomponent (future_ical) : clone_event (master);
  gboolean earlier = prefix > 0;
  const icalproperty_kind kinds[] = { ICAL_RDATE_PROPERTY, ICAL_EXDATE_PROPERTY };
  for (guint i = 0; i < G_N_ELEMENTS (kinds); i++)
    {
      remove_properties (native (past), kinds[i]); remove_properties (native (future), kinds[i]);
      for (icalproperty *p = icalcomponent_get_first_property (native (master), kinds[i]); p;
           p = icalcomponent_get_next_property (native (master), kinds[i]))
        {
          struct icaltimetype date;
          if (!property_time (&context, p, &date, error) || date.is_date != boundary.is_date)
            { g_object_unref (at); if (!(error && *error)) unsupported (error, "Mixed recurrence date types cannot be split safely"); return NULL; }
          gboolean in_past = compare_time (date, boundary) < 0;
          if (in_past && kinds[i] == ICAL_RDATE_PROPERTY) earlier = TRUE;
          icalcomponent_add_property (native (in_past ? past : future), icalproperty_new_clone (p));
        }
    }
  /* A DTSTART without RRULE is itself an inclusion. When an earlier RDATE
   * becomes the future anchor, retain that original standalone inclusion. */
  if (!icalcomponent_count_properties (native (master), ICAL_RRULE_PROPERTY) && compare_time (master_start, boundary) > 0)
    add_inclusion (&context, future, master_start);
  GHashTable *identities = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  for (const GSList *l = authoritative; l; l = l->next)
    if (l->data != master)
      {
        struct icaltimetype rid;
        if (!read_time (&context, l->data, ICAL_RECURRENCEID_PROPERTY, &rid, error)) { g_hash_table_unref (identities); g_object_unref (at); return NULL; }
        if (rid.is_date != boundary.is_date)
          { g_hash_table_unref (identities); g_object_unref (at); unsupported (error, "Mixed recurrence identity types cannot be split safely"); return NULL; }
        g_autofree char *key = canonical_time (rid);
        if (g_hash_table_contains (identities, key))
          { g_hash_table_unref (identities); g_object_unref (at); unsupported (error, "Duplicate recurrence overrides are ambiguous"); return NULL; }
        g_hash_table_add (identities, g_strdup (key));
        g_ptr_array_add (plan->source_before, clone_event (l->data));
        if (compare_time (rid, boundary) < 0) { earlier = TRUE; g_ptr_array_add (plan->past, clone_event (l->data)); }
        else
          {
            ECalComponent *copy = compare_time (rid, boundary) == 0 ? clone_event (desired) : clone_event (l->data);
            struct icaltimetype start, end;
            if (compare_time (rid, boundary) != 0)
              {
                if (!read_time (&context, copy, ICAL_DTSTART_PROPERTY, &start, error) || !read_time (&context, copy, ICAL_DTEND_PROPERTY, &end, error))
                  { g_object_unref (copy); g_hash_table_unref (identities); g_object_unref (at); return NULL; }
                write_time (copy, ICAL_DTSTART_PROPERTY, transformed (&context, start), context.desired_tzid);
                write_time (copy, ICAL_DTEND_PROPERTY, transformed (&context, end), context.desired_tzid);
                if (!apply_metadata_delta (copy, master, before, desired, FALSE, error))
                  { g_object_unref (copy); g_hash_table_unref (identities); g_object_unref (at); return NULL; }
              }
            struct icaltimetype new_rid = transformed (&context, rid);
            /* Check the moved wall time before UTC conversion hides a gap. */
            if (!valid_wall_time (new_rid))
              { g_object_unref (copy); g_hash_table_unref (identities); g_object_unref (at); unsupported (error, "The future times fall in an invalid daylight-saving interval"); return NULL; }
            if (!new_rid.is_date) new_rid = icaltime_convert_to_zone (new_rid, icaltimezone_get_utc_timezone ());
            remove_properties (native (copy), ICAL_RRULE_PROPERTY);
            remove_properties (native (copy), ICAL_RDATE_PROPERTY);
            remove_properties (native (copy), ICAL_EXDATE_PROPERTY);
            write_time (copy, ICAL_RECURRENCEID_PROPERTY, new_rid, NULL);
            icalcomponent_set_uid (native (copy), future_uid);
            g_hash_table_insert (plan->future_rid_map, g_strdup (key), canonical_time (new_rid));
            g_ptr_array_add (plan->future, copy);
          }
      }
  g_hash_table_unref (identities);
  plan->whole_series = !earlier;
  if (earlier)
    {
      if (!prefix)
        {
          /* Keep pre-rule RDATE/override history without COUNT=0 (which means
           * unbounded, not empty). An explicit inclusion anchor represents only
           * dates already present in the authoritative set. */
          remove_properties (native (past), ICAL_RRULE_PROPERTY);
          struct icaltimetype anchor = icaltime_null_time ();
          for (icalproperty *p = icalcomponent_get_first_property (native (past), ICAL_RDATE_PROPERTY); p;
               p = icalcomponent_get_next_property (native (past), ICAL_RDATE_PROPERTY))
            {
              struct icaltimetype point;
              if (!property_time (&context, p, &point, error)) { g_object_unref (at); return NULL; }
              if (icaltime_is_null_time (anchor) || compare_time (point, anchor) < 0) anchor = point;
            }
          for (guint i = 0; i < plan->past->len; i++)
            {
              struct icaltimetype point;
              if (!read_time (&context, g_ptr_array_index (plan->past, i), ICAL_RECURRENCEID_PROPERTY, &point, error))
                { g_object_unref (at); return NULL; }
              add_inclusion (&context, past, point);
              if (icaltime_is_null_time (anchor) || compare_time (point, anchor) < 0) anchor = point;
            }
          if (icaltime_is_null_time (anchor)) { g_object_unref (at); unsupported (error, "The past history has no valid anchor"); return NULL; }
          if (!anchor.is_date) anchor = icaltime_convert_to_zone (anchor, (icaltimezone *) context.source_zone);
          icalproperty *start_property = icalcomponent_get_first_property (native (master), ICAL_DTSTART_PROPERTY);
          icalparameter *start_tz = icalproperty_get_first_parameter (start_property, ICAL_TZID_PARAMETER);
          const char *old_tzid = start_tz ? icalparameter_get_tzid (start_tz) : NULL;
          write_time (past, ICAL_DTSTART_PROPERTY, anchor, old_tzid);
          write_time (past, ICAL_DTEND_PROPERTY, icaltime_add (anchor, icaltime_subtract (master_end, master_start)), old_tzid);
        }
      else
        {
          e_cal_util_remove_instances_ex (e_cal_component_get_icalcomponent (past), at, E_CAL_OBJ_MOD_THIS_AND_FUTURE, resolve_zone_object, &context);
          /* EDS truncates by iterating the raw rule, which misses a meeting
           * on a DATE UNTIL day and leaves the rule as it was. End the past
           * just before the chosen meeting, as EDS does for a timed UNTIL. */
          icalproperty *rule_property = icalcomponent_get_first_property (native (past), ICAL_RRULE_PROPERTY);
          struct icalrecurrencetype rule = rule_property ? icalproperty_get_rrule (rule_property) : (struct icalrecurrencetype) { 0 };
          icalproperty *master_start_prop = icalcomponent_get_first_property (native (master), ICAL_DTSTART_PROPERTY);
          gboolean master_floating = !master_start.is_date && !icaltime_is_utc (master_start) &&
                                     !icalproperty_get_first_parameter (master_start_prop, ICAL_TZID_PARAMETER);
          if (rule_property && !icaltime_is_null_time (rule.until) && rule.until.is_date && !boundary.is_date)
            {
              if (master_floating)
                {
                  rule.until = nominal;
                  icaltime_set_timezone (&rule.until, NULL);
                }
              else
                rule.until = icaltime_convert_to_zone (boundary, icaltimezone_get_utc_timezone ());
              icaltime_adjust (&rule.until, 0, 0, 0, -1);
              icalproperty_set_rrule (rule_property, rule);
            }
        }
      /* Native truncation may partition typed exceptions differently; retain our
       * explicit authoritative partition exactly. */
      for (guint i = 0; prefix && i < G_N_ELEMENTS (kinds); i++)
        {
          remove_properties (native (past), kinds[i]);
          for (icalproperty *p = icalcomponent_get_first_property (native (master), kinds[i]); p;
               p = icalcomponent_get_next_property (native (master), kinds[i]))
            {
              struct icaltimetype date;
              if (!property_time (&context, p, &date, error)) { g_object_unref (at); return NULL; }
              if (compare_time (date, boundary) < 0) icalcomponent_add_property (native (past), icalproperty_new_clone (p));
            }
        }
      g_ptr_array_insert (plan->past, 0, g_object_ref (past));
      gboolean found = TRUE;
      if (plan->past->len == 1 && !past_has_instance (&context, past, boundary, &found, error)) { g_object_unref (at); return NULL; }
      if (!found) { plan->whole_series = TRUE; g_ptr_array_set_size (plan->past, 0); }
    }
  g_object_unref (at);
  if (!adjust_rule (&context, future, before, desired, error)) return NULL;
  for (guint i = 0; i < G_N_ELEMENTS (kinds); i++)
    for (icalproperty *p = icalcomponent_get_first_property (native (future), kinds[i]); p;
         p = icalcomponent_get_next_property (native (future), kinds[i]))
      {
        struct icaltimetype old;
        if (!property_time (&context, p, &old, error)) return NULL;
        struct icaltimetype moved = transformed (&context, old);
        if (!valid_wall_time (moved)) { unsupported (error, "The future times fall in an invalid daylight-saving interval"); return NULL; }
        if (!moved.is_date) moved = icaltime_convert_to_zone (moved, icaltimezone_get_utc_timezone ());
        if (kinds[i] == ICAL_EXDATE_PROPERTY) icalproperty_set_exdate (p, moved);
        else { struct icaldatetimeperiodtype date = { 0 }; date.time = moved; icalproperty_set_rdate (p, date); }
        icalproperty_remove_parameter_by_kind (p, ICAL_TZID_PARAMETER);
      }
  write_time (future, ICAL_DTSTART_PROPERTY, desired_start, context.desired_tzid);
  icalproperty *end_property = icalcomponent_get_first_property (native (desired), ICAL_DTEND_PROPERTY);
  icalparameter *end_tz = icalproperty_get_first_parameter (end_property, ICAL_TZID_PARAMETER);
  write_time (future, ICAL_DTEND_PROPERTY, desired_end, end_tz ? icalparameter_get_tzid (end_tz) : context.desired_tzid);
  remove_properties (native (future), ICAL_RECURRENCEID_PROPERTY);
  if (!apply_metadata_delta (future, master, before, desired, TRUE, error)) return NULL;
  {
    g_autofree char *old_rule = property_text (before, ICAL_RRULE_PROPERTY), *new_rule = property_text (desired, ICAL_RRULE_PROPERTY);
    if (!validate_future_rule (&context, future, g_strcmp0 (old_rule, new_rule) != 0, error)) return NULL;
  }
  icalcomponent_set_uid (native (future), future_uid);
  if (plan->future->len && !e_cal_component_has_recurrences (future)) add_inclusion (&context, future, desired_start);
  g_ptr_array_insert (plan->future, 0, g_object_ref (future));
  g_autoptr (GHashTable) new_ids = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  /* Same zone and wall clock is the same instant. A zone change is a move even
   * at the same instant: the zones' daylight-saving rules can differ later. */
  gboolean moved = context.day_shift || context.clock_shift || context.desired_zone != context.source_zone;
  for (guint i = 0; i < plan->future->len; i++)
    {
      ECalComponent *event = g_ptr_array_index (plan->future, i);
      struct icaltimetype start, end;
      if (!read_time (&context, event, ICAL_DTSTART_PROPERTY, &start, error) ||
          !read_time (&context, event, ICAL_DTEND_PROPERTY, &end, error)) return NULL;
      if (!valid_wall_time (start) || !valid_wall_time (end) || compare_time (start, end) >= 0)
        { unsupported (error, "The future times fall in an invalid daylight-saving interval"); return NULL; }
      /* A reminder at a fixed date and time would still fire at the old time.
       * A zone change keeps the wall clock but still moves the meeting. */
      if (moved && has_fixed_time_alarm (event))
        { unsupported (error, "Reminders at a fixed time need review before moving this series"); return NULL; }
      if (e_cal_component_is_instance (event))
        {
          struct icaltimetype rid;
          if (!read_time (&context, event, ICAL_RECURRENCEID_PROPERTY, &rid, error)) return NULL;
          g_autofree char *id = canonical_time (rid);
          if (g_hash_table_contains (new_ids, id))
            { unsupported (error, "The moved recurrence identities overlap ambiguously"); return NULL; }
          g_hash_table_add (new_ids, g_steal_pointer (&id));
        }
    }
  gboolean fixed_alarms = FALSE;
  for (const GSList *l = authoritative; l && !fixed_alarms; l = l->next) fixed_alarms = has_fixed_time_alarm (l->data);
  if (plan->past->len && fixed_alarms)
    {
      /* EDS fires a fixed-time reminder once per calendar object. One dated
       * after the last past meeting ends moves to the future series when the
       * future carries it or this edit removed it; the past keeps the others,
       * and the future drops its copies of what the past keeps. With no past
       * meeting left, the past keeps every one. */
      if (!past_last_end (&context, plan->past, boundary, &plan->has_fixed_alarm_cutoff, &plan->fixed_alarm_cutoff, error)) return NULL;
      if (plan->has_fixed_alarm_cutoff)
        {
          g_autoptr (GHashTable) moved = moved_fixed_alarms ((ECalComponent *const *) plan->future->pdata, plan->future->len, before, desired);
          for (guint i = 0; i < plan->past->len; i++)
            strip_fixed_time_alarms_after (g_ptr_array_index (plan->past, i), plan->fixed_alarm_cutoff, moved);
        }
      for (guint i = 0; i < plan->future->len; i++)
        drop_copied_fixed_time_alarms (g_ptr_array_index (plan->future, i), g_ptr_array_index (plan->past, 0));
    }
  /* Freeze scheduling revisions before any action is journaled. EDS modify
   * changes LAST-MODIFIED but does not advance SEQUENCE for the caller. The
   * caller-provided edited DTSTAMP supplies the clock; planning reads no clock. */
  icalproperty *stamp = icalcomponent_get_first_property (native (desired), ICAL_DTSTAMP_PROPERTY);
  if (!stamp) { unsupported (error, "The edited snapshot needs a scheduling timestamp"); return NULL; }
  if (plan->past->len)
    {
      ECalComponent *changed_master = g_ptr_array_index (plan->past, 0);
      gint sequence = MAX (0, icalcomponent_get_sequence (native (master)));
      if (sequence == G_MAXINT) { unsupported (error, "The source scheduling revision cannot be advanced"); return NULL; }
      icalcomponent_set_sequence (native (changed_master), sequence + 1);
      copy_properties (changed_master, desired, ICAL_DTSTAMP_PROPERTY);
    }
  for (guint i = 0; i < plan->future->len; i++)
    {
      ECalComponent *event = g_ptr_array_index (plan->future, i);
      icalcomponent_set_sequence (native (event), 0);
      copy_properties (event, desired, ICAL_DTSTAMP_PROPERTY);
      remove_properties (native (event), ICAL_CREATED_PROPERTY);
      remove_properties (native (event), ICAL_LASTMODIFIED_PROPERTY);
      icalcomponent_add_property (native (event), icalproperty_new_created (icalproperty_get_dtstamp (stamp)));
      icalcomponent_add_property (native (event), icalproperty_new_lastmodified (icalproperty_get_dtstamp (stamp)));
    }
  g_ptr_array_sort_with_data (plan->source_before, component_order, &context);
  g_ptr_array_sort_with_data (plan->past, component_order, &context);
  g_ptr_array_sort_with_data (plan->future, component_order, &context);
  return g_steal_pointer (&plan);
}
