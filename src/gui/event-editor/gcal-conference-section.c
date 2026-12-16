/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-section.h"
#include "gcal-conference-event.h"
#include <glib/gi18n.h>

struct _GcalConferenceSection
{
  GcalEventEditorSection parent_instance;
  AdwComboRow *connection_row;
  AdwActionRow *join_row;
  GtkLinkButton *join_button;
  AdwButtonRow *setup_row, *add_row, *remove_row;
  GcalConferenceManager *manager;
  GcalEvent *event;
  GcalCalendar *target;
  GListModel *connections;
  GListStore *labels;
  GPtrArray *choices;
  GcalConferenceResource *owned;
  GcalConferenceChoice *choice;
  char *account_key;
  char *join_uri;
  gboolean is_new, writable, busy, building, can_host, choosing_conference, hint_shown;
  guint64 generation;
};
G_DEFINE_FINAL_TYPE (GcalConferenceSection, gcal_conference_section, GCAL_TYPE_EVENT_EDITOR_SECTION)
enum
{
  CHANGED,
  CONFIGURE_REQUESTED,
  N_SIGNALS
};
static guint signals[N_SIGNALS];
static void rebuild_choices (GcalConferenceSection *self);
static gboolean
connection_available (GcalConferenceSection *self, GcalConferenceConnection *connection)
{
  GcalConferenceProvider *provider = self->manager ? gcal_conference_manager_get_provider (self->manager, gcal_conference_connection_get_provider (connection)) : NULL;
  return provider && (gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_CREATE);
}
static void
update_sensitivity (GcalConferenceSection *self)
{
  gboolean editable = self->writable && self->can_host;
  gboolean existing = self->owned || self->join_uri;
  gtk_widget_set_visible (GTK_WIDGET (self->add_row), editable && !existing && !self->choosing_conference);
  gtk_widget_set_sensitive (GTK_WIDGET (self->add_row), !self->busy);
  gtk_widget_set_visible (GTK_WIDGET (self->remove_row), editable && !existing && self->choosing_conference);
  gtk_widget_set_sensitive (GTK_WIDGET (self->remove_row), !self->busy);
  gtk_widget_set_visible (GTK_WIDGET (self->connection_row), editable && (existing || self->choosing_conference));
  gtk_widget_set_sensitive (GTK_WIDGET (self->connection_row), !self->busy);
  gtk_widget_set_visible (GTK_WIDGET (self->setup_row), self->writable && self->can_host);
  gtk_widget_set_sensitive (GTK_WIDGET (self->setup_row), !self->busy);
}
void
gcal_conference_section_show_message (GcalConferenceSection *self, const char *message)
{
  self->hint_shown = FALSE;
  adw_preferences_group_set_description (ADW_PREFERENCES_GROUP (self), message);
}
/* #64: New Event opens an all-day event, and an all-day event cannot have a
 * video conference. Say so as soon as a service is chosen, and again when the
 * schedule goes back to All Day, rather than only when Save refuses. */
static const char *
choice_hint (GcalConferenceSection *self)
{
  if (!self->choice || self->choice->kind != GCAL_CONFERENCE_CHOICE_CONNECTION)
    return NULL;
  if (self->event && gcal_event_get_all_day (self->event))
    return _ ("A video conference needs meeting times. Choose Time Slot and set the start and end.");
  return self->is_new ? _ ("Save this event to create the video conference and add its join link.") : NULL;
}
/* Shows the hint for the current choice. A message from elsewhere is only
 * replaced when @replace is set or when it is itself a hint. */
static void
refresh_hint (GcalConferenceSection *self, gboolean replace)
{
  const char *hint = choice_hint (self);
  if (hint || replace || self->hint_shown)
    gcal_conference_section_show_message (self, hint);
  self->hint_shown = hint != NULL;
}
static void
on_event_all_day_changed (GcalConferenceSection *self)
{
  refresh_hint (self, FALSE);
}
static void
on_selected_changed (GcalConferenceSection *self)
{
  gboolean unavailable = FALSE;
  guint selected = adw_combo_row_get_selected (self->connection_row);
  if (self->building || selected >= self->choices->len)
    return;
  GcalConferenceChoice *choice = g_ptr_array_index (self->choices, selected);
  if (choice->kind == GCAL_CONFERENCE_CHOICE_CONNECTION)
    {
      gboolean allowed = FALSE;
      for (guint i = 0; self->connections && i < g_list_model_get_n_items (self->connections); i++)
        {
          g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (self->connections, i);
          if (g_strcmp0 (gcal_conference_connection_get_uuid (connection), choice->connection_uuid) == 0)
            allowed = connection_available (self, connection);
        }
      if (!allowed)
        {
          self->building = TRUE;
          adw_combo_row_set_selected (self->connection_row, 0);
          self->building = FALSE;
          choice = g_ptr_array_index (self->choices, 0);
          gcal_conference_section_show_message (self, _ ("This service needs a configured connection. Open Settings to reconnect or check availability."));
          unavailable = TRUE;
        }
    }
  g_clear_pointer (&self->choice, gcal_conference_choice_free);
  self->choice = gcal_conference_choice_copy (choice);
  /* A new event's message follows its choice; keep the one just set. */
  refresh_hint (self, self->is_new && !unavailable);
  g_signal_emit (self, signals[CHANGED], 0);
}
static void
on_add_activated (GcalConferenceSection *self)
{
  if (self->busy || !self->writable || !self->can_host)
    return;
  self->choosing_conference = TRUE;
  g_autofree char *uuid = self->manager && self->account_key
    ? gcal_conference_store_dup_default (gcal_conference_manager_get_store (self->manager), self->account_key, NULL) : NULL;
  if (!uuid || !gcal_conference_section_select_connection (self, uuid, NULL))
    gcal_conference_section_show_message (self, _ ("Choose a service for this event. Use Manage Conference Connections to connect and assign a service to this account."));
  update_sensitivity (self);
}
static void
on_remove_activated (GcalConferenceSection *self)
{
  if (self->busy || !self->writable || !self->can_host || self->owned || self->join_uri)
    return;
  gcal_conference_section_select_connection (self, NULL, NULL);
  self->choosing_conference = FALSE;
  gcal_conference_section_show_message (self, NULL);
  update_sensitivity (self);
}
static void
on_setup_activated (GcalConferenceSection *self)
{
  g_signal_emit (self, signals[CONFIGURE_REQUESTED], 0, self->account_key ? self->account_key : "");
}
static void
factory_setup (GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
  GtkWidget *label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_wrap (GTK_LABEL (label), TRUE);
  gtk_widget_set_margin_top (label, 8);
  gtk_widget_set_margin_bottom (label, 8);
  gtk_widget_set_margin_start (label, 12);
  gtk_widget_set_margin_end (label, 12);
  gtk_list_item_set_child (item, label);
}
static void
factory_bind (GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
  GtkStringObject *string = gtk_list_item_get_item (item);
  gboolean unavailable = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (string), "conference-unavailable"));
  GtkWidget *label = gtk_list_item_get_child (item);
  gtk_label_set_text (GTK_LABEL (label), gtk_string_object_get_string (string));
  gtk_widget_set_sensitive (label, !unavailable);
  gtk_list_item_set_selectable (item, !unavailable);
  gtk_list_item_set_activatable (item, !unavailable);
}
static void
append_choice (GcalConferenceSection *self, const char *label, GcalConferenceChoiceKind kind, const char *uuid, gboolean available)
{
  GcalConferenceChoice choice = { kind, (char *) uuid, FALSE };
  g_ptr_array_add (self->choices, gcal_conference_choice_copy (&choice));
  g_autoptr (GtkStringObject) item = gtk_string_object_new (label);
  g_object_set_data (G_OBJECT (item), "conference-unavailable", GINT_TO_POINTER (!available));
  g_list_store_append (self->labels, item);
}
static const char *
provider_name (const char *id)
{
  return g_strcmp0 (id, "zoom") == 0 ? "Zoom" : g_strcmp0 (id, "meet") == 0 ? "Google Meet"
                                                                            : "Microsoft Teams";
}
static void
rebuild_choices (GcalConferenceSection *self)
{
  g_autofree char *selected = self->choice ? g_strdup (self->choice->connection_uuid) : NULL;
  GcalConferenceChoiceKind previous_kind = self->choice ? self->choice->kind : self->is_new ? GCAL_CONFERENCE_CHOICE_NONE
                                                                                            : GCAL_CONFERENCE_CHOICE_KEEP;
  guint restore = 0;
  self->building = TRUE;
  g_ptr_array_set_size (self->choices, 0);
  g_list_store_remove_all (self->labels);
  append_choice (self, self->is_new ? _ ("No Video Conference") : self->owned  ? _ ("Keep Current Conference")
                                                              : self->join_uri ? _ ("Keep Existing Link")
                                                                               : _ ("No Video Conference"),
                 self->is_new ? GCAL_CONFERENCE_CHOICE_NONE : GCAL_CONFERENCE_CHOICE_KEEP, NULL, TRUE);
  if (self->owned)
    {
      append_choice (self, _ ("Remove Video Conference"), GCAL_CONFERENCE_CHOICE_NONE, NULL, TRUE);
      if (previous_kind == GCAL_CONFERENCE_CHOICE_NONE)
        restore = 1;
    }
  for (guint i = 0; self->connections && i < g_list_model_get_n_items (self->connections); i++)
    {
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (self->connections, i);
      gboolean available = connection_available (self, connection);
      const char *email = gcal_conference_connection_get_email (connection);
      const char *name = gcal_conference_connection_get_name (connection);
      g_autofree char *label = g_strdup_printf ("%s · %s%s%s%s", provider_name (gcal_conference_connection_get_provider (connection)),
                                                name && *name ? name : gcal_conference_connection_get_subject (connection), email && *email ? " — " : "", email && *email ? email : "",
                                                available ? "" : _ (" (Unavailable)"));
      append_choice (self, label, GCAL_CONFERENCE_CHOICE_CONNECTION, gcal_conference_connection_get_uuid (connection), available);
      if (available && g_strcmp0 (selected, gcal_conference_connection_get_uuid (connection)) == 0)
        restore = self->choices->len - 1;
    }
  adw_combo_row_set_selected (self->connection_row, restore);
  self->building = FALSE;
  on_selected_changed (self);
  if (selected && restore == 0)
    gcal_conference_section_show_message (self, _ ("The selected service is not available for this calendar. Choose a service assigned to this account."));
}
static void
on_connections_changed (GListModel *model, guint position, guint removed, guint added, gpointer data)
{
  rebuild_choices (data);
}
typedef struct
{
  GWeakRef section;
  guint64 generation;
} PermissionCheck;
static void
on_identity_checked (GObject *source, GAsyncResult *result, gpointer data)
{
  PermissionCheck *check = data;
  g_autoptr (GcalConferenceSection) self = g_weak_ref_get (&check->section);
  g_autofree char *email = NULL;
  g_autoptr (GError) error = NULL;
  gboolean success = e_client_get_backend_property_finish (E_CLIENT (source), result, &email, &error);
  if (self && self->generation == check->generation)
    {
      GcalEventOrganizer *organizer = gcal_event_get_organizer (self->event);
      self->can_host = success && email && *email && organizer &&
                       e_cal_util_email_addresses_equal (email, gcal_event_organizer_get_uri (organizer)) &&
                       (!gcal_event_organizer_get_sent_by (organizer) || !*gcal_event_organizer_get_sent_by (organizer));
      update_sensitivity (self);
      if (!self->can_host)
        gcal_conference_section_show_message (self, _ ("Only the organizer can manage this conference. You can still use its join link."));
    }
  g_weak_ref_clear (&check->section);
  g_free (check);
}
void
gcal_conference_section_set_target_calendar (GcalConferenceSection *self, GcalCalendar *target)
{
  g_autofree char *previous_account = g_strdup (self->account_key);
  self->generation++;
  if (self->connections)
    g_signal_handlers_disconnect_by_func (self->connections, on_connections_changed, self);
  g_clear_object (&self->connections);
  g_clear_pointer (&self->account_key, g_free);
  g_set_object (&self->target, target);
  self->account_key = self->manager && target ? gcal_conference_manager_dup_account_key (self->manager, target, NULL) : NULL;
  if (self->account_key)
    self->connections = gcal_conference_manager_list_for_account (self->manager, self->account_key);
  if (!self->connections)
    self->connections = G_LIST_MODEL (g_list_store_new (GCAL_TYPE_CONFERENCE_CONNECTION));
  g_signal_connect_object (self->connections, "items-changed", G_CALLBACK (on_connections_changed), self, 0);
  self->can_host = self->event && !gcal_event_get_organizer (self->event);
  if (self->writable && self->event && gcal_event_get_organizer (self->event) && target)
    {
      ECalClient *client = gcal_calendar_get_client (target);
      if (client)
        {
          PermissionCheck *check = g_new0 (PermissionCheck, 1);
          g_weak_ref_init (&check->section, self);
          check->generation = self->generation;
          e_client_get_backend_property (E_CLIENT (client), E_CAL_BACKEND_PROPERTY_CAL_EMAIL_ADDRESS, NULL, on_identity_checked, check);
        }
    }
  rebuild_choices (self);
  if (self->is_new && self->choosing_conference && self->account_key && g_strcmp0 (previous_account, self->account_key))
    {
      g_autofree char *uuid = gcal_conference_store_dup_default (gcal_conference_manager_get_store (self->manager), self->account_key, NULL);
      if (uuid)
        gcal_conference_section_select_connection (self, uuid, NULL);
    }
  update_sensitivity (self);
}
void
gcal_conference_section_load_event (GcalConferenceSection *self, GcalConferenceManager *manager, GcalEvent *event, gboolean is_new, gboolean writable)
{
  g_set_object (&self->manager, manager);
  if (self->event)
    g_signal_handlers_disconnect_by_func (self->event, on_event_all_day_changed, self);
  g_set_object (&self->event, event);
  if (event)
    g_signal_connect_object (event, "notify::all-day", G_CALLBACK (on_event_all_day_changed), self, G_CONNECT_SWAPPED);
  self->is_new = is_new;
  self->writable = writable;
  self->choosing_conference = FALSE;
  g_clear_pointer (&self->owned, gcal_conference_resource_free);
  g_clear_pointer (&self->choice, gcal_conference_choice_free);
  g_clear_pointer (&self->join_uri, g_free);
  if (event && manager && !is_new)
    self->owned = gcal_conference_manager_dup_owned (manager, event);
  self->join_uri = event ? gcal_conference_event_dup_join_uri (event) : NULL;
  gtk_widget_set_visible (GTK_WIDGET (self->join_row), self->join_uri != NULL);
  gtk_link_button_set_uri (self->join_button, self->join_uri ? self->join_uri : "");
  adw_action_row_set_subtitle (self->join_row, self->join_uri ? self->join_uri : "");
  gcal_conference_section_show_message (self, NULL);
  gcal_conference_section_set_target_calendar (self, event ? gcal_event_get_calendar (event) : NULL);
}
gboolean
gcal_conference_section_select_connection (GcalConferenceSection *self, const char *uuid, GError **error)
{
  if (!uuid && !self->busy && self->writable && self->can_host)
    {
      adw_combo_row_set_selected (self->connection_row, self->owned ? 1 : 0);
      return TRUE;
    }
  if (!self->busy && self->writable && self->can_host)
    for (guint i = 0; self->connections && i < g_list_model_get_n_items (self->connections); i++)
      {
        g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (self->connections, i);
        if (g_strcmp0 (uuid, gcal_conference_connection_get_uuid (connection)) == 0 && connection_available (self, connection))
          {
            for (guint j = 0; j < self->choices->len; j++)
              {
                GcalConferenceChoice *choice = g_ptr_array_index (self->choices, j);
                if (g_strcmp0 (choice->connection_uuid, uuid) == 0)
                  {
                    self->choosing_conference = TRUE;
                    adw_combo_row_set_selected (self->connection_row, j);
                    update_sensitivity (self);
                    return TRUE;
                  }
              }
          }
      }
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, _ ("This conference connection is unavailable for the selected calendar."));
  return FALSE;
}
GcalConferenceChoice *
gcal_conference_section_dup_choice (GcalConferenceSection *self)
{
  return self->choice ? gcal_conference_choice_copy (self->choice) : gcal_conference_choice_copy (&(GcalConferenceChoice) { GCAL_CONFERENCE_CHOICE_KEEP, NULL, FALSE });
}
void
gcal_conference_section_set_busy (GcalConferenceSection *self, gboolean busy)
{
  self->busy = busy;
  update_sensitivity (self);
}
GListModel *
gcal_conference_section_get_connections (GcalConferenceSection *self)
{
  return self->connections;
}
gboolean
gcal_conference_section_needs_external_confirmation (GcalConferenceSection *self)
{
  return self->join_uri && !self->owned && self->choice && self->choice->kind == GCAL_CONFERENCE_CHOICE_CONNECTION;
}
gboolean
gcal_conference_section_validate (GcalConferenceSection *self, GError **error)
{
  if (self->owned && self->choice && self->choice->kind == GCAL_CONFERENCE_CHOICE_KEEP)
    {
      gboolean assigned = FALSE;
      for (guint i = 0; self->connections && i < g_list_model_get_n_items (self->connections); i++)
        {
          g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (self->connections, i);
          if (g_strcmp0 (gcal_conference_connection_get_uuid (connection), self->owned->connection_uuid) == 0)
            assigned = TRUE;
        }
      if (!assigned)
        {
          g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE,
                               _ ("Remove the current conference or keep its original calendar. This host is not assigned to the selected account."));
          return FALSE;
        }
    }
  if (!self->choice || self->choice->kind != GCAL_CONFERENCE_CHOICE_CONNECTION)
    return TRUE;
  if (!self->writable || !self->can_host)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, _ ("Only the organizer can manage this conference."));
      return FALSE;
    }
  if (gcal_event_get_all_day (self->event))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, _ ("Choose meeting start and end times before adding a video conference."));
      return FALSE;
    }
  return TRUE;
}
static void
event_set (GcalEventEditorSection *section, GcalEvent *event)
{ /* Dialog explicitly supplies manager/new-event state on load. */
}
static void
dispose (GObject *object)
{
  GcalConferenceSection *self = GCAL_CONFERENCE_SECTION (object);
  self->generation++;
  if (self->connections)
    g_signal_handlers_disconnect_by_func (self->connections, on_connections_changed, self);
  g_clear_object (&self->connections);
  g_clear_object (&self->manager);
  if (self->event)
    g_signal_handlers_disconnect_by_func (self->event, on_event_all_day_changed, self);
  g_clear_object (&self->event);
  g_clear_object (&self->target);
  g_clear_object (&self->labels);
  gtk_widget_dispose_template (GTK_WIDGET (self), GCAL_TYPE_CONFERENCE_SECTION);
  G_OBJECT_CLASS (gcal_conference_section_parent_class)->dispose (object);
}
static void
finalize (GObject *object)
{
  GcalConferenceSection *self = GCAL_CONFERENCE_SECTION (object);
  g_ptr_array_unref (self->choices);
  g_free (self->account_key);
  g_free (self->join_uri);
  g_clear_pointer (&self->owned, gcal_conference_resource_free);
  g_clear_pointer (&self->choice, gcal_conference_choice_free);
  G_OBJECT_CLASS (gcal_conference_section_parent_class)->finalize (object);
}
static void
gcal_conference_section_class_init (GcalConferenceSectionClass *klass)
{
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  G_OBJECT_CLASS (klass)->dispose = dispose;
  G_OBJECT_CLASS (klass)->finalize = finalize;
  GCAL_EVENT_EDITOR_SECTION_CLASS (klass)->event_set_cb = event_set;
  gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/calendar/ui/event-editor/gcal-conference-section.ui");
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSection, connection_row);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSection, join_row);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSection, join_button);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSection, setup_row);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSection, add_row);
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceSection, remove_row);
  gtk_widget_class_bind_template_callback (widget_class, on_selected_changed);
  gtk_widget_class_bind_template_callback (widget_class, on_setup_activated);
  gtk_widget_class_bind_template_callback (widget_class, on_add_activated);
  gtk_widget_class_bind_template_callback (widget_class, on_remove_activated);
  signals[CHANGED] = g_signal_new ("changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  signals[CONFIGURE_REQUESTED] = g_signal_new ("configure-requested", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}
static void
gcal_conference_section_init (GcalConferenceSection *self)
{
  self->choices = g_ptr_array_new_with_free_func ((GDestroyNotify) gcal_conference_choice_free);
  gtk_widget_init_template (GTK_WIDGET (self));
  self->labels = g_list_store_new (GTK_TYPE_STRING_OBJECT);
  GtkExpression *expression = gtk_property_expression_new (GTK_TYPE_STRING_OBJECT, NULL, "string");
  adw_combo_row_set_expression (self->connection_row, expression);
  gtk_expression_unref (expression);
  adw_combo_row_set_model (self->connection_row, G_LIST_MODEL (self->labels));
  GtkListItemFactory *factory = gtk_signal_list_item_factory_new ();
  g_signal_connect (factory, "setup", G_CALLBACK (factory_setup), self);
  g_signal_connect (factory, "bind", G_CALLBACK (factory_bind), self);
  adw_combo_row_set_list_factory (self->connection_row, factory);
  g_object_unref (factory);
}
