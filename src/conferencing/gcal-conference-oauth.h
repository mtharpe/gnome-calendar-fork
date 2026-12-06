/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-credentials.h"
#include "gcal-conference-http.h"
#include "gcal-conference-store.h"

G_BEGIN_DECLS
/* Only the compiled provider registry registers metadata. Identity is obtained
 * from this provider's authenticated HTTPS endpoint, never an unverified JWT.
 * Numeric loopback HTTP endpoints also support isolated protocol tests. */
typedef struct
{
  const char *provider_id;
  const char *client_id;
  const char *authorization_uri;
  const char *token_uri;
  const char *identity_uri;
  const char *issuer;
  const char *subject_member;
  const char *email_member;
  const char *name_member;
  const char *redirect_uri;
  const char *scopes;
  const char *organization_uri; /* Optional authenticated Graph tenant endpoint. */
} GcalConferenceOAuthConfig;

#define GCAL_TYPE_CONFERENCE_OAUTH (gcal_conference_oauth_get_type ())
G_DECLARE_DERIVABLE_TYPE (GcalConferenceOAuth, gcal_conference_oauth, GCAL, CONFERENCE_OAUTH, GObject)
struct _GcalConferenceOAuthClass
{
  GObjectClass parent_class;
  /* Browser-launch double returns a boolean GTask. */
  void (*launch_async) (GcalConferenceOAuth *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
};
GcalConferenceOAuth *gcal_conference_oauth_new (GcalConferenceHttp *, GcalConferenceCredentials *, GcalConferenceStore *);
gboolean gcal_conference_oauth_register (GcalConferenceOAuth *, const GcalConferenceOAuthConfig *, GError **);
gboolean gcal_conference_oauth_is_configured (GcalConferenceOAuth *, const char *provider_id);
void gcal_conference_oauth_connect_async (GcalConferenceOAuth *, const char *provider_id, const char *nullable_existing_uuid, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceConnection *gcal_conference_oauth_connect_finish (GcalConferenceOAuth *, GAsyncResult *, GError **);
void gcal_conference_oauth_refresh_async (GcalConferenceOAuth *, GcalConferenceConnection *, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceTokens *gcal_conference_oauth_refresh_finish (GcalConferenceOAuth *, GAsyncResult *, GError **);
void gcal_conference_oauth_disconnect_async (GcalConferenceOAuth *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_oauth_disconnect_finish (GcalConferenceOAuth *, GAsyncResult *, GError **);
G_END_DECLS
