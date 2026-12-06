/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-auth-http.h"
#include "gcal-conference-provider.h"
G_BEGIN_DECLS
#define GCAL_ZOOM_SCOPES "user:read:user meeting:write:meeting meeting:read:meeting meeting:update:meeting meeting:delete:meeting"
GcalConferenceProvider *gcal_conference_zoom_new (GcalConferenceHttp *, GcalConferenceCredentials *);
/* Explicit registration metadata also supports isolated protocol fixtures.
 * Production registry uses compiled IDs and a live-verification build flag. */
GcalConferenceProvider *gcal_conference_zoom_new_full (GcalConferenceHttp *, GcalConferenceCredentials *, GcalConferenceOAuth *, const char *public_client_id, const char *redirect_uri, gboolean live_verified);
gboolean gcal_conference_zoom_register_oauth (GcalConferenceOAuth *, const char *public_client_id, const char *redirect_uri, gboolean live_verified, GError **);
G_END_DECLS
