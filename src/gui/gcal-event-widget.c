/* gcal-event-widget.c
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

#define G_LOG_DOMAIN "GcalEventWidget"

#include <libecal/libecal.h>
#include <glib/gi18n.h>
#include <math.h>
#include <string.h>

#include "gcal-fading-label.h"
#include "gcal-application.h"
#include "gcal-clock.h"
#include "gcal-debug.h"
#include "gcal-event-invitees.h"
#include "gcal-event-popover.h"
#include "gcal-event-reply.h"
#include "gcal-event-widget.h"
#include "gcal-conference-event.h"
#include "gcal-overflow-bin.h"
#include "gcal-timeline.h"
#include "gcal-view.h"
#include "gcal-utils.h"

#define LOCATION_MAX_LEN 50
#define DESC_MAX_CHAR    200
#define INTENSITY(c)     ((c->red) * 0.30 + (c->green) * 0.59 + (c->blue) * 0.11)
#define ICON_SIZE        16

typedef struct
{
  GcalEventWidget *event_widget;
  GcalEventPreviewCallback callback;
  gpointer user_data;
} PreviewData;

struct _GcalEventWidget
{
  GtkWidget           parent;

  /* properties */
  GDateTime          *dt_start;
  GDateTime          *dt_end;

  /* widgets */
  GtkWidget          *horizontal_box;
  GtkWidget          *timestamp_label;
  GtkWidget          *edge;
  GtkWidget          *overflow_bin;
  GtkWidget          *summary_label;
  GtkWidget          *vertical_box;
  GtkWidget          *conference_icon_horizontal;
  GtkWidget          *conference_icon_vertical;
  GtkEventController *drag_source;
  GtkWidget          *preview_popover;

  /* internal data */
  gchar              *css_class;

  GcalEvent          *event;

  GtkOrientation      orientation;

  GcalTimestampPolicy timestamp_policy;

  GSignalGroup       *clock_signal_group;
  GSignalGroup       *context_signal_group;
  GSignalGroup       *event_signal_group;
  GSignalGroup       *timeline_signal_group;
};

enum
{
  PROP_0,
  PROP_EVENT,
  PROP_TIMESTAMP_POLICY,
  N_PROPS,

  PROP_ORIENTATION,
};

enum
{
  ACTIVATE,
  NUM_SIGNALS
};

typedef enum
{
  CURSOR_NONE,
  CURSOR_GRAB,
  CURSOR_GRABBING
} CursorType;

static guint signals[NUM_SIGNALS] = { 0, };
static GParamSpec *properties[N_PROPS] = { NULL, };

G_DEFINE_TYPE_WITH_CODE (GcalEventWidget, gcal_event_widget, GTK_TYPE_WIDGET,
                         G_IMPLEMENT_INTERFACE (GTK_TYPE_ORIENTABLE, NULL));

/*
 * Auxiliary methods
 */

static void
gcal_event_widget_update_orientation_widgets (GcalEventWidget *self)
{
  gboolean is_vertical;
  gboolean is_all_day;

  is_vertical = self->orientation == GTK_ORIENTATION_VERTICAL;
  is_all_day = gcal_event_get_all_day (self->event);

  if (is_vertical && !is_all_day)
    gcal_overflow_bin_set_child (GCAL_OVERFLOW_BIN (self->overflow_bin), self->vertical_box);
  else
    gcal_overflow_bin_set_child (GCAL_OVERFLOW_BIN (self->overflow_bin), self->horizontal_box);
}

static GcalEventAttendeePartStat
get_invitation_rsvp_status (GcalEvent *event)
{
  GApplication *app = g_application_get_default ();
  GcalContext *context = GCAL_IS_APPLICATION (app) ? gcal_application_get_context (GCAL_APPLICATION (app)) : NULL;
  GcalManager *manager = context ? gcal_context_get_manager (context) : NULL;
  GcalTimeline *timeline = manager ? gcal_manager_get_timeline (manager) : NULL;
  GcalCalendar *calendar;
  ICalComponent *component;
  ICalProperty *organizer;
  g_auto (GStrv) my_addresses = NULL;
  gboolean is_organizer;

  if (!event)
    return GCAL_EVENT_ATTENDEE_PART_NONE;

  if (timeline)
    return gcal_timeline_get_event_rsvp_status (timeline, event);

  calendar = gcal_event_get_calendar (event);
  if (!calendar)
    return GCAL_EVENT_ATTENDEE_PART_NONE;

  component = e_cal_component_get_icalcomponent (gcal_event_get_component (event));
  organizer = component ? i_cal_component_get_first_property (component, I_CAL_ORGANIZER_PROPERTY) : NULL;
  if (!organizer)
    return GCAL_EVENT_ATTENDEE_PART_NONE;

  my_addresses = gcal_calendar_dup_my_addresses (calendar);
  is_organizer = gcal_address_is_mine (i_cal_property_get_organizer (organizer),
                                       (const gchar * const *) my_addresses);
  g_object_unref (organizer);
  if (is_organizer || !gcal_event_has_my_attendee (event, (const gchar * const *) my_addresses))
    return GCAL_EVENT_ATTENDEE_PART_NONE;

  return gcal_event_get_my_reply (event, (const gchar * const *) my_addresses);
}

static void
update_invitation_status (GcalEventWidget *self)
{
  GcalEventAttendeePartStat status;

  gtk_widget_remove_css_class (GTK_WIDGET (self), "invite-pending");
  gtk_widget_remove_css_class (GTK_WIDGET (self), "invite-tentative");
  gtk_widget_remove_css_class (GTK_WIDGET (self), "invite-declined");
  gcal_fading_label_set_strikethrough (GCAL_FADING_LABEL (self->summary_label), FALSE);

  if (!self->event)
    return;

  status = get_invitation_rsvp_status (self->event);

  switch (status)
    {
    case GCAL_EVENT_ATTENDEE_PART_NEEDS_ACTION:
      gtk_widget_add_css_class (GTK_WIDGET (self), "invite-pending");
      break;

    case GCAL_EVENT_ATTENDEE_PART_TENTATIVE:
      gtk_widget_add_css_class (GTK_WIDGET (self), "invite-tentative");
      break;

    case GCAL_EVENT_ATTENDEE_PART_DECLINED:
      gtk_widget_add_css_class (GTK_WIDGET (self), "invite-declined");
      gcal_fading_label_set_strikethrough (GCAL_FADING_LABEL (self->summary_label), TRUE);
      break;

    default:
      break;
    }
}

static void
gcal_event_widget_update_style (GcalEventWidget *self)
{
  gboolean slanted_start;
  gboolean slanted_end;
  gboolean timed;

  slanted_start = FALSE;
  slanted_end = FALSE;

  /* Clear previous style classes */
  gtk_widget_remove_css_class (GTK_WIDGET (self), "slanted");
  gtk_widget_remove_css_class (GTK_WIDGET (self), "slanted-start");
  gtk_widget_remove_css_class (GTK_WIDGET (self), "slanted-end");
  gtk_widget_remove_css_class (GTK_WIDGET (self), "timed");

  /*
   * If the event's dates differs from the widget's dates,
   * add a slanted edge class at the widget.
   */

  if (self->dt_start)
    slanted_start = g_date_time_compare (gcal_event_get_date_start (self->event), self->dt_start) != 0;

  if (self->dt_end)
    slanted_end = g_date_time_compare (gcal_event_get_date_end (self->event), self->dt_end) != 0;

  if (slanted_start && slanted_end)
    gtk_widget_add_css_class (GTK_WIDGET (self), "slanted");
  else if (slanted_start)
    gtk_widget_add_css_class (GTK_WIDGET (self), "slanted-start");
  else if (slanted_end)
    gtk_widget_add_css_class (GTK_WIDGET (self), "slanted-end");

  /* Add style classes for orientation selectors */
  if (self->orientation == GTK_ORIENTATION_HORIZONTAL)
    {
      gtk_widget_remove_css_class (GTK_WIDGET (self), "vertical");
      gtk_widget_add_css_class (GTK_WIDGET (self), "horizontal");
    }
  else
    {
      gtk_widget_remove_css_class (GTK_WIDGET (self), "horizontal");
      gtk_widget_add_css_class (GTK_WIDGET (self), "vertical");
    }

  /*
   * If the event is a timed, single-day event, draw it differently
   * from all-day or multi-day events.
   */
  timed = !gcal_event_get_all_day (self->event) && !gcal_event_is_multiday (self->event);

  if (timed)
    gtk_widget_add_css_class (GTK_WIDGET (self), "timed");

  update_invitation_status (self);
}

static void
update_color (GcalEventWidget *self)
{
  GdkRGBA *color;
  GQuark color_id;
  gchar *color_str;
  gchar *css_class;
  GDateTime *now;
  gint date_compare;

  color = gcal_event_get_color (self->event);
  now = g_date_time_new_now_local ();
  date_compare = g_date_time_compare (self->dt_end, now);

  /* Fades out an event that's earlier than the current date */
  if (date_compare < 0)
    gtk_widget_add_css_class (GTK_WIDGET (self), "past");
  else
    gtk_widget_remove_css_class (GTK_WIDGET (self), "past");

  /* Remove the old style class */
  if (self->css_class)
    {
      gtk_widget_remove_css_class (GTK_WIDGET (self), self->css_class);
      g_clear_pointer (&self->css_class, g_free);
    }

  color_str = gdk_rgba_to_string (color);
  color_id = g_quark_from_string (color_str);
  css_class = g_strdup_printf ("color-%d", color_id);

  gtk_widget_add_css_class (GTK_WIDGET (self), css_class);

  if (INTENSITY (color) > 0.5)
    {
      gtk_widget_remove_css_class (GTK_WIDGET (self), "color-dark");
      gtk_widget_add_css_class (GTK_WIDGET (self), "color-light");
    }
  else
    {
      gtk_widget_remove_css_class (GTK_WIDGET (self), "color-light");
      gtk_widget_add_css_class (GTK_WIDGET (self), "color-dark");
    }

  /* Keep the current style around, so we can remove it later */
  self->css_class = css_class;

  g_clear_pointer (&now, g_date_time_unref);
  g_free (color_str);
}

static gchar *
event_tooltip_markup (GcalEventWidget *self,
                      GcalEvent       *event,
                      GcalTimeFormat   time_format)
{
  g_autoptr (GDateTime) tooltip_start = NULL;
  g_autoptr (GDateTime) tooltip_end = NULL;
  g_autofree gchar *escaped_summary = NULL;
  g_autofree gchar *location = NULL;
  g_autofree gchar *start = NULL;
  g_autofree gchar *end = NULL;
  g_autofree char *display_description = NULL;
  g_autofree char *meeting_url = NULL;
  GString *tooltip_mesg;
  gboolean allday, multiday, is_ltr;
  guint description_len;

  tooltip_mesg = g_string_new (NULL);
  escaped_summary = g_markup_escape_text (gcal_event_get_summary (event), -1);
  g_string_append_printf (tooltip_mesg, "<b>%s</b>", escaped_summary);

  allday = gcal_event_get_all_day (event);
  multiday = gcal_event_is_multiday (event);

  is_ltr = gtk_widget_get_direction (GTK_WIDGET (self)) != GTK_TEXT_DIR_RTL;

  if (allday)
    {
      /* All day events span from [ start, end - 1 day ] */
      tooltip_start = g_date_time_ref (gcal_event_get_date_start (event));
      tooltip_end = g_date_time_add_days (gcal_event_get_date_end (event), -1);

      if (multiday)
        {
          start = g_date_time_format (tooltip_start, "%x");
          end = g_date_time_format (tooltip_end, "%x");
        }
      else
        {
          start = g_date_time_format (tooltip_start, "%x");
          end = NULL;
        }
    }
  else
    {
      tooltip_start = g_date_time_to_local (gcal_event_get_date_start (event));
      tooltip_end = g_date_time_to_local (gcal_event_get_date_end (event));

      if (multiday)
        {
          switch (time_format)
            {
            case GCAL_TIME_FORMAT_24H:
              if (is_ltr)
                {
                  start = g_date_time_format (tooltip_start, "%x %R");
                  end = g_date_time_format (tooltip_end, "%x %R");
                }
              else
                {
                  start = g_date_time_format (tooltip_start, "%R %x");
                  end = g_date_time_format (tooltip_end, "%R %x");
                }
              break;

            case GCAL_TIME_FORMAT_12H:
              if (is_ltr)
                {
                  start = g_date_time_format (tooltip_start, "%x %I:%M %P");
                  end = g_date_time_format (tooltip_end, "%x %I:%M %P");
                }
              else
                {
                  start = g_date_time_format (tooltip_start, "%P %I:%M %x");
                  end = g_date_time_format (tooltip_end, "%P %I:%M %x");
                }
              break;
            }
        }
      else
        {
          switch (time_format)
            {
            case GCAL_TIME_FORMAT_24H:
              if (is_ltr)
                {
                  start = g_date_time_format (tooltip_start, "%x, %R");
                  end = g_date_time_format (tooltip_end, "%R");
                }
              else
                {
                  start = g_date_time_format (tooltip_start, "%R ,%x");
                  end = g_date_time_format (tooltip_end, "%R");
                }
              break;

            case GCAL_TIME_FORMAT_12H:
              if (is_ltr)
                {
                  start = g_date_time_format (tooltip_start, "%x, %I:%M %P");
                  end = g_date_time_format (tooltip_end, "%I:%M %P");
                }
              else
                {
                  start = g_date_time_format (tooltip_start, "%P %I:%M ,%x");
                  end = g_date_time_format (tooltip_end, "%P %I:%M");
                }
              break;
            }
        }
    }

  if (allday && !multiday)
    {
      g_assert (start != NULL);

      g_string_append_printf (tooltip_mesg, "\n%s", start);
    }
  else
    {
      g_assert (start != NULL);
      g_assert (end != NULL);

      g_string_append_printf (tooltip_mesg,
                              "\n%s - %s",
                              is_ltr ? start : end,
                              is_ltr ? end : start);
    }

  switch (get_invitation_rsvp_status (event))
    {
    case GCAL_EVENT_ATTENDEE_PART_NEEDS_ACTION:
      g_string_append_printf (tooltip_mesg, "\n<i>%s</i>", _("Awaiting your response"));
      break;

    case GCAL_EVENT_ATTENDEE_PART_TENTATIVE:
      g_string_append_printf (tooltip_mesg, "\n<i>%s</i>", _("Maybe"));
      break;

    case GCAL_EVENT_ATTENDEE_PART_DECLINED:
      g_string_append_printf (tooltip_mesg, "\n<i>%s</i>", _("Declined"));
      break;

    default:
      break;
    }

  /* Append event location */
  location = g_strdup (gcal_event_get_location (event));
  if (location)
    g_strstrip (location);

  if (location && location[0] != '\0')
    {
      g_autofree gchar *escaped_location = NULL;
      g_autoptr (GUri) G_GNUC_UNUSED guri = NULL; /* we just check for a parse error; don't care about the URI */
      g_autoptr (GString) string = NULL;
      g_autoptr (GError) error = NULL;

      string = g_string_new (NULL);
      guri = g_uri_parse (location, SOUP_HTTP_URI_FLAGS | G_URI_FLAGS_PARSE_RELAXED, &error);

      if (error == NULL)
        {
          const gchar *service_name = gcal_util_get_service_name_from_url (location);

          if (service_name)
            {
              /* Translators: %s is the meeting service name for the event (e.g. "Google Meet") */
              g_string_append_printf (string, _("\n\nOn %s"), service_name);
            }
          else
            {
              g_autoptr (GString) truncated_location = g_string_new (location);

              if (g_utf8_strlen (truncated_location->str, -1) > LOCATION_MAX_LEN)
                {
                  char *cut = g_utf8_offset_to_pointer (truncated_location->str, LOCATION_MAX_LEN - 1);
                  g_string_truncate (truncated_location, cut - truncated_location->str);
                  g_string_append (truncated_location, "…");
                }

              /* Translators: %s is a URL informed as the location of the event */
              g_string_append_printf (string, _("\n\nAt %s"), truncated_location->str);
            }
        }
      else
        {
          /* Translators: %s is the location of the event (e.g. "Downtown, 3rd Avenue") */
          g_string_append_printf (string, _("\n\nAt %s"), location);
        }

      escaped_location = g_markup_escape_text (string->str, -1);

      g_string_append (tooltip_mesg, escaped_location);
    }

  gcal_util_extract_meeting_url (gcal_event_get_description (event), &display_description, &meeting_url);
  if (!meeting_url)
    meeting_url = gcal_conference_event_dup_join_uri (event);
  if (meeting_url)
    {
      const char *service = gcal_util_get_service_name_from_url (meeting_url);
      g_autofree char *escaped = g_markup_escape_text (service ? service : _("Video Conference"), -1);
      g_string_append_printf (tooltip_mesg, "\n\n%s", escaped);
    }
  description_len = display_description ? g_utf8_strlen (display_description, -1) : 0;

  /* Truncate long descriptions at a white space and ellipsize */
  if (description_len > 0)
    {
      g_autofree gchar *escaped_description;
      GString *tooltip_desc;

      tooltip_desc = g_string_new (display_description);

      /* If the description is larger than DESC_MAX_CHAR, ellipsize it */
      if (description_len > DESC_MAX_CHAR)
        {
          char *cut = g_utf8_offset_to_pointer (tooltip_desc->str, DESC_MAX_CHAR - 1);
          g_string_truncate (tooltip_desc, cut - tooltip_desc->str);
          g_string_append (tooltip_desc, "…");
        }

      escaped_description = g_markup_escape_text (tooltip_desc->str, -1);

      g_string_append_printf (tooltip_mesg, "\n\n%s", escaped_description);

      g_string_free (tooltip_desc, TRUE);
    }

  return g_string_free (tooltip_mesg, FALSE);
}

/* The conference icon participates in layout, so this stays eager. */
static void
update_conference_icon (GcalEventWidget *self,
                        GcalEvent       *event)
{
  g_autofree char *display_description = NULL;
  g_autofree char *meeting_url = NULL;

  gcal_util_extract_meeting_url (gcal_event_get_description (event), &display_description, &meeting_url);
  if (!meeting_url)
    meeting_url = gcal_conference_event_dup_join_uri (event);

  gtk_widget_set_visible (self->conference_icon_horizontal, meeting_url != NULL);
  gtk_widget_set_visible (self->conference_icon_vertical, meeting_url != NULL);
  if (meeting_url)
    {
      const char *service = gcal_util_get_service_name_from_url (meeting_url);
      gtk_widget_set_tooltip_text (self->conference_icon_horizontal, service ? service : _("Video Conference"));
      gtk_widget_set_tooltip_text (self->conference_icon_vertical, service ? service : _("Video Conference"));
    }
}

static gboolean
on_query_tooltip_cb (GtkWidget       *widget,
                     gint             x,
                     gint             y,
                     gboolean         keyboard_mode,
                     GtkTooltip      *tooltip,
                     GcalEventWidget *self)
{
  GcalContext *context;
  g_autofree char *markup = NULL;

  if (!self->event)
    return FALSE;

  context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);
  markup = event_tooltip_markup (self, self->event, gcal_context_get_time_format (context));
  gtk_tooltip_set_markup (tooltip, markup);
  return TRUE;
}

static void
gcal_event_widget_update_timestamp (GcalEventWidget *self)
{
  g_autofree gchar *timestamp_str = NULL;
  GcalContext *context;

  if (self->event && self->timestamp_policy != GCAL_TIMESTAMP_POLICY_NONE)
    {
      context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);
      g_autoptr (GDateTime) time = NULL;

      if (self->timestamp_policy == GCAL_TIMESTAMP_POLICY_START)
        time = g_date_time_to_local (gcal_event_get_date_start (self->event));
      else
        time = g_date_time_to_local (gcal_event_get_date_end (self->event));

      if (gcal_event_get_all_day (self->event) || gcal_event_is_multiday (self->event))
        /*
         * Translators: %a is the abbreviated day name, %B is the month name
         * and %d is the day of the month as a number between 0 and 31.
         * More formats can be found on the doc:
         * https://docs.gtk.org/glib/method.DateTime.format.html
         */
        timestamp_str = g_date_time_format (time, _("%a %B %d"));
      else if (gcal_context_get_time_format (context) == GCAL_TIME_FORMAT_24H)
        timestamp_str = g_date_time_format (time, "%R");
      else
        timestamp_str = g_date_time_format (time, "%I:%M %P");
    }

  gtk_widget_set_visible (self->timestamp_label, timestamp_str != NULL);
  gtk_label_set_label (GTK_LABEL (self->timestamp_label), timestamp_str);
}

/* GtkPopover's arrow height (TAIL_HEIGHT in gtk/gtkpopover.c), added to the
 * popover's height above or below its anchor when it has an arrow. */
#define PREVIEW_ARROW_HEIGHT 12

/* Places the detail where it fits inside the window, so the compositor need
 * not adjust it. Above an event against an edge of a maximized window it would
 * overflow the screen; xdg-shell lets the compositor flip, slide or resize it,
 * and one that shrinks it below its minimum width (weston) makes GTK close it
 * at once (#62). An offset slides it while the arrow still points at the
 * event, and opening it below when only below has room is what a flip does.
 * A detail wider than the window is centred on it. The compositor still keeps
 * it on screen for a window away from the screen's edges. Coordinates are
 * physical, so this holds for right-to-left text too. */
static void
place_preview_in_window (GcalEventWidget *self)
{
  GtkPopover *popover = GTK_POPOVER (self->preview_popover);
  GtkWidget *root = GTK_WIDGET (gtk_widget_get_root (GTK_WIDGET (self)));
  graphene_point_t corner, start, end;
  GtkWidget *contents;
  GdkRectangle rect;
  gint width_request;
  gint root_width;
  gint root_height;
  gint width;
  gint height;
  gdouble center;
  gint dx = 0;

  if (!root)
    return;

  root_width = gtk_widget_get_width (root);
  root_height = gtk_widget_get_height (root);
  if (root_width <= 0 || root_height <= 0)
    return;

  /* The anchor (the pointed-at part, or the whole event) in window coordinates. */
  gtk_popover_get_pointing_to (popover, &rect);
  corner = GRAPHENE_POINT_INIT (rect.x, rect.y);
  if (!gtk_widget_compute_point (GTK_WIDGET (self), root, &corner, &start))
    return;
  corner = GRAPHENE_POINT_INIT (rect.x + rect.width, rect.y + rect.height);
  if (!gtk_widget_compute_point (GTK_WIDGET (self), root, &corner, &end))
    return;

  /* The popover is not shown yet, and a hidden widget measures 0x0. Its
   * contents (the box the compositor places, without shadow or arrow) are. */
  contents = gtk_widget_get_first_child (GTK_WIDGET (popover));
  if (!contents)
    return;
  gtk_widget_measure (contents, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &width, NULL, NULL);
  gtk_widget_get_size_request (GTK_WIDGET (popover), &width_request, NULL);
  width = MAX (width, width_request);
  gtk_widget_measure (contents, GTK_ORIENTATION_VERTICAL, width, NULL, &height, NULL, NULL);
  if (width <= 0 || height <= 0)
    return;
  if (gtk_popover_get_has_arrow (popover))
    height += PREVIEW_ARROW_HEIGHT;

  gtk_popover_set_position (popover, GTK_POS_TOP);
  if (start.y < height && root_height - end.y >= height)
    gtk_popover_set_position (popover, GTK_POS_BOTTOM);

  center = (start.x + end.x) / 2.0;
  if (width > root_width)
    dx = (gint) round (root_width / 2.0 - center);
  else if (center - width / 2.0 < 0)
    dx = (gint) ceil (width / 2.0 - center);
  else if (center + width / 2.0 > root_width)
    dx = -(gint) ceil (center + width / 2.0 - root_width);

  gtk_popover_set_offset (popover, dx, 0);
}

static void
reply_preview_callback (GtkWidget              *event_popover,
                        PreviewData            *data,
                        GcalEventPreviewAction  action)
{
  g_autoptr (GtkWidget) popover_ref = g_object_ref (event_popover);
  g_autoptr (GcalEventWidget) event_widget = g_object_ref (data->event_widget);
  GcalEventPreviewCallback callback = data->callback;
  gpointer user_data = data->user_data;

  g_signal_handlers_disconnect_by_data (popover_ref, data);

  if (callback)
    callback (event_widget, action, user_data);

  gtk_popover_popdown (GTK_POPOVER (popover_ref));
  if (gtk_widget_get_parent (popover_ref) != NULL)
    gtk_widget_unparent (popover_ref);
  gtk_accessible_update_state (GTK_ACCESSIBLE (event_widget),
                               GTK_ACCESSIBLE_STATE_PRESSED, FALSE,
                               -1);
}


/*
 * Callbacks
 */

static void
on_click_gesture_pressed_cb (GtkGestureClick *click_gesture,
                             gint             n_press,
                             gdouble          x,
                             gdouble          y,
                             GcalEventWidget *self)
{
  gtk_gesture_set_state (GTK_GESTURE (click_gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

static void
on_click_gesture_release_cb (GtkGestureClick *click_gesture,
                             gint             n_press,
                             gdouble          x,
                             gdouble          y,
                             GcalEventWidget *self)
{
  gboolean not_inside_list_box;
  GdkRectangle rect;
  gint half_width;

  gtk_gesture_set_state (GTK_GESTURE (click_gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  g_signal_emit (self, signals[ACTIVATE], 0);

  g_assert (GCAL_IS_EVENT_POPOVER (self->preview_popover));

  not_inside_list_box = !gtk_widget_get_ancestor (GTK_WIDGET (self), GTK_TYPE_LIST_BOX);
  if (not_inside_list_box && gcal_event_is_multiday (self->event))
    {
      rect.width = gtk_widget_get_width (GTK_WIDGET (self));
      rect.height = gtk_widget_get_height (GTK_WIDGET (self));

      half_width = rect.width / 2;

      rect.x = CLAMP (x - half_width, -half_width, half_width);
      rect.y = 0;

      gtk_popover_set_pointing_to (GTK_POPOVER (self->preview_popover), &rect);
      place_preview_in_window (self);
    }
}

static void
on_drag_source_begin_cb (GtkDragSource   *source,
                         GdkDrag         *drag,
                         GcalEventWidget *self)
{
  g_autoptr (GdkPaintable) paintable = NULL;

  paintable = gtk_widget_paintable_new (GTK_WIDGET (self));
  gtk_drag_source_set_icon (source, paintable, 0, 0);
}

static GdkContentProvider*
on_drag_source_prepare_cb (GtkDragSource   *source,
                           gdouble          x,
                           gdouble          y,
                           GcalEventWidget *self)
{
  return gdk_content_provider_new_typed (GCAL_TYPE_EVENT_WIDGET, self);
}

static void
on_event_popover_closed_cb (GtkWidget   *event_popover,
                            PreviewData *data)
{
  reply_preview_callback (event_popover, data, GCAL_EVENT_PREVIEW_ACTION_NONE);
}

static void
on_event_popover_edit_cb (GtkWidget   *event_popover,
                               PreviewData *data)
{
  reply_preview_callback (event_popover, data, GCAL_EVENT_PREVIEW_ACTION_EDIT);
}

static GtkPropagationPhase
read_only_to_propagation_phase_cb (gpointer source_object,
                                   gboolean read_only,
                                   gpointer user_data)
{
  return read_only ? GTK_PHASE_NONE : GTK_PHASE_BUBBLE;
}


/*
 * GObject overrides
 */

static void
gcal_event_widget_set_property (GObject      *object,
                                guint         property_id,
                                const GValue *value,
                                GParamSpec   *pspec)
{
  GcalEventWidget *self = GCAL_EVENT_WIDGET (object);

  switch (property_id)
    {
    case PROP_EVENT:
      gcal_event_widget_set_event (self, g_value_get_object (value));
      break;

    case PROP_TIMESTAMP_POLICY:
      gcal_event_widget_set_timestamp_policy (self, g_value_get_enum (value));
      break;

    case PROP_ORIENTATION:
      self->orientation = g_value_get_enum (value);
      if (self->event)
        {
          gcal_event_widget_update_orientation_widgets (self);
          gcal_event_widget_update_style (self);
          gcal_event_widget_update_timestamp (self);
        }
      g_object_notify (object, "orientation");
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
    }
}

static void
gcal_event_widget_get_property (GObject      *object,
                                guint         property_id,
                                GValue       *value,
                                GParamSpec   *pspec)
{
  GcalEventWidget *self = GCAL_EVENT_WIDGET (object);

  switch (property_id)
    {
    case PROP_EVENT:
      g_value_set_object (value, self->event);
      break;

    case PROP_TIMESTAMP_POLICY:
      g_value_set_enum (value, self->timestamp_policy);
      break;

    case PROP_ORIENTATION:
      g_value_set_enum (value, self->orientation);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
    }
}

static void
gcal_event_widget_dispose (GObject *object)
{
  GcalEventWidget *self = GCAL_EVENT_WIDGET (object);

  g_clear_object (&self->clock_signal_group);
  g_clear_object (&self->context_signal_group);
  g_clear_object (&self->event_signal_group);
  g_clear_object (&self->timeline_signal_group);

  g_clear_pointer (&self->preview_popover, gtk_widget_unparent);
  g_clear_pointer (&self->overflow_bin, gtk_widget_unparent);
  g_clear_pointer (&self->edge, gtk_widget_unparent);

  G_OBJECT_CLASS (gcal_event_widget_parent_class)->dispose (object);
}

static void
gcal_event_widget_finalize (GObject *object)
{
  GcalEventWidget *self;

  self = GCAL_EVENT_WIDGET (object);

  /* releasing properties */
  g_clear_pointer (&self->css_class, g_free);
  gcal_clear_date_time (&self->dt_start);
  gcal_clear_date_time (&self->dt_end);
  g_clear_object (&self->event);

  G_OBJECT_CLASS (gcal_event_widget_parent_class)->finalize (object);
}

static void
gcal_event_widget_class_init (GcalEventWidgetClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  g_type_ensure (GCAL_TYPE_FADING_LABEL);

  object_class->set_property = gcal_event_widget_set_property;
  object_class->get_property = gcal_event_widget_get_property;
  object_class->dispose = gcal_event_widget_dispose;
  object_class->finalize = gcal_event_widget_finalize;

  /**
   * GcalEventWidget::event:
   *
   * The event this widget represents.
   */
  properties[PROP_EVENT] = g_param_spec_object ("event", NULL, NULL,
                                                GCAL_TYPE_EVENT,
                                                G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  /**
   * GcalEventWidget::timestamp-policy:
   *
   * The policy for this widget's timestamp.
   *
   * Whether to show the start time, end time, or no time for the
   * event. Depending on the event's kind, it will be an hour or a day.
   */
  properties[PROP_TIMESTAMP_POLICY] = g_param_spec_enum ("timestamp-policy", NULL, NULL,
                                                         GCAL_TYPE_TIMESTAMP_POLICY,
                                                         GCAL_TIMESTAMP_POLICY_NONE,
                                                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  g_object_class_install_properties (object_class, N_PROPS, properties);

  /**
   * GcalEventWidget::orientation:
   *
   * The orientation of the event widget.
   */
  g_object_class_override_property (object_class, PROP_ORIENTATION, "orientation");

  signals[ACTIVATE] = gcal_util_create_activate_signal_and_shortcuts (widget_class, GCAL_TYPE_EVENT_WIDGET);

  gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/calendar/ui/gui/gcal-event-widget.ui");

  gtk_widget_class_bind_template_child (widget_class, GcalEventWidget, drag_source);
  gtk_widget_class_bind_template_child (widget_class, GcalEventWidget, horizontal_box);
  gtk_widget_class_bind_template_child (widget_class, GcalEventWidget, edge);
  gtk_widget_class_bind_template_child (widget_class, GcalEventWidget, overflow_bin);
  gtk_widget_class_bind_template_child (widget_class, GcalEventWidget, timestamp_label);
  gtk_widget_class_bind_template_child (widget_class, GcalEventWidget, summary_label);
  gtk_widget_class_bind_template_child (widget_class, GcalEventWidget, vertical_box);
  gtk_widget_class_bind_template_child (widget_class, GcalEventWidget, conference_icon_horizontal);
  gtk_widget_class_bind_template_child (widget_class, GcalEventWidget, conference_icon_vertical);

  gtk_widget_class_bind_template_callback (widget_class, on_click_gesture_pressed_cb);
  gtk_widget_class_bind_template_callback (widget_class, on_click_gesture_release_cb);
  gtk_widget_class_bind_template_callback (widget_class, on_drag_source_begin_cb);
  gtk_widget_class_bind_template_callback (widget_class, on_drag_source_prepare_cb);
  gtk_widget_class_bind_template_callback (widget_class, read_only_to_propagation_phase_cb);

  gtk_widget_class_set_css_name (widget_class, "event");
  gtk_widget_class_set_accessible_role (widget_class, GTK_ACCESSIBLE_ROLE_TOGGLE_BUTTON);

  gtk_widget_class_set_layout_manager_type (widget_class, GTK_TYPE_BOX_LAYOUT);
}

static void
gcal_event_widget_init (GcalEventWidget *self)
{
  g_type_ensure (GCAL_TYPE_OVERFLOW_BIN);

  gtk_widget_init_template (GTK_WIDGET (self));

  g_signal_connect (self, "query-tooltip", G_CALLBACK (on_query_tooltip_cb), self);

  gtk_widget_set_cursor_from_name (GTK_WIDGET (self), "pointer");

  /* Starts with horizontal */
  self->orientation = GTK_ORIENTATION_HORIZONTAL;
  gtk_widget_add_css_class (GTK_WIDGET (self), "horizontal");

  gtk_accessible_update_state (GTK_ACCESSIBLE (self),
                               GTK_ACCESSIBLE_STATE_PRESSED, FALSE,
                               -1);

  self->clock_signal_group = g_signal_group_new (GCAL_TYPE_CLOCK);
  g_signal_group_connect_swapped (self->clock_signal_group,
                                  "minute-changed",
                                  G_CALLBACK (update_color),
                                  self);

  self->context_signal_group = g_signal_group_new (GCAL_TYPE_CONTEXT);
  g_signal_group_connect_swapped (self->context_signal_group,
                                  "notify::time-format",
                                  G_CALLBACK (gcal_event_widget_update_timestamp),
                                  self);

  self->event_signal_group = g_signal_group_new (GCAL_TYPE_EVENT);
  g_signal_group_connect_swapped (self->event_signal_group,
                                  "notify::color",
                                  G_CALLBACK (update_color),
                                  self);

  self->timeline_signal_group = g_signal_group_new (GCAL_TYPE_TIMELINE);
  g_signal_group_connect_swapped (self->timeline_signal_group,
                                  "pending-replies-changed",
                                  G_CALLBACK (update_invitation_status),
                                  self);
}

GtkWidget*
gcal_event_widget_new (GcalEvent   *event)
{
  return g_object_new (GCAL_TYPE_EVENT_WIDGET,
                       "event", event,
                       NULL);
}

/**
 * gcal_event_widget_get_date_end:
 * @self: a #GcalEventWidget
 *
 * Retrieves the visible end date of this widget. This
 * may differ from the event's end date.
 *
 * Returns: (transfer none): a #GDateTime
 */
GDateTime*
gcal_event_widget_get_date_end (GcalEventWidget *self)
{
  g_return_val_if_fail (GCAL_IS_EVENT_WIDGET (self), NULL);

  return self->dt_end ? self->dt_end : self->dt_start;
}

/**
 * gcal_event_widget_set_date_end:
 * @self: a #GcalEventWidget
 * @date_end: the end date of this widget
 *
 * Sets the visible end date of this widget. This
 * may differ from the event's end date, but cannot
 * be after it.
 *
 * The end date for this widget may differ from the event's end
 * date. For example, if the event spans more than one month and we're
 * in Month View, the end date marks the last day this event widget is
 * visible.
 */
void
gcal_event_widget_set_date_end (GcalEventWidget *self,
                                GDateTime       *date_end)
{
  g_return_if_fail (GCAL_IS_EVENT_WIDGET (self));

  if (self->dt_end != date_end &&
      (!self->dt_end || !date_end ||
       (self->dt_end && date_end && !g_date_time_equal (self->dt_end, date_end))))
    {
      /* The end date should never be after the event's end date */
      if (date_end && g_date_time_compare (date_end, gcal_event_get_date_end (self->event)) > 0)
        return;

      g_clear_pointer (&self->dt_end, g_date_time_unref);
      self->dt_end = g_date_time_ref (date_end);

      gcal_event_widget_update_style (self);
    }
}

/**
 * gcal_event_widget_get_date_start:
 * @self: a #GcalEventWidget
 *
 * Retrieves the visible start date of this widget. This
 * may differ from the event's start date.
 *
 * Returns: (transfer none): a #GDateTime
 */
GDateTime*
gcal_event_widget_get_date_start (GcalEventWidget *self)
{
  g_return_val_if_fail (GCAL_IS_EVENT_WIDGET (self), NULL);

  return self->dt_start;
}

/**
 * gcal_event_widget_set_date_start:
 * @self: a #GcalEventWidget
 * @date_start: the start date of this widget
 *
 * Sets the visible start date of this widget. This
 * may differ from the event's start date, but cannot
 * be before it.
 *
 * The start date for this widget may differ from the event's start
 * date. For example, if the event spans more than one month and we're
 * in Month View, the start date marks the first day this event widget
 * is visible.
 */
void
gcal_event_widget_set_date_start (GcalEventWidget *self,
                                  GDateTime       *date_start)
{
  g_return_if_fail (GCAL_IS_EVENT_WIDGET (self));

  if (self->dt_start != date_start &&
      (!self->dt_start || !date_start ||
       (self->dt_start && date_start && !g_date_time_equal (self->dt_start, date_start))))
    {
      /* The start date should never be before the event's start date */
      if (date_start && g_date_time_compare (date_start, gcal_event_get_date_start (self->event)) < 0)
        return;

      g_clear_pointer (&self->dt_start, g_date_time_unref);
      self->dt_start = g_date_time_ref (date_start);

      gcal_event_widget_update_style (self);
    }
}

/**
 * gcal_event_widget_set_timestamp_policy:
 * @self: a #GcalEventWidget
 * @policy: the timestamp policy
 *
 * Sets whether to show the start time, end time, or no time for the
 * event. Depending on the event's kind, it will be an hour or a day.
 */
void
gcal_event_widget_set_timestamp_policy (GcalEventWidget     *self,
                                        GcalTimestampPolicy  policy)
{
  g_return_if_fail (GCAL_IS_EVENT_WIDGET (self));
  g_return_if_fail (policy >= GCAL_TIMESTAMP_POLICY_NONE && policy <= GCAL_TIMESTAMP_POLICY_END);

  if (self->timestamp_policy != policy)
    {
      self->timestamp_policy = policy;

      gcal_event_widget_update_timestamp (self);

      g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_TIMESTAMP_POLICY]);
    }
}

/**
 * gcal_event_widget_show_preview:
 * @self: a #GcalEventWidget
 * @callback: (nullable): callback for the event preview
 * @user_data: (nullable): user data for @callback
 *
 * Shows an event preview popover for this event widget, and
 * calls @callback when the popover is either dismissed, or
 * the edit button is clicked.
 */
void
gcal_event_widget_show_preview (GcalEventWidget          *self,
                                GcalEventPreviewCallback  callback,
                                gpointer                  user_data)
{
  PreviewData *data;

  GCAL_ENTRY;

  g_clear_pointer (&self->preview_popover, gtk_widget_unparent);

  data = g_new0 (PreviewData, 1);
  data->event_widget = self;
  data->callback = callback;
  data->user_data = user_data;

  self->preview_popover = gcal_event_popover_new (self->event);
  g_object_add_weak_pointer (G_OBJECT (self->preview_popover), (gpointer *) &self->preview_popover);
  g_object_set_data_full (G_OBJECT (self->preview_popover), "preview-data", data, g_free);

  gtk_widget_set_parent (self->preview_popover, GTK_WIDGET (self));
  g_signal_connect (self->preview_popover, "closed", G_CALLBACK (on_event_popover_closed_cb), data);
  g_signal_connect (self->preview_popover, "edit", G_CALLBACK (on_event_popover_edit_cb), data);
  place_preview_in_window (self);
  gtk_popover_popup (GTK_POPOVER (self->preview_popover));
  gtk_accessible_update_state (GTK_ACCESSIBLE (self),
                               GTK_ACCESSIBLE_STATE_PRESSED, TRUE,
                               -1);

  GCAL_EXIT;
}

gchar *
gcal_event_widget_dup_tooltip_markup (GcalEventWidget *self,
                                      GcalTimeFormat   time_format)
{
  g_return_val_if_fail (GCAL_IS_EVENT_WIDGET (self), NULL);

  if (!self->event)
    return NULL;

  return event_tooltip_markup (self, self->event, time_format);
}

/**
 * gcal_event_widget_get_event:
 * @self: a #GcalEventWidget
 *
 * Retrieves the @GcalEvent this widget represents.
 *
 * Returns: (transfer none): a #GcalEvent
 */
GcalEvent*
gcal_event_widget_get_event (GcalEventWidget *self)
{
  g_return_val_if_fail (GCAL_IS_EVENT_WIDGET (self), NULL);

  return self->event;
}

/**
 * gcal_event_widget_set_event:
 * @event: (nullable)(transfer none): the event
 *
 * Sets the event of this widget to @event.
 */
void
gcal_event_widget_set_event (GcalEventWidget *self,
                             GcalEvent       *event)
{
  g_assert (GCAL_IS_EVENT_WIDGET (self));
  g_assert (event == NULL || GCAL_IS_EVENT (event));

  if (!g_set_object (&self->event, event))
    return;

  if (event)
    {
      GcalContext *context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);
      GcalManager *manager = context ? gcal_context_get_manager (context) : NULL;
      GcalTimeline *timeline = manager ? gcal_manager_get_timeline (manager) : NULL;

      gcal_event_widget_set_date_start (self, gcal_event_get_date_start (event));
      gcal_event_widget_set_date_end (self, gcal_event_get_date_end (event));

      g_signal_group_set_target (self->context_signal_group, context);
      g_signal_group_set_target (self->clock_signal_group, gcal_context_get_clock (context));
      g_signal_group_set_target (self->event_signal_group, event);
      g_signal_group_set_target (self->timeline_signal_group, timeline);

      update_color (self);
      gcal_event_widget_update_orientation_widgets (self);
      update_conference_icon (self, event);
      gtk_widget_set_has_tooltip (GTK_WIDGET (self), TRUE);
      gcal_event_widget_update_style (self);
      gcal_event_widget_update_timestamp (self);

      /* The toggle button is what assistive technology focuses, so it needs
       * the event's title as its accessible name. */
      const gchar *summary = gcal_event_get_summary (event);
      gtk_accessible_update_property (GTK_ACCESSIBLE (self),
                                      GTK_ACCESSIBLE_PROPERTY_LABEL,
                                      summary && *summary ? summary : _ ("Event"),
                                      -1);
    }
  else
    {
      gtk_accessible_update_property (GTK_ACCESSIBLE (self),
                                      GTK_ACCESSIBLE_PROPERTY_LABEL,
                                      "",
                                      -1);
      g_signal_group_set_target (self->context_signal_group, NULL);
      g_signal_group_set_target (self->clock_signal_group, NULL);
      g_signal_group_set_target (self->event_signal_group, NULL);
      g_signal_group_set_target (self->timeline_signal_group, NULL);
      update_invitation_status (self);
    }

  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_EVENT]);
}

GtkWidget*
gcal_event_widget_clone (GcalEventWidget *widget)
{
  return gcal_event_widget_new (widget->event);
}

/**
 * gcal_event_widget_equal:
 * @widget1: an #GcalEventWidget representing an event
 * @widget2: an #GcalEventWidget representing an event
 *
 * Check if two widget represent the same event.
 *
 * Returns: %TRUE if both widget represent the same event,
 *          false otherwise
 **/
gboolean
gcal_event_widget_equal (GcalEventWidget *widget1,
                         GcalEventWidget *widget2)
{
  return g_strcmp0 (gcal_event_get_uid (widget1->event), gcal_event_get_uid (widget2->event)) == 0;
}

/**
 * gcal_event_widget_compare_by_length:
 * @widget1:
 * @widget2:
 *
 * Compare two widgets by the duration of the events they represent. From shortest to longest span.
 *
 * Returns: negative value if a < b ; zero if a = b ; positive value if a > b
 **/
gint
gcal_event_widget_compare_by_length (GcalEventWidget *widget1,
                                     GcalEventWidget *widget2)
{
  time_t time_s1, time_s2;
  time_t time_e1, time_e2;

  time_e1 = time_s1 = g_date_time_to_unix (widget1->dt_start);
  time_e2 = time_s2 = g_date_time_to_unix (widget2->dt_start);

  if (widget1->dt_end != NULL)
    time_e1 = g_date_time_to_unix (widget1->dt_end);
  if (widget2->dt_end)
    time_e2 = g_date_time_to_unix (widget2->dt_end);

  return (time_e2 - time_s2) - (time_e1 - time_s1);
}

gint
gcal_event_widget_compare_by_start_date (GcalEventWidget *widget1,
                                         GcalEventWidget *widget2)
{
  return g_date_time_compare (widget1->dt_start, widget2->dt_start);
}

gint
gcal_event_widget_sort_events (GcalEventWidget *widget1,
                               GcalEventWidget *widget2)
{
  g_autoptr (GDateTime) dt_time1 = NULL;
  g_autoptr (GDateTime) dt_time2 = NULL;
  ICalTime *itt;
  gint diff;

  diff = gcal_event_is_multiday (widget2->event) - gcal_event_is_multiday (widget1->event);

  if (diff != 0)
    return diff;

  diff = gcal_event_widget_compare_by_start_date (widget1, widget2);

  if (diff != 0)
    return diff;

  diff = gcal_event_widget_compare_by_length (widget1, widget2);

  if (diff != 0)
    return diff;

  itt = e_cal_component_get_last_modified (gcal_event_get_component (widget1->event));
  if (itt)
    dt_time1 = gcal_date_time_from_icaltime (itt);
  g_clear_object (&itt);

  itt = e_cal_component_get_last_modified (gcal_event_get_component (widget2->event));
  if (itt)
    dt_time2 = gcal_date_time_from_icaltime (itt);
  g_clear_object (&itt);

  return dt_time1 && dt_time2 ? g_date_time_compare (dt_time2, dt_time1) : 0;
}
