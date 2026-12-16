/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "gcal-conference-test-calendar.h"

GcalTestCalendarTransport gcal_test_calendar_transport;
static ECalClient *source_client;
static ECalClient *destination_client;

GListStore *
gcal_test_calendar_model_new (void)
{
  GListStore *model = g_list_store_new (GCAL_TYPE_CALENDAR);
  const char *uids[] = { "source", "destination" };

  for (guint i = 0; i < G_N_ELEMENTS (uids); i++)
    {
      g_autoptr (ESource) source = e_source_new_with_uid (uids[i], NULL, NULL);
      g_autoptr (GcalCalendar) calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, NULL,
                                                        "source", source, "parent-source", source, NULL);
      ECalClient *client = g_object_new (E_TYPE_CAL_CLIENT, "source", source,
                                         "source-type", E_CAL_CLIENT_SOURCE_TYPE_EVENTS, NULL);

      if (i == 0)
        {
          g_clear_object (&source_client);
          source_client = client;
        }
      else
        {
          g_clear_object (&destination_client);
          destination_client = client;
        }
      g_list_store_append (model, calendar);
    }
  return model;
}

void
gcal_test_calendar_renew_clients (void)
{
  ECalClient **clients[] = { &source_client, &destination_client };

  for (guint i = 0; i < G_N_ELEMENTS (clients); i++)
    {
      ECalClient *old = g_steal_pointer (clients[i]);
      g_assert_nonnull (old);
      *clients[i] = g_object_new (E_TYPE_CAL_CLIENT, "source", e_client_get_source (E_CLIENT (old)),
                                  "source-type", E_CAL_CLIENT_SOURCE_TYPE_EVENTS, NULL);
      g_object_unref (old);
    }
}

GcalEvent *
gcal_test_calendar_event_new (GListModel *model)
{
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (model, 0);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\n"
    "DTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nSUMMARY:Before save\r\nEND:VEVENT\r\n");

  return gcal_event_new (calendar, component, NULL);
}

ECalClient *
__wrap_gcal_calendar_get_client (GcalCalendar *calendar)
{
  const char *uid = e_source_get_uid (gcal_calendar_get_source (calendar));

  if (g_str_equal (uid, "source"))
    return source_client;
  if (g_str_equal (uid, "destination"))
    return destination_client;
  return NULL;
}

void
__wrap_e_cal_client_create_object (ECalClient *client, ICalComponent *component,
                                   ECalOperationFlags flags, GCancellable *cancellable,
                                   GAsyncReadyCallback callback, gpointer data)
{
  GcalTestCalendarTransport *transport = &gcal_test_calendar_transport;

  g_assert_null (transport->create_task);
  transport->creates++;
  transport->create_task = g_task_new (client, cancellable, callback, data);
  g_set_object (&transport->created_component, component);
}

gboolean
__wrap_e_cal_client_create_object_finish (ECalClient *client, GAsyncResult *result,
                                          char **uid, GError **error)
{
  *uid = g_task_propagate_pointer (G_TASK (result), error);
  return *uid != NULL;
}

void
__wrap_e_cal_client_modify_object (ECalClient *client, ICalComponent *component,
                                   ECalObjModType mod, ECalOperationFlags flags,
                                   GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  GcalTestCalendarTransport *transport = &gcal_test_calendar_transport;

  g_assert_null (transport->update_task);
  transport->updates++;
  g_clear_object (&transport->updated_component);
  transport->updated_component = i_cal_component_clone (component);
  transport->last_update_mod = mod;
  transport->last_update_flags = flags;
  transport->update_task = g_task_new (client, cancellable, callback, data);
}

gboolean
__wrap_e_cal_client_modify_object_finish (ECalClient *client, GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}

void
__wrap_e_cal_client_remove_object (ECalClient *client, const char *uid, const char *rid,
                                   ECalObjModType mod, ECalOperationFlags flags,
                                   GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  GcalTestCalendarTransport *transport = &gcal_test_calendar_transport;

  g_assert_null (transport->remove_task);
  transport->removes++;
  transport->last_remove_mod = mod;
  g_free (transport->last_remove_rid);
  transport->last_remove_rid = g_strdup (rid);
  transport->remove_task = g_task_new (client, cancellable, callback, data);
}

gboolean
__wrap_e_cal_client_remove_object_finish (ECalClient *client, GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}

void
__wrap_e_cal_client_get_object (ECalClient *client, const char *uid, const char *rid,
                               GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  GcalTestCalendarTransport *transport = &gcal_test_calendar_transport;

  g_assert_null (transport->lookup_task);
  transport->lookups++;
  g_free (transport->last_lookup_uid);
  transport->last_lookup_uid = g_strdup (uid);
  g_free (transport->last_lookup_rid);
  transport->last_lookup_rid = g_strdup (rid);
  transport->lookup_task = g_task_new (client, cancellable, callback, data);
}

gboolean
__wrap_e_cal_client_get_object_finish (ECalClient *client, GAsyncResult *result,
                                       ICalComponent **component, GError **error)
{
  *component = g_task_propagate_pointer (G_TASK (result), error);
  return *component != NULL;
}

static void
free_component_list (gpointer data)
{
  g_slist_free_full (data, g_object_unref);
}

void
__wrap_e_cal_client_get_objects_for_uid (ECalClient *client, const char *uid,
                                        GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  __wrap_e_cal_client_get_object (client, uid, NULL, cancel, callback, data);
  gcal_test_calendar_transport.uid_set_lookups++;
  if (G_IS_TASK (data))
    g_object_set_data_full (G_OBJECT (gcal_test_calendar_transport.lookup_task), "uid-completion", g_object_ref (data), g_object_unref);
  g_task_set_source_tag (gcal_test_calendar_transport.lookup_task, e_cal_client_get_objects_for_uid);
}

gboolean
__wrap_e_cal_client_get_objects_for_uid_finish (ECalClient *client, GAsyncResult *result,
                                               GSList **components, GError **error)
{
  GError *local = NULL;
  *components = g_task_propagate_pointer (G_TASK (result), &local);
  if (local)
    {
      g_propagate_error (error, local);
      return FALSE;
    }
  return TRUE;
}

void
__wrap_e_cal_client_get_object_list_as_comps (ECalClient *client, const char *query,
                                              GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  GcalTestCalendarTransport *transport = &gcal_test_calendar_transport;

  g_assert_null (transport->query_task);
  transport->queries++;
  g_free (transport->last_query);
  transport->last_query = g_strdup (query);
  transport->query_task = g_task_new (client, cancel, callback, data);
}

gboolean
__wrap_e_cal_client_get_object_list_as_comps_finish (ECalClient *client, GAsyncResult *result,
                                                     GSList **components, GError **error)
{
  GError *local = NULL;
  *components = g_task_propagate_pointer (G_TASK (result), &local);
  if (local) { g_propagate_error (error, local); return FALSE; }
  return TRUE;
}

void
gcal_test_calendar_complete_query (const char *const *events)
{
  g_autoptr (GTask) task = g_steal_pointer (&gcal_test_calendar_transport.query_task);
  GSList *components = NULL;

  g_assert_nonnull (task);
  for (guint i = 0; events && events[i]; i++)
    components = g_slist_append (components, e_cal_component_new_from_string (events[i]));
  g_task_return_pointer (task, components, free_component_list);
}

void
gcal_test_calendar_fail_update (GQuark domain, gint code)
{
  g_autoptr (GTask) task = g_steal_pointer (&gcal_test_calendar_transport.update_task);

  g_assert_nonnull (task);
  g_task_return_new_error (task, domain, code, "Calendar refused the update");
}

void
gcal_test_calendar_complete_create (const char *uid)
{
  g_autoptr (GTask) task = g_steal_pointer (&gcal_test_calendar_transport.create_task);

  g_assert_nonnull (task);
  if (uid)
    g_task_return_pointer (task, g_strdup (uid), g_free);
  else
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Calendar reply was lost");
}

static void
complete_boolean (GTask **pending, gboolean success)
{
  g_autoptr (GTask) task = g_steal_pointer (pending);

  g_assert_nonnull (task);
  if (success)
    g_task_return_boolean (task, TRUE);
  else
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Calendar reply was lost");
}

void
gcal_test_calendar_complete_update (gboolean success)
{
  complete_boolean (&gcal_test_calendar_transport.update_task, success);
}

void
gcal_test_calendar_complete_remove (gboolean success)
{
  complete_boolean (&gcal_test_calendar_transport.remove_task, success);
}

static gboolean
wait_timeout_cb (gpointer data)
{
  *(gboolean *) data = TRUE;
  return G_SOURCE_REMOVE;
}

static gboolean
transport_has_pending_task (void)
{
  GcalTestCalendarTransport *transport = &gcal_test_calendar_transport;

  return transport->create_task != NULL ||
         transport->update_task != NULL ||
         transport->remove_task != NULL ||
         transport->lookup_task != NULL ||
         transport->query_task != NULL ||
         transport->identity_task != NULL;
}

void
gcal_test_calendar_complete_lookup (const char *ics)
{
  g_autoptr (GTask) task = g_steal_pointer (&gcal_test_calendar_transport.lookup_task);
  GTask *completion = task ? g_object_get_data (G_OBJECT (task), "uid-completion") : NULL;

  g_assert_nonnull (task);
  if (ics && g_task_get_source_tag (task) == e_cal_client_get_objects_for_uid)
    {
      ICalComponent *root = i_cal_component_new_from_string (ics);
      GSList *components = NULL;
      if (i_cal_component_isa (root) == I_CAL_VCALENDAR_COMPONENT)
        {
          for (ICalComponent *event = i_cal_component_get_first_component (root, I_CAL_VEVENT_COMPONENT); event;
               g_object_unref (event), event = i_cal_component_get_next_component (root, I_CAL_VEVENT_COMPONENT))
            components = g_slist_append (components, e_cal_component_new_from_icalcomponent (i_cal_component_clone (event)));
          g_object_unref (root);
        }
      else components = g_slist_append (components, e_cal_component_new_from_icalcomponent (root));
      g_task_return_pointer (task, components, free_component_list);
    }
  else if (ics)
    g_task_return_pointer (task, i_cal_component_new_from_string (ics), g_object_unref);
  else
    g_task_return_new_error (task, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND, "Event not found");
  /* Native projection runs on a worker. Complete this fixture operation before
   * allowing callers to answer the next revision recheck, bounded so a callback
   * that queues another transport task or stalls cannot spin indefinitely. */
  if (completion && !g_task_get_completed (completion))
    {
      gboolean timed_out = FALSE;
      guint timer = g_timeout_add_seconds (5, wait_timeout_cb, &timed_out);
      while (!g_task_get_completed (completion) && !transport_has_pending_task () && !timed_out)
        g_main_context_iteration (NULL, TRUE);
      if (!timed_out)
        g_source_remove (timer);
    }
}

/* Completes the pending lookup the way an unreachable backend answers. */
void
gcal_test_calendar_fail_lookup (GQuark domain, gint code)
{
  g_autoptr (GTask) task = g_steal_pointer (&gcal_test_calendar_transport.lookup_task);

  g_assert_nonnull (task);
  g_task_return_new_error (task, domain, code, "Calendar backend unreachable: https://calendar.example.org/dav?token=example-token-123&user=user@example.com");
}

void
gcal_test_calendar_transport_clear (void)
{
  GcalTestCalendarTransport *transport = &gcal_test_calendar_transport;

  g_assert_null (transport->create_task);
  g_assert_null (transport->update_task);
  g_assert_null (transport->remove_task);
  g_assert_null (transport->lookup_task);
  g_assert_null (transport->query_task);
  g_assert_null (transport->identity_task);
  g_clear_object (&transport->created_component);
  g_clear_object (&transport->updated_component);
  g_clear_pointer (&transport->last_lookup_uid, g_free);
  g_clear_pointer (&transport->last_lookup_rid, g_free);
  g_clear_pointer (&transport->last_remove_rid, g_free);
  g_clear_pointer (&transport->last_query, g_free);
  g_clear_object (&source_client);
  g_clear_object (&destination_client);
  memset (transport, 0, sizeof *transport);
}

void
__wrap_e_client_get_backend_property (EClient *client, const char *name, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_assert_cmpstr (name, ==, E_CAL_BACKEND_PROPERTY_CAL_EMAIL_ADDRESS);
  g_assert_null (gcal_test_calendar_transport.identity_task);
  gcal_test_calendar_transport.identity_task = g_task_new (client, cancel, callback, data);
}

/* The test clients have no D-Bus proxy to read backend properties from; they report no account address. */
gboolean
__wrap_e_client_get_backend_property_sync (EClient *client, const char *name, char **value, GCancellable *cancel, GError **error)
{
  if (value)
    *value = NULL;
  return FALSE;
}

gboolean
__wrap_e_cal_client_check_save_schedules (ECalClient *client)
{
  return gcal_test_calendar_transport.scheduling_enabled;
}
gboolean
__wrap_e_client_get_backend_property_finish (EClient *client, GAsyncResult *result, char **value, GError **error)
{
  *value = g_task_propagate_pointer (G_TASK (result), error);
  return *value != NULL;
}
void
gcal_test_calendar_complete_identity (const char *email)
{
  g_autoptr (GTask) task = g_steal_pointer (&gcal_test_calendar_transport.identity_task);
  g_assert_nonnull (task);
  if (email) g_task_return_pointer (task, g_strdup (email), g_free);
  else g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Identity unavailable");
}
