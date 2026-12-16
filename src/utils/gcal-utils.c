/* gcal-utils.c
 *
 * Copyright (C) 2012 - Erick Pérez Castellanos
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "config.h"

#define G_LOG_DOMAIN "Utils"

/* langinfo.h in glibc 2.27 defines ALTMON_* only if _GNU_SOURCE is defined.  */
#define _GNU_SOURCE

#include "gcal-application.h"
#include "gcal-context.h"
#include "gcal-enums.h"
#include "gcal-utils.h"
#include "gcal-conference-event.h"
#include "gcal-event-widget.h"
#include "gcal-view.h"

#include <libecal/libecal.h>
#include <libedataserver/libedataserver.h>
#include <libsoup/soup.h>

#include <glib/gi18n.h>

#include <langinfo.h>
#include <locale.h>

#include <string.h>
#include <math.h>
#include <stdlib.h>

/**
 * SECTION:gcal-utils
 * @short_description: Utility functions
 * @title:Utility functions
 */

static const gint
ab_day[GCAL_N_WEEKDAYS] =
{
  ABDAY_1,
  ABDAY_2,
  ABDAY_3,
  ABDAY_4,
  ABDAY_5,
  ABDAY_6,
  ABDAY_7,
};

static const gint
month_item[12] =
{
  /* ALTMON_* constants have been introduced in glibc 2.27 (Feb 1, 2018), also
   * have been supported in *BSD family (but not in OS X) since 1990s.
   * If they exist they are the correct way to obtain the month names in
   * nominative case, standalone, without the day number, as used in the
   * calendar header.  This is obligatory in some languages (Slavic, Baltic,
   * Greek, etc.) but also recommended to use in all languages because for
   * other languages there is no difference between ALTMON_* and MON_*.
   * If ALTMON_* is not supported then we must use MON_*.
   */
#ifdef HAVE_ALTMON
  ALTMON_1,
  ALTMON_2,
  ALTMON_3,
  ALTMON_4,
  ALTMON_5,
  ALTMON_6,
  ALTMON_7,
  ALTMON_8,
  ALTMON_9,
  ALTMON_10,
  ALTMON_11,
  ALTMON_12
#else
  MON_1,
  MON_2,
  MON_3,
  MON_4,
  MON_5,
  MON_6,
  MON_7,
  MON_8,
  MON_9,
  MON_10,
  MON_11,
  MON_12
#endif
};

#define SCROLL_HARDNESS 10.0

/**
 * gcal_util_get_weekday:
 * @i: the weekday index
 *
 * Retrieves the weekday name.
 *
 * Returns: (transfer full): the weekday name
 */
gchar*
gcal_util_get_weekday (gint i)
{
  return nl_langinfo (ab_day[i]);
}

/**
 * gcal_util_get_month_name:
 * @i: the month index
 *
 * Retrieves the month name.
 *
 * Returns: (transfer full): the month name
 */
gchar*
gcal_util_get_month_name (gint i)
{
  g_return_val_if_fail (i >= 0 && i < 12, NULL);

  return nl_langinfo (month_item[i]);
}

/**
 * gcal_util_get_circle_paintable_from_color:
 * @color: a #GdkRGBA
 * @size: the size of the surface
 *
 * Creates a circular surface filled with @color. The
 * surface is always @size x @size.
 *
 * Returns: (transfer full): a #cairo_surface_t
 */
GdkPaintable*
gcal_util_get_circle_paintable_from_color (const GdkRGBA *color,
                                           gint           size)
{
  g_autoptr (GtkSnapshot) snapshot = NULL;
  GskRoundedRect rect;

  snapshot = gtk_snapshot_new ();

  gtk_snapshot_push_rounded_clip (snapshot,
                                  gsk_rounded_rect_init_from_rect (&rect,
                                                                   &GRAPHENE_RECT_INIT (0, 0, size, size),
                                                                   size / 2.0));

  gtk_snapshot_append_color (snapshot, color, &GRAPHENE_RECT_INIT (0, 0, size, size));

  gtk_snapshot_pop (snapshot);

  return gtk_snapshot_to_paintable (snapshot, &GRAPHENE_SIZE_INIT (size, size));
}

/**
 * gcal_util_get_desc_from_component:
 * @component: an #ECalComponent
 * @joint_char: the character to use when merging event comments
 *
 * Utility method to handle the extraction of the description from an
 * #ECalComponent. This cycle through the list of #ECalComponentText
 * and concatenate each string into one.
 *
 * Returns: (nullable)(transfer full) a new allocated string with the
 * description
 **/
gchar*
gcal_util_get_desc_from_component (ECalComponent *component,
                                   const gchar   *joint_char)
{
  GSList *text_list;
  GSList *l;

  gchar *desc = NULL;
  text_list = e_cal_component_get_descriptions (component);

  for (l = text_list; l != NULL; l = l->next)
    {
      if (l->data != NULL)
        {
          ECalComponentText *text;
          gchar *carrier;
          text = l->data;

          if (desc != NULL)
            {
              carrier = g_strconcat (desc, joint_char, e_cal_component_text_get_value (text), NULL);
              g_free (desc);
              desc = carrier;
            }
          else
            {
              desc = g_strdup (e_cal_component_text_get_value (text));
            }
        }
    }

  g_slist_free_full (text_list, e_cal_component_text_free);
  return desc != NULL ? g_strstrip (desc) : NULL;
}

/**
 * gcal_util_get_first_weekday:
 *
 * Finds the locale default first day of week
 * respecting the ISO day counting (Monday: 1 - Sunday: 7).
 *
 * Prefer using `GcalContext:week-start-day` property or
 * the `GcalContext:gcal_context_get_week_start_day()` method
 * to get the current setting from gsettings-desktop-schemas.
 * Use this utility method only as a fallback.
 *
 * Returns: the first weekday, from 1 to 7
 */
gint
gcal_util_get_first_weekday_iso (void)
{
  gint week_start;

#ifdef HAVE__NL_TIME_FIRST_WEEKDAY

  union { unsigned int baseline; char *offset; } langinfo;
  gint iso_week_base = 7; /* default to Sunday (19971130) */
  gint first_weekday = 1;
  guint week_origin;

  /* first day of week index */
  langinfo.offset = nl_langinfo (_NL_TIME_FIRST_WEEKDAY);
  first_weekday = langinfo.offset[0];

  /* find the baseline week origin */
  langinfo.offset = nl_langinfo (_NL_TIME_WEEK_1STDAY);
  week_origin = langinfo.baseline;

  if (week_origin == 19971130) /* Sunday */
    iso_week_base = 7;
  else if (week_origin == 19971201) /* Monday */
    iso_week_base = 1;
  else if (week_origin == 19971129) /* unusual: Saturday */
    iso_week_base = 6;
  else
    g_warning ("Unknown value of _NL_TIME_WEEK_1STDAY.\n");

  week_start = ((iso_week_base - 1 + (first_weekday - 1)) % GCAL_N_WEEKDAYS) + 1;
#else

  gchar *gtk_week_start;


  /* Use a define to hide the string from xgettext */
# define GTK_WEEK_START "calendar:week_start:0"
  gtk_week_start = dgettext ("gtk40", GTK_WEEK_START);

  if (strncmp (gtk_week_start, "calendar:week_start:", 20) == 0)
    week_start = *(gtk_week_start + 20) - '0';
  else
    week_start = -1;

  if (week_start < 0 || week_start > GCAL_N_WEEKDAYS - 1)
    {
      g_warning ("Whoever translated calendar:week_start:0 for GTK+ "
                 "did so wrongly.\n");
      week_start = 0;
    }

#endif

  return week_start;
}

/**
 * gcal_util_build_component_from_details:
 * @summary:
 * @initial_date:
 * @final_date:
 *
 * Create a component with the provided details
 *
 * Returns: (transfer full): an {@link ECalComponent} object
 **/
ECalComponent*
gcal_util_build_component_from_details (const gchar *summary,
                                        GDateTime   *initial_date,
                                        GDateTime   *final_date)
{
  ECalComponent *event = NULL;
  ECalComponentDateTime *dt = NULL;
  ECalComponentText *summ = NULL;
  ICalTimezone *tz = NULL;
  ICalTime *itt = NULL;
  gboolean all_day = FALSE;

  event = e_cal_component_new ();
  e_cal_component_set_new_vtype (event, E_CAL_COMPONENT_EVENT);

  /*
   * Check if the event is all day. Notice that it can be all day even
   * without the final date.
   */
  all_day = gcal_date_time_is_date (initial_date) && (final_date ? gcal_date_time_is_date (final_date) : TRUE);

  /*
   * When the event is all day, we consider UTC timezone by default. Otherwise,
   * we always use the system timezone to create new events
   */
  if (all_day)
    {
      tz = i_cal_timezone_get_utc_timezone ();
    }
  else
    {
      g_autoptr (GTimeZone) zone = NULL;
      zone = gcal_util_get_app_timezone_or_local ();
      tz = gcal_timezone_to_icaltimezone (zone);
    }

  /* Start date */
  itt = gcal_date_time_to_icaltime (initial_date);
  i_cal_time_set_timezone (itt, tz);
  i_cal_time_set_is_date (itt, all_day);
  dt = e_cal_component_datetime_new_take (itt, tz ? g_strdup (i_cal_timezone_get_tzid (tz)) : NULL);
  e_cal_component_set_dtstart (event, dt);

  e_cal_component_datetime_free (dt);

  /* End date */
  g_autoptr (GDateTime) owned_final_date = NULL;
  if (!final_date)
    {
      owned_final_date = g_date_time_add_days (initial_date, 1);
      final_date = owned_final_date;
    }

  itt = gcal_date_time_to_icaltime (final_date);
  i_cal_time_set_timezone (itt, tz);
  i_cal_time_set_is_date (itt, all_day);
  dt = e_cal_component_datetime_new_take (itt, tz ? g_strdup (i_cal_timezone_get_tzid (tz)) : NULL);
  e_cal_component_set_dtend (event, dt);

  e_cal_component_datetime_free (dt);

  /* Summary */
  summ = e_cal_component_text_new (summary, NULL);
  e_cal_component_set_summary (event, summ);
  e_cal_component_text_free (summ);

  e_cal_component_abort_sequence (event);

  return event;
}

/**
 * gcal_util_format_utc_offset:
 * @offset: an UTC offset
 *
 * Formats the UTC offset to a string that GTimeZone can
 * parse. E.g. "-0300" or "+0530".
 *
 * Returns: (transfer full): a string representing the
 * offset
 */
gchar*
gcal_util_format_utc_offset (gint64 offset)
{
  const char *sign = "+";
  gint hours, minutes, seconds;

  if (offset < 0) {
      offset = -offset;
      sign = "-";
  }

  /* offset can be seconds or microseconds */
  if (offset >= 1000000)
    offset = offset / 1000000;

  hours = offset / 3600;
  minutes = (offset % 3600) / 60;
  seconds = offset % 60;

  if (seconds > 0)
    return g_strdup_printf ("%s%02i%02i%02i", sign, hours, minutes, seconds);
  else
    return g_strdup_printf ("%s%02i%02i", sign, hours, minutes);
}

/**
 * gcal_util_get_alarm_trigger_minutes:
 * @event: a #GcalEvent
 * @alarm: a #ECalComponentAlarm
 *
 * Calculates the number of minutes before @event's
 * start time that the alarm should be triggered.
 *
 * Returns: the number of minutes before the event
 * start that @alarm will be triggered.
 */
gint
gcal_util_get_alarm_trigger_minutes (GcalEvent          *event,
                                     ECalComponentAlarm *alarm)
{
  ECalComponentAlarmTrigger *trigger;
  ICalDuration *duration;
  GDateTime *alarm_dt;
  gint diff;

  trigger = e_cal_component_alarm_get_trigger (alarm);

  /*
   * We only support alarms relative to the start date, and solely
   * ignore whetever different it may be.
   */
  if (!trigger || e_cal_component_alarm_trigger_get_kind (trigger) != E_CAL_COMPONENT_ALARM_TRIGGER_RELATIVE_START)
    return -1;

  duration = e_cal_component_alarm_trigger_get_duration (trigger);
  alarm_dt = g_date_time_add_full (gcal_event_get_date_start (event),
                                   0,
                                   0,
                                   - (i_cal_duration_get_days (duration) + i_cal_duration_get_weeks (duration) * GCAL_N_WEEKDAYS),
                                   - i_cal_duration_get_hours (duration),
                                   - i_cal_duration_get_minutes (duration),
                                   - i_cal_duration_get_seconds (duration));

  diff = g_date_time_difference (gcal_event_get_date_start (event), alarm_dt) / G_TIME_SPAN_MINUTE;

  g_clear_pointer (&alarm_dt, g_date_time_unref);

  return diff;
}

struct
{
  const gchar        *territory;
  GcalWeekDay         no_work_days;
} no_work_day_per_locale[] = {
  { "AE", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* United Arab Emirates */,
  { "AF", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Afghanistan */,
  { "BD", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Bangladesh */,
  { "BH", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Bahrain */,
  { "BN", GCAL_WEEK_DAY_SUNDAY   | GCAL_WEEK_DAY_FRIDAY   } /* Brunei Darussalam */,
  { "CR", GCAL_WEEK_DAY_SATURDAY                          } /* Costa Rica */,
  { "DJ", GCAL_WEEK_DAY_FRIDAY                            } /* Djibouti */,
  { "DZ", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Algeria */,
  { "EG", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Egypt */,
  { "GN", GCAL_WEEK_DAY_SATURDAY                          } /* Equatorial Guinea */,
  { "HK", GCAL_WEEK_DAY_SATURDAY                          } /* Hong Kong */,
  { "IL", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Israel */,
  { "IQ", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Iraq */,
  { "IR", GCAL_WEEK_DAY_THURSDAY | GCAL_WEEK_DAY_FRIDAY   } /* Iran */,
  { "KW", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Kuwait */,
  { "KZ", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Kazakhstan */,
  { "LY", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Libya */,
  { "MX", GCAL_WEEK_DAY_SATURDAY                          } /* Mexico */,
  { "MY", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Malaysia */,
  { "NP", GCAL_WEEK_DAY_SATURDAY                          } /* Nepal */,
  { "OM", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Oman */,
  { "QA", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Qatar */,
  { "SA", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Saudi Arabia */,
  { "SU", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Sudan */,
  { "SY", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Syria */,
  { "UG", GCAL_WEEK_DAY_SUNDAY                            } /* Uganda */,
  { "YE", GCAL_WEEK_DAY_FRIDAY   | GCAL_WEEK_DAY_SATURDAY } /* Yemen */,
};


/**
 * gcal_util_is_workday:
 * @day: a guint representing the ISO 8601 day of a week (1…Monday, 7…Sunday)
 *
 * Checks whether @day is workday or not based on the Territory part of Locale.
 *
 * Returns: %TRUE if @day is a workday, %FALSE otherwise.
 */
gboolean
gcal_util_is_workday (guint day)
{
  GcalWeekDay no_work_days;
  gchar *locale;
  gchar territory[3] = { 0, };
  guint i;

  if (day < 1 || day > GCAL_N_WEEKDAYS)
    return FALSE;

  no_work_days = GCAL_WEEK_DAY_SATURDAY | GCAL_WEEK_DAY_SUNDAY;

  locale = setlocale (LC_TIME, NULL);

  if (!locale || g_utf8_strlen (locale, -1) < 5)
    {
      g_warning ("Locale is unset or lacks territory code, assuming Saturday and Sunday as non workdays");
      return !(no_work_days & 1 << day);
    }

  territory[0] = locale[3];
  territory[1] = locale[4];

  for (i = 0; i < G_N_ELEMENTS (no_work_day_per_locale); i++)
    {
      if (g_strcmp0 (territory, no_work_day_per_locale[i].territory) == 0)
        {
          no_work_days = no_work_day_per_locale[i].no_work_days;
          break;
        }
    }

  return !(no_work_days & 1 << day);
}

GList*
gcal_util_filter_children_by_uid_and_modtype (GtkWidget             *widget,
                                              GcalRecurrenceModType  mod,
                                              const gchar           *uid)
{
  GtkWidget *child;
  GcalEvent *event;
  GList *result;

  event = NULL;
  result = NULL;

  /* First pass: find the GcalEvent */
  for (child = gtk_widget_get_first_child (widget);
       child;
       child = gtk_widget_get_next_sibling (child))
    {
      GcalEventWidget *event_widget;
      GcalEvent *ev;

      /* Safeguard against stray widgets */
      if (!GCAL_IS_EVENT_WIDGET (child))
        continue;

      event_widget = GCAL_EVENT_WIDGET (child);
      ev = gcal_event_widget_get_event (event_widget);

      if (g_str_equal (uid, gcal_event_get_uid (ev)))
        {
          result = g_list_prepend (result, event_widget);
          event = ev;
        }
    }

  /* Second pass: find the other related events */
  if (event && mod != GCAL_RECURRENCE_MOD_THIS_ONLY)
    {
      g_autofree gchar *id_prefix = NULL;
      gsize id_prefix_len;
      ECalComponentId *id;
      ECalComponent *component;
      GcalCalendar *calendar;

      component = gcal_event_get_component (event);
      calendar = gcal_event_get_calendar (event);
      id = e_cal_component_get_id (component);
      id_prefix = g_strdup_printf ("%s:%s", gcal_calendar_get_id (calendar), e_cal_component_id_get_uid (id));
      id_prefix_len = strlen (id_prefix);

      for (child = gtk_widget_get_first_child (widget);
           child;
           child = gtk_widget_get_next_sibling (child))
        {
          GcalEventWidget *event_widget;
          GcalEvent *ev;
          const gchar *ev_uid;

          /* Safeguard against stray widgets */
          if (!GCAL_IS_EVENT_WIDGET (child))
            continue;

          event_widget = GCAL_EVENT_WIDGET (child);
          ev = gcal_event_widget_get_event (event_widget);
          ev_uid = gcal_event_get_uid (ev);

          if (g_str_equal (ev_uid, uid))
            continue;

          if (!g_str_has_prefix (ev_uid, id_prefix) ||
              (ev_uid[id_prefix_len] != '\0' && ev_uid[id_prefix_len] != ':'))
            continue;

          if (mod == GCAL_RECURRENCE_MOD_ALL)
            {
              result = g_list_prepend (result, event_widget);
            }
          else if (mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE)
            {
              if (g_date_time_compare (gcal_event_get_date_start (event), gcal_event_get_date_start (ev)) < 0)
                result = g_list_prepend (result, event_widget);
            }

        }

      e_cal_component_id_free (id);
    }

  return result;
}

static GDBusProxy *
create_dbus_proxy (GDBusConnection *connection,
                   const gchar     *name,
                   const gchar     *object_path)
{
  return g_dbus_proxy_new_sync (connection,
                                G_DBUS_PROXY_FLAGS_NONE,
                                NULL,
                                name,
                                object_path,
                                "org.gtk.Actions",
                                NULL,
                                NULL);
}

void
gcal_util_launch_gnome_settings (GDBusConnection *connection,
                                 const gchar     *panel_id,
                                 const gchar     *action)
{
  g_autoptr (GDBusProxy) proxy = NULL;
  GVariantBuilder builder;
  GVariant *params[3];
  GVariant *array[1];

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("av"));

  g_assert (panel_id != NULL && *panel_id != '\0');

  if (!action)
    {
      g_variant_builder_add (&builder, "v", g_variant_new_string (""));
    }
  else
    {
      g_variant_builder_add (&builder, "v", g_variant_new_string (action));
    }

  array[0] = g_variant_new ("v", g_variant_new ("(sav)", panel_id, &builder));

  params[0] = g_variant_new_string ("launch-panel");
  params[1] = g_variant_new_array (G_VARIANT_TYPE ("v"), array, 1);
  params[2] = g_variant_new_array (G_VARIANT_TYPE ("{sv}"), NULL, 0);

  proxy = create_dbus_proxy (connection, "org.gnome.Settings", "/org/gnome/Settings");

  /* Fallback for old GNOME versions */
  if (!proxy)
    proxy = create_dbus_proxy (connection, "org.gnome.ControlCenter", "/org/gnome/ControlCenter");

  if (!proxy)
    {
      g_warning ("Couldn't open panel '%s'", panel_id);
      return;
    }

  g_dbus_proxy_call_sync (proxy,
                          "Activate",
                          g_variant_new_tuple (params, 3),
                          G_DBUS_CALL_FLAGS_NONE,
                          -1,
                          NULL,
                          NULL);
}

gchar*
gcal_util_format_filename_for_display (const gchar *filename)
{
  /*
   * Foo_bar-something-cool.ics
   */
  g_autofree gchar *display_name = NULL;
  gchar *file_extension;

  display_name = g_strdup (filename);

  /* Strip out the file extension */
  file_extension = g_strrstr (display_name, ".");
  if (file_extension)
    *file_extension = '\0';

  /* Replace underscores with spaces */
  display_name = g_strdelimit (display_name, "_", ' ');
  display_name = g_strstrip (display_name);

  return g_steal_pointer (&display_name);
}

static gboolean
gcal_util_extract_google_section (const gchar  *description,
                                   gchar       **out_description,
                                   gchar       **out_meeting_url)
{
  g_autofree gchar *actual_description = NULL;
  g_autofree gchar *meeting_url = NULL;
  gsize description_len;
  gsize delimiter_len;
  const gchar *first_delimiter;
  const gchar *section_start;
  const gchar *last_delimiter;

  if (!description)
    return FALSE;

#define GOOGLE_DELIMITER "-::~:~::~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~::~:~::-"

  description_len = strlen (description);
  first_delimiter = g_strstr_len (description, description_len, GOOGLE_DELIMITER);
  if (!first_delimiter)
    return FALSE;

  delimiter_len = strlen (GOOGLE_DELIMITER);
  section_start = first_delimiter + delimiter_len;
  last_delimiter = g_strstr_len (section_start,
                                 description_len - (section_start - description),
                                 GOOGLE_DELIMITER);
  if (!last_delimiter)
    return FALSE;

  if (out_description)
    actual_description = g_strndup (description, first_delimiter - description);

  if (out_meeting_url)
    {
      const gchar *meet_url_start;

      meet_url_start = g_strstr_len (section_start,
                                     last_delimiter - section_start,
                                     "https://meet.google.com");
      if (meet_url_start)
        {
          const gchar *end = meet_url_start;

          while (end < last_delimiter && *end != '\0' && !g_ascii_isspace (*end))
            end++;

          meeting_url = g_strndup (meet_url_start, end - meet_url_start);
        }
    }

  if (out_description)
    *out_description = actual_description ? g_steal_pointer (&actual_description) : g_strdup (description);

  if (out_meeting_url)
    *out_meeting_url = g_steal_pointer (&meeting_url);

  return TRUE;
}

static gboolean
gcal_util_extract_teams_section (const gchar  *description,
                                  gchar       **out_description,
                                  gchar       **out_meeting_url)
{
  g_autofree gchar *actual_description = NULL;
  g_autofree gchar *meeting_url = NULL;
  gsize description_len;
  gsize delimiter_len;
  const gchar *first_delimiter;
  const gchar *section_start;
  const gchar *last_delimiter;

  if (!description)
    return FALSE;

#define TEAMS_DELIMITER "________________________________________________________________________________"

  description_len = strlen (description);
  first_delimiter = g_strstr_len (description, description_len, TEAMS_DELIMITER);
  if (!first_delimiter)
    return FALSE;

  delimiter_len = strlen (TEAMS_DELIMITER);
  section_start = first_delimiter + delimiter_len;
  last_delimiter = g_strstr_len (section_start,
                                 description_len - (section_start - description),
                                 TEAMS_DELIMITER);
  if (!last_delimiter)
    return FALSE;

  if (out_description)
    actual_description = g_strndup (description, first_delimiter - description);

  if (out_meeting_url)
    {
      const gchar *meet_url_start;

      meet_url_start = g_strstr_len (section_start,
                                     last_delimiter - section_start,
                                     "https://teams.microsoft.com");
      if (meet_url_start)
        {
          const gchar *end = g_strstr_len (meet_url_start,
                                           last_delimiter - meet_url_start,
                                           "\n");

          if (!end)
            {
              end = meet_url_start;
              while (end < last_delimiter && *end != '\0' && !g_ascii_isspace (*end))
                end++;
            }
          else
            {
              while (end > meet_url_start && g_ascii_isspace (end[-1]))
                end--;
            }

          meeting_url = g_strndup (meet_url_start, end - meet_url_start);
        }
    }

  if (out_description)
    *out_description = actual_description ? g_steal_pointer (&actual_description) : g_strdup (description);

  if (out_meeting_url)
    *out_meeting_url = g_steal_pointer (&meeting_url);

  return TRUE;
}

/**
 * gcal_util_extract_meeting_url:
 * @description: (nullable): a string description
 * @out_description: (nullable)(transfer full): return location for a parsed description
 * @out_meeting_url: (nullable)(transfer full): return location for the parsed meeting url
 *
 * Parses @description for meeting URLs.
 */
static gboolean
extract_calendar_conference_section (const char *description, char **out_description, char **out_url)
{
  return gcal_conference_description_extract (description, out_description, out_url);
}

void
gcal_util_extract_meeting_url (const char  *description,
                               char       **out_description,
                               char       **out_meeting_url)
{
  if (!extract_calendar_conference_section (description, out_description, out_meeting_url) &&
      !gcal_util_extract_google_section (description, out_description, out_meeting_url) &&
      !gcal_util_extract_teams_section (description, out_description, out_meeting_url))
    {
      if (out_description)
        *out_description = g_strdup (description);

      if (out_meeting_url)
        *out_meeting_url = NULL;
    }
}

static const gchar *notes_known_tags[] = {
  "br", "p", "div", "span", "b", "i", "u", "s", "strong", "em", "a", "font", "ul", "ol", "li",
  "h1", "h2", "h3", "h4", "h5", "h6", "table", "tr", "td", "th", "tbody", "thead", "hr", "blockquote",
  "pre", "code", "html", "body", "head", "style", "script", "center", "img", "small", "sup", "sub",
  "section", "article", "header", "footer", "nav", "label", "tt", "dl", "dt", "dd", "caption", "col",
  "colgroup", "meta", "link", "title", "svg", "figure", "details", "summary", "button", "form",
  "input", "abbr", "mark", "cite", "big", "strike", "del", "ins", "q", NULL
};

/*
 * Parses a syntactic HTML tag at @p ("<", optional "/", a name made of
 * letters, digits and ":-.", then whitespace, ">" or "/>"). The closing ">"
 * is found outside quoted attribute values. Returns the tag's length, or 0.
 * @out_name is the lowercased name; @out_known tells whether it is a known
 * HTML element or a namespaced (Office-style) one.
 */
static gsize
notes_parse_tag (const gchar  *p,
                 gchar       **out_name,
                 gboolean     *out_closing,
                 gboolean     *out_known,
                 gboolean     *out_self_closing)
{
  const gchar *q = p + 1;
  const gchar *name;
  gsize name_len;
  gchar quote = 0;
  gboolean closing = FALSE, known = FALSE, namespaced = FALSE, self_closing = FALSE;
  g_autofree gchar *lower = NULL;
  guint i;

  if (*q == '/')
    {
      closing = TRUE;
      q++;
    }

  name = q;
  if (!g_ascii_isalpha (*q))
    return 0;
  for (name_len = 0; q[name_len] != '\0' &&
                     (g_ascii_isalnum (q[name_len]) || strchr (":-.", q[name_len]) != NULL); name_len++)
    {
      if (q[name_len] == ':')
        {
          if (!g_ascii_isalpha (q[name_len + 1]) || name_len == 0)
            return 0;
          namespaced = TRUE;
        }
    }
  q += name_len;

  if (*q == '/' && q[1] == '>')
    {
      self_closing = !closing;
      q++;
    }
  else if (*q != '>' && !g_ascii_isspace (*q))
    return 0;

  /* Find the closing '>' outside of quotes */
  for (; *q; q++)
    {
      if (quote)
        {
          if (*q == quote)
            quote = 0;
        }
      else if (*q == '"' || *q == '\'')
        quote = *q;
      else if (*q == '>')
        break;
    }
  if (*q != '>')
    return 0;

  if (!closing && q > p + 1 && q[-1] == '/')
    self_closing = TRUE;

  lower = g_ascii_strdown (name, name_len);
  for (i = 0; notes_known_tags[i]; i++)
    {
      if (g_str_equal (notes_known_tags[i], lower))
        {
          known = TRUE;
          break;
        }
    }

  *out_name = g_steal_pointer (&lower);
  *out_closing = closing;
  *out_known = known || namespaced;
  if (out_self_closing)
    *out_self_closing = self_closing;
  return q - p + 1;
}

static gsize
notes_decode_entity (const gchar *p,
                     GString     *out)
{
  static const struct { const gchar *name; const gchar *text; } named[] = {
    { "&amp;", "&" }, { "&lt;", "<" }, { "&gt;", ">" }, { "&quot;", "\"" },
    { "&apos;", "'" }, { "&nbsp;", " " },
    { "&rsquo;", "\u2019" }, { "&lsquo;", "\u2018" }, { "&ldquo;", "\u201C" }, { "&rdquo;", "\u201D" },
    { "&ndash;", "\u2013" }, { "&mdash;", "\u2014" }, { "&hellip;", "\u2026" }, { "&copy;", "\u00A9" },
    { "&reg;", "\u00AE" }, { "&trade;", "\u2122" }, { "&bull;", "\u2022" }, { "&middot;", "\u00B7" },
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (named); i++)
    {
      gsize len = strlen (named[i].name);

      if (strncmp (p, named[i].name, len) == 0)
        {
          g_string_append (out, named[i].text);
          return len;
        }
    }

  if (p[1] == '#')
    {
      const gchar *q = p + 2;
      gint base = 10;
      guint64 value;
      gchar *endptr = NULL;

      if (*q == 'x' || *q == 'X')
        {
          base = 16;
          q++;
        }

      if (g_ascii_isxdigit (*q))
        {
          value = g_ascii_strtoull (q, &endptr, base);
          if (endptr && *endptr == ';' && value > 0 && g_unichar_validate ((gunichar) value) && value <= 0x10FFFF)
            {
              g_string_append_unichar (out, value == 0xA0 ? ' ' : (gunichar) value);
              return endptr - p + 1;
            }
        }
    }

  return 0;
}

/* The decoded href of the tag at @tag (@len bytes), or NULL */
static gchar *
notes_dup_href (const gchar *tag,
                gsize        len)
{
  g_autofree gchar *copy = g_strndup (tag, len);
  const gchar *p = copy;

  /* Skip '<' and tag name */
  if (*p == '<')
    p++;
  while (*p && !g_ascii_isspace (*p) && *p != '>' && *p != '/')
    p++;

  while (*p && *p != '>')
    {
      const gchar *attr_start;
      const gchar *attr_end;
      const gchar *val_start;
      const gchar *val_end;
      gchar quote = 0;

      while (g_ascii_isspace (*p))
        p++;
      if (!*p || *p == '>')
        break;
      if (*p == '/')
        {
          if (p[1] == '>')
            break;
          p++;
          continue;
        }

      attr_start = p;
      while (*p && !g_ascii_isspace (*p) && *p != '=' && *p != '>' && *p != '/')
        p++;
      attr_end = p;

      while (g_ascii_isspace (*p))
        p++;
      if (*p != '=')
        continue;
      p++;
      while (g_ascii_isspace (*p))
        p++;

      if (*p == '"' || *p == '\'')
        quote = *p++;

      val_start = p;
      while (*p && (quote ? *p != quote : !g_ascii_isspace (*p) && *p != '>'))
        p++;
      val_end = p;

      if (quote && *p == quote)
        p++;

      if (attr_end - attr_start == 4 &&
          g_ascii_strncasecmp (attr_start, "href", 4) == 0)
        {
          g_autoptr (GString) decoded = g_string_new (NULL);

          for (const gchar *c = val_start; c < val_end;)
            {
              gsize entity = *c == '&' ? notes_decode_entity (c, decoded) : 0;

              if (entity > 0)
                {
                  c += entity;
                  continue;
                }
              g_string_append_c (decoded, *c++);
            }

          return g_strstrip (g_string_free (g_steal_pointer (&decoded), FALSE));
        }
    }

  return NULL;
}

/* A description is HTML if it has a recognizable tag, a comment or an HTML entity. */
gboolean
gcal_util_notes_has_html (const gchar *text)
{
  g_autoptr (GString) scratch = g_string_new (NULL);
  const gchar *p;

  for (p = text; *p; p++)
    {
      if (g_str_has_prefix (p, "<!--"))
        return TRUE;

      if (*p == '<')
        {
          g_autofree gchar *name = NULL;
          gboolean closing, known = FALSE;

          if (notes_parse_tag (p, &name, &closing, &known, NULL) > 0 && known)
            return TRUE;
        }
      else if (*p == '&' && notes_decode_entity (p, scratch) > 0)
        {
          return TRUE;
        }
    }

  return FALSE;
}

/**
 * gcal_util_notes_to_markup:
 * @description: (nullable): event notes, after the meeting URL was removed
 *
 * Converts event notes, which may be plain text or HTML, into valid Pango
 * markup: line-breaking tags become newlines, other HTML tags are dropped,
 * entities are decoded, text is escaped and web links are made clickable.
 *
 * Returns: (transfer full) (nullable): the markup, or %NULL if nothing
 * visible remains
 */
gchar *
gcal_util_notes_to_markup (const gchar *description)
{
  g_autoptr (GString) plain = NULL;
  g_autoptr (GString) collapsed = NULL;
  g_autoptr (GString) markup = NULL;
  g_autofree gchar *stripped = NULL;
  g_autofree gchar *valid = NULL;
  g_autofree gchar *link_href = NULL;
  const gchar *p;
  gsize link_start = 0;
  guint newlines = 0;
  gboolean html;

  if (!description)
    return NULL;

  valid = g_utf8_make_valid (description, -1);
  html = gcal_util_notes_has_html (valid);

  plain = g_string_new (NULL);
  for (p = valid; *p;)
    {
      if (html && g_str_has_prefix (p, "<!--"))
        {
          const gchar *end = strstr (p + 4, "-->");

          p = end ? end + 3 : p + strlen (p);
          continue;
        }

      if (html && *p == '<')
        {
          g_autofree gchar *name = NULL;
          gboolean closing = FALSE, known = FALSE, self_closing = FALSE;
          gsize len = notes_parse_tag (p, &name, &closing, &known, &self_closing);

          if (len > 0)
            {
              /* A web link keeps its target when its text says something else */
              if (g_str_equal (name, "a") && !closing)
                {
                  g_free (link_href);
                  link_href = notes_dup_href (p, len);
                  link_start = plain->len;
                }
              else if (g_str_equal (name, "a") && closing && link_href)
                {
                  g_autofree gchar *text = g_strstrip (g_strdup (plain->str + MIN (link_start, plain->len)));

                  if ((g_str_has_prefix (link_href, "http://") || g_str_has_prefix (link_href, "https://")) &&
                      g_strcmp0 (text, link_href) != 0)
                    g_string_append_printf (plain, *text ? " (%s)" : "%s", link_href);

                  g_clear_pointer (&link_href, g_free);
                }

              p += len;

              if (!closing && !self_closing &&
                  (g_str_equal (name, "style") || g_str_equal (name, "script") ||
                   g_str_equal (name, "head")))
                {
                  g_autofree gchar *end_tag = g_strdup_printf ("</%s", name);
                  gsize end_tag_len = strlen (end_tag);
                  const gchar *found = NULL, *q;

                  for (q = p; *q; q++)
                    {
                      if (g_ascii_strncasecmp (q, end_tag, end_tag_len) == 0 &&
                          (q[end_tag_len] == '>' || g_ascii_isspace (q[end_tag_len])))
                        {
                          found = q;
                          break;
                        }
                    }

                  if (found)
                    {
                      gchar *end_name = NULL;
                      gboolean c, k;
                      gsize elen = notes_parse_tag (found, &end_name, &c, &k, NULL);

                      g_free (end_name);
                      p = found + (elen > 0 ? elen : end_tag_len);
                    }
                  else
                    {
                      p += strlen (p);
                    }
                }
              else if (g_str_equal (name, "br") ||
                       (!closing && (g_str_equal (name, "p") || g_str_equal (name, "div"))) ||
                       (closing && (g_str_equal (name, "p") || g_str_equal (name, "div") ||
                                    g_str_equal (name, "li") || g_str_equal (name, "tr") ||
                                    (name[0] == 'h' && name[1] >= '1' && name[1] <= '6' && !name[2]))))
                g_string_append_c (plain, '\n');
              else if (!closing && g_str_equal (name, "li"))
                g_string_append (plain, "\xE2\x80\xA2 ");

              continue;
            }
        }
      else if (html && *p == '&')
        {
          gsize len = notes_decode_entity (p, plain);

          if (len > 0)
            {
              p += len;
              continue;
            }
        }
      else if (*p == '\r')
        {
          p++;
          continue;
        }

      g_string_append_c (plain, *p);
      p++;
    }

  /* Collapse runs of 3+ newlines to 2 */
  collapsed = g_string_new (NULL);
  for (p = plain->str; *p; p++)
    {
      if (*p == '\n')
        {
          if (++newlines > 2)
            continue;
        }
      else
        {
          newlines = 0;
        }
      g_string_append_c (collapsed, *p);
    }

  stripped = g_strstrip (g_strdup (collapsed->str));
  if (!*stripped)
    return NULL;

  /* Escape, and link http(s) URLs */
  markup = g_string_new (NULL);
  for (p = stripped; *p;)
    {
      if (g_str_has_prefix (p, "http://") || g_str_has_prefix (p, "https://"))
        {
          const gchar *end = p;
          g_autofree gchar *url = NULL;
          g_autofree gchar *escaped = NULL;

          while (*end && !g_ascii_isspace (*end) && *end != '<' && *end != '>' && *end != '"')
            end++;
          while (end > p && strchr (".,;:!?)]'", end[-1]))
            end--;

          if (end - p > (p[4] == 's' ? 8 : 7))
            {
              url = g_strndup (p, end - p);
              escaped = g_markup_escape_text (url, -1);
              g_string_append_printf (markup, "<a href=\"%s\">%s</a>", escaped, escaped);
              p = end;
              continue;
            }
        }

      switch (*p)
        {
        case '&': g_string_append (markup, "&amp;"); break;
        case '<': g_string_append (markup, "&lt;"); break;
        case '>': g_string_append (markup, "&gt;"); break;
        case '"': g_string_append (markup, "&quot;"); break;
        case '\'': g_string_append (markup, "&apos;"); break;
        default: g_string_append_c (markup, *p);
        }
      p++;
    }

  return g_string_free (g_steal_pointer (&markup), FALSE);
}

typedef struct
{
  GcalEvent                 *event;
  GcalAskRecurrenceCallback  callback;
  gpointer                   user_data;
  GCancellable              *cancellable;
  gulong                     unmap_handler, response_handler;
} AskRecurrenceData;

/* The dialog answered: leaving the screen no longer cancels it, which would
 * turn the answer into Cancel before it is delivered. */
static void
on_recurrence_dialog_responded_cb (AdwAlertDialog    *dialog,
                                   const char        *response,
                                   AskRecurrenceData *data)
{
  g_clear_signal_handler (&data->unmap_handler, dialog);
  g_clear_signal_handler (&data->response_handler, dialog);
}

static void
on_message_dialog_response_cb (GObject      *source_object,
                               GAsyncResult *result,
                               gpointer      user_data)
{
  GcalRecurrenceModType mod_type;
  AskRecurrenceData *data;
  const char *response;

  response = adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source_object), result);

  if (g_strcmp0 (response, "this-only") == 0)
    mod_type = GCAL_RECURRENCE_MOD_THIS_ONLY;
  else if (g_strcmp0 (response, "all-future") == 0)
    mod_type = GCAL_RECURRENCE_MOD_THIS_AND_FUTURE;
  else
    mod_type = GCAL_RECURRENCE_MOD_NONE;

  data = (AskRecurrenceData *) user_data;
  g_clear_signal_handler (&data->unmap_handler, source_object);
  g_clear_signal_handler (&data->response_handler, source_object);
  data->callback (data->event, mod_type, data->user_data);
  g_clear_object (&data->event);
  g_clear_object (&data->cancellable);
  g_clear_pointer (&data, g_free);
}

/*
 * Like Mac Calendar, only two scopes are offered: this event, or this event
 * and all that follow. Changing a whole series is left to the series planner,
 * which converts "all future" from the first meeting into a whole-series edit.
 * Both choices always stay visible. Destructive policy: when deleting, both
 * deleting responses are destructive; when modifying, neither is.
 */
AdwDialog *
gcal_util_new_recurrence_dialog (gboolean deleting)
{
  AdwDialog *dialog;

  if (deleting)
    {
      dialog = adw_alert_dialog_new (_("Delete Recurring Event?"),
                                     _("This event repeats. “All future events” means this one and every later one in the series; earlier events are kept."));
      adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog),
                                      "cancel", _("_Cancel"),
                                      "this-only", _("_Delete Only This Event"),
                                      "all-future", _("_Delete All Future Events"),
                                      NULL);
      adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog), "this-only", ADW_RESPONSE_DESTRUCTIVE);
      adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog), "all-future", ADW_RESPONSE_DESTRUCTIVE);
    }
  else
    {
      dialog = adw_alert_dialog_new (_("Modify Recurring Event?"),
                                     _("This event repeats. “All future events” means this one and every later one in the series; earlier events are not changed."));
      adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog),
                                      "cancel", _("_Cancel"),
                                      "this-only", _("_Only This Event"),
                                      "all-future", _("_All Future Events"),
                                      NULL);
    }

  adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "cancel");
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "cancel");

  return dialog;
}

void
gcal_util_ask_recurrence_modification_type (GtkWidget                 *parent,
                                            GcalEvent                 *event,
                                            gboolean                   deleting,
                                            GcalAskRecurrenceCallback  callback,
                                            gpointer                   user_data)
{
  AskRecurrenceData *data;
  AdwDialog *dialog;

  data = g_new0 (AskRecurrenceData, 1);
  data->event = g_object_ref (event);
  data->callback = callback;
  data->user_data = user_data;
  data->cancellable = g_cancellable_new ();

  dialog = gcal_util_new_recurrence_dialog (deleting);
  /* Destroying the window doesn't answer the dialog; cancelling does (with
   * Cancel), so @callback always runs and frees what it holds (#29 R15). The
   * window's own "destroy" comes after it dropped its dialogs, too late to
   * close one, so this goes with the dialog leaving the screen, until it
   * answers. */
  data->unmap_handler = g_signal_connect_object (dialog, "unmap", G_CALLBACK (g_cancellable_cancel), data->cancellable, G_CONNECT_SWAPPED);
  data->response_handler = g_signal_connect (dialog, "response", G_CALLBACK (on_recurrence_dialog_responded_cb), data);
  adw_alert_dialog_choose (ADW_ALERT_DIALOG (dialog), parent, data->cancellable, on_message_dialog_response_cb, data);
}

typedef struct
{
  GcalAskReplyScopeCallback callback;
  gpointer                  data;
  GCancellable             *cancellable;
  gulong                    unmap_handler;
  gulong                    response_handler;
  gulong                    destroy_handler;
  GWeakRef                  root;
} AskReplyScopeData;

static void
clear_reply_scope_handlers (AskReplyScopeData *data,
                            gpointer           dialog)
{
  g_autoptr (GtkRoot) root = g_weak_ref_get (&data->root);

  g_clear_signal_handler (&data->unmap_handler, dialog);
  g_clear_signal_handler (&data->response_handler, dialog);
  if (root)
    g_clear_signal_handler (&data->destroy_handler, root);
  else
    data->destroy_handler = 0;
}

static void
on_reply_scope_dialog_responded_cb (AdwAlertDialog    *dialog,
                                    const char        *response,
                                    AskReplyScopeData *data)
{
  clear_reply_scope_handlers (data, dialog);
}

static void
on_reply_scope_response_cb (GObject      *source,
                            GAsyncResult *result,
                            gpointer      user_data)
{
  g_autofree AskReplyScopeData *data = user_data;
  g_autoptr (GCancellable) cancellable = g_steal_pointer (&data->cancellable);
  const gchar *response;

  clear_reply_scope_handlers (data, source);
  g_weak_ref_clear (&data->root);

  response = adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);

  if (g_strcmp0 (response, "this") == 0)
    data->callback (GCAL_REPLY_SCOPE_THIS, FALSE, data->data);
  else if (g_strcmp0 (response, "all") == 0)
    data->callback (GCAL_REPLY_SCOPE_ALL, FALSE, data->data);
  else
    data->callback (GCAL_REPLY_SCOPE_THIS, TRUE, data->data);
}

/**
 * gcal_util_ask_reply_scope:
 * @parent: the widget the question is about
 * @callback: called once with the chosen scope, or with @cancelled set
 * @data: data for @callback
 *
 * Asks which events of a recurring invitation a reply is for. Like Mac
 * Calendar there is no "all future events": an iTIP reply can't express it.
 * If @parent's window is destroyed first, @callback runs as cancelled.
 */
void
gcal_util_ask_reply_scope (GtkWidget                 *parent,
                           GcalAskReplyScopeCallback  callback,
                           gpointer                   data)
{
  AskReplyScopeData *ask;
  AdwDialog *dialog;
  GtkRoot *root;

  ask = g_new0 (AskReplyScopeData, 1);
  ask->callback = callback;
  ask->data = data;
  ask->cancellable = g_cancellable_new ();
  root = parent ? gtk_widget_get_root (parent) : NULL;
  g_weak_ref_init (&ask->root, root);

  dialog = adw_alert_dialog_new (_("Reply to Recurring Event?"),
                                 _("This event repeats. Which events is your reply for?"));
  adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog),
                                  "cancel", _("_Cancel"),
                                  "this", _("_Only This Event"),
                                  "all", _("_All Events"),
                                  NULL);
  adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "cancel");
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "cancel");

  ask->unmap_handler = g_signal_connect_object (dialog, "unmap", G_CALLBACK (g_cancellable_cancel), ask->cancellable, G_CONNECT_SWAPPED);
  if (root)
    ask->destroy_handler = g_signal_connect_object (root, "destroy", G_CALLBACK (g_cancellable_cancel), ask->cancellable, G_CONNECT_SWAPPED);
  ask->response_handler = g_signal_connect (dialog, "response", G_CALLBACK (on_reply_scope_dialog_responded_cb), ask);
  adw_alert_dialog_choose (ADW_ALERT_DIALOG (dialog), parent, ask->cancellable, on_reply_scope_response_cb, ask);
}

/**
 * gcal_util_dup_now:
 *
 * Returns the current time. Decisions that depend on the wall clock, such as
 * whether a recurring series has already started, use this so tests can fix
 * the clock.
 *
 * Returns: (transfer full): the current time in UTC
 */
GDateTime *
gcal_util_dup_now (void)
{
  return g_date_time_new_now_utc ();
}

/**
 * gcal_util_get_app_timezone_or_local:
 *
 * Returns a new reference to the application context timezone. If
 * g_application_get_default() returns null, because there's no default
 * application, it'll return a new local timezone created with
 * g_timezone_new_local().
 *
 * Returns: (transfer full): a #GTimeZone
 */
GTimeZone *
gcal_util_get_app_timezone_or_local (void)
{
  GApplication *application = g_application_get_default ();
  GcalContext *context = NULL;

  if (!GCAL_IS_APPLICATION (application))
    return g_time_zone_new_local ();

  context = gcal_application_get_context (GCAL_APPLICATION (application));
  return g_time_zone_ref (gcal_context_get_timezone (context));
}

/**
 * gcal_util_is_valid_event_name:
 * @event_name: the name of the event to check
 *
 * Check if the event name is valid
 *
 * Returns: %TRUE if the name is valid, %FALSE otherwise.
 */
gboolean
gcal_util_is_valid_event_name (const gchar *event_name)
{
  g_autofree gchar *aux = g_strstrip (g_strdup (event_name));
  return g_utf8_strlen (aux, -1) > 0;
}

/**
 * gcal_util_get_service_name_from_url:
 * @url: the meeting url to get service name from
 *
 * Given a meeting service URL, get the service provider name,
 * or return NULL in the case the service is not listed.
 *
 * Returns: the service name or NULL
 */
const gchar *
gcal_util_get_service_name_from_url (const gchar *url)
{
  struct {
    const gchar *needle;
    const gchar *service_name;
  } service_name_vtable[] = {
    // Conferencing
    { "bluejeans", N_("BlueJeans") },
    { "bigbluebutton", N_("BigBlueButton") },
    { "bbb", N_("BigBlueButton") },
    { "meet.google.com", N_("Google Meet") },
    { "meet.jit.si", N_("Jitsi") },
    { "jitsi", N_("Jitsi") },
    { "meetings.dialpad.com", N_("Uber Conference") },
    { "meet.gnome.org", N_("GNOME Meet") },
    { "teams.microsoft.com", N_("Microsoft Teams") },
    { "whereby.com", N_("Whereby") },
    { "webex", N_("Webex") },
    { "zoom.us", N_("Zoom") },

    // Map
    { "geo:", N_("View Map") },
    { "openstreetmap.org", N_("OpenStreetMap") },
    { "maps.app.goo.gl", N_("Google Maps") },
    { "google.com/maps", N_("Google Maps") },
    { "bing.com/maps", N_("Bing Maps") },
  };
  gsize i;

  for (i = 0; i < G_N_ELEMENTS (service_name_vtable); i++)
    {
      if (strstr (url, service_name_vtable[i].needle))
        return gettext (service_name_vtable[i].service_name);
    }

  return NULL;
}

/**
 * gcal_util_create_soup_session:
 *
* Creates a new #SoupSession with correct default settings.
 *
 * Returns: (transfer full): a new #SoupSession
 */
SoupSession *
gcal_util_create_soup_session (void)
{
  g_autoptr (SoupSession) session = NULL;

  session = soup_session_new ();

  /* Set up a 10 seconds default timeout, as 60 is too long for fail-fast performance in general.
   * Individual parts of the code can always override this if needed. */
  soup_session_set_timeout (session, 10);

  /* RFC2616 states HTTP requests "should" contain the User-Agent header. In practice though, in our situation
   * User-Agent is mandatory, or restrictive "web application firewalls" can do unexpected things with our request.
   * The trailing " - " lets libsoup append its name and version for us. */
  soup_session_set_user_agent (session, "GNOME Calendar/" PACKAGE_VERSION " - ");

  return g_steal_pointer (&session);
}

/**
 * gcal_util_create_writable_calendars_model:
 * @manager: a #GcalManager
 *
 * Retrieves a model with all available read-write #GcalCalendar.
 * This is useful for binding to combo rows.
 *
 * Returns: (transfer full): a #GListModel with all available read-write #GcalCalendar
 */
GListModel*
gcal_util_create_writable_calendars_model (GcalManager *manager)
{
  g_autoptr (GtkFilterListModel) filter_model = NULL;
  GtkBoolFilter *bool_filter;
  GListModel *calendars;

  g_return_val_if_fail (GCAL_IS_MANAGER (manager), NULL);

  calendars = gcal_manager_get_calendars_model (manager);

  bool_filter = gtk_bool_filter_new (gtk_property_expression_new (GCAL_TYPE_CALENDAR, NULL, "read-only"));
  gtk_bool_filter_set_invert (bool_filter, TRUE);

  filter_model = gtk_filter_list_model_new (g_object_ref (calendars), GTK_FILTER (bool_filter));
  gtk_filter_list_model_set_watch_items (filter_model, TRUE);

  return G_LIST_MODEL (g_steal_pointer (&filter_model));
}

/**
 * gcal_util_get_email_from_mailto_uri:
 * @mailto_uri: the original mailto string.
 *
 * Tries to strip the "mailto:" part of the incoming string.
 * The incoming original URI should be in the form: "mailto:email.address@host.org"
 * if it is coming from a valid iCal event.
 *
 * If the incoming string is malformed, i.e. contains more than one occurrence
 * of the ":" (colon) character, the original string is returned.
 * This may or may not be desirable.
 *
 * Returns: (transfer full) (nullable): The URI without the "mailto:" part.
 */
const gchar *
gcal_util_get_email_from_mailto_uri (const gchar *mailto_uri)
{
  if (mailto_uri == NULL)
    return NULL;

  GStrv uri_pieces = g_strsplit (mailto_uri, ":", 0);

  if (g_strv_length (uri_pieces) != 2)
    {
      g_strfreev (uri_pieces);
      g_warning ("Malformed organizer URI (value): %s", mailto_uri);

      /* note: There was a crash here! Copying is important
       * because the original string may be owned by someone else.
       * (The "mailto_uri" from GcalEventAttendee and GcalEventOrganizer are not transfered) */

      /* return original string */
      return g_strdup (mailto_uri);
    }

  gchar *address = g_strdup (uri_pieces[1]);
  g_strfreev (uri_pieces);

  return address;
}

/**
 * gcal_create_activate_signal_shortcuts:
 * @widget_class: the class to add the bindings to
 * @widget_type: the type this signal pertains to
 *
 * Adds activate signal and shortcuts to the desired widget during class instantiation.
 *
 * The primary use case is for custom widgets desiring to have activation functionality.
 *
 * Returns: the signal ID
 */
guint
gcal_util_create_activate_signal_and_shortcuts (GtkWidgetClass *widget_class,
                                                GType           widget_type)
{
  const guint activate_keyvals[] = {
    GDK_KEY_space,
    GDK_KEY_KP_Space,
    GDK_KEY_Return,
    GDK_KEY_ISO_Enter,
    GDK_KEY_KP_Enter,
  };

  guint signal_id =
    g_signal_new ("activate",
                  widget_type,
                  G_SIGNAL_RUN_FIRST | G_SIGNAL_ACTION,
                  0,
                  NULL, NULL,
                  g_cclosure_marshal_VOID__VOID,
                  G_TYPE_NONE,
                  0);

  gtk_widget_class_set_activate_signal (widget_class, signal_id);

  for (size_t i = 0; i < G_N_ELEMENTS (activate_keyvals); i++)
    gtk_widget_class_add_binding_signal (widget_class, activate_keyvals[i], 0, "activate", NULL);

  return signal_id;
}
