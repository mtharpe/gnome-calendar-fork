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
  g_autoptr (GError) local_error = NULL;
  const gchar *uid = i_cal_component_get_uid (event);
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
  if (i_cal_component_isa (found) == I_CAL_VCALENDAR_COMPONENT)
    {
      ICalComponent *child;
      g_autoptr (ICalComponent) master = NULL;
      g_autoptr (ICalComponent) matching = NULL;
      for (child = i_cal_component_get_first_component (found, I_CAL_VEVENT_COMPONENT); child;
           child = i_cal_component_get_next_component (found, I_CAL_VEVENT_COMPONENT))
        {
          g_autofree gchar *child_rid = recurrence_id (child);
          if (g_strcmp0 (rid, child_rid) == 0)
            matching = g_object_ref (child);
          if (!child_rid)
            g_set_object (&master, child);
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
      g_autoptr (ICalTime) occurrence = i_cal_component_get_recurrenceid (event);
      g_autoptr (ICalComponent) validation = i_cal_component_clone (found);
      g_autoptr (ICalTime) start = i_cal_component_get_dtstart (found);
      g_autoptr (ICalTime) end = i_cal_component_get_dtend (found);
      /* libical's recurrence overlap check needs a positive interval even for
       * valid instantaneous VEVENTs without DTEND or DURATION. */
      if (start && (!end || i_cal_time_is_null_time (end) || i_cal_time_compare (end, start) <= 0))
        {
          g_autoptr (ICalTime) check_end = i_cal_time_clone (start);
          i_cal_time_adjust (check_end, 0, 0, 0, 1);
          i_cal_component_set_dtend (validation, check_end);
        }
      ICalComponent *instance = e_cal_util_construct_instance (validation, occurrence);
      if (!instance)
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "This occurrence does not belong to the meeting series.");
          return FALSE;
        }
      /* Detached occurrences carry no recurrence rules and start at the
       * occurrence time, retaining the master's duration. */
      i_cal_component_set_dtstart (instance, occurrence);
      if (start && end && !i_cal_time_is_null_time (end))
        {
          ICalDuration *duration = i_cal_time_subtract (end, start);
          g_autoptr (ICalTime) instance_end = i_cal_time_add (occurrence, duration);
          i_cal_component_set_dtend (instance, instance_end);
          g_object_unref (duration);
        }
      else
        i_cal_component_set_dtend (instance, occurrence);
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
      g_object_unref (instance);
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
