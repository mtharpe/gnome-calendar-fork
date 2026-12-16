/* gcal-attendees-section.c
 *
 * Copyright (C) 2025 Alen Galinec <mind.on.warp@gmail.com>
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
 */

#include "gcal-attendees-section.h"

#include <adwaita.h>
#include <gtk/gtk.h>
#include <libintl.h>

#include "gcal-attendee-summary-row.h"
#include "gcal-event-attendee.h"
#include "gcal-event-organizer.h"
#include "gcal-event.h"
#include "gcal-organizer-row.h"
#include "glib-object.h"
#include <glib/gi18n.h>

struct _GcalAttendeesSection
{
  GcalEventEditorSection  parent_instance;

  GcalEventOrganizer  *organizer;

  AdwActionRow        *summary_row;

  GListModel          *attendees;
  AdwEntryRow         *email_entry;
  GtkWidget           *organizer_row;
  GPtrArray           *emails;
  GPtrArray           *participant_rows;
  gboolean            dirty;
};

G_DEFINE_FINAL_TYPE (GcalAttendeesSection, gcal_attendees_section, GCAL_TYPE_EVENT_EDITOR_SECTION)

enum
{
  PROP_0,
  PROP_ATTENDEES,
  PROP_ORGANIZER,
  N_PROPS
};

static GParamSpec *properties[N_PROPS] = { NULL, };

static void rebuild_participants (GcalAttendeesSection *self);

static void
remove_participant (GtkButton *button, GcalAttendeesSection *self)
{
  const char *email = g_object_get_data (G_OBJECT (button), "participant-email");
  for (guint i = 0; i < self->emails->len; i++)
    if (g_str_equal (email, g_ptr_array_index (self->emails, i)))
      {
        g_ptr_array_remove_index (self->emails, i);
        self->dirty = TRUE;
        rebuild_participants (self);
        break;
      }
}

static void
rebuild_participants (GcalAttendeesSection *self)
{
  for (guint i = 0; i < self->participant_rows->len; i++)
    adw_preferences_group_remove (ADW_PREFERENCES_GROUP (self), g_ptr_array_index (self->participant_rows, i));
  g_ptr_array_set_size (self->participant_rows, 0);
  for (guint i = 0; i < self->emails->len; i++)
    {
      const char *email = g_ptr_array_index (self->emails, i);
      GtkWidget *row = adw_action_row_new ();
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), email);
      GtkWidget *remove = gtk_button_new_from_icon_name ("list-remove-symbolic");
      gtk_widget_add_css_class (remove, "flat");
      gtk_widget_set_valign (remove, GTK_ALIGN_CENTER);
      gtk_widget_set_tooltip_text (remove, _("Remove Participant"));
      g_object_set_data_full (G_OBJECT (remove), "participant-email", g_strdup (email), g_free);
      g_signal_connect_object (remove, "clicked", G_CALLBACK (remove_participant), self, 0);
      adw_action_row_add_suffix (ADW_ACTION_ROW (row), remove);
      adw_preferences_group_add (ADW_PREFERENCES_GROUP (self), row);
      g_ptr_array_add (self->participant_rows, g_object_ref (row));
    }
  for (guint i = 0; self->attendees && i < g_list_model_get_n_items (self->attendees); i++)
    {
      g_autoptr (GcalEventAttendee) attendee = g_list_model_get_item (self->attendees, i);
      if (gcal_event_attendee_get_attendee_type (attendee) != GCAL_EVENT_ATTENDEE_TYPE_GROUP)
        continue;
      GtkWidget *row = adw_action_row_new ();
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), gcal_event_attendee_get_uri (attendee));
      adw_action_row_set_subtitle (ADW_ACTION_ROW (row), _("Group participant"));
      adw_preferences_group_add (ADW_PREFERENCES_GROUP (self), row);
      g_ptr_array_add (self->participant_rows, g_object_ref (row));
    }
}

gboolean
gcal_attendees_section_add_email (GcalAttendeesSection *self, const char *email, GError **error)
{
  GcalEvent *event = gcal_event_editor_section_get_event (GCAL_EVENT_EDITOR_SECTION (self));
  if (!event || !gtk_widget_is_sensitive (GTK_WIDGET (self)))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, _("This event cannot be edited"));
      return FALSE;
    }
  g_autofree char *address = g_strdup (email ? e_cal_util_strip_mailto (email) : "");
  g_strstrip (address);
  g_autofree const char **proposed = g_new0 (const char *, self->emails->len + 2);
  for (guint i = 0; i < self->emails->len; i++)
    proposed[i] = g_ptr_array_index (self->emails, i);
  proposed[self->emails->len] = address;
  g_autoptr (GcalEvent) draft = gcal_event_new_from_event (event);
  GcalEventOrganizer *organizer = gcal_event_get_organizer (event);
  const char *owner = organizer ? gcal_event_organizer_get_uri (organizer) : "calendar@example.invalid";
  if (!gcal_event_set_invitees (draft, proposed, owner, error))
    return FALSE;
  g_ptr_array_add (self->emails, g_steal_pointer (&address));
  self->dirty = TRUE;
  rebuild_participants (self);
  return TRUE;
}

static void
on_participant_add (GcalAttendeesSection *self)
{
  g_autoptr (GError) error = NULL;
  if (gcal_attendees_section_add_email (self, gtk_editable_get_text (GTK_EDITABLE (self->email_entry)), &error))
    {
      gtk_editable_set_text (GTK_EDITABLE (self->email_entry), "");
      gtk_widget_remove_css_class (GTK_WIDGET (self->email_entry), "error");
      adw_preferences_group_set_description (ADW_PREFERENCES_GROUP (self), _("Invitations are sent when you save the event."));
    }
  else
    {
      gtk_widget_add_css_class (GTK_WIDGET (self->email_entry), "error");
      adw_preferences_group_set_description (ADW_PREFERENCES_GROUP (self), error->message);
    }
}

gboolean
gcal_attendees_section_has_changes (GcalAttendeesSection *self)
{
  return self->dirty || *gtk_editable_get_text (GTK_EDITABLE (self->email_entry));
}

gboolean
gcal_attendees_section_apply (GcalAttendeesSection *self, const char *organizer_email, GError **error)
{
  const char *pending = gtk_editable_get_text (GTK_EDITABLE (self->email_entry));
  if (*pending)
    {
      if (!gcal_attendees_section_add_email (self, pending, error))
        return FALSE;
      gtk_editable_set_text (GTK_EDITABLE (self->email_entry), "");
    }
  g_autofree const char **emails = g_new0 (const char *, self->emails->len + 1);
  for (guint i = 0; i < self->emails->len; i++)
    emails[i] = g_ptr_array_index (self->emails, i);
  GcalEvent *event = gcal_event_editor_section_get_event (GCAL_EVENT_EDITOR_SECTION (self));
  if (!gcal_event_set_invitees (event, emails, organizer_email, error))
    return FALSE;
  self->organizer = gcal_event_get_organizer (event);
  gtk_widget_set_visible (self->organizer_row, self->organizer != NULL);
  self->attendees = gcal_event_get_attendees (event);
  self->dirty = FALSE;
  gtk_editable_set_text (GTK_EDITABLE (self->email_entry), "");
  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_ATTENDEES]);
  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_ORGANIZER]);
  return TRUE;
}


/*
 * GcalEventEditorSection overrides
 */

static void
gcal_attendees_section_event_set_cb (GcalEventEditorSection *section,
                                     GcalEvent              *event)
{
  GcalAttendeesSection *self = GCAL_ATTENDEES_SECTION (section);

  g_ptr_array_set_size (self->emails, 0);
  self->dirty = FALSE;
  gtk_editable_set_text (GTK_EDITABLE (self->email_entry), "");
  gtk_widget_remove_css_class (GTK_WIDGET (self->email_entry), "error");
  adw_preferences_group_set_description (ADW_PREFERENCES_GROUP (self), _("Invitations are sent when you save the event."));

  if (event)
    {
      self->organizer = gcal_event_get_organizer (event);
      self->attendees = gcal_event_get_attendees (event);
      for (guint i = 0; self->attendees && i < g_list_model_get_n_items (self->attendees); i++)
        {
          g_autoptr (GcalEventAttendee) attendee = g_list_model_get_item (self->attendees, i);
          const char *uri = gcal_event_attendee_get_uri (attendee);
          GcalEventAttendeeType type = gcal_event_attendee_get_attendee_type (attendee);
          if (type != GCAL_EVENT_ATTENDEE_TYPE_GROUP && type != GCAL_EVENT_ATTENDEE_TYPE_RESOURCE && type != GCAL_EVENT_ATTENDEE_TYPE_ROOM && uri && g_ascii_strncasecmp (uri, "mailto:", 7) == 0)
            g_ptr_array_add (self->emails, g_strdup (uri + 7));
        }
    }
  else
    {
      self->organizer = NULL;
      self->attendees = NULL;
    }

  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_ATTENDEES]);
  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_ORGANIZER]);
  gtk_widget_set_visible (self->organizer_row, self->organizer != NULL);
  rebuild_participants (self);
}


/*
 * GObject overrides
 */

static void
gcal_attendees_section_get_property (GObject *object,
                                     guint property_id,
                                     GValue *value,
                                     GParamSpec *pspec)
{
  GcalAttendeesSection *self = GCAL_ATTENDEES_SECTION (object);

  switch (property_id)
    {
    case PROP_ATTENDEES:
      g_value_set_object (value, self->attendees);
      break;

    case PROP_ORGANIZER:
      g_value_set_object (value, self->organizer);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
    }
}

static void
gcal_attendees_section_set_property (GObject *object,
                                     guint property_id,
                                     const GValue *value,
                                     GParamSpec *pspec)
{
  GcalAttendeesSection *self = GCAL_ATTENDEES_SECTION (object);

  switch (property_id)
    {
    case PROP_ORGANIZER:
      self->organizer = g_value_get_object (value);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
    }
}

static void
gcal_attendees_section_finalize (GObject *object)
{
  GcalAttendeesSection *self = (GcalAttendeesSection *) object;

  self->attendees = NULL; /* not owned */
  g_ptr_array_unref (self->emails);
  g_ptr_array_unref (self->participant_rows);

  G_OBJECT_CLASS (gcal_attendees_section_parent_class)->finalize (object);
}

static void
gcal_attendees_section_init (GcalAttendeesSection *instance)
{
  instance->emails = g_ptr_array_new_with_free_func (g_free);
  instance->participant_rows = g_ptr_array_new_with_free_func (g_object_unref);
  gtk_widget_init_template (GTK_WIDGET (instance));
}

static void
gcal_attendees_section_class_init (GcalAttendeesSectionClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  GcalEventEditorSectionClass *section_class = GCAL_EVENT_EDITOR_SECTION_CLASS (klass);

  g_type_ensure (GCAL_TYPE_ORGANIZER_ROW);
  g_type_ensure (GCAL_TYPE_ATTENDEE_SUMMARY_ROW);

  object_class->finalize = gcal_attendees_section_finalize;
  object_class->get_property = gcal_attendees_section_get_property;
  object_class->set_property = gcal_attendees_section_set_property;

  section_class->event_set_cb = gcal_attendees_section_event_set_cb;

  /**
   * GcalAttendeesSection:attendees:
   *
   * ListStore of #GcalEventAttendee.
   * Passed to the summary rows #GcalAttendeeSummaryRow.
   */
  properties[PROP_ATTENDEES] =
    g_param_spec_object ("attendees", NULL, NULL,
                         G_TYPE_LIST_MODEL,
                         G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

  /**
   * GcalAttendeesSection:organizer:
   *
   * Organizer of the event.
   * #GcalOrganizerRow binds to this property.
   */
  properties[PROP_ORGANIZER] =
    g_param_spec_object ("organizer", NULL, NULL,
                         GCAL_TYPE_EVENT_ORGANIZER,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, N_PROPS, properties);

  gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/calendar/ui/event-editor/gcal-attendees-section.ui");

  gtk_widget_class_bind_template_child (widget_class, GcalAttendeesSection, summary_row);
  gtk_widget_class_bind_template_child (widget_class, GcalAttendeesSection, email_entry);
  gtk_widget_class_bind_template_child (widget_class, GcalAttendeesSection, organizer_row);
  gtk_widget_class_bind_template_callback (widget_class, on_participant_add);
}
