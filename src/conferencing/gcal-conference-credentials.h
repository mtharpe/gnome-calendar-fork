/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "gcal-conference-types.h"

G_BEGIN_DECLS

typedef struct
{
  char *access_token;
  char *refresh_token;
  gint64 expires_at;
  char *scopes;
} GcalConferenceTokens;

GcalConferenceTokens *gcal_conference_tokens_new (const char *, const char *, gint64, const char *);
void gcal_conference_tokens_free (GcalConferenceTokens *tokens);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GcalConferenceTokens, gcal_conference_tokens_free)

#define GCAL_TYPE_CONFERENCE_CREDENTIALS (gcal_conference_credentials_get_type ())
G_DECLARE_DERIVABLE_TYPE (GcalConferenceCredentials, gcal_conference_credentials, GCAL, CONFERENCE_CREDENTIALS, GObject)

struct _GcalConferenceCredentialsClass
{
  GObjectClass parent_class;

  /* Backend results are GTasks: read returns an owned string; write a boolean.
   * NULL secret requests removal. Backends must copy their borrowed inputs. */
  void (*read_async) (GcalConferenceCredentials *, GHashTable *, GCancellable *, GAsyncReadyCallback, gpointer);
  void (*write_async) (GcalConferenceCredentials *, GHashTable *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
};

GcalConferenceCredentials *gcal_conference_credentials_new (void);
void gcal_conference_credentials_load_async (GcalConferenceCredentials *, GcalConferenceConnection *, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceTokens *gcal_conference_credentials_load_finish (GcalConferenceCredentials *, GAsyncResult *, GError **);
void gcal_conference_credentials_replace_async (GcalConferenceCredentials *, GcalConferenceConnection *, const GcalConferenceTokens *, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_credentials_replace_finish (GcalConferenceCredentials *, GAsyncResult *, GError **);
void gcal_conference_credentials_remove_async (GcalConferenceCredentials *, GcalConferenceConnection *, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_credentials_remove_finish (GcalConferenceCredentials *, GAsyncResult *, GError **);

G_END_DECLS
