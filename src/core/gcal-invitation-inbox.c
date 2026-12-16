/* gcal-invitation-inbox.c
 *
 * Maintains a chronologically sorted, deduplicated list of upcoming unanswered
 * calendar invitations across visible reply-capable calendars.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "GcalInvitationInbox"

#include "gcal-invitation-inbox.h"

#include "gcal-application.h"
#include "gcal-calendar.h"
#include "gcal-clock.h"
#include "gcal-context.h"
#include "gcal-date-time-utils.h"
#include "gcal-event.h"
#include "gcal-event-invitees.h"
#include "gcal-event-reply.h"
#include "gcal-range.h"
#include "gcal-timeline-subscriber.h"

#include <libecal/libecal.h>

/* Forward-looking horizon for unanswered invitations, independent of the
 * currently displayed calendar month/week. */
#define INBOX_HORIZON_DAYS 365

struct _GcalInvitationInbox
{
  GObject         parent_instance;

  GcalManager    *manager;
  GcalTimeline   *inbox_timeline;
  GcalTimeline   *pending_source;
  GListModel     *source_model;
  GListStore     *items;

  GDateTime      *fixed_now;
  GcalRange      *range;
  GHashTable     *my_addresses; /* GcalCalendar* -> GStrv */
  GHashTable     *watched_calendars; /* GcalCalendar* -> gulong (notify::visible) */

  gulong          source_items_changed_id;
  gulong          pending_replies_changed_id;
  guint           pending_count;
};

static void g_list_model_iface_init             (GListModelInterface             *iface);
static void gcal_timeline_subscriber_iface_init (GcalTimelineSubscriberInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE (GcalInvitationInbox, gcal_invitation_inbox, G_TYPE_OBJECT,
                               G_IMPLEMENT_INTERFACE (G_TYPE_LIST_MODEL, g_list_model_iface_init)
                               G_IMPLEMENT_INTERFACE (GCAL_TYPE_TIMELINE_SUBSCRIBER, gcal_timeline_subscriber_iface_init))

enum
{
  PROP_0,
  PROP_PENDING_COUNT,
  N_PROPS
};

static GParamSpec *properties[N_PROPS] = { NULL, };

static GcalRange *
build_inbox_range (GDateTime *reference_now)
{
  g_autoptr (GDateTime) now = reference_now ? g_date_time_ref (reference_now) : g_date_time_new_now_local ();
  g_autoptr (GDateTime) start = NULL;
  g_autoptr (GDateTime) end = NULL;

  start = g_date_time_new (g_date_time_get_timezone (now),
                           g_date_time_get_year (now),
                           g_date_time_get_month (now),
                           g_date_time_get_day_of_month (now),
                           0, 0, 0);
  end = g_date_time_add_days (start, INBOX_HORIZON_DAYS);

  return gcal_range_new (start, end, GCAL_RANGE_DEFAULT);
}

static const gchar * const *
peek_addresses (GcalInvitationInbox *self,
                GcalCalendar        *calendar)
{
  gchar **addresses;

  if (!calendar)
    return NULL;

  addresses = g_hash_table_lookup (self->my_addresses, calendar);
  if (!addresses)
    {
      addresses = gcal_calendar_dup_my_addresses (calendar);
      g_hash_table_insert (self->my_addresses, calendar, addresses);
    }

  return (const gchar * const *) addresses;
}

static gint
compare_events_chronological (gconstpointer a,
                              gconstpointer b)
{
  GcalEvent *event_a = *(GcalEvent * const *) a;
  GcalEvent *event_b = *(GcalEvent * const *) b;
  gint diff;

  diff = g_date_time_compare (gcal_event_get_date_start (event_a),
                              gcal_event_get_date_start (event_b));
  if (diff != 0)
    return diff;

  return g_strcmp0 (gcal_event_get_uid (event_a), gcal_event_get_uid (event_b));
}

static void
rebuild_items (GcalInvitationInbox *self)
{
  g_autoptr (GPtrArray) candidates = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr (GPtrArray) deduped = g_ptr_array_new ();
  g_autoptr (GHashTable) seen_series = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GDateTime) range_start = NULL;
  guint old_count;
  guint new_count;

  range_start = self->range ? gcal_range_get_start (self->range) : NULL;

  if (self->source_model)
    {
      guint n_items = g_list_model_get_n_items (self->source_model);

      for (guint i = 0; i < n_items; i++)
        {
          g_autoptr (GcalEvent) event = g_list_model_get_item (self->source_model, i);
          GcalCalendar *calendar;
          const gchar * const *addresses;

          if (!GCAL_IS_EVENT (event))
            continue;

          calendar = gcal_event_get_calendar (event);
          if (!calendar || !gcal_calendar_get_visible (calendar))
            continue;

          if (range_start &&
              g_date_time_compare (gcal_event_get_date_end (event), range_start) < 0)
            continue;

          addresses = peek_addresses (self, calendar);
          if (!gcal_event_is_unanswered_invitation (event, addresses))
            continue;

          if (self->pending_source &&
              gcal_timeline_get_effective_reply (self->pending_source, event) != GCAL_EVENT_ATTENDEE_PART_NEEDS_ACTION)
            continue;

          g_ptr_array_add (candidates, g_steal_pointer (&event));
        }
    }

  g_ptr_array_sort (candidates, compare_events_chronological);

  for (guint i = 0; i < candidates->len; i++)
    {
      GcalEvent *event = g_ptr_array_index (candidates, i);
      ECalComponent *comp = gcal_event_get_component (event);
      GcalCalendar *calendar = gcal_event_get_calendar (event);

      if (gcal_event_has_recurrence (event) || e_cal_component_is_instance (comp))
        {
          g_autofree gchar *series_key = g_strdup_printf ("%s:%s",
                                                          gcal_calendar_get_id (calendar),
                                                          e_cal_component_get_uid (comp));

          if (g_hash_table_contains (seen_series, series_key))
            continue;

          g_hash_table_add (seen_series, g_steal_pointer (&series_key));
        }

      g_ptr_array_add (deduped, event);
    }

  old_count = g_list_model_get_n_items (G_LIST_MODEL (self->items));
  new_count = deduped->len;

  g_list_store_splice (self->items, 0, old_count, deduped->pdata, new_count);

  if (self->pending_count != new_count)
    {
      self->pending_count = new_count;
      g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_PENDING_COUNT]);
    }
}

static void
on_source_model_items_changed_cb (GListModel          *model,
                                  guint                position,
                                  guint                removed,
                                  guint                added,
                                  GcalInvitationInbox *self)
{
  rebuild_items (self);
}

static void
on_pending_replies_changed_cb (GcalTimeline        *timeline,
                               GcalInvitationInbox *self)
{
  rebuild_items (self);
}

static void
on_calendar_visible_changed_cb (GcalCalendar        *calendar,
                                GParamSpec          *pspec,
                                GcalInvitationInbox *self)
{
  rebuild_items (self);
}

static void
on_inbox_items_changed_cb (GListModel          *model,
                           guint                position,
                           guint                removed,
                           guint                added,
                           GcalInvitationInbox *self)
{
  g_list_model_items_changed (G_LIST_MODEL (self), position, removed, added);
}

static void
attach_calendar (GcalInvitationInbox *self,
                 GcalCalendar        *calendar)
{
  gulong handler_id;

  if (!self->inbox_timeline || g_hash_table_contains (self->watched_calendars, calendar))
    return;

  /* Only monitor calendars that have an opened EDS client and can actually
   * deliver invitation replies (skip local, contacts, birthdays, and stubs). */
  if (!gcal_calendar_get_client (calendar) || !gcal_calendar_can_deliver_replies (calendar))
    return;

  g_hash_table_remove_all (self->my_addresses);
  handler_id = g_signal_connect (calendar, "notify::visible",
                                 G_CALLBACK (on_calendar_visible_changed_cb), self);
  g_hash_table_insert (self->watched_calendars, g_object_ref (calendar), GSIZE_TO_POINTER (handler_id));
  gcal_timeline_add_calendar (self->inbox_timeline, calendar);
}

static void
detach_calendar (GcalInvitationInbox *self,
                 GcalCalendar        *calendar)
{
  gpointer handler_ptr;

  g_hash_table_remove_all (self->my_addresses);

  if (g_hash_table_lookup_extended (self->watched_calendars, calendar, NULL, &handler_ptr))
    {
      gulong handler_id = GPOINTER_TO_SIZE (handler_ptr);

      g_signal_handler_disconnect (calendar, handler_id);
      g_hash_table_remove (self->watched_calendars, calendar);
    }

  if (self->inbox_timeline)
    gcal_timeline_remove_calendar (self->inbox_timeline, calendar);
}

static void
on_manager_calendar_added_cb (GcalManager         *manager,
                              GcalCalendar        *calendar,
                              GcalInvitationInbox *self)
{
  attach_calendar (self, calendar);
}

static void
on_manager_calendar_removed_cb (GcalManager         *manager,
                                GcalCalendar        *calendar,
                                GcalInvitationInbox *self)
{
  detach_calendar (self, calendar);
}

static void
on_day_changed_cb (GcalClock           *clock,
                   GcalInvitationInbox *self)
{
  if (self->fixed_now)
    return;

  g_clear_pointer (&self->range, gcal_range_unref);
  self->range = build_inbox_range (NULL);
  gcal_timeline_subscriber_range_changed (GCAL_TIMELINE_SUBSCRIBER (self));
  rebuild_items (self);
}

static void
set_source_model (GcalInvitationInbox *self,
                  GListModel          *model)
{
  if (self->source_model == model)
    return;

  if (self->source_model && self->source_items_changed_id)
    {
      g_signal_handler_disconnect (self->source_model, self->source_items_changed_id);
      self->source_items_changed_id = 0;
    }

  g_set_object (&self->source_model, model);

  if (self->source_model)
    {
      self->source_items_changed_id = g_signal_connect (self->source_model,
                                                        "items-changed",
                                                        G_CALLBACK (on_source_model_items_changed_cb),
                                                        self);
    }

  rebuild_items (self);
}

static void
set_pending_source (GcalInvitationInbox *self,
                    GcalTimeline        *pending_source)
{
  if (self->pending_source == pending_source)
    return;

  if (self->pending_source && self->pending_replies_changed_id)
    {
      g_signal_handler_disconnect (self->pending_source, self->pending_replies_changed_id);
      self->pending_replies_changed_id = 0;
    }

  g_set_object (&self->pending_source, pending_source);

  if (self->pending_source)
    {
      self->pending_replies_changed_id = g_signal_connect (self->pending_source,
                                                           "pending-replies-changed",
                                                           G_CALLBACK (on_pending_replies_changed_cb),
                                                           self);
    }
}

/*
 * GListModel interface
 */

static GType
gcal_invitation_inbox_get_item_type (GListModel *model)
{
  return GCAL_TYPE_EVENT;
}

static guint
gcal_invitation_inbox_get_n_items (GListModel *model)
{
  GcalInvitationInbox *self = GCAL_INVITATION_INBOX (model);

  return g_list_model_get_n_items (G_LIST_MODEL (self->items));
}

static gpointer
gcal_invitation_inbox_get_item (GListModel *model,
                                guint       position)
{
  GcalInvitationInbox *self = GCAL_INVITATION_INBOX (model);

  return g_list_model_get_item (G_LIST_MODEL (self->items), position);
}

static void
g_list_model_iface_init (GListModelInterface *iface)
{
  iface->get_item_type = gcal_invitation_inbox_get_item_type;
  iface->get_n_items = gcal_invitation_inbox_get_n_items;
  iface->get_item = gcal_invitation_inbox_get_item;
}

/*
 * GcalTimelineSubscriber interface
 */

static GcalRange *
gcal_invitation_inbox_get_range (GcalTimelineSubscriber *subscriber)
{
  GcalInvitationInbox *self = GCAL_INVITATION_INBOX (subscriber);

  if (!self->range)
    self->range = build_inbox_range (self->fixed_now);

  return gcal_range_ref (self->range);
}

static void
gcal_invitation_inbox_set_model (GcalTimelineSubscriber *subscriber,
                                 GListModel             *model)
{
  GcalInvitationInbox *self = GCAL_INVITATION_INBOX (subscriber);

  set_source_model (self, model);
}

static void
gcal_timeline_subscriber_iface_init (GcalTimelineSubscriberInterface *iface)
{
  iface->get_range = gcal_invitation_inbox_get_range;
  iface->set_model = gcal_invitation_inbox_set_model;
}

/*
 * GObject overrides
 */

static void
gcal_invitation_inbox_dispose (GObject *object)
{
  GcalInvitationInbox *self = GCAL_INVITATION_INBOX (object);
  GHashTableIter iter;
  gpointer key, value;

  if (self->watched_calendars)
    {
      g_hash_table_iter_init (&iter, self->watched_calendars);
      while (g_hash_table_iter_next (&iter, &key, &value))
        g_signal_handler_disconnect (key, GPOINTER_TO_SIZE (value));
      g_hash_table_remove_all (self->watched_calendars);
    }

  if (self->inbox_timeline)
    gcal_timeline_remove_subscriber (self->inbox_timeline, GCAL_TIMELINE_SUBSCRIBER (self));

  set_source_model (self, NULL);
  set_pending_source (self, NULL);

  g_clear_object (&self->inbox_timeline);
  g_clear_object (&self->manager);
  g_clear_pointer (&self->range, gcal_range_unref);
  g_clear_pointer (&self->fixed_now, g_date_time_unref);
  g_clear_pointer (&self->my_addresses, g_hash_table_destroy);
  g_clear_pointer (&self->watched_calendars, g_hash_table_destroy);
  g_clear_object (&self->items);

  G_OBJECT_CLASS (gcal_invitation_inbox_parent_class)->dispose (object);
}

static void
gcal_invitation_inbox_get_property (GObject    *object,
                                    guint       prop_id,
                                    GValue     *value,
                                    GParamSpec *pspec)
{
  GcalInvitationInbox *self = GCAL_INVITATION_INBOX (object);

  switch (prop_id)
    {
    case PROP_PENDING_COUNT:
      g_value_set_uint (value, self->pending_count);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
gcal_invitation_inbox_class_init (GcalInvitationInboxClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = gcal_invitation_inbox_dispose;
  object_class->get_property = gcal_invitation_inbox_get_property;

  properties[PROP_PENDING_COUNT] = g_param_spec_uint ("pending-count",
                                                      NULL, NULL,
                                                      0, G_MAXUINT, 0,
                                                      G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, N_PROPS, properties);
}

static void
gcal_invitation_inbox_init (GcalInvitationInbox *self)
{
  self->items = g_list_store_new (GCAL_TYPE_EVENT);
  g_signal_connect (self->items, "items-changed", G_CALLBACK (on_inbox_items_changed_cb), self);

  self->my_addresses = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, (GDestroyNotify) g_strfreev);
  self->watched_calendars = g_hash_table_new_full (g_direct_hash, g_direct_equal, g_object_unref, NULL);
}

GcalInvitationInbox *
gcal_invitation_inbox_new (GcalManager *manager)
{
  GcalInvitationInbox *self;
  GcalContext *context;

  g_return_val_if_fail (manager == NULL || GCAL_IS_MANAGER (manager), NULL);

  self = g_object_new (GCAL_TYPE_INVITATION_INBOX, NULL);
  self->range = build_inbox_range (NULL);

  if (manager)
    {
      g_autoptr (GList) calendars = NULL;
      GcalTimeline *main_timeline;

      self->manager = g_object_ref (manager);
      self->inbox_timeline = gcal_timeline_new ();

      main_timeline = gcal_manager_get_timeline (manager);
      if (main_timeline)
        set_pending_source (self, main_timeline);

      gcal_timeline_add_subscriber (self->inbox_timeline, GCAL_TIMELINE_SUBSCRIBER (self));

      /* Only attach existing calendars once the manager has started up with an
       * EDS source registry; unstarted test managers do not own real clients. */
      if (gcal_manager_get_source_registry (manager) != NULL)
        {
          calendars = gcal_manager_get_calendars (manager);
          for (GList *l = calendars; l; l = l->next)
            attach_calendar (self, GCAL_CALENDAR (l->data));
        }

      g_signal_connect_object (manager, "calendar-added",
                               G_CALLBACK (on_manager_calendar_added_cb), self, 0);
      g_signal_connect_object (manager, "calendar-removed",
                               G_CALLBACK (on_manager_calendar_removed_cb), self, 0);
    }

  GApplication *app = g_application_get_default ();
  context = GCAL_IS_APPLICATION (app) ? gcal_application_get_context (GCAL_APPLICATION (app)) : NULL;
  if (context && gcal_context_get_clock (context))
    g_signal_connect_object (gcal_context_get_clock (context), "day-changed",
                             G_CALLBACK (on_day_changed_cb), self, 0);

  return self;
}

GcalInvitationInbox *
gcal_invitation_inbox_new_for_model (GListModel   *source_model,
                                     GcalTimeline *pending_source,
                                     GDateTime    *now)
{
  GcalInvitationInbox *self;

  g_return_val_if_fail (source_model == NULL || G_IS_LIST_MODEL (source_model), NULL);
  g_return_val_if_fail (pending_source == NULL || GCAL_IS_TIMELINE (pending_source), NULL);

  self = g_object_new (GCAL_TYPE_INVITATION_INBOX, NULL);
  if (now)
    self->fixed_now = g_date_time_ref (now);
  self->range = build_inbox_range (self->fixed_now);

  set_pending_source (self, pending_source);
  set_source_model (self, source_model);

  return self;
}

guint
gcal_invitation_inbox_get_pending_count (GcalInvitationInbox *self)
{
  g_return_val_if_fail (GCAL_IS_INVITATION_INBOX (self), 0);

  return self->pending_count;
}
