/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-reminder-utils.h"

static const gchar *
address (const gchar *uri)
{
  return uri && g_ascii_strncasecmp (uri, "mailto:", 7) == 0 ? uri + 7 : uri;
}

static gboolean
same_address (const gchar *a, const gchar *b)
{
  a = address (a);
  b = address (b);
  return a && *a && b && *b && g_ascii_strcasecmp (a, b) == 0;
}

static ICalProperty *
find_attendee (ICalComponent *event, const gchar *email)
{
  ICalProperty *prop;
  if (!event || !email || !*email)
    return NULL;
  for (prop = i_cal_component_get_first_property (event, I_CAL_ATTENDEE_PROPERTY); prop;
       prop = i_cal_component_get_next_property (event, I_CAL_ATTENDEE_PROPERTY))
    {
      if (same_address (i_cal_property_get_attendee (prop), email))
        return prop;
      g_object_unref (prop);
    }
  return NULL;
}

ICalParameterPartstat
gcal_reminder_get_response (ICalComponent *event, const gchar *email)
{
  g_autoptr (ICalProperty) organizer = NULL;
  g_autoptr (ICalProperty) attendee = NULL;
  g_autoptr (ICalParameter) partstat = NULL;
  if (!event || i_cal_component_get_status (event) == I_CAL_STATUS_CANCELLED)
    return I_CAL_PARTSTAT_NONE;
  organizer = i_cal_component_get_first_property (event, I_CAL_ORGANIZER_PROPERTY);
  if (!organizer || same_address (i_cal_property_get_organizer (organizer), email))
    return I_CAL_PARTSTAT_NONE;
  attendee = find_attendee (event, email);
  if (!attendee)
    return I_CAL_PARTSTAT_NONE;
  partstat = i_cal_property_get_first_parameter (attendee, I_CAL_PARTSTAT_PARAMETER);
  return partstat ? i_cal_parameter_get_partstat (partstat) : I_CAL_PARTSTAT_NEEDSACTION;
}

gboolean
gcal_reminder_set_response (ICalComponent *event, const gchar *email, ICalParameterPartstat status)
{
  g_autoptr (ICalProperty) attendee = find_attendee (event, email);
  g_autoptr (ICalParameter) partstat = i_cal_parameter_new_partstat (status);
  g_autoptr (ICalParameter) rsvp = i_cal_parameter_new_rsvp (I_CAL_RSVP_FALSE);
  if (!attendee)
    return FALSE;
  i_cal_property_set_parameter (attendee, partstat);
  i_cal_property_set_parameter (attendee, rsvp);
  return TRUE;
}

typedef struct
{
  ECalClient *client;
  ICalComponent *vcalendar;
} ReminderZoneContext;

static ICalTimezone *
resolve_reminder_timezone (const gchar  *tzid,
                           gpointer      user_data,
                           GCancellable *cancellable,
                           GError      **error)
{
  ReminderZoneContext *ctx = user_data;
  ICalTimezone *zone = NULL;

  if (!tzid || !*tzid)
    return NULL;

  if (g_strcmp0 (tzid, "UTC") == 0)
    return i_cal_timezone_get_utc_timezone ();

  if (ctx && ctx->vcalendar)
    zone = i_cal_component_get_timezone (ctx->vcalendar, tzid);
  if (!zone)
    zone = i_cal_timezone_get_builtin_timezone (tzid);
  if (!zone)
    zone = i_cal_timezone_get_builtin_timezone_from_tzid (tzid);
  if (!zone && ctx && ctx->client)
    zone = e_cal_client_tzlookup_cb (tzid, ctx->client, cancellable, error);

  return zone;
}

static ICalTime *
component_recurrence_time (ReminderZoneContext *ctx,
                           ICalComponent       *component,
                           GCancellable        *cancellable)
{
  g_autoptr (ICalProperty) prop = NULL;
  g_autoptr (ICalParameter) tzid_param = NULL;
  g_autoptr (ICalTime) rid = NULL;

  if (!component)
    return NULL;

  rid = i_cal_component_get_recurrenceid (component);
  if (!rid || i_cal_time_is_null_time (rid))
    return NULL;

  if (i_cal_time_is_date (rid))
    return g_steal_pointer (&rid);

  if (i_cal_time_is_utc (rid))
    {
      i_cal_time_set_timezone (rid, i_cal_timezone_get_utc_timezone ());
      return g_steal_pointer (&rid);
    }

  prop = i_cal_component_get_first_property (component, I_CAL_RECURRENCEID_PROPERTY);
  tzid_param = prop ? i_cal_property_get_first_parameter (prop, I_CAL_TZID_PARAMETER) : NULL;
  if (tzid_param)
    {
      ICalTimezone *zone = resolve_reminder_timezone (i_cal_parameter_get_tzid (tzid_param), ctx, cancellable, NULL);

      if (zone)
        i_cal_time_set_timezone (rid, zone);
    }

  return g_steal_pointer (&rid);
}

static gboolean
same_recurrence_time (ICalTime     *a,
                      ICalTime     *b,
                      ICalTimezone *default_zone)
{
  ICalTimezone *zone_a;
  ICalTimezone *zone_b;

  if (!a && !b)
    return TRUE;
  if (!a || !b)
    return FALSE;

  if (i_cal_time_is_date (a) || i_cal_time_is_date (b))
    {
      if (!i_cal_time_is_date (a) || !i_cal_time_is_date (b))
        return FALSE;
      return i_cal_time_compare_date_only (a, b) == 0;
    }

  zone_a = i_cal_time_is_utc (a) ? i_cal_timezone_get_utc_timezone () : i_cal_time_get_timezone (a);
  zone_b = i_cal_time_is_utc (b) ? i_cal_timezone_get_utc_timezone () : i_cal_time_get_timezone (b);
  if (!zone_a)
    zone_a = default_zone;
  if (!zone_b)
    zone_b = default_zone;

  return i_cal_time_as_timet_with_zone (a, zone_a) == i_cal_time_as_timet_with_zone (b, zone_b);
}

typedef struct
{
  ICalTime *target;
  ICalTimezone *default_zone;
  gboolean matched;
  ICalTime *matched_start;
  ICalTime *matched_end;
} OccurrenceMatch;

static gboolean
match_occurrence_cb (ICalComponent *comp,
                     ICalTime      *instance_start,
                     ICalTime      *instance_end,
                     gpointer       user_data,
                     GCancellable  *cancellable,
                     GError       **error)
{
  OccurrenceMatch *match = user_data;

  if (same_recurrence_time (instance_start, match->target, match->default_zone))
    {
      match->matched = TRUE;
      match->matched_start = i_cal_time_clone (instance_start);
      if (instance_end && !i_cal_time_is_null_time (instance_end))
        match->matched_end = i_cal_time_clone (instance_end);
      return FALSE;
    }

  return TRUE;
}

static void
copy_tzid_if_needed (ICalComponent    *source,
                     ICalPropertyKind  source_kind,
                     ICalComponent    *dest,
                     ICalPropertyKind  dest_kind,
                     ICalTime         *value)
{
  g_autoptr (ICalProperty) source_prop = NULL;
  g_autoptr (ICalProperty) dest_prop = NULL;
  g_autoptr (ICalParameter) source_tzid = NULL;
  g_autoptr (ICalParameter) dest_tzid = NULL;

  if (!source || !dest || !value || i_cal_time_is_date (value) || i_cal_time_is_utc (value))
    return;

  dest_prop = i_cal_component_get_first_property (dest, dest_kind);
  if (!dest_prop)
    return;

  dest_tzid = i_cal_property_get_first_parameter (dest_prop, I_CAL_TZID_PARAMETER);
  if (dest_tzid)
    return;

  source_prop = i_cal_component_get_first_property (source, source_kind);
  source_tzid = source_prop ? i_cal_property_get_first_parameter (source_prop, I_CAL_TZID_PARAMETER) : NULL;
  if (source_tzid)
    {
      g_autoptr (ICalParameter) cloned = i_cal_parameter_clone (source_tzid);
      i_cal_property_set_parameter (dest_prop, cloned);
    }
}

static gchar *
recurrence_id (ICalComponent *event)
{
  g_autoptr (ICalTime) rid = i_cal_component_get_recurrenceid (event);
  return rid && !i_cal_time_is_null_time (rid) ? i_cal_time_as_ical_string (rid) : NULL;
}

gboolean
gcal_reminder_lookup_current (ECalClient *client, ICalComponent *event, ICalComponent **out, GCancellable *cancellable, GError **error)
{
  g_autofree gchar *rid = recurrence_id (event);
  g_autoptr (ICalComponent) found = NULL;
  g_autoptr (ICalComponent) container = NULL;
  g_autoptr (GError) local_error = NULL;
  ICalTimezone *default_zone = client ? e_cal_client_get_default_timezone (client) : NULL;
  ReminderZoneContext zone_ctx = { .client = client, .vcalendar = NULL };
  const gchar *uid = i_cal_component_get_uid (event);

  if (!default_zone)
    default_zone = i_cal_timezone_get_utc_timezone ();

  if (!e_cal_client_get_object_sync (client, uid, rid, &found, cancellable, &local_error))
    {
      if (!rid || !g_error_matches (local_error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND))
        {
          g_propagate_error (error, g_steal_pointer (&local_error));
          return FALSE;
        }
      g_clear_error (&local_error);
      if (!e_cal_client_get_object_sync (client, uid, NULL, &found, cancellable, error))
        return FALSE;
    }

  if (found && i_cal_component_isa (found) == I_CAL_VCALENDAR_COMPONENT)
    {
      container = g_object_ref (found);
      zone_ctx.vcalendar = container;
    }

  g_autoptr (ICalTime) requested_rid = component_recurrence_time (&zone_ctx, event, cancellable);

  if (found && i_cal_component_isa (found) == I_CAL_VCALENDAR_COMPONENT)
    {
      ICalComponent *child;
      g_autoptr (ICalComponent) master = NULL;
      g_autoptr (ICalComponent) matching = NULL;
      for (child = i_cal_component_get_first_component (found, I_CAL_VEVENT_COMPONENT); child;
           child = i_cal_component_get_next_component (found, I_CAL_VEVENT_COMPONENT))
        {
          g_autoptr (ICalTime) child_rid = component_recurrence_time (&zone_ctx, child, cancellable);
          if (!child_rid)
            {
              g_set_object (&master, child);
              if (!requested_rid)
                matching = g_object_ref (child);
            }
          else if (requested_rid && same_recurrence_time (requested_rid, child_rid, default_zone))
            {
              matching = g_object_ref (child);
            }
          g_object_unref (child);
          if (matching)
            break;
        }
      ICalComponent *selected = matching ? matching : master;
      g_set_object (&found, selected);
    }
  if (!found)
    {
      g_set_error_literal (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND, "Meeting not found.");
      return FALSE;
    }
  g_autofree gchar *found_rid = recurrence_id (found);
  if (rid && !found_rid)
    {
      g_autoptr (ICalComponent) validation = i_cal_component_clone (found);
      g_autoptr (ICalTime) start = i_cal_component_get_dtstart (found);
      g_autoptr (ICalTime) end = i_cal_component_get_dtend (found);
      gboolean has_positive_end = start && end && !i_cal_time_is_null_time (end) && i_cal_time_compare (end, start) > 0;
      OccurrenceMatch match = { .target = requested_rid, .default_zone = default_zone };
      ICalTimezone *occ_zone;
      time_t center;

      if (!requested_rid)
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "This occurrence does not belong to the meeting series.");
          return FALSE;
        }

      /* libical's recurrence overlap check needs a positive interval even for
       * valid instantaneous VEVENTs without DTEND or DURATION. DATE values must
       * advance by a day because adding 1 second is a no-op on DATE times. */
      if (start && !has_positive_end)
        {
          g_autoptr (ICalTime) check_end = i_cal_time_clone (start);
          if (i_cal_time_is_date (start))
            i_cal_time_adjust (check_end, 1, 0, 0, 0);
          else
            i_cal_time_adjust (check_end, 0, 0, 0, 1);
          i_cal_component_set_dtend (validation, check_end);
          copy_tzid_if_needed (found, I_CAL_DTSTART_PROPERTY, validation, I_CAL_DTEND_PROPERTY, check_end);
        }

      occ_zone = i_cal_time_is_date (requested_rid) ? default_zone
               : i_cal_time_is_utc (requested_rid) ? i_cal_timezone_get_utc_timezone ()
               : (i_cal_time_get_timezone (requested_rid) ?: default_zone);
      center = i_cal_time_as_timet_with_zone (requested_rid, occ_zone);
      g_autoptr (ICalTime) from = i_cal_time_new_from_timet_with_zone (center - 86400, FALSE, i_cal_timezone_get_utc_timezone ());
      g_autoptr (ICalTime) to = i_cal_time_new_from_timet_with_zone (center + 2 * 86400, FALSE, i_cal_timezone_get_utc_timezone ());

      e_cal_recur_generate_instances_sync (validation, from, to,
                                           match_occurrence_cb, &match,
                                           resolve_reminder_timezone, &zone_ctx,
                                           default_zone, cancellable, &local_error);
      if (local_error)
        {
          g_clear_object (&match.matched_start);
          g_clear_object (&match.matched_end);
          g_propagate_error (error, g_steal_pointer (&local_error));
          return FALSE;
        }

      if (!match.matched || !match.matched_start)
        {
          g_clear_object (&match.matched_start);
          g_clear_object (&match.matched_end);
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "This occurrence does not belong to the meeting series.");
          return FALSE;
        }

      /* Detached occurrences carry no recurrence rules and start at the
       * occurrence time, retaining the master's duration. */
      g_autoptr (ICalComponent) instance = i_cal_component_clone (found);
      i_cal_component_set_recurrenceid (instance, requested_rid);
      copy_tzid_if_needed (event, I_CAL_RECURRENCEID_PROPERTY, instance, I_CAL_RECURRENCEID_PROPERTY, requested_rid);
      i_cal_component_set_dtstart (instance, match.matched_start);
      copy_tzid_if_needed (found, I_CAL_DTSTART_PROPERTY, instance, I_CAL_DTSTART_PROPERTY, match.matched_start);
      if (has_positive_end && match.matched_end)
        {
          i_cal_component_set_dtend (instance, match.matched_end);
          copy_tzid_if_needed (found, I_CAL_DTEND_PROPERTY, instance, I_CAL_DTEND_PROPERTY, match.matched_end);
        }
      else
        {
          i_cal_component_set_dtend (instance, match.matched_start);
          copy_tzid_if_needed (found, I_CAL_DTSTART_PROPERTY, instance, I_CAL_DTEND_PROPERTY, match.matched_start);
        }
      g_clear_object (&match.matched_start);
      g_clear_object (&match.matched_end);

      const ICalPropertyKind rules[] = { I_CAL_RRULE_PROPERTY, I_CAL_RDATE_PROPERTY, I_CAL_EXRULE_PROPERTY, I_CAL_EXDATE_PROPERTY };
      for (guint i = 0; i < G_N_ELEMENTS (rules); i++)
        {
          ICalProperty *rule;
          while ((rule = i_cal_component_get_first_property (instance, rules[i])))
            {
              i_cal_component_remove_property (instance, rule);
              g_object_unref (rule);
            }
        }
      g_set_object (&found, instance);
    }
  *out = g_steal_pointer (&found);
  return TRUE;
}

gchar *
gcal_reminder_dup_account_email (ECalClient *client)
{
  g_autofree gchar *email = NULL;

  if (!client ||
      !e_client_get_backend_property_sync (E_CLIENT (client), E_CAL_BACKEND_PROPERTY_CAL_EMAIL_ADDRESS,
                                           &email, NULL, NULL) ||
      !email || !strchr (email, '@'))
    return NULL;

  g_strstrip (email);
  return g_ascii_strdown (email, -1);
}

GDateTime *
gcal_reminder_datetime (gint64 seconds)
{
  g_autoptr (GDateTime) utc = g_date_time_new_from_unix_utc (seconds);
  g_autoptr (GTimeZone) zone = gcal_util_get_app_timezone_or_local ();
  return utc ? g_date_time_to_timezone (utc, zone) : NULL;
}
