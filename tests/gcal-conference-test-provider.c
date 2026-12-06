/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-test-provider.h"
typedef struct
{
  GObject parent_instance;
  GcalConferenceCapabilities capabilities;
  guint calls;
  guint deletes;
  guint updates;
  gboolean delayed;
  gint failure_code;
  GcalConferenceRefusal failure_refusal;
  gint reconcile_failure_code;
  GcalConferenceRefusal reconcile_failure_refusal;
  gboolean fail_delete;
  GcalConferenceResource *last_deleted;
  GcalConferenceRequest *last_reconcile;
  GTask *pending;
  char *create_remote_id;
} TestConferenceProvider;
typedef GObjectClass TestConferenceProviderClass;
static void provider_iface_init (GcalConferenceProviderInterface *iface);
G_DEFINE_TYPE_WITH_CODE (TestConferenceProvider, test_conference_provider, G_TYPE_OBJECT, G_IMPLEMENT_INTERFACE (GCAL_TYPE_CONFERENCE_PROVIDER, provider_iface_init))
static const char *
get_id (GcalConferenceProvider *self)
{
  return "zoom";
}
static GcalConferenceCapabilities
get_caps (GcalConferenceProvider *self)
{
  return ((TestConferenceProvider *) self)->capabilities;
}
static void
create (GcalConferenceProvider *provider, GcalConferenceConnection *connection, const GcalConferenceRequest *request, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (provider, cancel, callback, data);
  ((TestConferenceProvider *) provider)->calls++;
  g_task_set_source_tag (task, gcal_conference_provider_create_async);
  g_task_set_task_data (task, g_object_ref (connection), g_object_unref);
  ((TestConferenceProvider *) provider)->pending = g_object_ref (task);
  if (!((TestConferenceProvider *) provider)->delayed)
    gcal_test_conference_provider_complete_create (provider, TRUE);
}
void
gcal_test_conference_provider_complete_create (GcalConferenceProvider *provider, gboolean success)
{
  TestConferenceProvider *self = (TestConferenceProvider *) provider;
  g_autoptr (GTask) task = g_steal_pointer (&self->pending);
  GcalConferenceConnection *connection = g_task_get_task_data (task);
  if (self->failure_code >= 0)
    {
      gint code = self->failure_code;
      self->failure_code = -1;
      gcal_conference_task_set_refusal (task, self->failure_refusal);
      self->failure_refusal = GCAL_CONFERENCE_REFUSAL_NONE;
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, code, "Request rejected before meeting creation");
    }
  else if (!success)
    g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Create reply lost");
  else
    g_task_return_pointer (task, gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (connection), gcal_conference_connection_get_subject (connection), gcal_conference_connection_get_issuer (connection), self->create_remote_id ? self->create_remote_id : "owned-resource", "https://zoom.us/j/123", NULL), (GDestroyNotify) gcal_conference_resource_free);
}
/* Make create return this remote meeting ID, e.g. one the account already owns. */
void
gcal_test_conference_provider_set_create_remote_id (GcalConferenceProvider *provider, const char *remote_id)
{
  TestConferenceProvider *self = (TestConferenceProvider *) provider;
  g_free (self->create_remote_id);
  self->create_remote_id = g_strdup (remote_id);
}
void
gcal_test_conference_provider_delay_create (GcalConferenceProvider *provider)
{
  ((TestConferenceProvider *) provider)->delayed = TRUE;
}
guint
gcal_test_conference_provider_get_deletes (GcalConferenceProvider *provider)
{
  return ((TestConferenceProvider *) provider)->deletes;
}

static void
remove_resource (GcalConferenceProvider *provider, GcalConferenceConnection *connection, const GcalConferenceResource *resource, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (provider, cancel, callback, data);
  ((TestConferenceProvider *) provider)->calls++;
  ((TestConferenceProvider *) provider)->deletes++;
  g_task_set_source_tag (task, gcal_conference_provider_delete_async);
  TestConferenceProvider *self = (TestConferenceProvider *) provider;
  g_clear_pointer (&self->last_deleted, gcal_conference_resource_free);
  self->last_deleted = gcal_conference_resource_copy (resource);
  if (self->fail_delete)
    { self->fail_delete = FALSE; g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Delete reply lost"); }
  else g_task_return_boolean (task, TRUE);
}
static void
update_resource (GcalConferenceProvider *provider, GcalConferenceConnection *connection, const GcalConferenceRequest *request, const GcalConferenceResource *resource, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (provider, cancel, callback, data);
  ((TestConferenceProvider *) provider)->calls++;
  ((TestConferenceProvider *) provider)->updates++;
  g_task_set_source_tag (task, gcal_conference_provider_update_async);
  g_task_return_pointer (task, gcal_conference_resource_copy (resource), (GDestroyNotify) gcal_conference_resource_free);
}
guint
gcal_test_conference_provider_get_updates (GcalConferenceProvider *provider)
{
  return ((TestConferenceProvider *) provider)->updates;
}

static void
reconcile_resource (GcalConferenceProvider *provider, GcalConferenceConnection *connection, const GcalConferenceRequest *request, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  TestConferenceProvider *self = (TestConferenceProvider *) provider;
  g_autoptr (GTask) task = g_task_new (provider, cancel, callback, data);
  g_clear_pointer (&self->last_reconcile, gcal_conference_request_free);
  self->last_reconcile = gcal_conference_request_copy (request);
  self->calls++;
  g_task_set_source_tag (task, gcal_conference_provider_reconcile_async);
  if (self->reconcile_failure_code >= 0)
    {
      gint code = self->reconcile_failure_code;
      self->reconcile_failure_code = -1;
      gcal_conference_task_set_refusal (task, self->reconcile_failure_refusal);
      self->reconcile_failure_refusal = GCAL_CONFERENCE_REFUSAL_NONE;
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, code, "Request rejected while looking for the meeting");
      return;
    }
  g_task_return_pointer (task, gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (connection), gcal_conference_connection_get_subject (connection), gcal_conference_connection_get_issuer (connection), "owned-resource", "https://zoom.us/j/123", NULL), (GDestroyNotify) gcal_conference_resource_free);
}
GcalConferenceRequest *
gcal_test_conference_provider_dup_reconcile_request (GcalConferenceProvider *provider)
{
  TestConferenceProvider *self = (TestConferenceProvider *) provider;
  return self->last_reconcile ? gcal_conference_request_copy (self->last_reconcile) : NULL;
}
static void
provider_finalize (GObject *object)
{
  g_clear_pointer (&((TestConferenceProvider *) object)->last_deleted, gcal_conference_resource_free);
  g_clear_pointer (&((TestConferenceProvider *) object)->create_remote_id, g_free);
  g_clear_pointer (&((TestConferenceProvider *) object)->last_reconcile, gcal_conference_request_free);
  G_OBJECT_CLASS (test_conference_provider_parent_class)->finalize (object);
}

static void
provider_iface_init (GcalConferenceProviderInterface *iface)
{
  iface->get_id = get_id;
  iface->get_capabilities = get_caps;
  iface->create_async = create;
  iface->delete_async = remove_resource;
  iface->update_async = update_resource;
  iface->reconcile_async = reconcile_resource;
}
static void
test_conference_provider_class_init (TestConferenceProviderClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = provider_finalize;
}
static void
test_conference_provider_init (TestConferenceProvider *self)
{
  self->failure_code = -1;
  self->reconcile_failure_code = -1;
}
GcalConferenceProvider *
gcal_test_conference_provider_new (GcalConferenceCapabilities capabilities)
{
  TestConferenceProvider *self = g_object_new (test_conference_provider_get_type (), NULL);
  self->capabilities = capabilities;
  return GCAL_CONFERENCE_PROVIDER (self);
}
guint
gcal_test_conference_provider_get_calls (GcalConferenceProvider *self)
{
  return ((TestConferenceProvider *) self)->calls;
}

typedef struct
{
  GcalConferenceHttp parent_instance;
  GPtrArray *requests;
  GQueue replies;
} TestConferenceHttp;
typedef GcalConferenceHttpClass TestConferenceHttpClass;
G_DEFINE_TYPE (TestConferenceHttp, test_conference_http, GCAL_TYPE_CONFERENCE_HTTP)
static void
http_send (GcalConferenceHttp *http, GcalConferenceHttpRequest *request, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  TestConferenceHttp *self = (TestConferenceHttp *) http;
  g_autoptr (GTask) task = g_task_new (http, cancel, callback, data);
  g_ptr_array_add (self->requests, gcal_conference_http_request_ref (request));
  g_task_set_source_tag (task, gcal_conference_http_send_async);
  if (g_queue_is_empty (&self->replies))
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Test service response lost");
  else
    g_task_return_pointer (task, g_queue_pop_head (&self->replies), (GDestroyNotify) gcal_conference_http_response_free);
}
static void
http_finalize (GObject *object)
{
  TestConferenceHttp *self = (TestConferenceHttp *) object;
  g_ptr_array_unref (self->requests);
  g_queue_clear_full (&self->replies, (GDestroyNotify) gcal_conference_http_response_free);
  G_OBJECT_CLASS (test_conference_http_parent_class)->finalize (object);
}
static void
test_conference_http_class_init (TestConferenceHttpClass *klass)
{
  klass->send_async = http_send;
  G_OBJECT_CLASS (klass)->finalize = http_finalize;
}
static void
test_conference_http_init (TestConferenceHttp *self)
{
  self->requests = g_ptr_array_new_with_free_func ((GDestroyNotify) gcal_conference_http_request_unref);
  g_queue_init (&self->replies);
}
GcalConferenceHttp *
gcal_test_conference_http_new (void)
{
  return g_object_new (test_conference_http_get_type (), NULL);
}
void
gcal_test_conference_http_enqueue (GcalConferenceHttp *http, guint status, const char *json)
{
  g_autoptr (GBytes) body = g_bytes_new (json ? json : "", json ? strlen (json) : 0);
  g_queue_push_tail (&((TestConferenceHttp *) http)->replies, gcal_conference_http_response_new (status, NULL, body));
}
guint
gcal_test_conference_http_get_n_requests (GcalConferenceHttp *http)
{
  return ((TestConferenceHttp *) http)->requests->len;
}
const GcalConferenceHttpRequest *
gcal_test_conference_http_get_request (GcalConferenceHttp *http, guint index)
{
  return g_ptr_array_index (((TestConferenceHttp *) http)->requests, index);
}

typedef struct
{
  GcalConferenceCredentials parent_instance;
  GHashTable *secrets;
} TestConferenceCredentials;
typedef GcalConferenceCredentialsClass TestConferenceCredentialsClass;
G_DEFINE_TYPE (TestConferenceCredentials, test_conference_credentials, GCAL_TYPE_CONFERENCE_CREDENTIALS)
static char *
secret_key (GHashTable *attributes)
{
  return g_strdup_printf ("%s|%s|%s|%s|%s", (char *) g_hash_table_lookup (attributes, "application"),
                          (char *) g_hash_table_lookup (attributes, "connection"), (char *) g_hash_table_lookup (attributes, "provider"),
                          (char *) g_hash_table_lookup (attributes, "issuer"), (char *) g_hash_table_lookup (attributes, "subject"));
}
static void
credentials_read (GcalConferenceCredentials *credentials, GHashTable *attributes, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (credentials, cancel, callback, data);
  g_autofree char *key = secret_key (attributes);
  g_task_return_pointer (task, g_strdup (g_hash_table_lookup (((TestConferenceCredentials *) credentials)->secrets, key)), g_free);
}
static void
credentials_write (GcalConferenceCredentials *credentials, GHashTable *attributes, const char *secret, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (credentials, cancel, callback, data);
  g_autofree char *key = secret_key (attributes);
  if (!secret && g_object_get_data (G_OBJECT (credentials), "fail-purge"))
    { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Simulated locked credential store"); return; }
  if (secret)
    g_hash_table_replace (((TestConferenceCredentials *) credentials)->secrets, g_strdup (key), g_strdup (secret));
  else
    g_hash_table_remove (((TestConferenceCredentials *) credentials)->secrets, key);
  g_task_return_boolean (task, TRUE);
}
static void
credentials_finalize (GObject *object)
{
  g_hash_table_unref (((TestConferenceCredentials *) object)->secrets);
  G_OBJECT_CLASS (test_conference_credentials_parent_class)->finalize (object);
}
static void
test_conference_credentials_class_init (TestConferenceCredentialsClass *klass)
{
  klass->read_async = credentials_read;
  klass->write_async = credentials_write;
  G_OBJECT_CLASS (klass)->finalize = credentials_finalize;
}
static void
test_conference_credentials_init (TestConferenceCredentials *self)
{
  self->secrets = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
}
GcalConferenceCredentials *
gcal_test_conference_credentials_new (void)
{
  return g_object_new (test_conference_credentials_get_type (), NULL);
}

void
gcal_test_conference_provider_fail_create_once (GcalConferenceProvider *provider, GcalConferenceError code)
{
  gcal_test_conference_provider_fail_create_once_with_refusal (provider, code, GCAL_CONFERENCE_REFUSAL_NONE);
}
void
gcal_test_conference_provider_fail_create_once_with_refusal (GcalConferenceProvider *provider, GcalConferenceError code,
                                                             GcalConferenceRefusal refusal)
{
  ((TestConferenceProvider *) provider)->failure_code = code;
  ((TestConferenceProvider *) provider)->failure_refusal = refusal;
}

void
gcal_test_conference_provider_fail_delete_once (GcalConferenceProvider *provider)
{
  ((TestConferenceProvider *) provider)->fail_delete = TRUE;
}
GcalConferenceResource *
gcal_test_conference_provider_dup_deleted_resource (GcalConferenceProvider *provider)
{
  return gcal_conference_resource_copy (((TestConferenceProvider *) provider)->last_deleted);
}
/* #77: the next reconcile is refused, naming @refusal. */
void
gcal_test_conference_provider_fail_reconcile_once_with_refusal (GcalConferenceProvider *provider, GcalConferenceError code,
                                                                GcalConferenceRefusal refusal)
{
  ((TestConferenceProvider *) provider)->reconcile_failure_code = code;
  ((TestConferenceProvider *) provider)->reconcile_failure_refusal = refusal;
}
void
gcal_test_conference_provider_set_capabilities (GcalConferenceProvider *provider, GcalConferenceCapabilities capabilities)
{
  ((TestConferenceProvider *) provider)->capabilities = capabilities;
}
