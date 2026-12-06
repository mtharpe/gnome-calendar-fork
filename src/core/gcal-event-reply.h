/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "gcal-calendar.h"
#include "gcal-enums.h"
#include "gcal-event.h"
#include "gcal-manager.h"

G_BEGIN_DECLS

/* Errors whose message is written for the user and can be shown as is. */
#define GCAL_EVENT_REPLY_ERROR (gcal_event_reply_error_quark ())
typedef enum
{
  /* The backend did not confirm the save, so the organizer wasn't told. */
  GCAL_EVENT_REPLY_ERROR_NOT_SAVED,
  /* All Events: the series was saved (so the organizer may have been told),
   * but a stored exception wasn't. Re-read the stored state; retrying
   * writes only what is still different. */
  GCAL_EVENT_REPLY_ERROR_PARTIALLY_SAVED,
} GcalEventReplyError;
GQuark gcal_event_reply_error_quark (void);

typedef enum
{
  GCAL_REPLY_SCOPE_THIS,
  GCAL_REPLY_SCOPE_ALL,
} GcalReplyScope;

/* Whether saving the user's PARTSTAT on @calendar reaches the organizer. Replies
 * are delivered by the save itself; nothing calls e_cal_client_send_objects.
 * FALSE for "ews" and "microsoft365" (the calendar source's or its
 * collection's backend): they report CREATE_MESSAGES too, but send a meeting
 * response only from e_cal_client_receive_objects, never on save.
 * Otherwise TRUE when either:
 *  - the calendar is under a "google" collection
 *    (gcal_calendar_dup_collection_backend): Google CalDAV schedules the
 *    reply server-side when the attendee's PARTSTAT changes. This doesn't
 *    depend on the source's ESourceWebdav:calendar-auto-schedule: EDS 3.62
 *    marks SCHEDULE-AGENT=CLIENT only when it saves without
 *    overwrite_existing, i.e. on create (e-cal-backend-caldav.c:1747-1773,
 *    ecb_caldav_save_component_sync), while a reply is a modify, which passes
 *    overwrite_existing = TRUE (e-cal-meta-backend.c:2033). Whether Google
 *    e-mails an external organizer is still pending a live check;
 *  - the opened ECalClient reports E_CAL_STATIC_CAPABILITY_CREATE_MESSAGES.
 *    EDS CalDAV reports it only when the server schedules on save
 *    (auto-schedule with save-schedules).
 * Local, ICS-file and generic CalDAV calendars without scheduling are FALSE.
 * Tests force the capability by wrapping e_client_check_capability. */
gboolean gcal_calendar_can_deliver_replies (GcalCalendar *calendar);

/* @my_addresses: the user's e-mail addresses; attendee and organizer values
 * match them through gcal_address_is_mine (trimmed, without "mailto:",
 * case-insensitive), the same matcher that marks "You" among the invitees. */

/* TRUE when the user is an attendee of @event and not its organizer, and the
 * event's calendar is writable and can deliver replies. On a Google calendar
 * the calendar must also be the user's own: the calendar id in its WebDAV
 * resource path (".../calendars/<id>/..." or ".../<id>/events", URL-decoded)
 * is one of @my_addresses. A reply saved on a shared or delegated calendar
 * would edit someone else's copy instead of replying. */
gboolean gcal_event_can_reply (GcalEvent *event, const gchar * const *my_addresses);

/* The user's PARTSTAT on @event itself (an exception's own value), or
 * GCAL_EVENT_ATTENDEE_PART_NONE when the user isn't an attendee. A missing
 * PARTSTAT is NEEDS-ACTION. */
GcalEventAttendeePartStat gcal_event_get_my_reply (GcalEvent *event, const gchar * const *my_addresses);

/* Whether the user's attendee entry still requests a reply (RSVP=TRUE), even
 * when its PARTSTAT already matches the answer shown in the popover. */
gboolean gcal_event_reply_is_pending (GcalEvent *event, const gchar * const *my_addresses);

/* TRUE when @event belongs to a calendar and has an ATTENDEE entry matching one
 * of @my_addresses. Without a calendar the user's identity cannot be resolved,
 * so calendar-less events are never the user's here, even when
 * gcal_event_get_my_reply() reads a PARTSTAT from their attendee rows: that
 * function does not require a calendar, so the two can differ for one such
 * event. */
gboolean gcal_event_has_my_attendee (GcalEvent *event, const gchar * const *my_addresses);

/* TRUE when @event belongs to a calendar and the user's ATTENDEE entry is
 * DECLINED and the invitation is settled: it doesn't still ask for a reply
 * (RSVP=TRUE, so a DECLINED that carries RSVP isn't an answer yet), and the
 * user isn't the organizer (an organizer's own attendee row says nothing about
 * replying). FALSE when the user isn't an attendee, and for a calendar-less
 * event, whose identity cannot be resolved. An empty or NULL @my_addresses
 * matches nobody. */
gboolean gcal_event_is_declined (GcalEvent *event, const gchar * const *my_addresses);

/* Saves @reply (ACCEPTED, TENTATIVE or DECLINED) as the PARTSTAT of the user's
 * ATTENDEE entries, with RSVP=FALSE, through the manager's write backend. Only
 * those parameters change and SEQUENCE is kept (an attendee reply doesn't bump
 * it in iTIP).
 *  - Non-recurring event: one UPDATE with MOD_ALL.
 *  - Recurring, THIS: the occurrence (stored exception or generated instance)
 *    is updated with MOD_THIS, which writes or updates its exception.
 *  - Recurring, ALL: the master with MOD_ALL, then each stored exception that
 *    lists the user with MOD_THIS, one after the other; stops at the first
 *    failure.
 * Entries already at @reply aren't written; nothing to write is success.
 * A THIS write (an override) drops RRULE, RDATE, EXRULE and EXDATE.
 * Success means every write was GCAL_CALENDAR_WRITE_CONFIRMED. An unknown
 * outcome, any error, or the user missing from the stored copy fails with
 * GCAL_EVENT_REPLY_ERROR_NOT_SAVED; with ALL, once the master write was
 * confirmed a later failure is GCAL_EVENT_REPLY_ERROR_PARTIALLY_SAVED.
 * A cancel can surface as G_IO_ERROR_CANCELLED even after a confirmed write;
 * treat it as dismissal and re-read the stored state. */
void     gcal_event_reply_async  (GcalManager               *manager,
                                  GcalEvent                 *occurrence,
                                  const gchar * const       *my_addresses,
                                  GcalEventAttendeePartStat  reply,
                                  GcalReplyScope             scope,
                                  GCancellable              *cancellable,
                                  GAsyncReadyCallback        callback,
                                  gpointer                   data);
gboolean gcal_event_reply_finish (GcalManager               *manager,
                                  GAsyncResult              *result,
                                  GError                   **error);

G_END_DECLS
