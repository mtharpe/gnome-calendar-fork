/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-auth-http.h"
#include "gcal-conference-provider.h"
G_BEGIN_DECLS
#define GCAL_MEET_SCOPES "openid email profile https://www.googleapis.com/auth/meetings.space.created"
GcalConferenceProvider *gcal_conference_meet_new (GcalConferenceHttp *, GcalConferenceCredentials *);
GcalConferenceProvider *gcal_conference_meet_new_full (GcalConferenceHttp *, GcalConferenceCredentials *, GcalConferenceOAuth *, const char *public_client_id, const char *redirect_uri, gboolean live_verified);
gboolean gcal_conference_meet_register_oauth (GcalConferenceOAuth *, const char *public_client_id, const char *redirect_uri, gboolean live_verified, GError **);
G_END_DECLS
