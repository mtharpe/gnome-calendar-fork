/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-provider.h"
G_DEFINE_INTERFACE (GcalConferenceProvider, gcal_conference_provider, G_TYPE_OBJECT)
gboolean
gcal_conference_provider_has_local_auth (GcalConferenceProvider *self)
{
  GcalConferenceProviderInterface *iface = GCAL_CONFERENCE_PROVIDER_GET_IFACE (self);
  return iface->connect_async && iface->disconnect_async;
}
void
gcal_conference_provider_connect_async (GcalConferenceProvider *self, const char *uuid, GcalConferenceConnection *existing, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_return_if_fail (gcal_conference_provider_has_local_auth (self));
  GCAL_CONFERENCE_PROVIDER_GET_IFACE (self)->connect_async (self, uuid, existing, cancel, callback, data);
}
GcalConferenceConnection *
gcal_conference_provider_connect_finish (GcalConferenceProvider *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_provider_connect_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}
void
gcal_conference_provider_disconnect_async (GcalConferenceProvider *self, GcalConferenceConnection *connection, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_return_if_fail (gcal_conference_provider_has_local_auth (self));
  GCAL_CONFERENCE_PROVIDER_GET_IFACE (self)->disconnect_async (self, connection, cancel, callback, data);
}
gboolean
gcal_conference_provider_disconnect_finish (GcalConferenceProvider *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_provider_disconnect_async, FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}
static void
gcal_conference_provider_default_init (GcalConferenceProviderInterface *iface)
{
}

GcalConferenceRequest *
gcal_conference_request_new (const char *operation_uuid, const char *title, GDateTime *start, GDateTime *end, const char *timezone, gboolean recurring)
{
  GcalConferenceRequest *r = g_new0 (GcalConferenceRequest, 1);
  r->operation_uuid = g_strdup (operation_uuid);
  r->title = g_strdup (title);
  r->start = start ? g_date_time_ref (start) : NULL;
  r->end = end ? g_date_time_ref (end) : NULL;
  r->timezone = g_strdup (timezone);
  r->recurring = recurring;
  return r;
}
GcalConferenceRequest *
gcal_conference_request_copy (const GcalConferenceRequest *r)
{
  return gcal_conference_request_new (r->operation_uuid, r->title, r->start, r->end, r->timezone, r->recurring);
}
void
gcal_conference_request_free (GcalConferenceRequest *r)
{
  if (!r)
    return;
  g_free (r->operation_uuid);
  g_free (r->title);
  g_clear_pointer (&r->start, g_date_time_unref);
  g_clear_pointer (&r->end, g_date_time_unref);
  g_free (r->timezone);
  g_free (r);
}
const char *
gcal_conference_provider_get_id (GcalConferenceProvider *self)
{
  return GCAL_CONFERENCE_PROVIDER_GET_IFACE (self)->get_id (self);
}
GcalConferenceCapabilities
gcal_conference_provider_get_capabilities (GcalConferenceProvider *self)
{
  GcalConferenceProviderInterface *iface = GCAL_CONFERENCE_PROVIDER_GET_IFACE (self);
  return iface->get_capabilities ? iface->get_capabilities (self) : 0;
}
gboolean
gcal_conference_provider_owns_resource (GcalConferenceProvider *self, GcalConferenceConnection *connection, const GcalConferenceResource *r)
{
  return r && g_strcmp0 (r->provider_id, gcal_conference_provider_get_id (self)) == 0 &&
         g_strcmp0 (r->provider_id, gcal_conference_connection_get_provider (connection)) == 0 &&
         g_strcmp0 (r->connection_uuid, gcal_conference_connection_get_uuid (connection)) == 0 &&
         g_strcmp0 (r->owner_subject, gcal_conference_connection_get_subject (connection)) == 0 &&
         g_strcmp0 (r->owner_issuer, gcal_conference_connection_get_issuer (connection)) == 0 &&
         r->remote_id && *r->remote_id;
}
static void
reject (GcalConferenceProvider *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data, gpointer tag, GcalConferenceError code)
{
  g_autoptr (GTask) task = g_task_new (self, cancellable, callback, data);
  g_task_set_source_tag (task, tag);
  const char *message = "Conference operation is unavailable";
  if (code == GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH)
    message = "Conference owner does not match the connection";
  else if (code == GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME)
    message = "Conference creation cannot be safely reconciled";
  g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, code, "%s", message);
}

static gboolean
reject_cancelled (GcalConferenceProvider *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data, gpointer tag)
{
  if (!cancellable || !g_cancellable_is_cancelled (cancellable))
    return FALSE;
  g_autoptr (GTask) task = g_task_new (self, cancellable, callback, data);
  g_task_set_source_tag (task, tag);
  g_task_return_error_if_cancelled (task);
  return TRUE;
}

void
gcal_conference_provider_create_async (GcalConferenceProvider *self, GcalConferenceConnection *connection, const GcalConferenceRequest *request, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  GcalConferenceProviderInterface *iface = GCAL_CONFERENCE_PROVIDER_GET_IFACE (self);
  if (reject_cancelled (self, cancellable, callback, data, gcal_conference_provider_create_async))
    return;
  if (g_strcmp0 (gcal_conference_provider_get_id (self), gcal_conference_connection_get_provider (connection)) != 0)
    reject (self, cancellable, callback, data, gcal_conference_provider_create_async, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  else if (!iface->create_async || !(gcal_conference_provider_get_capabilities (self) & GCAL_CONFERENCE_CAPABILITY_CREATE))
    reject (self, cancellable, callback, data, gcal_conference_provider_create_async, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  else
    iface->create_async (self, connection, request, cancellable, callback, data);
}
GcalConferenceResource *
gcal_conference_provider_create_finish (GcalConferenceProvider *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_provider_create_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

void
gcal_conference_provider_inspect_async (GcalConferenceProvider *self, GcalConferenceConnection *connection, const GcalConferenceResource *resource, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  GcalConferenceProviderInterface *iface = GCAL_CONFERENCE_PROVIDER_GET_IFACE (self);
  if (reject_cancelled (self, cancellable, callback, data, gcal_conference_provider_inspect_async))
    return;
  if (g_strcmp0 (gcal_conference_provider_get_id (self), gcal_conference_connection_get_provider (connection)) != 0 ||
      !gcal_conference_provider_owns_resource (self, connection, resource))
    reject (self, cancellable, callback, data, gcal_conference_provider_inspect_async, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  else if (!iface->inspect_async)
    reject (self, cancellable, callback, data, gcal_conference_provider_inspect_async, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  else
    iface->inspect_async (self, connection, resource, cancellable, callback, data);
}
GcalConferenceResource *
gcal_conference_provider_inspect_finish (GcalConferenceProvider *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_provider_inspect_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

void
gcal_conference_provider_update_async (GcalConferenceProvider *self, GcalConferenceConnection *connection, const GcalConferenceRequest *request, const GcalConferenceResource *resource, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  GcalConferenceProviderInterface *iface = GCAL_CONFERENCE_PROVIDER_GET_IFACE (self);
  if (reject_cancelled (self, cancellable, callback, data, gcal_conference_provider_update_async))
    return;
  if (g_strcmp0 (gcal_conference_provider_get_id (self), gcal_conference_connection_get_provider (connection)) != 0 ||
      !gcal_conference_provider_owns_resource (self, connection, resource))
    reject (self, cancellable, callback, data, gcal_conference_provider_update_async, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  else if (!iface->update_async || !(gcal_conference_provider_get_capabilities (self) & GCAL_CONFERENCE_CAPABILITY_UPDATE_SCHEDULE))
    reject (self, cancellable, callback, data, gcal_conference_provider_update_async, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  else
    iface->update_async (self, connection, request, resource, cancellable, callback, data);
}
GcalConferenceResource *
gcal_conference_provider_update_finish (GcalConferenceProvider *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_provider_update_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

void
gcal_conference_provider_delete_async (GcalConferenceProvider *self, GcalConferenceConnection *connection, const GcalConferenceResource *resource, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  GcalConferenceProviderInterface *iface = GCAL_CONFERENCE_PROVIDER_GET_IFACE (self);
  if (reject_cancelled (self, cancellable, callback, data, gcal_conference_provider_delete_async))
    return;
  if (g_strcmp0 (gcal_conference_provider_get_id (self), gcal_conference_connection_get_provider (connection)) != 0 ||
      !gcal_conference_provider_owns_resource (self, connection, resource))
    reject (self, cancellable, callback, data, gcal_conference_provider_delete_async, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  else if (!iface->delete_async || !(gcal_conference_provider_get_capabilities (self) & GCAL_CONFERENCE_CAPABILITY_DELETE))
    reject (self, cancellable, callback, data, gcal_conference_provider_delete_async, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  else
    iface->delete_async (self, connection, resource, cancellable, callback, data);
}
gboolean
gcal_conference_provider_delete_finish (GcalConferenceProvider *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_provider_delete_async, FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

void
gcal_conference_provider_reconcile_async (GcalConferenceProvider *self, GcalConferenceConnection *connection, const GcalConferenceRequest *request, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  GcalConferenceProviderInterface *iface = GCAL_CONFERENCE_PROVIDER_GET_IFACE (self);
  if (reject_cancelled (self, cancellable, callback, data, gcal_conference_provider_reconcile_async))
    return;
  if (g_strcmp0 (gcal_conference_provider_get_id (self), gcal_conference_connection_get_provider (connection)) != 0)
    reject (self, cancellable, callback, data, gcal_conference_provider_reconcile_async, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  else if (!iface->reconcile_async || !(gcal_conference_provider_get_capabilities (self) & GCAL_CONFERENCE_CAPABILITY_RECONCILE_CREATE))
    reject (self, cancellable, callback, data, gcal_conference_provider_reconcile_async, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  else
    iface->reconcile_async (self, connection, request, cancellable, callback, data);
}
GcalConferenceResource *
gcal_conference_provider_reconcile_finish (GcalConferenceProvider *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_provider_reconcile_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}
