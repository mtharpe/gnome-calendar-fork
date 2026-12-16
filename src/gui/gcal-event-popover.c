/* gcal-event-popover.c
 *
 * Copyright 2020 Georges Basile Stavracas Neto <georges.stavracas@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "GcalEventPopover"

#include "gcal-calendar.h"
#include "gcal-debug.h"
#include "gcal-event-invitees.h"
#include "gcal-event-popover.h"
#include "gcal-calendar-write.h"
#include "gcal-event-reply.h"
#include "gcal-meeting-row.h"
#include "gcal-conference-event.h"
#include "gcal-timeline.h"
#include "gcal-utils.h"
#include "gcal-window.h"

#include <glib/gi18n.h>

struct _GcalEventPopover
{
  GtkPopover          parent;

  GtkWidget          *action_button;
  GtkLabel           *date_time_label;
  GtkLabel           *description_label;
  GtkScrolledWindow  *description_scrolled_window;
  GtkWidget          *notes_heading_label;
  GtkWidget          *invitees_box;
  GtkLabel           *invitees_heading_label;
  GtkBox             *invitees_list;
  GtkWidget          *location_box;
  GtkLabel           *location_label;
  GtkListBox         *meetings_listbox;
  GtkBox             *meetings_box;
  GtkLabel           *placeholder_label;
  GtkLabel           *summary_label;
  GtkImage           *read_only_icon;
  GtkButton          *show_all_button;

  GtkWidget          *reply_box;
  GtkWidget          *reply_group;
  GtkToggleButton    *accept_button;
  GtkToggleButton    *maybe_button;
  GtkToggleButton    *decline_button;

  GcalEvent          *event;
  GStrv               my_addresses;

  GPtrArray          *invitees;
  gboolean            invitees_expanded;

  /* The reply the event has; the one being asked about or saved (NONE when idle) */
  GcalEventAttendeePartStat my_reply;
  GcalEventAttendeePartStat pending_reply;
  gboolean            reply_requested;
  gboolean            disposed;
};

static void          on_join_meeting_cb                          (GcalMeetingRow     *meeting_row,
                                                                  const gchar        *url,
                                                                  GcalEventPopover   *self);

G_DEFINE_TYPE (GcalEventPopover, gcal_event_popover, GTK_TYPE_POPOVER)

enum
{
  PROP_0,
  PROP_EVENT,
  N_PROPS
};

enum
{
  EDIT,
  NUM_SIGNALS
};

static guint signals[NUM_SIGNALS] = { 0, };
static GParamSpec *properties[N_PROPS] = { NULL, };


/*
 * Auxiliary methods
 */

static gint
get_number_of_days_from_today (GDateTime *now,
                               GDateTime *day)
{
  GDate event_day;
  GDate today;

  g_date_set_dmy (&today,
                  g_date_time_get_day_of_month (now),
                  g_date_time_get_month (now),
                  g_date_time_get_year (now));

  g_date_set_dmy (&event_day,
                  g_date_time_get_day_of_month (day),
                  g_date_time_get_month (day),
                  g_date_time_get_year (day));

  return g_date_days_between (&today, &event_day);
}

static gchar*
format_time (GcalEventPopover *self,
             GDateTime        *date)
{
  GcalContext *context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);
  GcalTimeFormat time_format;

  time_format = gcal_context_get_time_format (context);

  switch (time_format)
    {
    case GCAL_TIME_FORMAT_12H:
      return g_date_time_format (date, "%I:%M %P");

    case GCAL_TIME_FORMAT_24H:
      return g_date_time_format (date, "%R");

    default:
      g_assert_not_reached ();
    }

  return NULL;
}

static const gchar*
get_month_name (gint month)
{
  const gchar *month_names[] = {
    N_("January"),
    N_("February"),
    N_("March"),
    N_("April"),
    N_("May"),
    N_("June"),
    N_("July"),
    N_("August"),
    N_("September"),
    N_("October"),
    N_("November"),
    N_("December"),
    NULL
  };

  return gettext (month_names[month]);
}

static gchar*
format_multiday_date (GcalEventPopover *self,
                      GDateTime        *dt,
                      gboolean          force_show_year,
                      gboolean          show_time)
{
  g_autoptr (GDateTime) now = NULL;
  gint n_days_from_dt;

  now = g_date_time_new_now_local ();
  n_days_from_dt = get_number_of_days_from_today (now, dt);

  if (show_time)
    {
      g_autofree gchar *hours = format_time (self, dt);

      if (n_days_from_dt == 0)
        {
          return g_strdup_printf (_("Today %s"), hours);
        }
      else if (n_days_from_dt == 1)
        {
          return g_strdup_printf (_("Tomorrow %s"), hours);
        }
      else if (n_days_from_dt == -1)
        {
          return g_strdup_printf (_("Yesterday %s"), hours);
        }
      else if (!force_show_year && g_date_time_get_year (now) == g_date_time_get_year (dt))
        {
          /*
           * Translators: %1$s is a month name (e.g. November), %2$d is the day
           * of month, and %3$ is the hour. This format string results in dates
           * like "November 21, 22:00".
           */
          return g_strdup_printf (_("%1$s %2$d, %3$s"),
                                  get_month_name (g_date_time_get_month (dt) - 1),
                                  g_date_time_get_day_of_month (dt),
                                  hours);
        }
      else
        {
          /*
           * Translators: %1$s is a month name (e.g. November), %2$d is the day
           * of month, %3$d is the year, and %4$s is the hour. This format string
           * results in dates like "November 21, 2020, 22:00".
           */
          return g_strdup_printf (_("%1$s %2$d, %3$d, %4$s"),
                                  get_month_name (g_date_time_get_month (dt) - 1),
                                  g_date_time_get_day_of_month (dt),
                                  g_date_time_get_year (dt),
                                  hours);
        }

    }
  else
    {
      if (n_days_from_dt == 0)
        {
          return g_strdup (_("Today"));
        }
      else if (n_days_from_dt == 1)
        {
          return g_strdup (_("Tomorrow"));
        }
      else if (n_days_from_dt == -1)
        {
          return g_strdup (_("Yesterday"));
        }
      else if (!force_show_year && g_date_time_get_year (now) == g_date_time_get_year (dt))
        {
          /*
           * Translators: %1$s is a month name (e.g. November), and %2$d is
           * the day of month. This format string results in dates like
           * "November 21".
           */
          return g_strdup_printf (_("%1$s %2$d"),
                                  get_month_name (g_date_time_get_month (dt) - 1),
                                  g_date_time_get_day_of_month (dt));
        }
      else
        {
          /*
           * Translators: %1$s is a month name (e.g. November), %2$d is the day
           * of month, and %3$d is the year. This format string results in dates
           * like "November 21, 2020".
           */
          return g_strdup_printf (_("%1$s %2$d, %3$d"),
                                  get_month_name (g_date_time_get_month (dt) - 1),
                                  g_date_time_get_day_of_month (dt),
                                  g_date_time_get_year (dt));
        }

    }

  g_assert_not_reached ();
}

static gchar*
format_single_day (GcalEventPopover *self,
                   GDateTime        *start_dt,
                   GDateTime        *end_dt,
                   gboolean          show_time)
{
  g_autoptr (GDateTime) now = NULL;
  gint n_days_from_dt;

  now = g_date_time_new_now_local ();
  n_days_from_dt = get_number_of_days_from_today (now, start_dt);

  if (show_time)
    {
      g_autofree gchar *start_hours = format_time (self, start_dt);
      g_autofree gchar *end_hours = format_time (self, end_dt);

      if (n_days_from_dt == 0)
        {
          /*
           * Translators: %1$s is the start hour, and %2$s is the end hour, for
           * example: "Today, 19:00 – 22:00"
           */
          return g_strdup_printf (_("Today, %1$s – %2$s"), start_hours, end_hours);
        }
      else if (n_days_from_dt == 1)
        {
          /*
           * Translators: %1$s is the start hour, and %2$s is the end hour, for
           * example: "Tomorrow, 19:00 – 22:00"
           */
          return g_strdup_printf (_("Tomorrow, %1$s – %2$s"), start_hours, end_hours);
        }
      else if (n_days_from_dt == -1)
        {
          /*
           * Translators: %1$s is the start hour, and %2$s is the end hour, for
           * example: "Tomorrow, 19:00 – 22:00"
           */
          return g_strdup_printf (_("Yesterday, %1$s – %2$s"), start_hours, end_hours);
        }
      else if (g_date_time_get_year (now) == g_date_time_get_year (start_dt))
        {
          /*
           * Translators: %1$s is a month name (e.g. November), %2$d is the day
           * of month, %3$s is the start hour, and %4$s is the end hour. This
           * format string results in dates like "November 21, 19:00 – 22:00".
           */
          return g_strdup_printf (_("%1$s %2$d, %3$s – %4$s"),
                                  get_month_name (g_date_time_get_month (start_dt) - 1),
                                  g_date_time_get_day_of_month (start_dt),
                                  start_hours,
                                  end_hours);
        }
      else
        {
          /*
           * Translators: %1$s is a month name (e.g. November), %2$d is the day
           * of month, %3$d is the year, %4$s is the start hour, and %5$s is the
           * end hour. This format string results in dates like:
           *
           * "November 21, 2021, 19:00 – 22:00".
           */
          return g_strdup_printf (_("%1$s %2$d, %3$d, %4$s – %5$s"),
                                  get_month_name (g_date_time_get_month (start_dt) - 1),
                                  g_date_time_get_day_of_month (start_dt),
                                  g_date_time_get_year (start_dt),
                                  start_hours,
                                  end_hours);
        }
    }
  else
    {
      if (n_days_from_dt == 0)
        {
          return g_strdup (_("Today"));
        }
      else if (n_days_from_dt == 1)
        {
          return g_strdup (_("Tomorrow"));
        }
      else if (n_days_from_dt == -1)
        {
          return g_strdup (_("Yesterday"));
        }
      else if (g_date_time_get_year (now) == g_date_time_get_year (start_dt))
        {
          /*
           * Translators: %1$s is a month name (e.g. November), and %2$d is
           * the day of month. This format string results in dates like
           * "November 21".
           */
          return g_strdup_printf (_("%1$s %2$d"),
                                  get_month_name (g_date_time_get_month (start_dt) - 1),
                                  g_date_time_get_day_of_month (start_dt));
        }
      else
        {
          /*
           * Translators: %1$s is a month name (e.g. November), %2$d is the day
           * of month, and %3$d is the year. This format string results in dates
           * like "November 21, 2020".
           */
          return g_strdup_printf (_("%1$s %2$d, %3$d"),
                                  get_month_name (g_date_time_get_month (start_dt) - 1),
                                  g_date_time_get_day_of_month (start_dt),
                                  g_date_time_get_year (start_dt));
        }
    }

  g_assert_not_reached ();
}

static void
update_decorations (GcalEventPopover *self,
                    GcalEvent        *event)
{
  GcalCalendar *calendar;
  gboolean calendar_is_read_only;

  calendar = gcal_event_get_calendar (event);
  calendar_is_read_only = gcal_calendar_is_read_only (calendar);

  gtk_widget_set_visible (GTK_WIDGET (self->read_only_icon), calendar_is_read_only);

  if (calendar_is_read_only)
    {
      gtk_button_set_icon_name (GTK_BUTTON (self->action_button), "info-outline-symbolic");
      gtk_widget_set_tooltip_text (self->action_button, _("View Additional Details"));
    }
  else
    {
      gtk_button_set_icon_name (GTK_BUTTON (self->action_button), "edit-symbolic");
      gtk_widget_set_tooltip_text (self->action_button, _("Edit Additional Details"));
    }
}

static void
update_date_time_label (GcalEventPopover *self)
{
  g_autoptr (GDateTime) start_dt = NULL;
  g_autoptr (GDateTime) end_dt = NULL;
  g_autoptr (GString) string = NULL;
  const gchar *calendar_name;
  gboolean show_hours;
  gboolean multiday;
  gboolean all_day;

  string = g_string_new ("");
  all_day = gcal_event_get_all_day (self->event);
  multiday = gcal_event_is_multiday (self->event);
  show_hours = !all_day;

  if (all_day)
    {
      start_dt = g_date_time_ref (gcal_event_get_date_start (self->event));
      end_dt = g_date_time_ref (gcal_event_get_date_end (self->event));
    }
  else
    {
      start_dt = g_date_time_to_local (gcal_event_get_date_start (self->event));
      end_dt = g_date_time_to_local (gcal_event_get_date_end (self->event));
    }

  if (multiday)
    {
      g_autofree gchar *start_str = NULL;
      g_autofree gchar *end_str = NULL;
      gboolean show_year;
      g_autoptr (GDateTime) real_end_dt = NULL;

      show_year = g_date_time_get_year (start_dt) != g_date_time_get_year (end_dt);
      start_str = format_multiday_date (self, start_dt, show_year, show_hours);

      if (!show_hours)
        real_end_dt = g_date_time_add_days (end_dt, -1);
      else
        real_end_dt = g_date_time_ref (end_dt);
      
      end_str = format_multiday_date (self, real_end_dt, show_year, show_hours);

      /* Translators: %1$s is the start date, and %2$s. For example: June 21 – November 29, 2022 */
      g_string_printf (string, _("%1$s – %2$s"), start_str, end_str);

    }
  else
    {
      g_autofree gchar *str = format_single_day (self, start_dt, end_dt, show_hours);
      g_string_append (string, str);
    }

  calendar_name = gcal_calendar_get_name (gcal_event_get_calendar (self->event));
  if (calendar_name && *calendar_name)
    {
      g_autofree gchar *date_time = g_string_free (g_steal_pointer (&string), FALSE);

      /* Translators: %1$s is the event's date and time, and %2$s is the name of its calendar */
      string = g_string_new (NULL);
      g_string_printf (string, _("%1$s · %2$s"), date_time, calendar_name);
    }

  gtk_label_set_label (self->date_time_label, string->str);
}

static void
update_placeholder_label (GcalEventPopover *self)
{
  gtk_widget_set_visible (GTK_WIDGET (self->placeholder_label),
                          !gtk_widget_get_visible (GTK_WIDGET (self->description_scrolled_window)));
}

static void
add_meeting (GcalEventPopover *self,
             const gchar      *url)
{
  g_autofree gchar *trimmed = NULL;
  GtkWidget *row;

  if (!url || !*url)
    return;

  trimmed = g_strstrip (g_strdup (url));
  if (!*trimmed)
    return;

  for (GtkWidget *child = gtk_widget_get_first_child (GTK_WIDGET (self->meetings_listbox));
       child;
       child = gtk_widget_get_next_sibling (child))
    {
      if (GCAL_IS_MEETING_ROW (child))
        {
          g_autofree gchar *existing_url = NULL;

          g_object_get (child, "url", &existing_url, NULL);
          if (g_strcmp0 (existing_url, trimmed) == 0)
            return;
        }
    }

  row = gcal_meeting_row_new (trimmed);
  g_signal_connect (row, "join-meeting", G_CALLBACK (on_join_meeting_cb), self);
  gtk_list_box_append (self->meetings_listbox, row);

  gtk_widget_set_visible (GTK_WIDGET (self->meetings_box), TRUE);
}

static gboolean
is_web_uri (GUri *uri)
{
  const gchar *scheme = uri ? g_uri_get_scheme (uri) : NULL;

  return scheme && (g_ascii_strcasecmp (scheme, "http") == 0 ||
                    g_ascii_strcasecmp (scheme, "https") == 0);
}

static void
set_up_location_label (GcalEventPopover *self)
{
  g_autoptr (GUri) guri = NULL;
  g_autofree gchar *location = NULL;

  location = g_strdup (gcal_event_get_location (self->event));
  if (location)
    g_strstrip (location);

  if (location && *location)
    guri = g_uri_parse (location, SOUP_HTTP_URI_FLAGS | G_URI_FLAGS_PARSE_RELAXED, NULL);

  /* LOCATION is untrusted calendar data. Escape it for markup, and only turn
   * an http(s) value into a link and a Join action. */
  if (guri && is_web_uri (guri))
    {
      g_autofree gchar *escaped = g_markup_escape_text (location, -1);
      g_autofree gchar *markup = g_strdup_printf ("<a href=\"%s\">%s</a>", escaped, escaped);

      add_meeting (self, location);
      gtk_label_set_markup (self->location_label, markup);
    }
  else
    {
      gtk_label_set_attributes (self->location_label, NULL);
      gtk_label_set_text (self->location_label, location ? location : "");
    }

  gtk_widget_set_visible (self->location_box,
                          location && *location &&
                          !gtk_widget_get_visible (GTK_WIDGET (self->meetings_box)));
}

static void
set_up_description_label (GcalEventPopover *self)
{
  g_autofree gchar *description = NULL;
  g_autofree gchar *meeting_url = NULL;
  g_autofree gchar *markup = NULL;

  gcal_util_extract_meeting_url (gcal_event_get_description (self->event), &description, &meeting_url);
  if (!meeting_url)
    meeting_url = gcal_conference_event_dup_join_uri (self->event);

  g_strstrip (description);

  if (meeting_url)
    add_meeting (self, meeting_url);

  markup = gcal_util_notes_to_markup (description);

  gtk_label_set_markup (self->description_label, markup ? markup : "");
  gtk_widget_set_visible (GTK_WIDGET (self->description_scrolled_window), markup != NULL);
  gtk_widget_set_visible (self->notes_heading_label, markup != NULL);
}

/* At most this many invitees are listed until "Show all" is clicked. */
#define MAX_COLLAPSED_INVITEES 4

static GtkWidget *
new_invitee_label (const gchar *text,
                   const gchar *style)
{
  GtkWidget *label = gtk_label_new (text);

  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  if (style)
    gtk_widget_add_css_class (label, style);

  /* The row's accessible label says all of it. */
  gtk_accessible_update_state (GTK_ACCESSIBLE (label), GTK_ACCESSIBLE_STATE_HIDDEN, TRUE, -1);

  return label;
}

static GtkWidget *
new_invitee_row (GcalInvitee *invitee)
{
  g_autoptr (GString) accessible_label = NULL;
  const gchar *status_text = NULL;
  const gchar *mark = NULL;
  const gchar *style = NULL;
  const gchar *name;
  GtkWidget *label;
  GtkWidget *row;

  switch (invitee->status)
    {
    case GCAL_EVENT_ATTENDEE_PART_ACCEPTED:
      mark = "✓";
      style = "success";
      status_text = _("Accepted");
      break;

    case GCAL_EVENT_ATTENDEE_PART_TENTATIVE:
      mark = "?";
      style = "warning";
      status_text = _("Maybe");
      break;

    case GCAL_EVENT_ATTENDEE_PART_DECLINED:
      mark = "✗";
      style = "error";
      status_text = _("Declined");
      break;

    case GCAL_EVENT_ATTENDEE_PART_NONE:
      /* An organizer who isn't also an attendee has no reply to show */
      break;

    default:
      mark = "•";
      style = "dimmed";
      status_text = _("No reply");
      break;
    }

  name = invitee->is_you ? _("You") : invitee->name;

  row = g_object_new (GTK_TYPE_BOX,
                      "orientation", GTK_ORIENTATION_HORIZONTAL,
                      "spacing", 6,
                      "accessible-role", GTK_ACCESSIBLE_ROLE_LIST_ITEM,
                      NULL);

  /* Empty when there is no reply, so names stay aligned */
  label = new_invitee_label (mark ? mark : "", style);
  gtk_label_set_width_chars (GTK_LABEL (label), 1);
  gtk_label_set_xalign (GTK_LABEL (label), 0.5);
  gtk_box_append (GTK_BOX (row), label);

  label = new_invitee_label (name, NULL);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
  gtk_widget_set_tooltip_text (label, invitee->address);
  gtk_box_append (GTK_BOX (row), label);

  if (invitee->is_organizer)
    {
      label = new_invitee_label (_("organizer"), "dimmed");
      gtk_widget_add_css_class (label, "caption");
      gtk_widget_set_valign (label, GTK_ALIGN_BASELINE_CENTER);
      gtk_box_append (GTK_BOX (row), label);
    }

  accessible_label = g_string_new (name);
  if (status_text)
    {
      /* Translators: separates the parts of an invitee's description, e.g. "Alex, Accepted, organizer" */
      g_string_append (accessible_label, _(", "));
      g_string_append (accessible_label, status_text);
    }
  if (invitee->is_organizer)
    {
      g_string_append (accessible_label, _(", "));
      g_string_append (accessible_label, _("organizer"));
    }

  gtk_accessible_update_property (GTK_ACCESSIBLE (row),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, accessible_label->str,
                                  -1);

  return row;
}

/* (Re)builds the heading and rows from self->invitees */
static void
fill_invitees (GcalEventPopover *self)
{
  g_autofree gchar *heading = NULL;
  GPtrArray *invitees = self->invitees;
  GtkWidget *row;

  while ((row = gtk_widget_get_first_child (GTK_WIDGET (self->invitees_list))))
    gtk_box_remove (self->invitees_list, row);

  gtk_widget_set_visible (self->invitees_box, invitees && invitees->len > 0);

  if (!invitees || invitees->len == 0)
    return;

  heading = gcal_invitees_dup_heading (invitees);
  gtk_label_set_label (self->invitees_heading_label, heading);

  for (guint i = 0; i < invitees->len; i++)
    {
      row = new_invitee_row (g_ptr_array_index (invitees, i));

      gtk_widget_set_visible (row, self->invitees_expanded || i < MAX_COLLAPSED_INVITEES);
      gtk_box_append (self->invitees_list, row);
    }

  if (!self->invitees_expanded && invitees->len > MAX_COLLAPSED_INVITEES)
    {
      g_autofree gchar *label = NULL;

      label = g_strdup_printf (ngettext ("Show all %u invitee", "Show all %u invitees", invitees->len),
                               invitees->len);
      gtk_button_set_label (self->show_all_button, label);
      gtk_widget_set_visible (GTK_WIDGET (self->show_all_button), TRUE);
    }
  else
    {
      gtk_widget_set_visible (GTK_WIDGET (self->show_all_button), FALSE);
    }
}

static void
set_up_invitees (GcalEventPopover *self)
{
  g_clear_pointer (&self->invitees, g_ptr_array_unref);
  self->invitees = gcal_event_dup_invitees (self->event, (const gchar * const *) self->my_addresses);
  fill_invitees (self);
}

/* Shows @reply as the user's own in the invitees section, as if the event had it */
static void
show_my_reply_in_invitees (GcalEventPopover          *self,
                           GcalEventAttendeePartStat  reply)
{
  gboolean changed = FALSE;

  for (guint i = 0; self->invitees && i < self->invitees->len; i++)
    {
      GcalInvitee *invitee = g_ptr_array_index (self->invitees, i);

      if (invitee->is_you && invitee->status != GCAL_EVENT_ATTENDEE_PART_NONE && invitee->status != reply)
        {
          invitee->status = reply;
          changed = TRUE;
        }
    }

  if (changed)
    fill_invitees (self);
}

/* The reply buttons, in the order of their replies */
static GtkToggleButton *
get_reply_button (GcalEventPopover          *self,
                  GcalEventAttendeePartStat  reply)
{
  switch (reply)
    {
    case GCAL_EVENT_ATTENDEE_PART_ACCEPTED:
      return self->accept_button;

    case GCAL_EVENT_ATTENDEE_PART_TENTATIVE:
      return self->maybe_button;

    case GCAL_EVENT_ATTENDEE_PART_DECLINED:
      return self->decline_button;

    default:
      return NULL;
    }
}

static GcalEventAttendeePartStat
get_button_reply (GcalEventPopover *self,
                  GtkToggleButton  *button)
{
  if (button == self->accept_button)
    return GCAL_EVENT_ATTENDEE_PART_ACCEPTED;
  if (button == self->maybe_button)
    return GCAL_EVENT_ATTENDEE_PART_TENTATIVE;
  if (button == self->decline_button)
    return GCAL_EVENT_ATTENDEE_PART_DECLINED;

  g_assert_not_reached ();
}

/* Selects the button of @reply; none for "no reply" */
static void
show_reply (GcalEventPopover          *self,
            GcalEventAttendeePartStat  reply)
{
  GtkToggleButton *buttons[] = { self->accept_button, self->maybe_button, self->decline_button };
  GtkToggleButton *selected = get_reply_button (self, reply);

  if (selected)
    {
      gtk_toggle_button_set_active (selected, TRUE);
      return;
    }

  for (guint i = 0; i < G_N_ELEMENTS (buttons); i++)
    gtk_toggle_button_set_active (buttons[i], FALSE);
}

static gboolean
reply_row_has_focus (GcalEventPopover *self)
{
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  GtkWidget *focus = root ? gtk_root_get_focus (root) : NULL;

  return focus && (focus == self->reply_group || gtk_widget_is_ancestor (focus, self->reply_group));
}

/*
 * While busy the buttons are insensitive. A focused button would then drop
 * the focus out of the row, so the group holds it meanwhile and hands it
 * back to the selected button afterwards.
 */
static void
set_reply_busy (GcalEventPopover *self,
                gboolean          busy)
{
  gboolean had_focus = reply_row_has_focus (self);

  if (busy && had_focus)
    {
      gtk_widget_set_focusable (self->reply_group, TRUE);
      gtk_widget_grab_focus (self->reply_group);
    }

  gtk_widget_set_sensitive (GTK_WIDGET (self->accept_button), !busy);
  gtk_widget_set_sensitive (GTK_WIDGET (self->maybe_button), !busy);
  gtk_widget_set_sensitive (GTK_WIDGET (self->decline_button), !busy);
  gtk_accessible_update_state (GTK_ACCESSIBLE (self->reply_group), GTK_ACCESSIBLE_STATE_BUSY, busy, -1);

  if (!busy)
    {
      if (had_focus)
        {
          GtkToggleButton *selected = get_reply_button (self, self->my_reply);

          gtk_widget_grab_focus (GTK_WIDGET (selected ? selected : self->accept_button));
        }
      gtk_widget_set_focusable (self->reply_group, FALSE);
    }
}

static void
set_up_reply (GcalEventPopover *self)
{
  GApplication *app = g_application_get_default ();
  GcalContext *context = GCAL_IS_APPLICATION (app) ? gcal_application_get_context (GCAL_APPLICATION (app)) : NULL;
  GcalManager *manager = context ? gcal_context_get_manager (context) : NULL;
  GcalTimeline *timeline = manager ? gcal_manager_get_timeline (manager) : NULL;
  const gchar * const *my_addresses = (const gchar * const *) self->my_addresses;
  GcalEventAttendeePartStat stored_reply;
  GcalEventAttendeePartStat effective_reply;

  stored_reply = gcal_event_get_my_reply (self->event, my_addresses);
  effective_reply = timeline ? gcal_timeline_get_effective_reply (timeline, self->event) : stored_reply;
  self->my_reply = effective_reply != GCAL_EVENT_ATTENDEE_PART_NONE ? effective_reply : stored_reply;
  self->pending_reply = GCAL_EVENT_ATTENDEE_PART_NONE;
  self->reply_requested = (effective_reply == stored_reply) && gcal_event_reply_is_pending (self->event, my_addresses);

  gtk_widget_set_visible (self->reply_box, gcal_event_can_reply (self->event, my_addresses));
  show_reply (self, self->my_reply);
  if (self->my_reply != stored_reply)
    show_my_reply_in_invitees (self, self->my_reply);
}

/*
 * A reply the user committed to (clicked, or chose a scope for) is owned by a
 * ReplyOperation, not the popover: it runs to completion even when the popover
 * hides or is destroyed. Only destroying the window cancels it.
 */
typedef struct
{
  GcalManager               *manager;
  GcalEvent                 *event;
  GStrv                      my_addresses;
  GcalEventAttendeePartStat  reply;
  GWeakRef                   popover;
  GWeakRef                   window;
  GCancellable              *cancellable;
  GcalTimeline              *timeline;
  gchar                     *pending_uid;
  gboolean                   hidden_by_decline;
} ReplyOperation;

static ReplyOperation *
reply_operation_new (GcalEventPopover          *self,
                     GcalEventAttendeePartStat  reply)
{
  GcalContext *context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);
  ReplyOperation *op = g_new0 (ReplyOperation, 1);
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));

  op->manager = g_object_ref (gcal_context_get_manager (context));
  op->event = g_object_ref (self->event);
  op->my_addresses = g_strdupv (self->my_addresses);
  op->reply = reply;
  op->cancellable = g_cancellable_new ();
  g_weak_ref_init (&op->popover, self);
  g_weak_ref_init (&op->window, GTK_IS_WINDOW (root) ? root : NULL);

  if (GTK_IS_WINDOW (root))
    g_signal_connect_object (root, "destroy", G_CALLBACK (g_cancellable_cancel), op->cancellable, G_CONNECT_SWAPPED);

  return op;
}

static void
reply_operation_free (ReplyOperation *op)
{
  g_clear_object (&op->manager);
  g_clear_object (&op->event);
  g_clear_pointer (&op->my_addresses, g_strfreev);
  g_weak_ref_clear (&op->popover);
  g_weak_ref_clear (&op->window);
  g_clear_object (&op->cancellable);
  g_clear_object (&op->timeline);
  g_clear_pointer (&op->pending_uid, g_free);
  g_free (op);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ReplyOperation, reply_operation_free)

/* The popover of @op, if it is still in use */
static GcalEventPopover *
reply_operation_dup_popover (ReplyOperation *op)
{
  GcalEventPopover *self = g_weak_ref_get (&op->popover);

  if (self && self->disposed)
    g_clear_object (&self);

  return self;
}

/*
 * Optimistic reply
 *
 * A reply (Accept, Maybe, or Decline) is recorded on the timeline as soon as
 * the user commits so the grid, popover, inbox, and declined filter update
 * immediately. A confirmed write stays active until the monitor delivers the
 * updated component from EDS; a failed write reverts it immediately.
 */

static gboolean
hide_declined_enabled (void)
{
  GcalContext *context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);
  GSettings *settings;

  if (!context)
    return FALSE;

  settings = gcal_context_get_settings (context);
  return settings && g_settings_get_boolean (settings, "hide-declined-events");
}

static void
apply_pending_reply (ReplyOperation *op,
                     GcalReplyScope  scope)
{
  GcalTimeline *timeline;
  GcalCalendar *calendar;

  calendar = gcal_event_get_calendar (op->event);
  if (!calendar)
    return;

  timeline = gcal_manager_get_timeline (op->manager);
  if (!timeline)
    return;

  if (scope == GCAL_REPLY_SCOPE_ALL)
    {
      /* The rid-less series form; each instance of the series matches it. */
      op->pending_uid = g_strdup_printf ("%s:%s",
                                         gcal_calendar_get_id (calendar),
                                         e_cal_component_get_uid (gcal_event_get_component (op->event)));
    }
  else
    {
      op->pending_uid = g_strdup (gcal_event_get_uid (op->event));
    }

  op->hidden_by_decline = (op->reply == GCAL_EVENT_ATTENDEE_PART_DECLINED && hide_declined_enabled ());
  op->timeline = g_object_ref (timeline);
  gcal_timeline_set_pending_reply (op->timeline, op->pending_uid, op->reply);
}

/* The reply did not land: revert the optimistic state right away. */
static void
discard_pending_reply (ReplyOperation *op)
{
  if (!op->timeline || !op->pending_uid)
    return;

  gcal_timeline_remove_pending_reply (op->timeline, op->pending_uid);

  g_clear_object (&op->timeline);
  g_clear_pointer (&op->pending_uid, g_free);
  op->hidden_by_decline = FALSE;
}

/* On the window if it is still shown, so the message survives the popover. */
static void
show_reply_failed_toast (ReplyOperation *op)
{
  g_autoptr (GcalEventPopover) self = reply_operation_dup_popover (op);
  g_autoptr (GtkWidget) window = g_weak_ref_get (&op->window);
  GtkRoot *root = NULL;

  if (self)
    root = gtk_widget_get_root (GTK_WIDGET (self));
  if (!root && window && !gtk_widget_in_destruction (window))
    root = gtk_widget_get_root (window);

  if (GTK_IS_WINDOW (root))
    gcal_window_show_toast (GTK_WINDOW (root),
                            _("Your reply wasn’t sent. The meeting is back on your calendar."));
}

static void
on_reply_not_saved (ReplyOperation *op,
                    gboolean        notify)
{
  gboolean was_hidden = op->hidden_by_decline;

  if (!op->pending_uid)
    return;

  discard_pending_reply (op);

  if (notify && was_hidden)
    show_reply_failed_toast (op);
}

/* On the popover if it is still shown, else on its window, else nowhere */
static void
present_reply_alert (ReplyOperation *op,
                     const gchar    *heading,
                     const gchar    *body)
{
  g_autoptr (GcalEventPopover) self = reply_operation_dup_popover (op);
  g_autoptr (GtkWidget) window = g_weak_ref_get (&op->window);
  GtkWidget *parent = NULL;
  AdwDialog *alert;

  if (self && gtk_widget_get_root (GTK_WIDGET (self)))
    parent = GTK_WIDGET (self);
  else if (window && !gtk_widget_in_destruction (window))
    parent = window;

  if (!parent)
    return;

  alert = adw_alert_dialog_new (heading, body);
  adw_alert_dialog_add_response (ADW_ALERT_DIALOG (alert), "close", _("_Close"));
  adw_dialog_present (alert, parent);
}

/* The popover is no longer busy; @reply is what the event has now */
static void
finish_in_popover (GcalEventPopover          *self,
                   GcalEventAttendeePartStat  reply)
{
  self->pending_reply = GCAL_EVENT_ATTENDEE_PART_NONE;
  self->my_reply = reply;
  show_reply (self, reply);
  set_reply_busy (self, FALSE);
  show_my_reply_in_invitees (self, reply);
}

static void
on_shown_reply_reread_cb (GObject      *source,
                          GAsyncResult *result,
                          gpointer      user_data)
{
  g_autoptr (ReplyOperation) op = user_data;
  g_autoptr (GcalEventPopover) self = reply_operation_dup_popover (op);
  g_autoptr (ECalComponent) component = NULL;
  ICalComponent *stored;
  g_autoptr (GcalEvent) event = NULL;
  g_autoptr (GError) error = NULL;

  stored = gcal_calendar_write_backend_lookup_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  /* Takes the stored copy, freeing it if it isn't an event */
  if (stored)
    component = e_cal_component_new_from_icalcomponent (stored);

  if (!self)
    return;
  if (component)
    event = gcal_event_new (gcal_event_get_calendar (op->event), component, &error);

  if (!event)
    {
      /* Unknown: keep claiming nothing more than before */
      g_debug ("Couldn't re-read the reply: %s", error ? error->message : "no event");
      finish_in_popover (self, self->my_reply);
      return;
    }

  self->reply_requested = gcal_event_reply_is_pending (event, (const gchar * const *) op->my_addresses);
  finish_in_popover (self, gcal_event_get_my_reply (event, (const gchar * const *) op->my_addresses));
}

/* Takes @op. Re-reads the shown occurrence and shows the user's stored reply. */
static void
reread_shown_reply (ReplyOperation *op)
{
  ECalComponent *component = gcal_event_get_component (op->event);
  g_autofree gchar *rid = e_cal_component_get_recurid_as_string (component);

  gcal_calendar_write_backend_lookup_async (gcal_manager_get_write_backend (op->manager),
                                            gcal_event_get_calendar (op->event),
                                            e_cal_component_get_uid (component),
                                            rid && *rid ? rid : NULL,
                                            op->cancellable,
                                            on_shown_reply_reread_cb,
                                            op);
}

static void
on_reply_saved_cb (GObject      *source,
                   GAsyncResult *result,
                   gpointer      user_data)
{
  g_autoptr (ReplyOperation) op = user_data;
  g_autoptr (GcalEventPopover) self = reply_operation_dup_popover (op);
  g_autoptr (GError) error = NULL;
  gboolean saved;

  saved = gcal_event_reply_finish (GCAL_MANAGER (source), result, &error);

  if (saved)
    {
      if (op->timeline && op->pending_uid)
        {
          /* Keep the optimistic reply active until the monitor delivers the
           * updated component from EDS (no fixed 2s race). */
          gcal_timeline_confirm_pending_reply (op->timeline, op->pending_uid);
          g_clear_object (&op->timeline);
          g_clear_pointer (&op->pending_uid, g_free);
        }

      if (self)
        {
          self->reply_requested = FALSE;
          finish_in_popover (self, op->reply);
        }
      return;
    }

  /* The window went away; there is nobody left to tell */
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
      on_reply_not_saved (op, FALSE);

      if (self)
        finish_in_popover (self, self->my_reply);
      return;
    }

  if (g_error_matches (error, GCAL_EVENT_REPLY_ERROR, GCAL_EVENT_REPLY_ERROR_PARTIALLY_SAVED))
    {
      /* The occurrence may have been saved, so do not claim the meeting is
       * back; just stop suppressing it while the re-read says otherwise. */
      on_reply_not_saved (op, FALSE);

      present_reply_alert (op,
                           _("Reply Partly Saved"),
                           _("Your reply was saved for some of these events, but not all. Try again to finish."));
      /* Which of them has it? Show what is stored for this one */
      if (self)
        reread_shown_reply (g_steal_pointer (&op));
      return;
    }

  if (!g_error_matches (error, GCAL_EVENT_REPLY_ERROR, GCAL_EVENT_REPLY_ERROR_NOT_SAVED))
    g_warning ("Error saving the reply: %s", error->message);

  on_reply_not_saved (op, TRUE);

  if (self)
    finish_in_popover (self, self->my_reply);
  present_reply_alert (op,
                       _("Reply Not Saved"),
                       _("Your reply couldn’t be saved, so the organizer wasn’t told. Try again later."));
}

/* Takes @op */
static void
save_reply (ReplyOperation *op,
            GcalReplyScope  scope)
{
  apply_pending_reply (op, scope);

  gcal_event_reply_async (op->manager,
                          op->event,
                          (const gchar * const *) op->my_addresses,
                          op->reply,
                          scope,
                          op->cancellable,
                          on_reply_saved_cb,
                          op);
}

static void
on_reply_scope_chosen_cb (GcalReplyScope scope,
                          gboolean       cancelled,
                          gpointer       user_data)
{
  g_autoptr (ReplyOperation) op = user_data;
  g_autoptr (GcalEventPopover) self = NULL;

  if (!cancelled && !g_cancellable_is_cancelled (op->cancellable))
    {
      save_reply (g_steal_pointer (&op), scope);
      return;
    }

  self = reply_operation_dup_popover (op);
  if (self)
    finish_in_popover (self, self->my_reply);
}

static void
set_event_internal (GcalEventPopover *self,
                    GcalEvent        *event)
{
  g_set_object (&self->event, event);

  g_clear_pointer (&self->my_addresses, g_strfreev);
  g_clear_pointer (&self->invitees, g_ptr_array_unref);
  self->my_addresses = gcal_calendar_dup_my_addresses (gcal_event_get_calendar (event));

  gtk_label_set_label (self->summary_label, gcal_event_get_summary (event));

  set_up_description_label (self);
  set_up_location_label (self);
  set_up_invitees (self);
  set_up_reply (self);
  update_placeholder_label (self);
  update_date_time_label (self);
  update_decorations (self, event);

  gtk_widget_grab_focus (self->action_button);
}


/*
 * Callbacks
 */

static void
on_action_button_clicked_cb (GtkButton        *action_button,
                             GcalEventPopover *self)
{
  g_signal_emit (self, signals[EDIT], 0);
  gtk_popover_popdown (GTK_POPOVER (self));
}

static void
on_export_file_contents_replaced_cb (GObject      *source_object,
                                     GAsyncResult *res,
                                     gpointer      user_data)
{
  g_autofree gchar *contents = user_data;
  g_autoptr (GError) error = NULL;

  if (!g_file_replace_contents_finish (G_FILE (source_object), res, NULL, &error))
    g_warning ("Error writing exported file: %s", error->message);
}

static void
on_file_dialog_save_cb (GObject      *object,
                        GAsyncResult *res,
                        gpointer      user_data)
{
  g_autoptr (GcalEventPopover) self = user_data;
  g_autofree gchar *contents = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (GFile) file = NULL;
  ECalComponent *component = NULL;
  ICalComponent *icalcomp = NULL;
  GcalCalendar *calendar = NULL;
  ECalClient *client = NULL;
  gchar *owned_contents;
  gsize length;

  file = gtk_file_dialog_save_finish (GTK_FILE_DIALOG (object), res, &error);
  if (error)
    {
      if (!g_error_matches (error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED))
        g_warning ("Error saving file: %s", error->message);
      return;
    }

  if (!file || !self->event)
    return;

  component = gcal_event_get_component (self->event);
  icalcomp = component ? e_cal_component_get_icalcomponent (component) : NULL;
  calendar = gcal_event_get_calendar (self->event);
  client = calendar ? gcal_calendar_get_client (calendar) : NULL;
  if (!client || !icalcomp)
    {
      g_warning ("Cannot export event: calendar client or component is unavailable");
      return;
    }

  contents = e_cal_client_get_component_as_string (client, icalcomp);
  if (!contents)
    {
      g_warning ("Cannot export event: failed to serialize iCalendar component");
      return;
    }

  length = strlen (contents);
  owned_contents = g_steal_pointer (&contents);
  g_file_replace_contents_async (file,
                                 owned_contents,
                                 length,
                                 NULL,
                                 FALSE,
                                 G_FILE_CREATE_REPLACE_DESTINATION,
                                 NULL,
                                 on_export_file_contents_replaced_cb,
                                 owned_contents);
}


static void
on_ics_export_button_clicked_cb (GtkButton        *button,
                                 GcalEventPopover *self)
{
  g_autofree gchar *filename = NULL;
  g_autoptr (GtkFileDialog) file_dialog = NULL;
  GtkWindow *window = NULL;

  window = GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self)));
  file_dialog = gtk_file_dialog_new ();
  filename = g_strconcat (gcal_event_get_summary (self->event), ".ics", NULL);

  gtk_file_dialog_set_title (file_dialog, _("Export Event"));
  gtk_file_dialog_set_initial_name (file_dialog, filename);

  /*
   * We need to close the popover before showing the dialog, as otherwise the
   * popover will continue to capture the first click (i.e. first click will
   * appear unresponsive as it closes the popover)
   */
  gtk_popover_popdown (GTK_POPOVER (self));

  gtk_file_dialog_save (file_dialog,
                        window,
                        NULL,
                        on_file_dialog_save_cb,
                        g_object_ref (self));
}

typedef struct
{
  GWeakRef popover;
  GWeakRef window;
  char *url;
} UriLaunchRequest;

static void
uri_launch_request_free (UriLaunchRequest *request)
{
  g_weak_ref_clear (&request->popover);
  g_weak_ref_clear (&request->window);
  g_free (request->url);
  g_free (request);
}

static void
on_copy_link_chosen (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autofree char *response = g_strdup (adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result));
  g_autofree char *url = data;

  if (g_strcmp0 (response, "copy") == 0)
    {
      GdkDisplay *display = gdk_display_get_default ();

      if (display)
        gdk_clipboard_set_text (gdk_display_get_clipboard (display), url);
    }
}

static void
on_uri_launched_cb (GObject      *source_object,
                    GAsyncResult *result,
                    gpointer      user_data)
{
  UriLaunchRequest *request = user_data;
  g_autoptr (GcalEventPopover) self = g_weak_ref_get (&request->popover);
  g_autoptr (GtkWindow) window = g_weak_ref_get (&request->window);
  g_autoptr (GError) error = NULL;

  if (!gtk_uri_launcher_launch_finish (GTK_URI_LAUNCHER (source_object), result, &error))
    {
      if (!g_error_matches (error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED))
        {
          if (self && gtk_widget_get_root (GTK_WIDGET (self)) != NULL)
            gtk_popover_popdown (GTK_POPOVER (self));

          if (window && !gtk_widget_in_destruction (GTK_WIDGET (window)))
            {
              g_autofree char *body = NULL;
              AdwDialog *dialog;

              /* Never fail silently: say why, and let the link be copied. */
              body = g_strdup_printf (_ ("Calendar could not open this link. %s\n\n%s"),
                                      error ? error->message : _ ("No application is available to handle it."),
                                      request->url);
              dialog = adw_alert_dialog_new (_ ("Could Not Open the Link"), body);
              adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog),
                                              "close", _ ("_Close"),
                                              "copy", _ ("_Copy Link"),
                                              NULL);
              adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "close");
              adw_alert_dialog_choose (ADW_ALERT_DIALOG (dialog), GTK_WIDGET (window), NULL,
                                       on_copy_link_chosen, g_strdup (request->url));
            }
        }
    }
  else if (self && gtk_widget_get_root (GTK_WIDGET (self)) != NULL)
    {
      gtk_popover_popdown (GTK_POPOVER (self));
    }

  uri_launch_request_free (request);
}

static void
launch_uri (GcalEventPopover *self,
            const gchar      *url)
{
  g_autoptr (GtkUriLauncher) uri_launcher = NULL;
  GtkRoot *root;
  GtkWindow *window;
  UriLaunchRequest *request;

  root = gtk_widget_get_root (GTK_WIDGET (self));
  window = GTK_IS_WINDOW (root) ? GTK_WINDOW (root) : NULL;
  g_return_if_fail (window != NULL);

  uri_launcher = gtk_uri_launcher_new (url);
  request = g_new0 (UriLaunchRequest, 1);
  g_weak_ref_init (&request->popover, self);
  g_weak_ref_init (&request->window, window);
  request->url = g_strdup (url);
  gtk_uri_launcher_launch (uri_launcher,
                           window,
                           NULL,
                           on_uri_launched_cb,
                           request);
}

static void
on_join_meeting_cb (GcalMeetingRow   *meeting_row,
                    const gchar      *url,
                    GcalEventPopover *self)
{
  launch_uri (self, url);
}

static void
on_map_button_clicked_cb (GtkButton        *action_button,
                          GcalEventPopover *self)
{
  g_autofree gchar *location = NULL;
  g_autofree gchar *escaped_location = NULL;
  g_autofree gchar *uri = NULL;

  location = g_strdup (gcal_event_get_location (self->event));
  if (!location)
    return;

  g_strstrip (location);
  if (!*location)
    return;

  escaped_location = g_uri_escape_string (location, NULL, TRUE);
  uri = g_strconcat ("maps:q=", escaped_location, NULL);
  if (!g_uri_is_valid (uri, G_URI_FLAGS_NONE, NULL))
    {
      g_warning ("Could not construct a valid maps URI");
      return;
    }

  launch_uri (self, uri);
}

static void
on_show_all_button_clicked_cb (GtkButton        *button,
                               GcalEventPopover *self)
{
  GtkWidget *first_revealed = NULL;
  GtkWidget *row;

  for (row = gtk_widget_get_first_child (GTK_WIDGET (self->invitees_list));
       row;
       row = gtk_widget_get_next_sibling (row))
    {
      if (!first_revealed && !gtk_widget_get_visible (row))
        first_revealed = row;

      gtk_widget_set_visible (row, TRUE);
    }

  self->invitees_expanded = TRUE;

  /* The button goes away, so keep the focus on the list it revealed */
  if (first_revealed)
    gtk_widget_grab_focus (GTK_WIDGET (self->invitees_list));

  gtk_widget_set_visible (GTK_WIDGET (self->show_all_button), FALSE);
}

static void
on_reply_button_clicked_cb (GtkToggleButton  *button,
                            GcalEventPopover *self)
{
  GcalEventAttendeePartStat reply = get_button_reply (self, button);

  /* Busy asking or saving: keep showing that reply */
  if (self->pending_reply != GCAL_EVENT_ATTENDEE_PART_NONE)
    {
      show_reply (self, self->pending_reply);
      return;
    }

  /* A matching PARTSTAT can still be an unanswered RSVP request. */
  if (reply == self->my_reply && !self->reply_requested)
    {
      show_reply (self, self->my_reply);
      return;
    }

  self->pending_reply = reply;
  show_reply (self, reply);
  set_reply_busy (self, TRUE);

  /* A stored exception has no rules of its own, but is still part of a series */
  if (gcal_event_has_recurrence (self->event) ||
      e_cal_component_is_instance (gcal_event_get_component (self->event)))
    {
      g_autoptr (GtkWidget) window = NULL;
      g_autoptr (GtkWidget) self_ref = NULL;
      GtkRoot *root;
      ReplyOperation *op;

      /* Close the detail first: the scope alert must not open underneath it.
       * Closing emits GtkPopover::closed, which in production unparents (and
       * may destroy) the popover, so capture the parent and build the reply
       * operation before the popdown. */
      root = gtk_widget_get_root (GTK_WIDGET (self));
      if (root && GTK_IS_WINDOW (root))
        window = GTK_WIDGET (g_object_ref (root));
      else
        self_ref = GTK_WIDGET (g_object_ref (self));

      op = reply_operation_new (self, reply);
      if (window)
        g_weak_ref_set (&op->window, window);

      gtk_popover_popdown (GTK_POPOVER (self));

      gcal_util_ask_reply_scope (window ? window : GTK_WIDGET (self_ref),
                                 on_reply_scope_chosen_cb, op);
      return;
    }

  save_reply (reply_operation_new (self, reply), GCAL_REPLY_SCOPE_THIS);
}

static void
on_time_format_changed_cb (GcalEventPopover *self)
{
  GCAL_ENTRY;

  update_date_time_label (self);

  GCAL_EXIT;
}


/*
 * GtkWidget overrides
 */

static void
gcal_event_popover_map (GtkWidget *widget)
{
  GcalEventPopover *self = (GcalEventPopover *) widget;

  GTK_WIDGET_CLASS (gcal_event_popover_parent_class)->map (widget);

  gtk_widget_grab_focus (self->action_button);
}


/*
 * GObject overrides
 */

static void
gcal_event_popover_dispose (GObject *object)
{
  GcalEventPopover *self = (GcalEventPopover *)object;

  /* A reply in progress keeps going; see ReplyOperation */
  self->disposed = TRUE;

  G_OBJECT_CLASS (gcal_event_popover_parent_class)->dispose (object);
}

static void
gcal_event_popover_finalize (GObject *object)
{
  GcalEventPopover *self = (GcalEventPopover *)object;

  g_clear_object (&self->event);
  g_clear_pointer (&self->my_addresses, g_strfreev);
  g_clear_pointer (&self->invitees, g_ptr_array_unref);

  G_OBJECT_CLASS (gcal_event_popover_parent_class)->finalize (object);
}

static void
gcal_event_popover_get_property (GObject    *object,
                                 guint       prop_id,
                                 GValue     *value,
                                 GParamSpec *pspec)
{
  GcalEventPopover *self = GCAL_EVENT_POPOVER (object);

  switch (prop_id)
    {
    case PROP_EVENT:
      g_value_set_object (value, self->event);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
gcal_event_popover_set_property (GObject      *object,
                                 guint         prop_id,
                                 const GValue *value,
                                 GParamSpec   *pspec)
{
  GcalEventPopover *self = GCAL_EVENT_POPOVER (object);

  switch (prop_id)
    {
    case PROP_EVENT:
      g_assert (self->event == NULL);
      set_event_internal (self, g_value_get_object (value));
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
gcal_event_popover_class_init (GcalEventPopoverClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose = gcal_event_popover_dispose;
  object_class->finalize = gcal_event_popover_finalize;
  object_class->get_property = gcal_event_popover_get_property;
  object_class->set_property = gcal_event_popover_set_property;

  widget_class->map = gcal_event_popover_map;

  /**
   * GcalEventPopover::event:
   *
   * The event this popover represents.
   */
  properties[PROP_EVENT] = g_param_spec_object ("event",
                                                "Event",
                                                "The event this popover represents",
                                                GCAL_TYPE_EVENT,
                                                G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY);

  g_object_class_install_properties (object_class, N_PROPS, properties);

  signals[EDIT] = g_signal_new ("edit",
                                GCAL_TYPE_EVENT_POPOVER,
                                G_SIGNAL_RUN_LAST,
                                0,
                                NULL, NULL,
                                g_cclosure_marshal_VOID__VOID,
                                G_TYPE_NONE,
                                0);

  gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/calendar/ui/gui/gcal-event-popover.ui");

  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, date_time_label);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, description_label);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, description_scrolled_window);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, notes_heading_label);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, reply_box);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, reply_group);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, accept_button);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, maybe_button);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, decline_button);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, action_button);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, invitees_box);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, invitees_heading_label);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, invitees_list);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, location_box);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, location_label);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, meetings_box);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, meetings_listbox);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, placeholder_label);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, summary_label);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, read_only_icon);
  gtk_widget_class_bind_template_child (widget_class, GcalEventPopover, show_all_button);

  gtk_widget_class_bind_template_callback (widget_class, on_action_button_clicked_cb);
  gtk_widget_class_bind_template_callback (widget_class, on_ics_export_button_clicked_cb);
  gtk_widget_class_bind_template_callback (widget_class, on_map_button_clicked_cb);
  gtk_widget_class_bind_template_callback (widget_class, on_show_all_button_clicked_cb);
  gtk_widget_class_bind_template_callback (widget_class, on_reply_button_clicked_cb);
}

static void
gcal_event_popover_init (GcalEventPopover *self)
{
  GcalContext *context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);

  gtk_widget_init_template (GTK_WIDGET (self));

  g_signal_connect_object (context,
                           "notify::time-format",
                           G_CALLBACK (on_time_format_changed_cb),
                           self,
                           G_CONNECT_SWAPPED);
}

GtkWidget*
gcal_event_popover_new (GcalEvent   *event)
{
  return g_object_new (GCAL_TYPE_EVENT_POPOVER,
                       "event", event,
                       NULL);
}
