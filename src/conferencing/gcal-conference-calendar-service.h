/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-provider.h"
#include "gcal-conference-workstation.h"
#include <libecal/libecal.h>
G_BEGIN_DECLS
#define GCAL_TYPE_CONFERENCE_CALENDAR_SERVICE (gcal_conference_calendar_service_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceCalendarService, gcal_conference_calendar_service, GCAL, CONFERENCE_CALENDAR_SERVICE, GObject)
typedef struct
{
  GcalConferenceResource *resource;
  char *event_uid;
} GcalConferenceCalendarReceipt;
void gcal_conference_calendar_receipt_free (GcalConferenceCalendarReceipt *);
GcalConferenceCalendarReceipt *gcal_conference_calendar_receipt_copy (const GcalConferenceCalendarReceipt *);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GcalConferenceCalendarReceipt, gcal_conference_calendar_receipt_free)
GcalConferenceCalendarService *gcal_conference_calendar_service_new (const char *, GcalConferenceWorkstation *, gboolean);
GcalConferenceWorkstation *gcal_conference_calendar_service_get_auth (GcalConferenceCalendarService *);
/* Snapshots remain immutable. Identical notes and unchanged Graph attendee
 * collections are omitted from PATCH to preserve server conference data and
 * responses. Attempts to edit read-only Graph response states are rejected. */
void gcal_conference_calendar_service_save_async (GcalConferenceCalendarService *, GcalConferenceConnection *, const char *account_key, ESource *, ECalComponent *desired, ECalComponent *nullable_before, const GcalConferenceResource *nullable_previous, const char *operation_uuid, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceCalendarReceipt *gcal_conference_calendar_service_save_finish (GcalConferenceCalendarService *, GAsyncResult *, GError **);
void gcal_conference_calendar_service_remove_async (GcalConferenceCalendarService *, GcalConferenceConnection *, const char *account_key, ESource *, const GcalConferenceResource *, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_calendar_service_remove_finish (GcalConferenceCalendarService *, GAsyncResult *, GError **);
void gcal_conference_calendar_service_cancel_occurrence_async (GcalConferenceCalendarService *, GcalConferenceConnection *, const char *account_key, ESource *, const GcalConferenceResource *series, const char *occurrence, GCancellable *, GAsyncReadyCallback, gpointer);
void gcal_conference_calendar_service_update_occurrence_async (GcalConferenceCalendarService *, GcalConferenceConnection *, const char *account_key, ESource *, const GcalConferenceResource *series, const char *occurrence, ECalComponent *desired, const char *operation_uuid, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_calendar_service_update_occurrence_finish (GcalConferenceCalendarService *, GAsyncResult *, GError **);
G_END_DECLS
