/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "gcal-conference-credentials.h"

typedef struct
{
  GcalConferenceCredentials parent_instance;
  GHashTable *secrets;
  gboolean locked;
} TestCredentials;

typedef GcalConferenceCredentialsClass TestCredentialsClass;
G_DEFINE_TYPE (TestCredentials, test_credentials, GCAL_TYPE_CONFERENCE_CREDENTIALS)

static char *
attributes_key (GHashTable *attributes)
{
  return g_strdup_printf ("%s/%s/%s/%s/%s",
                          (char *) g_hash_table_lookup (attributes, "application"),
                          (char *) g_hash_table_lookup (attributes, "connection"),
                          (char *) g_hash_table_lookup (attributes, "provider"),
                          (char *) g_hash_table_lookup (attributes, "issuer"),
                          (char *) g_hash_table_lookup (attributes, "subject"));
}

static void
test_credentials_read (GcalConferenceCredentials *credentials,
                       GHashTable                *attributes,
                       GCancellable              *cancellable,
                       GAsyncReadyCallback        callback,
                       gpointer                   data)
{
  TestCredentials *self = (TestCredentials *) credentials;
  g_autofree char *key = attributes_key (attributes);
  g_autoptr (GTask) task = g_task_new (credentials, cancellable, callback, data);

  if (self->locked)
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Test keyring locked");
  else
    g_task_return_pointer (task, g_strdup (g_hash_table_lookup (self->secrets, key)), g_free);
}

static void
test_credentials_write (GcalConferenceCredentials *credentials,
                        GHashTable                *attributes,
                        const char                *secret,
                        GCancellable              *cancellable,
                        GAsyncReadyCallback        callback,
                        gpointer                   data)
{
  TestCredentials *self = (TestCredentials *) credentials;
  g_autofree char *key = attributes_key (attributes);
  g_autoptr (GTask) task = g_task_new (credentials, cancellable, callback, data);

  if (self->locked)
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Test keyring locked");
  else
    {
      if (secret)
        g_hash_table_replace (self->secrets, g_strdup (key), g_strdup (secret));
      else
        g_hash_table_remove (self->secrets, key);
      g_task_return_boolean (task, TRUE);
    }
}

static void
test_credentials_finalize (GObject *object)
{
  g_hash_table_unref (((TestCredentials *) object)->secrets);
  G_OBJECT_CLASS (test_credentials_parent_class)->finalize (object);
}

static void
test_credentials_class_init (TestCredentialsClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = test_credentials_finalize;
  klass->read_async = test_credentials_read;
  klass->write_async = test_credentials_write;
}

static void
test_credentials_init (TestCredentials *self)
{
  self->secrets = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
}

static void
completed (GObject *source, GAsyncResult *result, gpointer data)
{
  GAsyncResult **out = data;
  *out = g_object_ref (result);
}

static GAsyncResult *
await_result (GAsyncResult **result)
{
  while (!*result)
    g_main_context_iteration (NULL, TRUE);
  return g_steal_pointer (result);
}

static GcalConferenceConnection *
connection_new (const char *uuid, const char *subject, const char *issuer)
{
  return gcal_conference_connection_new (uuid, "teams", subject, issuer,
                                         "same@example.com", "Same label", NULL);
}

static void
credential_isolation_and_rotation (void)
{
  g_autoptr (GcalConferenceCredentials) credentials = g_object_new (test_credentials_get_type (), NULL);
  TestCredentials *backend = (TestCredentials *) credentials;
  g_autoptr (GcalConferenceConnection) a = connection_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", "a", "tenant-a");
  g_autoptr (GcalConferenceConnection) b = connection_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "b", "tenant-a");
  g_autoptr (GcalConferenceConnection) other_tenant = connection_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", "a", "tenant-b");
  g_autoptr (GcalConferenceTokens) tokens = gcal_conference_tokens_new ("access-one", "refresh-one", 1900000000, "meeting-scope");
  g_autoptr (GcalConferenceTokens) loaded = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  GAsyncResult *pending = NULL;
  g_autoptr (GError) error = NULL;

  gcal_conference_credentials_replace_async (credentials, a, tokens, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_credentials_replace_finish (credentials, result, &error));
  g_assert_no_error (error);
  g_clear_object (&result);

  gcal_conference_credentials_load_async (credentials, a, NULL, completed, &pending);
  result = await_result (&pending);
  loaded = gcal_conference_credentials_load_finish (credentials, result, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (loaded->access_token, ==, "access-one");
  g_assert_cmpstr (loaded->refresh_token, ==, "refresh-one");
  g_assert_cmpint (loaded->expires_at, ==, 1900000000);
  g_clear_object (&result);
  g_clear_pointer (&loaded, gcal_conference_tokens_free);

  gcal_conference_credentials_load_async (credentials, b, NULL, completed, &pending);
  result = await_result (&pending);
  loaded = gcal_conference_credentials_load_finish (credentials, result, &error);
  g_assert_null (loaded);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
  g_clear_error (&error);
  g_clear_object (&result);

  gcal_conference_credentials_load_async (credentials, other_tenant, NULL, completed, &pending);
  result = await_result (&pending);
  loaded = gcal_conference_credentials_load_finish (credentials, result, &error);
  g_assert_null (loaded);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
  g_clear_error (&error);
  g_clear_object (&result);

  backend->locked = TRUE;
  g_clear_pointer (&tokens, gcal_conference_tokens_free);
  tokens = gcal_conference_tokens_new ("access-two", "refresh-two", 1900000100, "meeting-scope");
  gcal_conference_credentials_replace_async (credentials, a, tokens, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_false (gcal_conference_credentials_replace_finish (credentials, result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_clear_error (&error);
  g_clear_object (&result);

  gcal_conference_credentials_load_async (credentials, a, NULL, completed, &pending);
  result = await_result (&pending);
  loaded = gcal_conference_credentials_load_finish (credentials, result, &error);
  g_assert_null (loaded);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_clear_error (&error);
  g_clear_object (&result);
  backend->locked = FALSE;

  gcal_conference_credentials_load_async (credentials, a, NULL, completed, &pending);
  result = await_result (&pending);
  loaded = gcal_conference_credentials_load_finish (credentials, result, &error);
  g_assert_cmpstr (loaded->refresh_token, ==, "refresh-one");
  g_clear_pointer (&loaded, gcal_conference_tokens_free);
  g_clear_object (&result);

  gcal_conference_credentials_replace_async (credentials, a, tokens, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_credentials_replace_finish (credentials, result, &error));
  g_clear_object (&result);
  gcal_conference_credentials_load_async (credentials, a, NULL, completed, &pending);
  result = await_result (&pending);
  loaded = gcal_conference_credentials_load_finish (credentials, result, &error);
  g_assert_cmpstr (loaded->refresh_token, ==, "refresh-two");
  g_clear_pointer (&loaded, gcal_conference_tokens_free);
  g_clear_object (&result);

  gcal_conference_credentials_remove_async (credentials, a, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_credentials_remove_finish (credentials, result, &error));
  g_clear_object (&result);
  gcal_conference_credentials_load_async (credentials, a, NULL, completed, &pending);
  result = await_result (&pending);
  loaded = gcal_conference_credentials_load_finish (credentials, result, &error);
  g_assert_null (loaded);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
}

static void
malformed_secret_is_not_disclosed (void)
{
  g_autoptr (GcalConferenceCredentials) credentials = g_object_new (test_credentials_get_type (), NULL);
  TestCredentials *backend = (TestCredentials *) credentials;
  g_autoptr (GcalConferenceConnection) connection = connection_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", "a", "tenant-a");
  g_autoptr (GcalConferenceTokens) tokens = gcal_conference_tokens_new ("access-secret", "refresh-secret", 1, "scope");
  g_autoptr (GcalConferenceTokens) loaded = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  GAsyncResult *pending = NULL;
  GHashTableIter iter;
  gpointer key;

  gcal_conference_credentials_replace_async (credentials, connection, tokens, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_credentials_replace_finish (credentials, result, NULL));
  g_clear_object (&result);
  g_hash_table_iter_init (&iter, backend->secrets);
  g_assert_true (g_hash_table_iter_next (&iter, &key, NULL));
  g_hash_table_replace (backend->secrets, g_strdup (key), g_strdup ("malformed-access-secret"));
  gcal_conference_credentials_load_async (credentials, connection, NULL, completed, &pending);
  result = await_result (&pending);
  loaded = gcal_conference_credentials_load_finish (credentials, result, &error);
  g_assert_null (loaded);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_assert_null (strstr (error->message, "access-secret"));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/conferencing/credentials/isolation-and-rotation", credential_isolation_and_rotation);
  g_test_add_func ("/conferencing/credentials/malformed-secret-redacted", malformed_secret_is_not_disclosed);
  return g_test_run ();
}
