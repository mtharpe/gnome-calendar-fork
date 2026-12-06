/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "config.h"
#include "gcal-conference-credentials.h"

#include <libsecret/secret.h>

static const SecretSchema schema = {
  .name = "org.gnome.Calendar.ConferenceIdentity",
  .flags = SECRET_SCHEMA_NONE,
  .attributes = {
    { "application", SECRET_SCHEMA_ATTRIBUTE_STRING },
    { "connection", SECRET_SCHEMA_ATTRIBUTE_STRING },
    { "provider", SECRET_SCHEMA_ATTRIBUTE_STRING },
    { "issuer", SECRET_SCHEMA_ATTRIBUTE_STRING },
    { "subject", SECRET_SCHEMA_ATTRIBUTE_STRING },
    { NULL, 0 },
  },
};

G_DEFINE_TYPE (GcalConferenceCredentials, gcal_conference_credentials, G_TYPE_OBJECT)

static void
clear_secret (char *secret)
{
  if (secret)
    {
      volatile char *p = secret;
      gsize length = strlen (secret);

      while (length--)
        *p++ = 0;
      g_free (secret);
    }
}

GcalConferenceTokens *
gcal_conference_tokens_new (const char *access,
                            const char *refresh,
                            gint64      expires_at,
                            const char *scopes)
{
  GcalConferenceTokens *tokens = g_new0 (GcalConferenceTokens, 1);

  tokens->access_token = g_strdup (access);
  tokens->refresh_token = g_strdup (refresh ? refresh : "");
  tokens->expires_at = expires_at;
  tokens->scopes = g_strdup (scopes ? scopes : "");
  return tokens;
}

void
gcal_conference_tokens_free (GcalConferenceTokens *tokens)
{
  if (!tokens)
    return;
  clear_secret (tokens->access_token);
  clear_secret (tokens->refresh_token);
  g_free (tokens->scopes);
  g_free (tokens);
}

static GHashTable *
connection_attributes (GcalConferenceConnection *connection)
{
  GHashTable *attributes = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);

  g_hash_table_insert (attributes, g_strdup ("application"), g_strdup (APPLICATION_ID));
  g_hash_table_insert (attributes, g_strdup ("connection"), g_strdup (gcal_conference_connection_get_uuid (connection)));
  g_hash_table_insert (attributes, g_strdup ("provider"), g_strdup (gcal_conference_connection_get_provider (connection)));
  g_hash_table_insert (attributes, g_strdup ("issuer"), g_strdup (gcal_conference_connection_get_issuer (connection)));
  g_hash_table_insert (attributes, g_strdup ("subject"), g_strdup (gcal_conference_connection_get_subject (connection)));
  return attributes;
}

static void
password_read_cb (GObject      *source,
                  GAsyncResult *result,
                  gpointer      data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  char *password = secret_password_lookup_finish (result, &error);

  if (error)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    {
      g_task_return_pointer (task, g_strdup (password), (GDestroyNotify) clear_secret);
      secret_password_free (password);
    }
}

static void
password_written_cb (GObject      *source,
                     GAsyncResult *result,
                     gpointer      data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  gboolean success;

  success = secret_password_store_finish (result, &error);
  if (error)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_boolean (task, success);
}

static void
password_removed_cb (GObject      *source,
                     GAsyncResult *result,
                     gpointer      data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;

  secret_password_clear_finish (result, &error);
  if (error)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_boolean (task, TRUE); /* Removal is idempotent. */
}

static void
secret_read_async (GcalConferenceCredentials *self,
                    GHashTable                *attributes,
                    GCancellable              *cancellable,
                    GAsyncReadyCallback        callback,
                    gpointer                   data)
{
  GTask *task = g_task_new (self, cancellable, callback, data);

  secret_password_lookupv (&schema, attributes, cancellable, password_read_cb, task);
}

static void
secret_write_async (GcalConferenceCredentials *self,
                     GHashTable                *attributes,
                     const char                *secret,
                     GCancellable              *cancellable,
                     GAsyncReadyCallback        callback,
                     gpointer                   data)
{
  GTask *task = g_task_new (self, cancellable, callback, data);

  /* A cancellation after a successful keyring write must not turn the result
   * into "not stored": the owner must know whether credentials were persisted. */
  g_task_set_check_cancellable (task, FALSE);
  if (secret)
    secret_password_storev (&schema, attributes, SECRET_COLLECTION_DEFAULT,
                             "Calendar conference connection", secret, cancellable,
                             password_written_cb, task);
  else
    secret_password_clearv (&schema, attributes, cancellable, password_removed_cb, task);
}

static void
gcal_conference_credentials_class_init (GcalConferenceCredentialsClass *klass)
{
  klass->read_async = secret_read_async;
  klass->write_async = secret_write_async;
}

static void
gcal_conference_credentials_init (GcalConferenceCredentials *self)
{
}

GcalConferenceCredentials *
gcal_conference_credentials_new (void)
{
  return g_object_new (GCAL_TYPE_CONFERENCE_CREDENTIALS, NULL);
}

static void
load_ready_cb (GObject      *source,
               GAsyncResult *result,
               gpointer      data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) value = NULL;
  char *encoded = g_task_propagate_pointer (G_TASK (result), &error);
  const char *access, *refresh, *scopes;
  gint64 expires_at;

  if (error)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  if (!encoded)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED,
                               "Sign in to this conference connection");
      return;
    }
  value = g_variant_parse (G_VARIANT_TYPE ("(ssxs)"), encoded, NULL, NULL, NULL);
  clear_secret (encoded);
  if (!value)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE,
                               "Invalid stored conference credentials");
      return;
    }
  g_variant_get (value, "(&s&sx&s)", &access, &refresh, &expires_at, &scopes);
  if (!*access || expires_at < 0)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE,
                               "Invalid stored conference credentials");
      return;
    }
  g_task_return_pointer (task, gcal_conference_tokens_new (access, refresh, expires_at, scopes),
                         (GDestroyNotify) gcal_conference_tokens_free);
}

void
gcal_conference_credentials_load_async (GcalConferenceCredentials *self,
                                        GcalConferenceConnection  *connection,
                                        GCancellable              *cancellable,
                                        GAsyncReadyCallback        callback,
                                        gpointer                   data)
{
  g_autoptr (GHashTable) attributes = connection_attributes (connection);
  GTask *task = g_task_new (self, cancellable, callback, data);

  g_task_set_source_tag (task, gcal_conference_credentials_load_async);
  GCAL_CONFERENCE_CREDENTIALS_GET_CLASS (self)->read_async (self, attributes, cancellable, load_ready_cb, task);
}

GcalConferenceTokens *
gcal_conference_credentials_load_finish (GcalConferenceCredentials *self,
                                         GAsyncResult              *result,
                                         GError                   **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_credentials_load_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

static void
write_ready_cb (GObject      *source,
                GAsyncResult *result,
                gpointer      data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  gboolean success = g_task_propagate_boolean (G_TASK (result), &error);

  if (error)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_boolean (task, success);
}

void
gcal_conference_credentials_replace_async (GcalConferenceCredentials  *self,
                                           GcalConferenceConnection   *connection,
                                           const GcalConferenceTokens *tokens,
                                           GCancellable               *cancellable,
                                           GAsyncReadyCallback         callback,
                                           gpointer                    data)
{
  g_autoptr (GHashTable) attributes = connection_attributes (connection);
  g_autoptr (GVariant) value = NULL;
  char *encoded;
  GTask *task = g_task_new (self, cancellable, callback, data);

  g_task_set_source_tag (task, gcal_conference_credentials_replace_async);
  g_task_set_check_cancellable (task, FALSE);
  if (!tokens || !tokens->access_token || !*tokens->access_token ||
      !g_utf8_validate (tokens->access_token, -1, NULL) ||
      !tokens->refresh_token || !g_utf8_validate (tokens->refresh_token, -1, NULL) ||
      !tokens->scopes || !g_utf8_validate (tokens->scopes, -1, NULL) || tokens->expires_at < 0)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE,
                               "Invalid conference credentials");
      g_object_unref (task);
      return;
    }
  value = g_variant_ref_sink (g_variant_new ("(ssxs)", tokens->access_token, tokens->refresh_token,
                                             tokens->expires_at, tokens->scopes));
  encoded = g_variant_print (value, TRUE);
  g_task_set_task_data (task, encoded, (GDestroyNotify) clear_secret);
  GCAL_CONFERENCE_CREDENTIALS_GET_CLASS (self)->write_async (self, attributes, encoded, cancellable, write_ready_cb, task);
}

gboolean
gcal_conference_credentials_replace_finish (GcalConferenceCredentials *self,
                                            GAsyncResult              *result,
                                            GError                   **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_credentials_replace_async, FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

void
gcal_conference_credentials_remove_async (GcalConferenceCredentials *self,
                                          GcalConferenceConnection  *connection,
                                          GCancellable              *cancellable,
                                          GAsyncReadyCallback        callback,
                                          gpointer                   data)
{
  g_autoptr (GHashTable) attributes = connection_attributes (connection);
  GTask *task = g_task_new (self, cancellable, callback, data);

  g_task_set_source_tag (task, gcal_conference_credentials_remove_async);
  g_task_set_check_cancellable (task, FALSE);
  GCAL_CONFERENCE_CREDENTIALS_GET_CLASS (self)->write_async (self, attributes, NULL, cancellable, write_ready_cb, task);
}

gboolean
gcal_conference_credentials_remove_finish (GcalConferenceCredentials *self,
                                           GAsyncResult              *result,
                                           GError                   **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_credentials_remove_async, FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}
