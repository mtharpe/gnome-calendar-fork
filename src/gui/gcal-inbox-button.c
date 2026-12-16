/* gcal-inbox-button.c
 *
 * Header bar Invitation Inbox button and popover displaying unanswered
 * invitations with inline Accept / Maybe / Decline actions.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "GcalInboxButton"

#include "gcal-inbox-button.h"

#include "gcal-application.h"
#include "gcal-calendar.h"
#include "gcal-context.h"
#include "gcal-event.h"
#include "gcal-event-invitees.h"
#include "gcal-event-organizer.h"
#include "gcal-event-reply.h"
#include "gcal-manager.h"
#include "gcal-timeline.h"
#include "gcal-utils.h"
#include "gcal-window.h"

#include <glib/gi18n.h>

struct _GcalInboxButton
{
  AdwBin               parent_instance;

  GtkMenuButton       *menu_button;
  GtkLabel            *badge_label;
  GtkPopover          *popover;
  GtkButton           *refresh_button;
  GtkStack            *stack;
  GtkListBox          *invitations_listbox;

  GcalInvitationInbox *inbox;
  gulong               inbox_items_changed_id;
  gulong               inbox_count_notify_id;
};

G_DEFINE_FINAL_TYPE (GcalInboxButton, gcal_inbox_button, ADW_TYPE_BIN)

enum
{
  EVENT_SELECTED,
  NUM_SIGNALS
};

static guint signals[NUM_SIGNALS] = { 0, };

typedef struct
{
  GcalManager               *manager;
  GcalTimeline              *timeline;
  GcalEvent                 *event;
  GStrv                      my_addresses;
  GcalEventAttendeePartStat  reply;
  GWeakRef                   window;
  GCancellable              *cancellable;
  gchar                     *pending_uid;
} InboxReplyOp;

static void
inbox_reply_op_free (InboxReplyOp *op)
{
  if (!op)
    return;

  g_clear_object (&op->manager);
  g_clear_object (&op->timeline);
  g_clear_object (&op->event);
  g_clear_pointer (&op->my_addresses, g_strfreev);
  g_weak_ref_clear (&op->window);
  g_clear_object (&op->cancellable);
  g_clear_pointer (&op->pending_uid, g_free);
  g_free (op);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (InboxReplyOp, inbox_reply_op_free)

static GcalContext *
get_app_context (void)
{
  GApplication *app = g_application_get_default ();

  return GCAL_IS_APPLICATION (app) ? gcal_application_get_context (GCAL_APPLICATION (app)) : NULL;
}

static gchar *
format_event_time (GDateTime *dt)
{
  GcalContext *context = get_app_context ();
  GcalTimeFormat format = context ? gcal_context_get_time_format (context) : GCAL_TIME_FORMAT_24H;

  if (format == GCAL_TIME_FORMAT_12H)
    return g_date_time_format (dt, "%I:%M %P");
  return g_date_time_format (dt, "%R");
}

static gchar *
format_invitation_when (GcalEvent *event)
{
  g_autoptr (GDateTime) now = g_date_time_new_now_local ();
  g_autoptr (GDateTime) start = NULL;
  g_autoptr (GDateTime) end = NULL;
  g_autofree gchar *date_part = NULL;
  g_autoptr (GString) out = g_string_new (NULL);
  gboolean all_day = gcal_event_get_all_day (event);
  GDate today_date, event_date;
  gint delta_days;

  if (all_day)
    {
      start = g_date_time_ref (gcal_event_get_date_start (event));
      end = g_date_time_ref (gcal_event_get_date_end (event));
    }
  else
    {
      start = g_date_time_to_local (gcal_event_get_date_start (event));
      end = g_date_time_to_local (gcal_event_get_date_end (event));
    }

  g_date_set_dmy (&today_date,
                  g_date_time_get_day_of_month (now),
                  g_date_time_get_month (now),
                  g_date_time_get_year (now));
  g_date_set_dmy (&event_date,
                  g_date_time_get_day_of_month (start),
                  g_date_time_get_month (start),
                  g_date_time_get_year (start));
  delta_days = g_date_days_between (&today_date, &event_date);

  if (delta_days == 0)
    date_part = g_strdup (_("Today"));
  else if (delta_days == 1)
    date_part = g_strdup (_("Tomorrow"));
  else if (g_date_time_get_year (now) == g_date_time_get_year (start))
    date_part = g_date_time_format (start, "%a, %b %-d");
  else
    date_part = g_date_time_format (start, "%b %-d, %Y");

  if (all_day)
    {
      g_string_append (out, date_part);
    }
  else
    {
      g_autofree gchar *start_str = format_event_time (start);
      g_autofree gchar *end_str = format_event_time (end);

      /* Translators: %1$s is the date, %2$s is the start time, %3$s is the end time */
      g_string_printf (out, _("%1$s, %2$s – %3$s"), date_part, start_str, end_str);
    }

  if (gcal_event_has_recurrence (event) ||
      e_cal_component_is_instance (gcal_event_get_component (event)))
    {
      g_string_append (out, " · ");
      g_string_append (out, _("Repeats"));
    }

  return g_string_free (g_steal_pointer (&out), FALSE);
}

static gchar *
format_invitation_meta (GcalEvent *event)
{
  GcalEventOrganizer *organizer = gcal_event_get_organizer (event);
  GcalCalendar *calendar = gcal_event_get_calendar (event);
  const gchar *calendar_name = calendar ? gcal_calendar_get_name (calendar) : NULL;
  const gchar *organizer_name = NULL;
  g_autofree gchar *fallback_addr = NULL;

  if (organizer)
    {
      organizer_name = gcal_event_organizer_get_name (organizer);
      if (!organizer_name || !*organizer_name)
        {
          fallback_addr = gcal_address_normalize (gcal_event_organizer_get_uri (organizer));
          if (*fallback_addr)
            organizer_name = fallback_addr;
        }
    }

  if (organizer_name && *organizer_name && calendar_name && *calendar_name)
    /* Translators: %1$s is the organizer name, %2$s is the calendar name */
    return g_strdup_printf (_("From %1$s · %2$s"), organizer_name, calendar_name);

  if (organizer_name && *organizer_name)
    /* Translators: %s is the organizer name */
    return g_strdup_printf (_("From %s"), organizer_name);

  return g_strdup (calendar_name ? calendar_name : "");
}

static void
present_reply_error (InboxReplyOp *op,
                     const gchar  *heading,
                     const gchar  *body)
{
  g_autoptr (GtkWidget) window = g_weak_ref_get (&op->window);
  AdwDialog *alert;

  if (!window || gtk_widget_in_destruction (window))
    return;

  if (GCAL_IS_WINDOW (window))
    {
      gcal_window_show_toast (GTK_WINDOW (window), body);
      return;
    }

  alert = adw_alert_dialog_new (heading, body);
  adw_alert_dialog_add_response (ADW_ALERT_DIALOG (alert), "close", _("_Close"));
  adw_dialog_present (alert, window);
}

static void
on_inbox_reply_saved_cb (GObject      *source,
                         GAsyncResult *result,
                         gpointer      user_data)
{
  g_autoptr (InboxReplyOp) op = user_data;
  g_autoptr (GError) error = NULL;
  gboolean saved;

  saved = gcal_event_reply_finish (GCAL_MANAGER (source), result, &error);
  if (saved)
    {
      if (op->timeline && op->pending_uid)
        gcal_timeline_confirm_pending_reply (op->timeline, op->pending_uid);
      return;
    }

  if (op->timeline && op->pending_uid)
    gcal_timeline_remove_pending_reply (op->timeline, op->pending_uid);

  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;

  if (g_error_matches (error, GCAL_EVENT_REPLY_ERROR, GCAL_EVENT_REPLY_ERROR_PARTIALLY_SAVED))
    {
      present_reply_error (op,
                           _("Reply Partly Saved"),
                           _("Your reply was saved for some of these events, but not all. Try again to finish."));
      return;
    }

  present_reply_error (op,
                       _("Reply Not Saved"),
                       _("Your reply couldn’t be saved, so the organizer wasn’t told. Try again later."));
}

static void
dispatch_inbox_reply (InboxReplyOp   *op,
                      GcalReplyScope  scope)
{
  GcalCalendar *calendar = gcal_event_get_calendar (op->event);

  if (op->timeline && calendar)
    {
      if (scope == GCAL_REPLY_SCOPE_ALL)
        op->pending_uid = g_strdup_printf ("%s:%s",
                                           gcal_calendar_get_id (calendar),
                                           e_cal_component_get_uid (gcal_event_get_component (op->event)));
      else
        op->pending_uid = g_strdup (gcal_event_get_uid (op->event));

      gcal_timeline_set_pending_reply (op->timeline, op->pending_uid, op->reply);
    }

  gcal_event_reply_async (op->manager,
                          op->event,
                          (const gchar * const *) op->my_addresses,
                          op->reply,
                          scope,
                          op->cancellable,
                          on_inbox_reply_saved_cb,
                          op);
}

static void
on_inbox_reply_scope_chosen_cb (GcalReplyScope scope,
                                gboolean       cancelled,
                                gpointer       user_data)
{
  g_autoptr (InboxReplyOp) op = user_data;

  if (!cancelled && !g_cancellable_is_cancelled (op->cancellable))
    dispatch_inbox_reply (g_steal_pointer (&op), scope);
}

static void
start_inbox_reply (GcalInboxButton           *self,
                   GcalEvent                 *event,
                   GcalEventAttendeePartStat  reply)
{
  GcalContext *context = get_app_context ();
  GcalManager *manager = context ? gcal_context_get_manager (context) : NULL;
  GcalCalendar *calendar = gcal_event_get_calendar (event);
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  InboxReplyOp *op;

  if (!manager || !calendar)
    return;

  op = g_new0 (InboxReplyOp, 1);
  op->manager = g_object_ref (manager);
  if (gcal_manager_get_timeline (manager))
    op->timeline = g_object_ref (gcal_manager_get_timeline (manager));
  op->event = g_object_ref (event);
  op->my_addresses = gcal_calendar_dup_my_addresses (calendar);
  op->reply = reply;
  op->cancellable = g_cancellable_new ();
  g_weak_ref_init (&op->window, GTK_IS_WINDOW (root) ? root : NULL);

  if (GTK_IS_WINDOW (root))
    g_signal_connect_object (root, "destroy", G_CALLBACK (g_cancellable_cancel), op->cancellable, G_CONNECT_SWAPPED);

  if (gcal_event_has_recurrence (event) ||
      e_cal_component_is_instance (gcal_event_get_component (event)))
    {
      GtkWidget *parent = GTK_IS_WINDOW (root) ? GTK_WIDGET (root) : GTK_WIDGET (self);

      gtk_popover_popdown (self->popover);
      gcal_util_ask_reply_scope (parent, on_inbox_reply_scope_chosen_cb, op);
      return;
    }

  dispatch_inbox_reply (op, GCAL_REPLY_SCOPE_THIS);
}

static void
on_accept_clicked_cb (GtkButton *button,
                      gpointer   user_data)
{
  GcalInboxButton *self = GCAL_INBOX_BUTTON (user_data);
  GcalEvent *event = g_object_get_data (G_OBJECT (button), "inbox-event");

  if (event)
    start_inbox_reply (self, event, GCAL_EVENT_ATTENDEE_PART_ACCEPTED);
}

static void
on_maybe_clicked_cb (GtkButton *button,
                     gpointer   user_data)
{
  GcalInboxButton *self = GCAL_INBOX_BUTTON (user_data);
  GcalEvent *event = g_object_get_data (G_OBJECT (button), "inbox-event");

  if (event)
    start_inbox_reply (self, event, GCAL_EVENT_ATTENDEE_PART_TENTATIVE);
}

static void
on_decline_clicked_cb (GtkButton *button,
                       gpointer   user_data)
{
  GcalInboxButton *self = GCAL_INBOX_BUTTON (user_data);
  GcalEvent *event = g_object_get_data (G_OBJECT (button), "inbox-event");

  if (event)
    start_inbox_reply (self, event, GCAL_EVENT_ATTENDEE_PART_DECLINED);
}

static void
on_event_info_clicked_cb (GtkButton *button,
                          gpointer   user_data)
{
  GcalInboxButton *self = GCAL_INBOX_BUTTON (user_data);
  GcalEvent *event = g_object_get_data (G_OBJECT (button), "inbox-event");

  if (!event)
    return;

  gtk_popover_popdown (self->popover);
  g_signal_emit (self, signals[EVENT_SELECTED], 0, event);
}

static GtkWidget *
create_invitation_row (GcalInboxButton *self,
                       GcalEvent       *event)
{
  GtkWidget *row;
  GtkWidget *card_box;
  GtkWidget *info_button;
  GtkWidget *header_box;
  GtkWidget *color_dot;
  GtkWidget *text_box;
  GtkWidget *summary_label;
  GtkWidget *when_label;
  GtkWidget *meta_label;
  GtkWidget *actions_box;
  GtkWidget *accept_btn;
  GtkWidget *maybe_btn;
  GtkWidget *decline_btn;
  GcalCalendar *calendar = gcal_event_get_calendar (event);
  g_autoptr (GdkPaintable) dot_paintable = NULL;
  g_autofree gchar *when_text = format_invitation_when (event);
  g_autofree gchar *meta_text = format_invitation_meta (event);
  const gchar *summary = gcal_event_get_summary (event);

  row = gtk_list_box_row_new ();
  gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);
  gtk_list_box_row_set_selectable (GTK_LIST_BOX_ROW (row), FALSE);

  card_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_top (card_box, 10);
  gtk_widget_set_margin_bottom (card_box, 10);
  gtk_widget_set_margin_start (card_box, 12);
  gtk_widget_set_margin_end (card_box, 12);
  gtk_list_box_row_set_child (GTK_LIST_BOX_ROW (row), card_box);

  info_button = gtk_button_new ();
  gtk_widget_add_css_class (info_button, "flat");
  gtk_widget_add_css_class (info_button, "inbox-event-button");
  g_object_set_data_full (G_OBJECT (info_button), "inbox-event", g_object_ref (event), g_object_unref);
  g_signal_connect (info_button, "clicked", G_CALLBACK (on_event_info_clicked_cb), self);
  gtk_box_append (GTK_BOX (card_box), info_button);

  header_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_button_set_child (GTK_BUTTON (info_button), header_box);

  dot_paintable = calendar ? gcal_util_get_circle_paintable_from_color (gcal_calendar_get_color (calendar), 12) : NULL;
  color_dot = gtk_image_new_from_paintable (dot_paintable);
  gtk_widget_set_valign (color_dot, GTK_ALIGN_START);
  gtk_widget_set_margin_top (color_dot, 4);
  gtk_box_append (GTK_BOX (header_box), color_dot);

  text_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_hexpand (text_box, TRUE);
  gtk_box_append (GTK_BOX (header_box), text_box);

  summary_label = gtk_label_new (summary && *summary ? summary : _("Untitled Event"));
  gtk_label_set_xalign (GTK_LABEL (summary_label), 0.0);
  gtk_label_set_ellipsize (GTK_LABEL (summary_label), PANGO_ELLIPSIZE_END);
  gtk_widget_add_css_class (summary_label, "heading");
  gtk_box_append (GTK_BOX (text_box), summary_label);

  when_label = gtk_label_new (when_text);
  gtk_label_set_xalign (GTK_LABEL (when_label), 0.0);
  gtk_label_set_ellipsize (GTK_LABEL (when_label), PANGO_ELLIPSIZE_END);
  gtk_widget_add_css_class (when_label, "caption");
  gtk_widget_add_css_class (when_label, "dimmed");
  gtk_box_append (GTK_BOX (text_box), when_label);

  if (meta_text && *meta_text)
    {
      meta_label = gtk_label_new (meta_text);
      gtk_label_set_xalign (GTK_LABEL (meta_label), 0.0);
      gtk_label_set_ellipsize (GTK_LABEL (meta_label), PANGO_ELLIPSIZE_END);
      gtk_widget_add_css_class (meta_label, "caption");
      gtk_widget_add_css_class (meta_label, "dimmed");
      gtk_box_append (GTK_BOX (text_box), meta_label);
    }

  actions_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_set_homogeneous (GTK_BOX (actions_box), TRUE);
  gtk_widget_add_css_class (actions_box, "linked");
  gtk_widget_add_css_class (actions_box, "reply-group");
  gtk_box_append (GTK_BOX (card_box), actions_box);

  accept_btn = gtk_button_new_with_label (_("Accept"));
  g_object_set_data_full (G_OBJECT (accept_btn), "inbox-event", g_object_ref (event), g_object_unref);
  g_signal_connect (accept_btn, "clicked", G_CALLBACK (on_accept_clicked_cb), self);
  gtk_box_append (GTK_BOX (actions_box), accept_btn);

  maybe_btn = gtk_button_new_with_label (_("Maybe"));
  g_object_set_data_full (G_OBJECT (maybe_btn), "inbox-event", g_object_ref (event), g_object_unref);
  g_signal_connect (maybe_btn, "clicked", G_CALLBACK (on_maybe_clicked_cb), self);
  gtk_box_append (GTK_BOX (actions_box), maybe_btn);

  decline_btn = gtk_button_new_with_label (_("Decline"));
  g_object_set_data_full (G_OBJECT (decline_btn), "inbox-event", g_object_ref (event), g_object_unref);
  g_signal_connect (decline_btn, "clicked", G_CALLBACK (on_decline_clicked_cb), self);
  gtk_box_append (GTK_BOX (actions_box), decline_btn);

  return row;
}

static void
update_badge_and_list (GcalInboxButton *self)
{
  guint count = self->inbox ? gcal_invitation_inbox_get_pending_count (self->inbox) : 0;
  GtkWidget *child;

  if (count > 0)
    {
      g_autofree gchar *badge = count > 99 ? g_strdup ("99+") : g_strdup_printf ("%u", count);
      g_autofree gchar *tooltip = g_strdup_printf (ngettext ("%u pending invitation",
                                                             "%u pending invitations",
                                                             count),
                                                   count);

      gtk_label_set_text (self->badge_label, badge);
      gtk_widget_set_visible (GTK_WIDGET (self->badge_label), TRUE);
      gtk_widget_set_tooltip_text (GTK_WIDGET (self->menu_button), tooltip);
      gtk_stack_set_visible_child_name (self->stack, "list");
    }
  else
    {
      gtk_widget_set_visible (GTK_WIDGET (self->badge_label), FALSE);
      gtk_widget_set_tooltip_text (GTK_WIDGET (self->menu_button), _("Invitations"));
      gtk_stack_set_visible_child_name (self->stack, "empty");
    }

  while ((child = gtk_widget_get_first_child (GTK_WIDGET (self->invitations_listbox))) != NULL)
    gtk_list_box_remove (self->invitations_listbox, child);

  if (!self->inbox || count == 0)
    return;

  for (guint i = 0; i < count; i++)
    {
      g_autoptr (GcalEvent) event = g_list_model_get_item (G_LIST_MODEL (self->inbox), i);

      if (GCAL_IS_EVENT (event))
        gtk_list_box_append (self->invitations_listbox, create_invitation_row (self, event));
    }
}

static void
on_inbox_changed_cb (GcalInboxButton *self)
{
  update_badge_and_list (self);
}

static void
on_popover_visible_changed_cb (GtkWidget       *popover,
                               GParamSpec      *pspec,
                               GcalInboxButton *self)
{
  if (gtk_widget_get_visible (popover))
    {
      GcalContext *context = get_app_context ();
      GcalManager *manager = context ? gcal_context_get_manager (context) : NULL;

      if (manager)
        gcal_manager_refresh_if_stale (manager, 30);
    }
}

static void
on_refresh_button_clicked_cb (GtkButton       *button,
                              GcalInboxButton *self)
{
  GcalContext *context = get_app_context ();
  GcalManager *manager = context ? gcal_context_get_manager (context) : NULL;

  if (manager)
    gcal_manager_refresh (manager);
}

static void
disconnect_inbox (GcalInboxButton *self)
{
  if (!self->inbox)
    return;

  if (self->inbox_items_changed_id)
    {
      g_signal_handler_disconnect (self->inbox, self->inbox_items_changed_id);
      self->inbox_items_changed_id = 0;
    }
  if (self->inbox_count_notify_id)
    {
      g_signal_handler_disconnect (self->inbox, self->inbox_count_notify_id);
      self->inbox_count_notify_id = 0;
    }

  g_clear_object (&self->inbox);
}

static void
gcal_inbox_button_dispose (GObject *object)
{
  GcalInboxButton *self = GCAL_INBOX_BUTTON (object);

  disconnect_inbox (self);

  G_OBJECT_CLASS (gcal_inbox_button_parent_class)->dispose (object);
}

static void
gcal_inbox_button_class_init (GcalInboxButtonClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose = gcal_inbox_button_dispose;

  signals[EVENT_SELECTED] = g_signal_new ("event-selected",
                                          GCAL_TYPE_INBOX_BUTTON,
                                          G_SIGNAL_RUN_LAST,
                                          0,
                                          NULL, NULL,
                                          NULL,
                                          G_TYPE_NONE,
                                          1,
                                          GCAL_TYPE_EVENT);

  gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/calendar/ui/gui/gcal-inbox-button.ui");

  gtk_widget_class_bind_template_child (widget_class, GcalInboxButton, menu_button);
  gtk_widget_class_bind_template_child (widget_class, GcalInboxButton, badge_label);
  gtk_widget_class_bind_template_child (widget_class, GcalInboxButton, popover);
  gtk_widget_class_bind_template_child (widget_class, GcalInboxButton, refresh_button);
  gtk_widget_class_bind_template_child (widget_class, GcalInboxButton, stack);
  gtk_widget_class_bind_template_child (widget_class, GcalInboxButton, invitations_listbox);

  gtk_widget_class_bind_template_callback (widget_class, on_popover_visible_changed_cb);
  gtk_widget_class_bind_template_callback (widget_class, on_refresh_button_clicked_cb);
}

static void
gcal_inbox_button_init (GcalInboxButton *self)
{
  GcalContext *context = get_app_context ();
  GcalManager *manager = context ? gcal_context_get_manager (context) : NULL;

  gtk_widget_init_template (GTK_WIDGET (self));

  if (manager)
    {
      g_autoptr (GcalInvitationInbox) inbox = gcal_invitation_inbox_new (manager);
      gcal_inbox_button_set_inbox (self, inbox);
    }
  else
    {
      update_badge_and_list (self);
    }
}

GtkWidget *
gcal_inbox_button_new (void)
{
  return g_object_new (GCAL_TYPE_INBOX_BUTTON, NULL);
}

GcalInvitationInbox *
gcal_inbox_button_get_inbox (GcalInboxButton *self)
{
  g_return_val_if_fail (GCAL_IS_INBOX_BUTTON (self), NULL);

  return self->inbox;
}

void
gcal_inbox_button_set_inbox (GcalInboxButton     *self,
                             GcalInvitationInbox *inbox)
{
  g_return_if_fail (GCAL_IS_INBOX_BUTTON (self));
  g_return_if_fail (inbox == NULL || GCAL_IS_INVITATION_INBOX (inbox));

  if (self->inbox == inbox)
    return;

  disconnect_inbox (self);

  if (inbox)
    {
      self->inbox = g_object_ref (inbox);
      self->inbox_items_changed_id = g_signal_connect_swapped (self->inbox,
                                                               "items-changed",
                                                               G_CALLBACK (on_inbox_changed_cb),
                                                               self);
      self->inbox_count_notify_id = g_signal_connect_swapped (self->inbox,
                                                              "notify::pending-count",
                                                              G_CALLBACK (on_inbox_changed_cb),
                                                              self);
    }

  update_badge_and_list (self);
}
