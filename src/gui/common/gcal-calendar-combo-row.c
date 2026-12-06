/* gcal-calendar-combo-row.c
 *
 * Copyright (C) 2024 Titouan Real <titouan.real@gmail.com>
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

#define G_LOG_DOMAIN "GcalCalendarComboRow"

#include "gcal-calendar-combo-row.h"
#include "gcal-utils.h"

#include <locale.h>
#include <langinfo.h>
#include <stdlib.h>
#include <glib/gi18n.h>

struct _GcalCalendarComboRow
{
  AdwComboRow         parent;
  GcalCalendarAccountNameFunc account_name_func;
  gpointer account_name_data;
  GDestroyNotify account_name_destroy;
};

G_DEFINE_TYPE (GcalCalendarComboRow, gcal_calendar_combo_row, ADW_TYPE_COMBO_ROW);

enum
{
  PROP_0,
  PROP_CALENDAR,
  N_PROPS
};

static GParamSpec* properties[N_PROPS] = { NULL, };


/*
 * Callbacks
 */

static void
on_calendar_selected_cb (AdwComboRow *row,
                         GParamSpec  *pspec,
                         GtkListItem *item)
{
  GtkWidget *checkmark = GTK_WIDGET (g_object_get_data (G_OBJECT (item), "checkmark"));

  if (adw_combo_row_get_selected_item (row) == gtk_list_item_get_item (item))
    gtk_widget_set_opacity (checkmark, 1);
  else
    gtk_widget_set_opacity (checkmark, 0);
}

static void
calendar_item_setup_cb (GtkSignalListItemFactory *factory,
                        GtkListItem              *item)
{
  GtkWidget *box, *checkmark;

  box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);

  checkmark = g_object_new (GTK_TYPE_IMAGE,
                            "accessible-role", GTK_ACCESSIBLE_ROLE_PRESENTATION,
                            "icon-name", "object-select-symbolic",
                            NULL);
  gtk_box_append (GTK_BOX (box), checkmark);

  g_object_set_data (G_OBJECT (item), "box", box);
  g_object_set_data (G_OBJECT (item), "checkmark", checkmark);

  gtk_list_item_set_child (item, box);
}

static gboolean
calendar_color_to_paintable (GBinding *binding, const GValue *from, GValue *to, gpointer data)
{
  g_value_take_object (to, gcal_util_get_circle_paintable_from_color (g_value_get_boxed (from), 16));
  return TRUE;
}
static GtkWidget *
calendar_item_content_new (GcalCalendarComboRow *self, GcalCalendar *calendar)
{
  /* A list-item factory needs embeddable content, not a PreferencesRow, which
   * is only valid directly inside GtkListBox. */
  GtkWidget *content = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  GtkWidget *color = gtk_image_new ();
  GtkWidget *name = gtk_label_new (NULL);
  GtkWidget *labels = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  GtkWidget *hidden = gtk_image_new_from_icon_name ("eye-not-looking-symbolic");
  gtk_widget_add_css_class (color, "calendar-color-image");
  gtk_label_set_xalign (GTK_LABEL (name), 0);
  gtk_label_set_ellipsize (GTK_LABEL (name), PANGO_ELLIPSIZE_END);
  gtk_widget_set_hexpand (name, TRUE);
  gtk_widget_set_tooltip_text (hidden, _ ("This calendar is hidden"));
  gtk_box_append (GTK_BOX (content), color);
  gtk_box_append (GTK_BOX (labels), name);
  if (self->account_name_func)
    {
      g_autofree char *account = self->account_name_func (calendar, self->account_name_data);
      if (account && *account && g_strcmp0 (account, gcal_calendar_get_name (calendar)))
        {
          GtkWidget *subtitle = gtk_label_new (account);
          gtk_label_set_xalign (GTK_LABEL (subtitle), 0);
          gtk_label_set_wrap (GTK_LABEL (subtitle), TRUE);
          gtk_label_set_wrap_mode (GTK_LABEL (subtitle), PANGO_WRAP_WORD_CHAR);
          gtk_label_set_max_width_chars (GTK_LABEL (subtitle), 36);
          gtk_widget_add_css_class (subtitle, "dim-label");
          gtk_widget_add_css_class (subtitle, "caption");
          gtk_box_append (GTK_BOX (labels), subtitle);
        }
    }
  gtk_widget_set_hexpand (labels, TRUE);
  gtk_box_append (GTK_BOX (content), labels);
  gtk_box_append (GTK_BOX (content), hidden);
  g_object_bind_property_full (calendar, "color", color, "paintable", G_BINDING_SYNC_CREATE, calendar_color_to_paintable, NULL, NULL, NULL);
  g_object_bind_property (calendar, "name", name, "label", G_BINDING_SYNC_CREATE);
  g_object_bind_property (calendar, "visible", hidden, "visible", G_BINDING_SYNC_CREATE | G_BINDING_INVERT_BOOLEAN);
  g_object_set_data_full (G_OBJECT (content), "calendar", g_object_ref (calendar), g_object_unref);
  return content;
}
static void
calendar_item_bind_cb (GtkSignalListItemFactory *factory,
                       GtkListItem              *item,
                       GcalCalendarComboRow     *self)
{
  AdwComboRow *row = ADW_COMBO_ROW (self);
  GtkWidget *box, *calendar_row, *checkmark;
  GcalCalendar *data;
  GtkWidget *popup;

  data = gtk_list_item_get_item (item);

  box = GTK_WIDGET (g_object_get_data (G_OBJECT (item), "box"));
  checkmark = GTK_WIDGET (g_object_get_data (G_OBJECT (item), "checkmark"));

  calendar_row = calendar_item_content_new (self, data);
  g_object_set_data (G_OBJECT (item), "calendar-content", calendar_row);

  gtk_box_insert_child_after (GTK_BOX (box), calendar_row, NULL);

  popup = gtk_widget_get_ancestor (box, GTK_TYPE_POPOVER);
  if (popup && gtk_widget_is_ancestor (popup, GTK_WIDGET (row)))
    {
      gtk_box_set_spacing (GTK_BOX (box), 0);
      gtk_widget_set_visible (checkmark, TRUE);
      g_signal_connect (row, "notify::selected-item", G_CALLBACK (on_calendar_selected_cb), item);
      on_calendar_selected_cb (row, NULL, item);
    }
  else
    {
      gtk_box_set_spacing (GTK_BOX (box), 6);
      gtk_widget_set_visible (checkmark, FALSE);
    }

}

static void
calendar_item_unbind_cb (GtkSignalListItemFactory *factory,
                         GtkListItem              *item,
                         GcalCalendarComboRow     *self)
{
  AdwComboRow *row = ADW_COMBO_ROW (self);

  g_signal_handlers_disconnect_by_func (row, on_calendar_selected_cb, item);
  GtkWidget *content = g_object_get_data (G_OBJECT (item), "calendar-content");
  GtkWidget *box = g_object_get_data (G_OBJECT (item), "box");
  if (content && box)
    gtk_box_remove (GTK_BOX (box), content);
  g_object_set_data (G_OBJECT (item), "calendar-content", NULL);
}


/*
 * GObject overrides
 */

static void
gcal_calendar_combo_row_get_property (GObject    *object,
                                      guint       prop_id,
                                      GValue     *value,
                                      GParamSpec *pspec)
{
  GcalCalendarComboRow *self = GCAL_CALENDAR_COMBO_ROW (object);

  switch (prop_id)
    {
    case PROP_CALENDAR:
      g_value_set_object (value, GCAL_CALENDAR (adw_combo_row_get_selected_item (ADW_COMBO_ROW (self))));
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
gcal_calendar_combo_row_set_property (GObject      *object,
                                      guint         prop_id,
                                      const GValue *value,
                                      GParamSpec   *pspec)
{
  GcalCalendarComboRow *self = GCAL_CALENDAR_COMBO_ROW (object);

  switch (prop_id)
    {
    case PROP_CALENDAR:
      gcal_calendar_combo_row_set_calendar (self, g_value_get_object (value));
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
gcal_calendar_combo_row_dispose (GObject *object)
{
  GcalCalendarComboRow *self = GCAL_CALENDAR_COMBO_ROW (object);
  if (self->account_name_destroy)
    self->account_name_destroy (self->account_name_data);
  self->account_name_destroy = NULL;
  self->account_name_func = NULL;
  self->account_name_data = NULL;
  G_OBJECT_CLASS (gcal_calendar_combo_row_parent_class)->dispose (object);
}

static void
gcal_calendar_combo_row_class_init (GcalCalendarComboRowClass *klass)
{
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = gcal_calendar_combo_row_get_property;
  object_class->set_property = gcal_calendar_combo_row_set_property;
  object_class->dispose = gcal_calendar_combo_row_dispose;

  /**
   * GcalCalendarComboRow::calendar:
   *
   * The selected calendar of the combo row.
   */
  properties[PROP_CALENDAR] = g_param_spec_object ("calendar",
                                                   "Calendar of the combo row",
                                                   "The selected calendar from the combo row",
                                                   GCAL_TYPE_CALENDAR,
                                                   G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, N_PROPS, properties);

  gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/calendar/ui/common/gcal-calendar-combo-row.ui");

  gtk_widget_class_bind_template_callback (widget_class, calendar_item_setup_cb);
  gtk_widget_class_bind_template_callback (widget_class, calendar_item_bind_cb);
  gtk_widget_class_bind_template_callback (widget_class, calendar_item_unbind_cb);
}

static void
on_selected_item_changed (GcalCalendarComboRow *self)
{
  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_CALENDAR]);
}

static void
gcal_calendar_combo_row_init (GcalCalendarComboRow *self)
{
  gtk_widget_init_template (GTK_WIDGET (self));
  g_signal_connect (self, "notify::selected-item", G_CALLBACK (on_selected_item_changed), NULL);
}

/**
 * gcal_calendar_combo_row_new:
 *
 * Creates a new `CalendarComboRow`.
 *
 * Returns: the newly created `CalendarComboRow`
 */
GtkWidget*
gcal_calendar_combo_row_new (void)
{
  return g_object_new (GCAL_TYPE_CALENDAR_COMBO_ROW, NULL);
}

/* Set before assigning the calendar model so each bound item gets its account. */
void
gcal_calendar_combo_row_set_account_name_func (GcalCalendarComboRow *self,
                                              GcalCalendarAccountNameFunc func,
                                              gpointer data,
                                              GDestroyNotify destroy)
{
  g_return_if_fail (GCAL_IS_CALENDAR_COMBO_ROW (self));
  if (self->account_name_destroy)
    self->account_name_destroy (self->account_name_data);
  self->account_name_func = func;
  self->account_name_data = data;
  self->account_name_destroy = destroy;
}

/**
 * gcal_calendar_combo_row_set_calendar:
 * @self: a #GcalCalendarComboRow
 * @calendar: a valid #GcalCalendar
 *
 * Sets the selected calendar.
 */
void
gcal_calendar_combo_row_set_calendar (GcalCalendarComboRow *self,
                                      GcalCalendar         *calendar)
{
  GListModel *model;

  g_return_if_fail (GCAL_IS_CALENDAR_COMBO_ROW (self));

  model = adw_combo_row_get_model (ADW_COMBO_ROW (self));

  if (model == NULL)
    return;

  for (guint i = 0; i < g_list_model_get_n_items (model); i++)
    {
      g_autoptr (GcalCalendar) aux = g_list_model_get_item (model, i);
      if (aux == calendar)
        {
          adw_combo_row_set_selected (ADW_COMBO_ROW (self), i);
          break;
        }
    }

}

/**
 * gcal_calendar_combo_row_get_calendar:
 * @self: a #GcalCalendarComboRow
 *
 * Gets the selected calendar.
 *
 * Returns: (nullable) (transfer none): The selected calendar
 */
GcalCalendar*
gcal_calendar_combo_row_get_calendar (GcalCalendarComboRow *self)
{
  g_return_val_if_fail (GCAL_IS_CALENDAR_COMBO_ROW (self), NULL);

  return adw_combo_row_get_selected_item (ADW_COMBO_ROW (self));
}
