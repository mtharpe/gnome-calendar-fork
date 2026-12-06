/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-manager.h"
#include <adwaita.h>
G_BEGIN_DECLS

typedef enum
{
  GCAL_CONFERENCE_MEETING_UNCHECKED,
  GCAL_CONFERENCE_MEETING_CHECKING,
  /* The calendar returned the event. */
  GCAL_CONFERENCE_MEETING_PRESENT,
  /* Not found by an online calendar (OBJECT_NOT_FOUND); see check_owned_finish for its limit. */
  GCAL_CONFERENCE_MEETING_LEFTOVER,
  /* The calendar could not be asked or did not answer; never a leftover. */
  GCAL_CONFERENCE_MEETING_UNREACHABLE,
  /* Not returned by an online server calendar, whose miss is no proof (#39):
   * shown and listed like a leftover, but never called "not found". */
  GCAL_CONFERENCE_MEETING_UNCONFIRMED,
} GcalConferenceMeetingStatus;

/* The Zoom meetings Calendar created with one identity, with the result of
 * the latest calendar check for each. Shared by the account page (count and
 * leftover summary) and the meetings page (the list). Never deletes. */
#define GCAL_TYPE_CONFERENCE_MEETINGS (gcal_conference_meetings_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceMeetings, gcal_conference_meetings, GCAL, CONFERENCE_MEETINGS, GObject)
GcalConferenceMeetings *gcal_conference_meetings_new (GcalConferenceManager *manager, const char *connection_uuid);
/* Records currently listed (GcalConferenceOwned *), in store order. Emits "changed" when it or a status changes. */
GPtrArray *gcal_conference_meetings_get_records (GcalConferenceMeetings *);
gboolean gcal_conference_meetings_get_load_failed (GcalConferenceMeetings *);
GcalConferenceMeetingStatus gcal_conference_meetings_get_status (GcalConferenceMeetings *, const GcalConferenceOwned *);
guint gcal_conference_meetings_count_status (GcalConferenceMeetings *, GcalConferenceMeetingStatus);
/* The warning for meetings the calendars did not return (leftovers and
 * unconfirmed ones), or NULL when there are none. Free with g_free. */
char *gcal_conference_meetings_dup_missing_text (GcalConferenceMeetings *);
/* Checks every listed meeting that has never been checked, one at a time. */
void gcal_conference_meetings_check_all (GcalConferenceMeetings *);
/* Re-checks one meeting; the result is its new status. */
void gcal_conference_meetings_check_async (GcalConferenceMeetings *, const GcalConferenceOwned *, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceMeetingStatus gcal_conference_meetings_check_finish (GcalConferenceMeetings *, GAsyncResult *, GError **);
/* TRUE while a check is running or queued. */
gboolean gcal_conference_meetings_is_busy (GcalConferenceMeetings *);
/* Stops queued and running checks (their meetings return to unchecked). */
void gcal_conference_meetings_cancel (GcalConferenceMeetings *);

#define GCAL_TYPE_CONFERENCE_MEETINGS_PAGE (gcal_conference_meetings_page_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceMeetingsPage, gcal_conference_meetings_page, GCAL, CONFERENCE_MEETINGS_PAGE, AdwNavigationPage)
GtkWidget *gcal_conference_meetings_page_new (GcalConferenceManager *manager, GcalConferenceMeetings *meetings);
G_END_DECLS
