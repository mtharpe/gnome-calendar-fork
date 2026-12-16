/* SPDX-License-Identifier: GPL-3.0-or-later */
#define G_LOG_DOMAIN "GcalEventReply"

#include "gcal-event-reply.h"
#include "gcal-application-lifetime.h"
#include "gcal-calendar-write.h"
#include "gcal-event-invitees.h"
#include "gcal-utils.h"

#include <glib/gi18n.h>
#include <libecal/libecal.h>

/* Saving the user's reply to an invitation. Deliverable backends tell the
 * organizer when the attendee's PARTSTAT is saved, so a reply is an ordinary
 * calendar write that changes nothing but that attendee's PARTSTAT and RSVP. */

G_DEFINE_QUARK (gcal-event-reply-error-quark, gcal_event_reply_error)

/*
 * Who is "you"
 */

static gboolean
is_my_address (const gchar         *value,
               const gchar * const *my_addresses)
{
  return gcal_address_is_mine (value, my_addresses);
}

/* RFC 5545: a missing PARTSTAT is NEEDS-ACTION. */
static ICalParameterPartstat
property_partstat (ICalProperty *property)
{
  ICalParameter *param = i_cal_property_get_first_parameter (property, I_CAL_PARTSTAT_PARAMETER);
  ICalParameterPartstat partstat = param ? i_cal_parameter_get_partstat (param) : I_CAL_PARTSTAT_NEEDSACTION;

  g_clear_object (&param);
  return partstat;
}

/* RFC 5545: a missing RSVP is FALSE. */
static gboolean
property_rsvp (ICalProperty *property)
{
  ICalParameter *param = i_cal_property_get_first_parameter (property, I_CAL_RSVP_PARAMETER);
  gboolean rsvp = param && i_cal_parameter_get_rsvp (param) == I_CAL_RSVP_TRUE;

  g_clear_object (&param);
  return rsvp;
}

/* The user's first ATTENDEE property in @component, or NULL. */
static ICalProperty *
find_my_attendee (ICalComponent       *component,
                  const gchar * const *my_addresses)
{
  for (ICalProperty *prop = i_cal_component_get_first_property (component, I_CAL_ATTENDEE_PROPERTY);
       prop;
       prop = i_cal_component_get_next_property (component, I_CAL_ATTENDEE_PROPERTY))
    {
      if (is_my_address (i_cal_property_get_attendee (prop), my_addresses))
        return prop;
      g_object_unref (prop);
    }
  return NULL;
}

static gboolean
is_my_organizer (ICalComponent       *component,
                 const gchar * const *my_addresses)
{
  ICalProperty *organizer = i_cal_component_get_first_property (component, I_CAL_ORGANIZER_PROPERTY);
  gboolean mine = organizer && is_my_address (i_cal_property_get_organizer (organizer), my_addresses);

  g_clear_object (&organizer);
  return mine;
}

static GcalEventAttendeePartStat
to_gcal_partstat (ICalParameterPartstat partstat)
{
  switch (partstat)
    {
    case I_CAL_PARTSTAT_NEEDSACTION: return GCAL_EVENT_ATTENDEE_PART_NEEDS_ACTION;
    case I_CAL_PARTSTAT_ACCEPTED: return GCAL_EVENT_ATTENDEE_PART_ACCEPTED;
    case I_CAL_PARTSTAT_DECLINED: return GCAL_EVENT_ATTENDEE_PART_DECLINED;
    case I_CAL_PARTSTAT_TENTATIVE: return GCAL_EVENT_ATTENDEE_PART_TENTATIVE;
    case I_CAL_PARTSTAT_DELEGATED: return GCAL_EVENT_ATTENDEE_PART_DELEGATED;
    case I_CAL_PARTSTAT_COMPLETED: return GCAL_EVENT_ATTENDEE_PART_COMPLETED;
    case I_CAL_PARTSTAT_INPROCESS: return GCAL_EVENT_ATTENDEE_PART_INPROCESS;
    case I_CAL_PARTSTAT_FAILED: return GCAL_EVENT_ATTENDEE_PART_FAILED;
    case I_CAL_PARTSTAT_NONE:
    default: return GCAL_EVENT_ATTENDEE_PART_NONE;
    }
}

/*
 * Rules
 */

/* EWS and Microsoft 365 send a meeting response from receive_objects
 * (AcceptItem/DeclineItem via iTIP METHOD:REPLY), not modify_object. */
static gboolean
responds_only_on_receive (const gchar *backend)
{
  return !g_strcmp0 (backend, "ews") || !g_strcmp0 (backend, "microsoft365");
}

static const gchar *
calendar_backend_name (GcalCalendar *calendar)
{
  ESource *source = gcal_calendar_get_source (calendar);

  if (!e_source_has_extension (source, E_SOURCE_EXTENSION_CALENDAR))
    return NULL;
  return e_source_backend_get_backend_name (e_source_get_extension (source, E_SOURCE_EXTENSION_CALENDAR));
}

static gboolean
calendar_uses_receive_reply (GcalCalendar *calendar)
{
  g_autofree gchar *collection = NULL;

  collection = gcal_calendar_dup_collection_backend (calendar, NULL);
  return responds_only_on_receive (collection) || responds_only_on_receive (calendar_backend_name (calendar));
}

static ESourceWebdav *
calendar_webdav (GcalCalendar *calendar)
{
  ESource *source = gcal_calendar_get_source (calendar);

  if (!source || !e_source_has_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND))
    return NULL;
  return e_source_get_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND);
}

gboolean
gcal_calendar_can_deliver_replies (GcalCalendar *calendar)
{
  g_autofree gchar *collection = NULL;
  ECalClient *client;

  g_return_val_if_fail (GCAL_IS_CALENDAR (calendar), FALSE);

  collection = gcal_calendar_dup_collection_backend (calendar, NULL);

  /* Google schedules the reply when the PARTSTAT is saved; see the header. */
  if (!g_strcmp0 (collection, "google"))
    return TRUE;

  client = gcal_calendar_get_client (calendar);
  return client && e_client_check_capability (E_CLIENT (client), E_CAL_STATIC_CAPABILITY_CREATE_MESSAGES);
}

/* The calendar id in a CalDAV resource path: ".../calendars/<id>/..." or
 * ".../<id>/events", URL-decoded; NULL if there is none. */
static gchar *
dup_calendar_id (const gchar *path)
{
  g_auto (GStrv) segments = NULL;
  g_autoptr (GPtrArray) parts = g_ptr_array_new ();

  if (!path)
    return NULL;

  segments = g_strsplit (path, "/", -1);
  for (guint i = 0; segments[i]; i++)
    if (*segments[i])
      g_ptr_array_add (parts, segments[i]);

  for (guint i = 0; i < parts->len; i++)
    {
      const gchar *segment = g_ptr_array_index (parts, i);

      if (!g_strcmp0 (segment, "calendars") && i + 1 < parts->len)
        return g_uri_unescape_string (g_ptr_array_index (parts, i + 1), NULL);
      if (!g_strcmp0 (segment, "events") && i > 0)
        return g_uri_unescape_string (g_ptr_array_index (parts, i - 1), NULL);
    }

  return NULL;
}

/* On Google, the user's own calendar is the one whose id is the user's address. */
static gboolean
is_my_google_calendar (GcalCalendar        *calendar,
                       const gchar * const *my_addresses)
{
  g_autofree gchar *collection = gcal_calendar_dup_collection_backend (calendar, NULL);
  g_autofree gchar *path = NULL;
  g_autofree gchar *id = NULL;
  ESourceWebdav *webdav;

  if (g_strcmp0 (collection, "google") != 0)
    return TRUE;

  webdav = calendar_webdav (calendar);
  path = webdav ? e_source_webdav_dup_resource_path (webdav) : NULL;
  id = dup_calendar_id (path);

  return id && gcal_address_is_mine (id, my_addresses);
}

gboolean
gcal_event_can_reply (GcalEvent           *event,
                      const gchar * const *my_addresses)
{
  ICalComponent *component;
  ICalProperty *mine;
  GcalCalendar *calendar;

  g_return_val_if_fail (GCAL_IS_EVENT (event), FALSE);

  component = e_cal_component_get_icalcomponent (gcal_event_get_component (event));
  mine = find_my_attendee (component, my_addresses);
  if (!mine)
    return FALSE;
  g_object_unref (mine);
  /* Without an ORGANIZER there's nobody to reply to. */
  if (!e_cal_component_has_organizer (gcal_event_get_component (event)) || is_my_organizer (component, my_addresses))
    return FALSE;

  calendar = gcal_event_get_calendar (event);
  return calendar && !gcal_calendar_is_read_only (calendar) && gcal_calendar_can_deliver_replies (calendar) &&
         is_my_google_calendar (calendar, my_addresses);
}

GcalEventAttendeePartStat
gcal_event_get_my_reply (GcalEvent           *event,
                         const gchar * const *my_addresses)
{
  GcalEventAttendeePartStat partstat = GCAL_EVENT_ATTENDEE_PART_NONE;
  ICalProperty *mine;

  g_return_val_if_fail (GCAL_IS_EVENT (event), GCAL_EVENT_ATTENDEE_PART_NONE);

  mine = find_my_attendee (e_cal_component_get_icalcomponent (gcal_event_get_component (event)), my_addresses);
  if (mine)
    partstat = to_gcal_partstat (property_partstat (mine));
  g_clear_object (&mine);
  return partstat;
}

gboolean
gcal_event_reply_is_pending (GcalEvent           *event,
                             const gchar * const *my_addresses)
{
  ICalComponent *component;

  g_return_val_if_fail (GCAL_IS_EVENT (event), FALSE);

  component = e_cal_component_get_icalcomponent (gcal_event_get_component (event));
  for (ICalProperty *prop = i_cal_component_get_first_property (component, I_CAL_ATTENDEE_PROPERTY);
       prop;
       prop = i_cal_component_get_next_property (component, I_CAL_ATTENDEE_PROPERTY))
    {
      gboolean pending = is_my_address (i_cal_property_get_attendee (prop), my_addresses) && property_rsvp (prop);

      g_object_unref (prop);
      if (pending)
        return TRUE;
    }
  return FALSE;
}

gboolean
gcal_event_has_my_attendee (GcalEvent           *event,
                            const gchar * const *my_addresses)
{
  ICalProperty *mine;
  gboolean has;

  g_return_val_if_fail (GCAL_IS_EVENT (event), FALSE);

  /* Without a calendar the user's identity cannot be resolved. This guard is
   * why this function can be FALSE while gcal_event_get_my_reply() reports a
   * PARTSTAT: only this one requires a calendar. */
  if (!gcal_event_get_calendar (event) || !my_addresses || !*my_addresses)
    return FALSE;

  mine = find_my_attendee (e_cal_component_get_icalcomponent (gcal_event_get_component (event)), my_addresses);
  has = mine != NULL;
  g_clear_object (&mine);
  return has;
}

gboolean
gcal_event_is_declined (GcalEvent           *event,
                        const gchar * const *my_addresses)
{
  ICalComponent *component;
  gboolean matched = FALSE;
  gboolean all_declined = TRUE;

  g_return_val_if_fail (GCAL_IS_EVENT (event), FALSE);

  /* Without a calendar the user's identity cannot be resolved. */
  if (!gcal_event_get_calendar (event) || !my_addresses || !*my_addresses)
    return FALSE;

  component = e_cal_component_get_icalcomponent (gcal_event_get_component (event));
  if (is_my_organizer (component, my_addresses))
    return FALSE;

  for (ICalProperty *prop = i_cal_component_get_first_property (component, I_CAL_ATTENDEE_PROPERTY);
       prop;
       g_object_unref (prop), prop = i_cal_component_get_next_property (component, I_CAL_ATTENDEE_PROPERTY))
    {
      if (!is_my_address (i_cal_property_get_attendee (prop), my_addresses))
        continue;
      matched = TRUE;
      if (property_partstat (prop) != I_CAL_PARTSTAT_DECLINED)
        all_declined = FALSE;
    }

  return matched && all_declined;
}

gboolean
gcal_event_is_unanswered_invitation (GcalEvent           *event,
                                     const gchar * const *my_addresses)
{
  ICalComponent *component;

  g_return_val_if_fail (GCAL_IS_EVENT (event), FALSE);

  if (!gcal_event_get_calendar (event) || !my_addresses || !*my_addresses)
    return FALSE;

  component = e_cal_component_get_icalcomponent (gcal_event_get_component (event));
  if (i_cal_component_get_status (component) == I_CAL_STATUS_CANCELLED)
    return FALSE;

  if (!gcal_event_can_reply (event, my_addresses))
    return FALSE;

  return gcal_event_get_my_reply (event, my_addresses) == GCAL_EVENT_ATTENDEE_PART_NEEDS_ACTION;
}

/*
 * Writing
 */

typedef struct
{
  ECalComponent *snapshot;
  GcalRecurrenceModType mod;
} ReplyWrite;

typedef struct
{
  GApplication *application;
  GcalCalendar *calendar;
  gchar **my_addresses;
  ICalParameterPartstat partstat;
  GQueue writes;
  /* Writes the backend confirmed so far. */
  guint confirmed;
} ReplyData;

static void
release_application (ReplyData *data)
{
  if (!data->application)
    return;
  gcal_application_operation_release (data->application);
  g_clear_object (&data->application);
}

static void
reply_write_free (ReplyWrite *write)
{
  g_clear_object (&write->snapshot);
  g_free (write);
}

static void
reply_data_free (ReplyData *data)
{
  release_application (data);
  g_clear_object (&data->calendar);
  g_strfreev (data->my_addresses);
  g_queue_clear_full (&data->writes, (GDestroyNotify) reply_write_free);
  g_free (data);
}

static void
return_not_saved (GTask  *task,
                  GError *diagnostic)
{
  ReplyData *data = g_task_get_task_data (task);

  release_application (data);
  if (diagnostic)
    g_debug ("Reply not saved: %s", diagnostic->message);
  if (data->confirmed > 0)
    {
      g_task_return_new_error (task, GCAL_EVENT_REPLY_ERROR, GCAL_EVENT_REPLY_ERROR_PARTIALLY_SAVED,
                               "%s", _("Your reply was saved for some of these events, but not all. Try again to finish."));
      return;
    }
  g_task_return_new_error (task, GCAL_EVENT_REPLY_ERROR, GCAL_EVENT_REPLY_ERROR_NOT_SAVED,
                           "%s", _("Your reply couldn’t be saved, so the organizer wasn’t told. Try again later."));
}

/* Sets PARTSTAT and RSVP=FALSE on the user's ATTENDEE entries of @component.
 * Returns FALSE when the user isn't an attendee. *changed tells whether any
 * entry had another PARTSTAT. */
static gboolean
apply_reply (ECalComponent         *component,
             const gchar * const   *my_addresses,
             ICalParameterPartstat  partstat,
             gboolean              *changed)
{
  ICalComponent *ical = e_cal_component_get_icalcomponent (component);
  gboolean found = FALSE;

  *changed = FALSE;
  for (ICalProperty *prop = i_cal_component_get_first_property (ical, I_CAL_ATTENDEE_PROPERTY);
       prop;
       g_object_unref (prop), prop = i_cal_component_get_next_property (ical, I_CAL_ATTENDEE_PROPERTY))
    {
      if (!is_my_address (i_cal_property_get_attendee (prop), my_addresses))
        continue;
      found = TRUE;
      /* A matching PARTSTAT with RSVP=TRUE is still an unanswered invitation. */
      if (property_partstat (prop) == partstat && !property_rsvp (prop))
        continue;
      i_cal_property_remove_parameter_by_kind (prop, I_CAL_PARTSTAT_PARAMETER);
      i_cal_property_take_parameter (prop, i_cal_parameter_new_partstat (partstat));
      i_cal_property_remove_parameter_by_kind (prop, I_CAL_RSVP_PARAMETER);
      i_cal_property_take_parameter (prop, i_cal_parameter_new_rsvp (I_CAL_RSVP_FALSE));
      *changed = TRUE;
    }

  /* An attendee's reply doesn't change SEQUENCE in iTIP. */
  e_cal_component_abort_sequence (component);
  return found;
}

static void run_next_write (GTask *task);

static void
on_reply_written (GObject      *source,
                  GAsyncResult *result,
                  gpointer      user_data)
{
  g_autoptr (GTask) task = user_data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = NULL;

  receipt = gcal_calendar_write_backend_run_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  if (!receipt || receipt->outcome != GCAL_CALENDAR_WRITE_CONFIRMED)
    {
      return_not_saved (task, error ? error : receipt ? receipt->diagnostic : NULL);
      return;
    }
  ((ReplyData *) g_task_get_task_data (task))->confirmed++;
  run_next_write (g_steal_pointer (&task));
}

/* Takes @task. Writes the queued snapshots one after the other. */
static void
run_next_write (GTask *task)
{
  ReplyData *data = g_task_get_task_data (task);
  GcalManager *manager = g_task_get_source_object (task);
  ReplyWrite *write;

  if (g_cancellable_is_cancelled (g_task_get_cancellable (task)))
    {
      release_application (data);
      g_task_return_error_if_cancelled (task);
      g_object_unref (task);
      return;
    }

  write = g_queue_pop_head (&data->writes);
  if (!write)
    {
      release_application (data);
      g_task_return_boolean (task, TRUE);
      g_object_unref (task);
      return;
    }

  /* A known offline EDS write only reaches its cache. The online check
   * cannot rule out EDS disconnecting before it takes the write. */
  gcal_calendar_write_backend_run_online_async (gcal_manager_get_write_backend (manager),
                                                calendar_uses_receive_reply (data->calendar)
                                                  ? GCAL_CALENDAR_WRITE_RECEIVE_REPLY
                                                  : GCAL_CALENDAR_WRITE_UPDATE,
                                                data->calendar, NULL, write->snapshot, write->mod,
                                                g_task_get_cancellable (task), on_reply_written, task);
  reply_write_free (write);
}

/* Queues @component (owned by the queue) unless it already has the reply. */
static gboolean
queue_reply (ReplyData             *data,
             ECalComponent         *component,
             GcalRecurrenceModType  mod)
{
  gboolean changed;

  if (!apply_reply (component, (const gchar * const *) data->my_addresses, data->partstat, &changed))
    return FALSE;

  if (changed)
    {
      ReplyWrite *write;

      /* An override carries none of the series' recurrence rules. */
      if (mod == GCAL_RECURRENCE_MOD_THIS_ONLY)
        {
          ICalComponent *ical = e_cal_component_get_icalcomponent (component);
          const ICalPropertyKind rules[] = { I_CAL_RRULE_PROPERTY, I_CAL_RDATE_PROPERTY,
                                             I_CAL_EXRULE_PROPERTY, I_CAL_EXDATE_PROPERTY };

          for (guint i = 0; i < G_N_ELEMENTS (rules); i++)
            e_cal_util_component_remove_property_by_kind (ical, rules[i], TRUE);
        }

      write = g_new0 (ReplyWrite, 1);
      write->snapshot = g_object_ref (component);
      write->mod = mod;
      g_queue_push_tail (&data->writes, write);
    }
  return TRUE;
}

static void
on_occurrence_loaded (GObject      *source,
                      GAsyncResult *result,
                      gpointer      user_data)
{
  g_autoptr (GTask) task = user_data;
  ReplyData *data = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (ECalComponent) component = NULL;
  ICalComponent *ical;
  GcalRecurrenceModType mod;

  ical = gcal_calendar_write_backend_lookup_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  if (ical)
    component = e_cal_component_new_from_icalcomponent (ical);
  if (!component)
    {
      return_not_saved (task, error);
      return;
    }

  mod = e_cal_component_is_instance (component) ? GCAL_RECURRENCE_MOD_THIS_ONLY : GCAL_RECURRENCE_MOD_ALL;
  if (!queue_reply (data, component, mod))
    {
      return_not_saved (task, NULL);
      return;
    }
  run_next_write (g_steal_pointer (&task));
}

static void
on_series_loaded (GObject      *source,
                  GAsyncResult *result,
                  gpointer      user_data)
{
  g_autoptr (GTask) task = user_data;
  ReplyData *data = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  ECalComponent *master = NULL;
  gboolean ambiguous = FALSE;
  GSList *components;

  components = gcal_calendar_write_backend_lookup_series_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  for (GSList *item = components; item; item = item->next)
    if (!e_cal_component_is_instance (item->data))
      {
        ambiguous |= master != NULL;
        master = item->data;
      }

  /* A stored exception can arrive without its master: an organizer's
   * single-occurrence invitation, or a series the calendar never stored
   * whole. A series-wide reply then answers every occurrence the calendar
   * holds, which is all it can answer. */
  if (components && !master)
    {
      gboolean queued = FALSE;

      for (GSList *item = components; item; item = item->next)
        if (e_cal_component_get_status (item->data) != I_CAL_STATUS_CANCELLED)
          queued |= queue_reply (data, item->data, GCAL_RECURRENCE_MOD_THIS_ONLY);

      g_slist_free_full (components, g_object_unref);
      if (!queued)
        {
          return_not_saved (task, error);
          return;
        }
      run_next_write (g_steal_pointer (&task));
      return;
    }

  /* The master first, with MOD_ALL. More than one master is no series to reply to. */
  if (!master || ambiguous || !queue_reply (data, master, GCAL_RECURRENCE_MOD_ALL))
    {
      g_slist_free_full (components, g_object_unref);
      return_not_saved (task, error);
      return;
    }

  /* Then each stored exception that still lists the user, on its own. */
  for (GSList *item = components; item; item = item->next)
    if (item->data != master && e_cal_component_get_status (item->data) != I_CAL_STATUS_CANCELLED)
      queue_reply (data, item->data, GCAL_RECURRENCE_MOD_THIS_ONLY);

  g_slist_free_full (components, g_object_unref);
  run_next_write (g_steal_pointer (&task));
}

static ICalParameterPartstat
to_ical_partstat (GcalEventAttendeePartStat reply)
{
  switch (reply)
    {
    case GCAL_EVENT_ATTENDEE_PART_ACCEPTED: return I_CAL_PARTSTAT_ACCEPTED;
    case GCAL_EVENT_ATTENDEE_PART_TENTATIVE: return I_CAL_PARTSTAT_TENTATIVE;
    case GCAL_EVENT_ATTENDEE_PART_DECLINED: return I_CAL_PARTSTAT_DECLINED;
    default: return I_CAL_PARTSTAT_NONE;
    }
}

void
gcal_event_reply_async (GcalManager               *manager,
                        GcalEvent                 *occurrence,
                        const gchar * const       *my_addresses,
                        GcalEventAttendeePartStat  reply,
                        GcalReplyScope             scope,
                        GCancellable              *cancellable,
                        GAsyncReadyCallback        callback,
                        gpointer                   user_data)
{
  g_autoptr (GTask) task = NULL;
  g_autofree gchar *rid = NULL;
  ECalComponent *component;
  GcalCalendarWriteBackend *backend;
  ReplyData *data;
  const gchar *uid;
  gboolean recurring;

  g_return_if_fail (GCAL_IS_MANAGER (manager));
  g_return_if_fail (GCAL_IS_EVENT (occurrence));

  task = g_task_new (manager, cancellable, callback, user_data);
  g_task_set_source_tag (task, gcal_event_reply_async);

  data = g_new0 (ReplyData, 1);
  data->calendar = g_object_ref (gcal_event_get_calendar (occurrence));
  data->my_addresses = g_strdupv ((gchar **) my_addresses);
  data->partstat = to_ical_partstat (reply);
  g_queue_init (&data->writes);
  GApplication *application = g_application_get_default ();
  if (application)
    {
      data->application = g_object_ref (application);
      gcal_application_operation_hold (application);
    }
  g_task_set_task_data (task, data, (GDestroyNotify) reply_data_free);

  if (data->partstat == I_CAL_PARTSTAT_NONE)
    {
      release_application (data);
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Not a reply: %d", reply);
      return;
    }

  component = gcal_event_get_component (occurrence);
  uid = e_cal_component_get_uid (component);
  rid = e_cal_component_get_recurid_as_string (component);
  if (rid && !*rid)
    g_clear_pointer (&rid, g_free);
  recurring = rid || e_cal_component_has_recurrences (component);
  backend = gcal_manager_get_write_backend (manager);

  if (recurring && scope == GCAL_REPLY_SCOPE_ALL)
    gcal_calendar_write_backend_lookup_series_async (backend, data->calendar, uid, cancellable,
                                                     on_series_loaded, g_steal_pointer (&task));
  else if (recurring && !rid)
    return_not_saved (task, NULL); /* No occurrence to reply to alone. */
  else
    gcal_calendar_write_backend_lookup_async (backend, data->calendar, uid, rid, cancellable,
                                              on_occurrence_loaded, g_steal_pointer (&task));
}

gboolean
gcal_event_reply_finish (GcalManager   *manager,
                         GAsyncResult  *result,
                         GError       **error)
{
  g_return_val_if_fail (g_task_is_valid (result, manager), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_event_reply_async, FALSE);

  return g_task_propagate_boolean (G_TASK (result), error);
}
