/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <libecal/libecal.h>
#include <libedataserver/libedataserver.h>

#include "gcal-conference-types.h"

G_BEGIN_DECLS

/* Serializes a one-off timed VEVENT without modifying snapshot. Unsupported ICS
 * semantics fail with G_IO_ERROR_NOT_SUPPORTED before any remote mutation.
 * Graph UPDATE omits read-only attendee status; callers must first ensure the
 * editor did not change those response states (the calendar service does so).
 * Google creates require conferenceDataVersion=1 on the HTTP request.
 * Graph PATCH deliberately omits body and rejects nonempty DESCRIPTION: callers
 * may remove an unchanged description from their disposable snapshot, but must
 * reject edits until they can preserve the complete server meeting body.
 */
GBytes *gcal_conference_calendar_payload_new (const char    *provider_id,
                                            ECalComponent *snapshot,
                                            const char    *operation_uuid,
                                            gboolean       creating,
                                            GError       **error);

/* Caller must first prove source belongs to the chosen authenticated account.
 * Returns the exact selected calendar ID, never a guessed/default calendar.
 */
char *gcal_conference_calendar_payload_dup_calendar_id (const char  *provider_id,
                                                       ESource     *source,
                                                       GError     **error);

/* The check behind an error either function above returned (#77): NONE for
 * any other error, UNSPECIFIED for a refusal it cannot name. */
GcalConferenceRefusal gcal_conference_calendar_payload_get_refusal (const GError *error);

G_END_DECLS
