/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-provider.h"
GcalConferenceProvider *gcal_test_conference_provider_new (GcalConferenceCapabilities capabilities);
guint gcal_test_conference_provider_get_calls (GcalConferenceProvider *);
void gcal_test_conference_provider_delay_create (GcalConferenceProvider *);
void gcal_test_conference_provider_complete_create (GcalConferenceProvider *, gboolean success);
void gcal_test_conference_provider_set_create_remote_id (GcalConferenceProvider *, const char *remote_id);
guint gcal_test_conference_provider_get_deletes (GcalConferenceProvider *);
guint gcal_test_conference_provider_get_updates (GcalConferenceProvider *);
#include "gcal-conference-credentials.h"
#include "gcal-conference-http.h"
GcalConferenceHttp *gcal_test_conference_http_new (void);
void gcal_test_conference_http_enqueue (GcalConferenceHttp *, guint status, const char *json);
guint gcal_test_conference_http_get_n_requests (GcalConferenceHttp *);
const GcalConferenceHttpRequest *gcal_test_conference_http_get_request (GcalConferenceHttp *, guint index);
GcalConferenceCredentials *gcal_test_conference_credentials_new (void);
void gcal_test_conference_provider_fail_create_once (GcalConferenceProvider *, GcalConferenceError);
/* The same, returned with the check behind it, as a provider names it (#59). */
void gcal_test_conference_provider_fail_create_once_with_refusal (GcalConferenceProvider *, GcalConferenceError, GcalConferenceRefusal);
void gcal_test_conference_provider_fail_reconcile_once_with_refusal (GcalConferenceProvider *, GcalConferenceError, GcalConferenceRefusal);
void gcal_test_conference_provider_set_capabilities (GcalConferenceProvider *, GcalConferenceCapabilities);
GcalConferenceRequest *gcal_test_conference_provider_dup_reconcile_request (GcalConferenceProvider *);

void gcal_test_conference_provider_fail_delete_once (GcalConferenceProvider *);
GcalConferenceResource *gcal_test_conference_provider_dup_deleted_resource (GcalConferenceProvider *);
