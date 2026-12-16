/* gcal-timeline.c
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

#define G_LOG_DOMAIN "GcalTimeline"

#include "gcal-calendar.h"
#include "gcal-calendar-monitor.h"
#include "gcal-date-time-utils.h"
#include "gcal-debug.h"
#include "gcal-event.h"
#include "gcal-event-invitees.h"
#include "gcal-event-reply.h"
#include "gcal-range-tree.h"
#include "gcal-timeline.h"
#include "gcal-timeline-subscriber.h"
#include "gcal-utils.h"

#include <libedataserver/libedataserver.h>

/* Safety timeout (seconds) for a confirmed optimistic reply in case EDS never
 * emits an updated object (e.g. a server silently rejects or reverts). */
#define PENDING_REPLY_SAFETY_TIMEOUT_SECONDS 60

typedef struct
{
  GcalTimeline              *timeline;
  gchar                     *uid;
  GcalEventAttendeePartStat  reply;
  gboolean                   confirmed;
  guint                      timeout_id;
} PendingReply;

struct _GcalTimeline
{
  GObject             parent_instance;

  double              augmentation_factor;

  guint               update_range_idle_id;
  GcalRange          *range;
  GcalRange          *augmented_range;

  gchar              *filter;

  GHashTable         *calendars; /* GcalCalendar* -> GcalCalendarMonitor* */
  gboolean            complete;
  gboolean            expand_recurrences;
  gboolean            hide_declined;

  /* Composite or series UID -> PendingReply*, reflected until EDS catches up. */
  GHashTable         *pending_replies;

  /* GcalCalendar* -> gchar**, resolved once per calendar. */
  GHashTable         *my_addresses;

  GListStore         *calendar_monitors;
  GListModel         *events_model;

  GHashTable         *subscribers; /* GcalTimelineSubscriber* -> SubscriberData* */

  GCancellable       *cancellable;
};

G_DEFINE_TYPE (GcalTimeline, gcal_timeline, G_TYPE_OBJECT)

enum
{
  PROP_0,
  PROP_COMPLETE,
  PROP_EXPAND_RECURRENCES,
  PROP_FILTER,
  PROP_HIDE_DECLINED,
  N_PROPS
};

enum
{
  PENDING_REPLIES_CHANGED,
  NUM_SIGNALS
};

static GParamSpec *properties [N_PROPS] = { NULL, };
static guint signals [NUM_SIGNALS] = { 0, };

static void
pending_reply_free (PendingReply *pending)
{
  if (!pending)
    return;

  g_clear_handle_id (&pending->timeout_id, g_source_remove);
  g_clear_pointer (&pending->uid, g_free);
  g_free (pending);
}

static PendingReply *
lookup_pending_reply_for_event (GcalTimeline *self,
                                GcalEvent    *event)
{
  const gchar *event_uid;
  PendingReply *exact;
  GHashTableIter iter;
  const gchar *uid;
  PendingReply *pending;

  if (!self->pending_replies || g_hash_table_size (self->pending_replies) == 0)
    return NULL;

  event_uid = gcal_event_get_uid (event);
  if (event_uid)
    {
      exact = g_hash_table_lookup (self->pending_replies, event_uid);
      if (exact)
        return exact;
    }

  g_hash_table_iter_init (&iter, self->pending_replies);
  while (g_hash_table_iter_next (&iter, (gpointer *) &uid, (gpointer *) &pending))
    {
      if (gcal_event_uid_matches (event, uid))
        return pending;
    }

  return NULL;
}

/*
 * SubscriberData
 */

typedef struct
{
  GcalTimeline *timeline;
  GcalRange *range;
  GtkFilterListModel *events;
  GtkSortListModel *sorted_events;
} SubscriberData;

static void
subscriber_data_free (SubscriberData *data)
{
  gtk_filter_list_model_set_model (data->events, NULL);

  g_clear_pointer (&data->range, gcal_range_unref);
  g_clear_object (&data->sorted_events);
  g_clear_object (&data->events);
  g_clear_pointer (&data, g_free);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (SubscriberData, subscriber_data_free)

static gboolean
event_in_subscriber_range_func (gpointer item,
                                gpointer user_data)
{
  SubscriberData *data = user_data;

  g_assert (GCAL_IS_EVENT (item));

  if (data->timeline->hide_declined)
    {
      PendingReply *pending = lookup_pending_reply_for_event (data->timeline, item);

      if (pending)
        {
          if (pending->reply == GCAL_EVENT_ATTENDEE_PART_DECLINED)
            return FALSE;
        }
      else if (gcal_timeline_event_is_declined (data->timeline, item))
        {
          return FALSE;
        }
    }

  if (!data->range)
    return FALSE;

  if (!data->timeline->expand_recurrences && gcal_event_has_recurrence (item))
    return TRUE;

  return gcal_event_overlaps (item, data->range);
}

static int
compare_events_by_length (GcalEvent *event_a,
                          GcalEvent *event_b)
{
  time_t time_s1, time_s2;
  time_t time_e1, time_e2;

  time_s1 = g_date_time_to_unix (gcal_event_get_date_start (event_a));
  time_e1 = g_date_time_to_unix (gcal_event_get_date_end (event_a));

  time_s2 = g_date_time_to_unix (gcal_event_get_date_start (event_b));
  time_e2 = g_date_time_to_unix (gcal_event_get_date_end (event_b));

  return (time_e2 - time_s2) - (time_e1 - time_s1);
}

static gint
compare_events_cb (gconstpointer a,
                   gconstpointer b,
                   gpointer      user_data)
{
  g_autoptr (ICalTime) icaltime_a = NULL;
  g_autoptr (ICalTime) icaltime_b = NULL;
  GcalEvent *event_a = (GcalEvent *) a;
  GcalEvent *event_b = (GcalEvent *) b;
  gint diff;

  diff = gcal_event_is_multiday (event_b) - gcal_event_is_multiday (event_a);
  if (diff != 0)
    return diff;

  diff = g_date_time_compare (gcal_event_get_date_start (event_a), gcal_event_get_date_start (event_b));
  if (diff != 0)
    return diff;

  diff = compare_events_by_length (event_a, event_b);
  if (diff != 0)
    return diff;

  icaltime_a = e_cal_component_get_last_modified (gcal_event_get_component (event_a));
  icaltime_b = e_cal_component_get_last_modified (gcal_event_get_component (event_b));

  return icaltime_a && icaltime_b ? i_cal_time_compare (icaltime_b, icaltime_a) : 0;
}

static SubscriberData *
subscriber_data_new (GcalTimeline           *self,
                     GcalTimelineSubscriber *subscriber)
{
  g_autoptr (GtkCustomFilter) filter = NULL;
  g_autoptr (SubscriberData) data = NULL;

  data = g_new0 (SubscriberData, 1);
  data->timeline = self;
  data->range = gcal_timeline_subscriber_get_range (subscriber);

  filter = gtk_custom_filter_new (event_in_subscriber_range_func, data, NULL);
  data->events = gtk_filter_list_model_new (g_object_ref (self->events_model), GTK_FILTER (g_steal_pointer (&filter)));
  data->sorted_events = gtk_sort_list_model_new (G_LIST_MODEL (g_object_ref (data->events)),
                                                 GTK_SORTER (gtk_custom_sorter_new (compare_events_cb, NULL, NULL)));

  return g_steal_pointer (&data);
}

/*
 * Auxiliary methods
 */

static void
update_completed_calendars (GcalTimeline *self)
{
  GcalCalendarMonitor *calendar_monitor;
  GcalCalendar *calendar;
  GHashTableIter iter;
  gboolean was_complete;
  gboolean is_complete;

  GCAL_ENTRY;

  was_complete = self->complete;
  is_complete = TRUE;

  g_hash_table_iter_init (&iter, self->calendars);
  while (g_hash_table_iter_next (&iter, (gpointer*) &calendar, (gpointer*) &calendar_monitor))
    {
      if (gcal_calendar_get_visible (calendar))
        is_complete &= gcal_calendar_monitor_is_complete (calendar_monitor);
    }

  if (was_complete != is_complete)
    {
      GCAL_TRACE_MSG ("Timeline %p is %s", self, is_complete ? "complete" : "incomplete");

      self->complete = is_complete;
      g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_COMPLETE]);
    }

  GCAL_EXIT;
}

static void
set_model_on_subscriber (GcalTimelineSubscriber *subscriber,
                         GListModel             *model)
{
  /* Optional while we transition away from add/update/remove_event */
  if (!GCAL_TIMELINE_SUBSCRIBER_GET_IFACE (subscriber)->set_model)
    return;

  GCAL_TRACE_MSG ("Setting event model %p on subscriber %s",
                  model,
                  G_OBJECT_TYPE_NAME (subscriber));

  GCAL_TIMELINE_SUBSCRIBER_GET_IFACE (subscriber)->set_model (subscriber, model);
}

static GcalRange *
augment_range (GcalRange *range,
               double     augmentation_factor)
{
  g_autoptr (GcalRange) augmented_range = NULL;
  g_autoptr (GDateTime) range_start = NULL;
  g_autoptr (GDateTime) range_end = NULL;
  GTimeSpan timespan;
  GTimeSpan offset;

  g_assert (range != NULL);
  g_assert (augmentation_factor >= 1.0 || G_APPROX_VALUE (augmentation_factor, 1.0, DBL_EPSILON));

  if (G_APPROX_VALUE (augmentation_factor, 1.0, DBL_EPSILON))
    {
#ifdef GCAL_ENABLE_TRACE
      GCAL_TRACE_MSG ("%s: Augmenting range by 1.0, skipping", G_STRFUNC);
#endif
      return gcal_range_ref (range);
    }

  range_start = gcal_range_get_start (range);
  range_end = gcal_range_get_end (range);

  timespan = g_date_time_difference (range_end, range_start);
  g_assert (timespan > 0);

  offset = (timespan / 2) * augmentation_factor;

  augmented_range = gcal_range_new_take (g_date_time_add (range_start, -offset),
                                         g_date_time_add (range_end, offset),
                                         gcal_range_get_range_type (range));
#ifdef GCAL_ENABLE_TRACE
    {
      g_autofree char *range_str = gcal_range_to_string (range);
      g_autofree char *augmented_range_str = gcal_range_to_string (augmented_range);

      GCAL_TRACE_MSG ("%s: Range %s augmented to %s", G_STRFUNC, range_str, augmented_range_str);
    }
#endif

  return g_steal_pointer (&augmented_range);
}

static void
update_range (GcalTimeline *self)
{
  GcalTimelineSubscriber *subscriber;
  GHashTableIter iter;
  gboolean has_subscribers;
  gboolean range_changed;

  GCAL_ENTRY;

  range_changed = FALSE;
  has_subscribers = g_hash_table_size (self->subscribers) > 0;

  if (has_subscribers)
    {
      g_autoptr (GcalRange) new_range = NULL;

      g_hash_table_iter_init (&iter, self->subscribers);
      while (g_hash_table_iter_next (&iter, (gpointer*) &subscriber, NULL))
        {
          g_autoptr (GcalRange) subscriber_range = NULL;
          g_autoptr (GcalRange) union_range = NULL;

          subscriber_range = gcal_timeline_subscriber_get_range (subscriber);

          if (new_range)
            {
              union_range = gcal_range_union (subscriber_range, new_range);

              g_clear_pointer (&new_range, gcal_range_unref);
              new_range = g_steal_pointer (&union_range);
            }
          else
            {
              new_range = g_steal_pointer (&subscriber_range);
            }
        }

      if (!self->range || gcal_range_compare (self->range, new_range) != 0)
        {
          g_autoptr (GcalRange) new_augmented_range = NULL;

          g_clear_pointer (&self->range, gcal_range_unref);
          self->range = g_steal_pointer (&new_range);

          if (self->augmented_range)
            {
              switch (gcal_range_calculate_overlap (self->range, self->augmented_range, NULL))
                {
                case GCAL_RANGE_NO_OVERLAP:
                case GCAL_RANGE_INTERSECTS:
                case GCAL_RANGE_SUPERSET:
                  g_clear_pointer (&self->augmented_range, gcal_range_unref);
                  self->augmented_range = augment_range (self->range, self->augmentation_factor);
                  range_changed = TRUE;
                  break;

                case GCAL_RANGE_SUBSET:
                case GCAL_RANGE_EQUAL:
                  break;

                default:
                  g_assert_not_reached ();
                }
            }
          else
            {
              self->augmented_range = augment_range (self->range, self->augmentation_factor);
              range_changed = TRUE;
            }
        }

    }
  else if (self->range)
    {
      g_clear_pointer (&self->range, gcal_range_unref);
      g_clear_pointer (&self->augmented_range, gcal_range_unref);
      range_changed = TRUE;
    }

  if (range_changed)
    {
      GcalCalendarMonitor *monitor;

      g_hash_table_iter_init (&iter, self->calendars);
      while (g_hash_table_iter_next (&iter, NULL, (gpointer*) &monitor))
        gcal_calendar_monitor_set_range (monitor, self->augmented_range);
    }

  GCAL_EXIT;
}

static void
update_subscriber_range (GcalTimeline           *self,
                         GcalTimelineSubscriber *subscriber)
{
  g_autoptr (GcalRange) old_range = NULL;
  g_autoptr (GcalRange) new_range = NULL;
  SubscriberData *subscriber_data;
  GtkFilter *filter;

  GCAL_ENTRY;

  subscriber_data = g_hash_table_lookup (self->subscribers, subscriber);

  old_range = g_steal_pointer (&subscriber_data->range);
  g_assert (old_range != NULL);

  new_range = gcal_timeline_subscriber_get_range (subscriber);

  subscriber_data->range = gcal_range_ref (new_range);

  g_assert (old_range != NULL);
  g_assert (new_range != NULL);

  filter = gtk_filter_list_model_get_filter (subscriber_data->events);
  g_assert (GTK_IS_FILTER (filter));

  switch (gcal_range_calculate_overlap (new_range, old_range, NULL))
    {
    case GCAL_RANGE_NO_OVERLAP:
    case GCAL_RANGE_INTERSECTS:
      gtk_filter_changed (filter, GTK_FILTER_CHANGE_DIFFERENT);
      break;

    case GCAL_RANGE_SUBSET:
      gtk_filter_changed (filter, GTK_FILTER_CHANGE_MORE_STRICT);
      break;

    case GCAL_RANGE_EQUAL:
      /* No need to refilter */
      break;

    case GCAL_RANGE_SUPERSET:
      gtk_filter_changed (filter, GTK_FILTER_CHANGE_LESS_STRICT);
      break;

    default:
      g_assert_not_reached ();
    }

  GCAL_EXIT;
}

static void
update_calendar_monitor_filters (GcalTimeline *self)
{
  GcalCalendarMonitor *monitor;
  GHashTableIter iter;

  g_hash_table_iter_init (&iter, self->calendars);
  while (g_hash_table_iter_next (&iter, NULL, (gpointer*) &monitor))
    gcal_calendar_monitor_set_filter (monitor, self->filter);
}

/* The user's addresses for the calendar of @event, resolved once per calendar.
 * Returns a borrowed array owned by @self, or NULL for an event without a
 * calendar, whose identity is unknown. */
static gchar **
timeline_peek_addresses (GcalTimeline *self,
                         GcalEvent    *event)
{
  GcalCalendar *calendar = gcal_event_get_calendar (event);
  gchar **addresses;

  if (!calendar)
    return NULL;

  addresses = g_hash_table_lookup (self->my_addresses, calendar);
  if (!addresses)
    {
      addresses = gcal_calendar_dup_my_addresses (calendar);
      g_hash_table_insert (self->my_addresses, calendar, addresses);
    }

  return addresses;
}

/* Refilters every subscriber after the predicate changed. */
static void
refilter_subscribers (GcalTimeline *self)
{
  GHashTableIter iter;
  SubscriberData *data;

  g_hash_table_iter_init (&iter, self->subscribers);
  while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &data))
    {
      GtkFilter *filter = gtk_filter_list_model_get_filter (data->events);

      g_assert (GTK_IS_FILTER (filter));
      gtk_filter_changed (filter, GTK_FILTER_CHANGE_DIFFERENT);
    }
}

static void
gcal_timeline_set_hide_declined (GcalTimeline *self,
                                 gboolean      hide_declined)
{
  if (self->hide_declined == hide_declined)
    return;

  self->hide_declined = hide_declined;

  refilter_subscribers (self);

  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_HIDE_DECLINED]);
}

/**
 * gcal_timeline_event_is_declined:
 * @self: a #GcalTimeline
 * @event: a #GcalEvent
 *
 * Whether @event is an invitation the user declined.
 *
 * The decision uses the displayed component only: its own attendee rows and
 * the identity from its calendar, resolved once per calendar. A recurring
 * exception that omits the user's attendee row is therefore not hidden.
 *
 * Returns: %TRUE if @event is a declined invitation
 */
gboolean
gcal_timeline_event_is_declined (GcalTimeline *self,
                                 GcalEvent    *event)
{
  g_return_val_if_fail (GCAL_IS_TIMELINE (self), FALSE);
  g_return_val_if_fail (GCAL_IS_EVENT (event), FALSE);

  return gcal_event_is_declined (event, (const gchar * const *) timeline_peek_addresses (self, event));
}

static gboolean
pending_reply_has_landed (GcalTimeline *self,
                          PendingReply *pending)
{
  guint n_items;
  guint matched = 0;

  if (!self->events_model)
    return FALSE;

  n_items = g_list_model_get_n_items (self->events_model);
  for (guint i = 0; i < n_items; i++)
    {
      g_autoptr (GcalEvent) event = g_list_model_get_item (self->events_model, i);

      if (!gcal_event_uid_matches (event, pending->uid))
        continue;

      matched++;
      if (gcal_event_get_my_reply (event, (const gchar * const *) timeline_peek_addresses (self, event)) != pending->reply)
        return FALSE;
    }

  return matched > 0;
}

static void
reconcile_confirmed_pending_replies (GcalTimeline *self)
{
  GHashTableIter iter;
  PendingReply *pending;
  gboolean removed = FALSE;

  if (!self->pending_replies || g_hash_table_size (self->pending_replies) == 0)
    return;

  g_hash_table_iter_init (&iter, self->pending_replies);
  while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &pending))
    {
      if (pending->confirmed && pending_reply_has_landed (self, pending))
        {
          g_hash_table_iter_remove (&iter);
          removed = TRUE;
        }
    }

  if (removed)
    {
      refilter_subscribers (self);
      g_signal_emit (self, signals[PENDING_REPLIES_CHANGED], 0);
    }
}

static gboolean
on_pending_reply_timeout_cb (gpointer user_data)
{
  PendingReply *pending = user_data;
  GcalTimeline *self = pending->timeline;

  pending->timeout_id = 0;
  if (g_hash_table_remove (self->pending_replies, pending->uid))
    {
      refilter_subscribers (self);
      g_signal_emit (self, signals[PENDING_REPLIES_CHANGED], 0);
    }

  return G_SOURCE_REMOVE;
}

static void
on_events_model_items_changed_cb (GListModel   *model,
                                  guint         position,
                                  guint         removed,
                                  guint         added,
                                  GcalTimeline *self)
{
  if (added > 0)
    reconcile_confirmed_pending_replies (self);
}

/**
 * gcal_timeline_set_pending_reply:
 * @self: a #GcalTimeline
 * @uid: a composite event UID, or the rid-less series form of one
 * @reply: the optimistic #GcalEventAttendeePartStat being saved
 *
 * Records an optimistic reply for events matching @uid until EDS confirms and
 * delivers the updated component, or until removed on failure.
 */
void
gcal_timeline_set_pending_reply (GcalTimeline              *self,
                                 const gchar               *uid,
                                 GcalEventAttendeePartStat  reply)
{
  PendingReply *existing;
  PendingReply *pending;

  g_return_if_fail (GCAL_IS_TIMELINE (self));

  if (!uid || !*uid)
    return;

  existing = g_hash_table_lookup (self->pending_replies, uid);
  if (existing && existing->reply == reply && !existing->confirmed)
    return;

  pending = g_new0 (PendingReply, 1);
  pending->timeline = self;
  pending->uid = g_strdup (uid);
  pending->reply = reply;
  pending->confirmed = FALSE;

  g_hash_table_replace (self->pending_replies, g_strdup (uid), pending);
  refilter_subscribers (self);
  g_signal_emit (self, signals[PENDING_REPLIES_CHANGED], 0);
}

/**
 * gcal_timeline_confirm_pending_reply:
 * @self: a #GcalTimeline
 * @uid: a UID previously passed to gcal_timeline_set_pending_reply()
 *
 * Marks the optimistic reply for @uid as saved to EDS. The optimistic state
 * remains active until the calendar monitor delivers the matching updated
 * component (or a generous safety timeout expires), preventing flicker.
 */
void
gcal_timeline_confirm_pending_reply (GcalTimeline *self,
                                     const gchar  *uid)
{
  PendingReply *pending;

  g_return_if_fail (GCAL_IS_TIMELINE (self));

  if (!uid || !*uid)
    return;

  pending = g_hash_table_lookup (self->pending_replies, uid);
  if (!pending)
    return;

  pending->confirmed = TRUE;

  if (pending_reply_has_landed (self, pending))
    {
      g_hash_table_remove (self->pending_replies, uid);
      refilter_subscribers (self);
      g_signal_emit (self, signals[PENDING_REPLIES_CHANGED], 0);
      return;
    }

  g_clear_handle_id (&pending->timeout_id, g_source_remove);
  pending->timeout_id = g_timeout_add_seconds (PENDING_REPLY_SAFETY_TIMEOUT_SECONDS,
                                               on_pending_reply_timeout_cb,
                                               pending);
}

/**
 * gcal_timeline_remove_pending_reply:
 * @self: a #GcalTimeline
 * @uid: a UID previously passed to gcal_timeline_set_pending_reply()
 *
 * Removes an optimistic reply (e.g. when saving failed or was cancelled) and
 * notifies subscribers and listeners immediately.
 */
void
gcal_timeline_remove_pending_reply (GcalTimeline *self,
                                    const gchar  *uid)
{
  g_return_if_fail (GCAL_IS_TIMELINE (self));

  if (!uid || !*uid)
    return;

  if (!g_hash_table_remove (self->pending_replies, uid))
    return;

  refilter_subscribers (self);
  g_signal_emit (self, signals[PENDING_REPLIES_CHANGED], 0);
}

/**
 * gcal_timeline_get_effective_reply:
 * @self: a #GcalTimeline
 * @event: a #GcalEvent
 *
 * Returns the user's effective participation status for @event, preferring any
 * active optimistic reply over the component's stored PARTSTAT.
 */
GcalEventAttendeePartStat
gcal_timeline_get_effective_reply (GcalTimeline *self,
                                   GcalEvent    *event)
{
  PendingReply *pending;

  g_return_val_if_fail (GCAL_IS_TIMELINE (self), GCAL_EVENT_ATTENDEE_PART_NONE);
  g_return_val_if_fail (GCAL_IS_EVENT (event), GCAL_EVENT_ATTENDEE_PART_NONE);

  pending = lookup_pending_reply_for_event (self, event);
  if (pending)
    return pending->reply;

  return gcal_event_get_my_reply (event, (const gchar * const *) timeline_peek_addresses (self, event));
}

/**
 * gcal_timeline_get_event_rsvp_status:
 * @self: a #GcalTimeline
 * @event: a #GcalEvent
 *
 * Returns the user's effective RSVP status for a received invitation (where
 * @event has an organizer who is not the user and lists the user as an
 * attendee), or %GCAL_EVENT_ATTENDEE_PART_NONE otherwise.
 */
GcalEventAttendeePartStat
gcal_timeline_get_event_rsvp_status (GcalTimeline *self,
                                     GcalEvent    *event)
{
  const gchar * const *addresses;
  ICalComponent *component;
  ICalProperty *organizer;
  gboolean is_organizer;

  g_return_val_if_fail (GCAL_IS_TIMELINE (self), GCAL_EVENT_ATTENDEE_PART_NONE);
  g_return_val_if_fail (GCAL_IS_EVENT (event), GCAL_EVENT_ATTENDEE_PART_NONE);

  addresses = (const gchar * const *) timeline_peek_addresses (self, event);
  if (!addresses || !*addresses)
    return GCAL_EVENT_ATTENDEE_PART_NONE;

  component = e_cal_component_get_icalcomponent (gcal_event_get_component (event));
  if (!component)
    return GCAL_EVENT_ATTENDEE_PART_NONE;

  organizer = i_cal_component_get_first_property (component, I_CAL_ORGANIZER_PROPERTY);
  if (!organizer)
    return GCAL_EVENT_ATTENDEE_PART_NONE;

  is_organizer = gcal_address_is_mine (i_cal_property_get_organizer (organizer), addresses);
  g_object_unref (organizer);
  if (is_organizer)
    return GCAL_EVENT_ATTENDEE_PART_NONE;

  if (!gcal_event_has_my_attendee (event, addresses))
    return GCAL_EVENT_ATTENDEE_PART_NONE;

  return gcal_timeline_get_effective_reply (self, event);
}

/**
 * gcal_timeline_add_pending_decline:
 * @self: a #GcalTimeline
 * @uid: a composite event UID, or the rid-less series form of one
 *
 * Suppresses the events matching @uid until the decline is written to EDS.
 * A rid-less series UID suppresses every occurrence; an instance UID suppresses
 * that occurrence only. Only effective while hiding declined events is on.
 */
void
gcal_timeline_add_pending_decline (GcalTimeline *self,
                                   const gchar  *uid)
{
  gcal_timeline_set_pending_reply (self, uid, GCAL_EVENT_ATTENDEE_PART_DECLINED);
}

/**
 * gcal_timeline_remove_pending_decline:
 * @self: a #GcalTimeline
 * @uid: a UID previously passed to gcal_timeline_add_pending_decline()
 *
 * Stops suppressing the events matching @uid.
 */
void
gcal_timeline_remove_pending_decline (GcalTimeline *self,
                                      const gchar  *uid)
{
  gcal_timeline_remove_pending_reply (self, uid);
}

/**
 * gcal_timeline_event_is_pending_declined:
 * @self: a #GcalTimeline
 * @event: a #GcalEvent
 *
 * Whether @event is hidden because its decline is still being written and the
 * user asks declined events to be hidden. Uses gcal_event_uid_matches(), so a
 * rid-less series UID matches each of its instances.
 *
 * Returns: %TRUE if @event is suppressed by a pending decline
 */
gboolean
gcal_timeline_event_is_pending_declined (GcalTimeline *self,
                                         GcalEvent    *event)
{
  PendingReply *pending;

  g_return_val_if_fail (GCAL_IS_TIMELINE (self), FALSE);
  g_return_val_if_fail (GCAL_IS_EVENT (event), FALSE);

  if (!self->hide_declined)
    return FALSE;

  pending = lookup_pending_reply_for_event (self, event);
  return pending && pending->reply == GCAL_EVENT_ATTENDEE_PART_DECLINED;
}

/**
 * gcal_timeline_get_events_model:
 * @self: a #GcalTimeline
 *
 * Returns the unfiltered flattened #GListModel of #GcalEvent objects across
 * all calendars attached to @self.
 *
 * Returns: (transfer none): a #GListModel
 */
GListModel *
gcal_timeline_get_events_model (GcalTimeline *self)
{
  g_return_val_if_fail (GCAL_IS_TIMELINE (self), NULL);

  return self->events_model;
}

/**
 * gcal_timeline_dup_event_by_uid:
 * @self: a #GcalTimeline
 * @uid: a composite event UID, as returned by gcal_event_get_uid(), or the
 *   rid-less series form of one
 *
 * Looks up the event matching @uid in @self, using gcal_event_uid_matches().
 * A rid-less series UID therefore also finds the instances of that series,
 * which is how a search result resolves against an expanded timeline.
 *
 * When several events match, the master event of the exact UID wins, then any
 * event of the exact UID, then a series match; within a series match a master
 * event wins over an instance.
 *
 * Returns: (transfer full) (nullable): the event matching @uid, or %NULL
 */
GcalEvent *
gcal_timeline_dup_event_by_uid (GcalTimeline *self,
                                const gchar  *uid)
{
  g_autoptr (GcalEvent) exact_match = NULL;
  g_autoptr (GcalEvent) first_prefix_match = NULL;
  g_autoptr (GcalEvent) master_prefix_match = NULL;
  guint n_items;
  guint i;

  g_return_val_if_fail (GCAL_IS_TIMELINE (self), NULL);
  g_return_val_if_fail (uid != NULL, NULL);

  n_items = g_list_model_get_n_items (self->events_model);

  for (i = 0; i < n_items; i++)
    {
      g_autoptr (GcalEvent) event = g_list_model_get_item (self->events_model, i);
      g_autofree gchar *recurid = NULL;
      gboolean exact;
      gboolean master;

      g_assert (GCAL_IS_EVENT (event));

      if (!gcal_event_uid_matches (event, uid))
        continue;

      exact = g_strcmp0 (gcal_event_get_uid (event), uid) == 0;

      recurid = e_cal_component_get_recurid_as_string (gcal_event_get_component (event));
      master = !recurid || !*recurid;

      if (exact && master)
        return g_steal_pointer (&event);

      if (exact)
        {
          if (!exact_match)
            exact_match = g_steal_pointer (&event);
          continue;
        }

      if (!first_prefix_match)
        first_prefix_match = g_object_ref (event);
      if (master && !master_prefix_match)
        master_prefix_match = g_object_ref (event);
    }

  if (exact_match)
    return g_steal_pointer (&exact_match);
  if (master_prefix_match)
    return g_steal_pointer (&master_prefix_match);
  return g_steal_pointer (&first_prefix_match);
}


/*
 * Callbacks
 */

static void
on_calendar_monitor_completed_cb (GcalCalendarMonitor *monitor,
                                  GParamSpec          *pspec,
                                  GcalTimeline        *self)
{
  GCAL_ENTRY;

  update_completed_calendars (self);

  GCAL_EXIT;
}

static gboolean
update_timeline_range_in_idle_cb (gpointer user_data)
{
  GcalTimeline *self;

  GCAL_ENTRY;

  self = GCAL_TIMELINE (user_data);

  update_range (self);

  self->update_range_idle_id = 0;

  GCAL_RETURN (G_SOURCE_REMOVE);
}

static void
on_subscriber_range_changed_cb (GcalTimelineSubscriber *subscriber,
                                GcalTimeline           *self)
{
  update_subscriber_range (self, subscriber);

  if (self->update_range_idle_id)
    return;

  self->update_range_idle_id = g_idle_add (update_timeline_range_in_idle_cb, self);
}


/*
 * GObject overrides
 */

static void
gcal_timeline_finalize (GObject *object)
{
  GcalTimeline *self = (GcalTimeline *)object;

  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);

  g_clear_handle_id (&self->update_range_idle_id, g_source_remove);

  if (self->events_model)
    g_signal_handlers_disconnect_by_func (self->events_model, on_events_model_items_changed_cb, self);

  g_clear_pointer (&self->calendars, g_hash_table_destroy);
  g_clear_pointer (&self->subscribers, g_hash_table_destroy);
  g_clear_pointer (&self->my_addresses, g_hash_table_destroy);
  g_clear_pointer (&self->pending_replies, g_hash_table_destroy);

  g_clear_pointer (&self->augmented_range, gcal_range_unref);
  g_clear_pointer (&self->range, gcal_range_unref);
  g_clear_pointer (&self->filter, g_free);

  /* The flatten model holds the store; release it first. */
  g_clear_object (&self->events_model);
  g_clear_object (&self->calendar_monitors);

  G_OBJECT_CLASS (gcal_timeline_parent_class)->finalize (object);
}

static void
gcal_timeline_get_property (GObject    *object,
                            guint       prop_id,
                            GValue     *value,
                            GParamSpec *pspec)
{
  GcalTimeline *self = GCAL_TIMELINE (object);

  switch (prop_id)
    {
    case PROP_COMPLETE:
      g_value_set_boolean (value, self->complete);
      break;

    case PROP_EXPAND_RECURRENCES:
      g_value_set_boolean (value, self->expand_recurrences);
      break;

    case PROP_FILTER:
      g_value_set_string (value, self->filter);
      break;

    case PROP_HIDE_DECLINED:
      g_value_set_boolean (value, self->hide_declined);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
gcal_timeline_set_property (GObject      *object,
                            guint         prop_id,
                            const GValue *value,
                            GParamSpec   *pspec)
{
  GcalTimeline *self = GCAL_TIMELINE (object);

  switch (prop_id)
    {
    case PROP_EXPAND_RECURRENCES:
      self->expand_recurrences = g_value_get_boolean (value);
      break;

    case PROP_FILTER:
      gcal_timeline_set_filter (self, g_value_get_string (value));
      break;

    case PROP_HIDE_DECLINED:
      gcal_timeline_set_hide_declined (self, g_value_get_boolean (value));
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
gcal_timeline_class_init (GcalTimelineClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = gcal_timeline_finalize;
  object_class->get_property = gcal_timeline_get_property;
  object_class->set_property = gcal_timeline_set_property;

  /**
   * GcalTimeline::complete:
   *
   * Whether all calendars in this timeline are completed.
   */
  properties[PROP_COMPLETE] = g_param_spec_boolean ("complete",
                                                    "Complete",
                                                    "Complete",
                                                    FALSE,
                                                    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

  /**
   * GcalTimeline:expand-recurrences:
   *
   * Whether to expand recurrences into multiple instances.
   */
  properties[PROP_EXPAND_RECURRENCES] = g_param_spec_boolean ("expand-recurrences",
                                                              "Expand recurrences",
                                                              "Expand recurrences",
                                                              TRUE,
                                                              G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  /**
   * GcalTimeline::filter:
   *
   * The search filter.
   */
  properties[PROP_FILTER] = g_param_spec_string ("filter",
                                                 "Filter",
                                                 "Filter",
                                                 NULL,
                                                 G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

  /**
   * GcalTimeline::hide-declined:
   *
   * Whether events the user declined are left out of the timeline.
   */
  properties[PROP_HIDE_DECLINED] = g_param_spec_boolean ("hide-declined",
                                                         "Hide declined",
                                                         "Hide declined events",
                                                         FALSE,
                                                         G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, N_PROPS, properties);

  /**
   * GcalTimeline::pending-replies-changed:
   *
   * Emitted when an optimistic invitation reply is added, confirmed, reconciled,
   * or rolled back.
   */
  signals[PENDING_REPLIES_CHANGED] = g_signal_new ("pending-replies-changed",
                                                   GCAL_TYPE_TIMELINE,
                                                   G_SIGNAL_RUN_LAST,
                                                   0,
                                                   NULL, NULL,
                                                   NULL,
                                                   G_TYPE_NONE,
                                                   0);
}

static void
gcal_timeline_init (GcalTimeline *self)
{
  self->augmentation_factor = 1.0;
  self->expand_recurrences = TRUE;

  self->cancellable = g_cancellable_new ();
  self->calendars = g_hash_table_new_full (NULL, NULL, NULL, g_object_unref);
  self->subscribers = g_hash_table_new_full (NULL, NULL, g_object_unref, (GDestroyNotify) subscriber_data_free);
  self->my_addresses = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, (GDestroyNotify) g_strfreev);
  self->pending_replies = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) pending_reply_free);

  self->calendar_monitors = g_list_store_new (GCAL_TYPE_CALENDAR_MONITOR);
  self->events_model = G_LIST_MODEL (gtk_flatten_list_model_new (g_object_ref (G_LIST_MODEL (self->calendar_monitors))));
  g_signal_connect (self->events_model, "items-changed", G_CALLBACK (on_events_model_items_changed_cb), self);
}

/**
 * gcal_timeline_new:
 *
 * Creates a new #GcalTimeline.
 *
 * Returns: (transfer full): a #GcalTimeline
 */
GcalTimeline*
gcal_timeline_new (void)
{
  return g_object_new (GCAL_TYPE_TIMELINE,
                       NULL);
}

/**
 * gcal_timeline_new_augmented:
 *
 * Creates a new #GcalTimeline that augments its ranges by
 * @augmentation_factor. This is
 *
 * Returns: (transfer full): a #GcalTimeline
 */
GcalTimeline*
gcal_timeline_new_augmented (double augmentation_factor)
{
  g_autoptr (GcalTimeline) self = NULL;

  self = g_object_new (GCAL_TYPE_TIMELINE, NULL);
  self->augmentation_factor = augmentation_factor;

  return g_steal_pointer (&self);
}

/**
 * gcal_timeline_add_calendar:
 * @self: a #GcalTimeline
 * @calendar: a #GcalCalendar
 *
 * Adds @calendar to @self. The events in @calendar will be added
 * respectively to
 *
 */
void
gcal_timeline_add_calendar (GcalTimeline *self,
                            GcalCalendar *calendar)
{
  g_autoptr (GcalCalendarMonitor) monitor = NULL;

  g_return_if_fail (GCAL_IS_TIMELINE (self));
  g_return_if_fail (GCAL_IS_CALENDAR (calendar));

  GCAL_ENTRY;

  if (g_hash_table_contains (self->calendars, calendar))
    return;

  GCAL_TRACE_MSG ("Adding calendar '%s' to timeline %p", gcal_calendar_get_name (calendar), self);

  g_hash_table_remove_all (self->my_addresses);

  monitor = g_object_new (GCAL_TYPE_CALENDAR_MONITOR,
                          "calendar", calendar,
                          "expand-recurrences", self->expand_recurrences,
                          NULL);
  g_signal_connect_object (monitor, "notify::complete", G_CALLBACK (on_calendar_monitor_completed_cb), self, 0);
  g_hash_table_insert (self->calendars, calendar, g_object_ref (monitor));
  g_list_store_append (self->calendar_monitors, monitor);

  if (self->filter)
    gcal_calendar_monitor_set_filter (monitor, self->filter);

  if (self->augmented_range)
    gcal_calendar_monitor_set_range (monitor, self->augmented_range);

  update_completed_calendars (self);

  GCAL_EXIT;
}

void
gcal_timeline_remove_calendar (GcalTimeline *self,
                               GcalCalendar *calendar)
{
  g_autoptr (GcalCalendarMonitor) calendar_monitor = NULL;

  g_return_if_fail (GCAL_IS_TIMELINE (self));
  g_return_if_fail (GCAL_IS_CALENDAR (calendar));

  GCAL_ENTRY;

  g_object_ref (calendar);

  g_hash_table_remove_all (self->my_addresses);

  if (g_hash_table_steal_extended (self->calendars, calendar, NULL, (gpointer *) &calendar_monitor))
    {
      guint position = 0;

      GCAL_TRACE_MSG ("Removing calendar '%s' from timeline %p", gcal_calendar_get_name (calendar), self);

      g_signal_handlers_disconnect_by_func (calendar_monitor, on_calendar_monitor_completed_cb, self);

      if (g_list_store_find (self->calendar_monitors, calendar_monitor, &position))
        g_list_store_remove (self->calendar_monitors, position);

      update_completed_calendars (self);
    }

  g_object_unref (calendar);

  GCAL_EXIT;
}

void
gcal_timeline_add_subscriber (GcalTimeline           *self,
                              GcalTimelineSubscriber *subscriber)
{
  g_autoptr (SubscriberData) subscriber_data = NULL;

  g_return_if_fail (GCAL_IS_TIMELINE (self));
  g_return_if_fail (GCAL_IS_TIMELINE_SUBSCRIBER (subscriber));

  GCAL_ENTRY;

  if (g_hash_table_contains (self->subscribers, subscriber))
    GCAL_RETURN ();

  g_debug ("Adding subscriber %s to timeline %p", G_OBJECT_TYPE_NAME (subscriber), self);

  subscriber_data = subscriber_data_new (self, subscriber);

  set_model_on_subscriber (subscriber, G_LIST_MODEL (subscriber_data->sorted_events));

  g_hash_table_insert (self->subscribers, g_object_ref (subscriber), g_steal_pointer (&subscriber_data));
  g_signal_connect_object (subscriber,
                           "range-changed",
                           G_CALLBACK (on_subscriber_range_changed_cb),
                           self,
                           0);

  update_subscriber_range (self, subscriber);
  update_range (self);

  GCAL_EXIT;
}

void
gcal_timeline_remove_subscriber (GcalTimeline           *self,
                                 GcalTimelineSubscriber *subscriber)
{
  g_return_if_fail (GCAL_IS_TIMELINE (self));

  GCAL_ENTRY;

  if (!g_hash_table_contains (self->subscribers, subscriber))
    GCAL_RETURN ();

  g_debug ("Removing subscriber %s from timeline %p", G_OBJECT_TYPE_NAME (subscriber), self);

  g_signal_handlers_disconnect_by_func (subscriber, on_subscriber_range_changed_cb, self);
  g_hash_table_remove (self->subscribers, subscriber);

  update_range (self);

  GCAL_EXIT;
}

const gchar*
gcal_timeline_get_filter (GcalTimeline *self)
{
  g_return_val_if_fail (GCAL_IS_TIMELINE (self), NULL);

  return self->filter;
}

void
gcal_timeline_set_filter (GcalTimeline *self,
                          const gchar  *filter)
{
  g_return_if_fail (GCAL_IS_TIMELINE (self));

  GCAL_ENTRY;

  if (g_strcmp0 (self->filter, filter) == 0)
    GCAL_RETURN ();

  g_debug ("Setting timeline filter to \"%s\"", filter);

  g_clear_pointer (&self->filter, g_free);
  self->filter = g_strdup (filter);

  update_calendar_monitor_filters (self);

  GCAL_EXIT;
}

gboolean
gcal_timeline_is_complete (GcalTimeline *self)
{
  g_return_val_if_fail (GCAL_IS_TIMELINE (self), FALSE);

  return self->complete;
}

gboolean
gcal_timeline_get_expand_recurrences (GcalTimeline *self)
{
  g_return_val_if_fail (GCAL_IS_TIMELINE (self), TRUE);

  return self->expand_recurrences;
}

