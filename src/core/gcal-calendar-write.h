/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "gcal-calendar.h"
#include "gcal-recurrence.h"

G_BEGIN_DECLS

typedef enum
{
  GCAL_CALENDAR_WRITE_CONFIRMED,
  GCAL_CALENDAR_WRITE_UNKNOWN,
  GCAL_CALENDAR_WRITE_PARTIAL_MOVE,
} GcalCalendarWriteOutcome;

typedef enum
{
  GCAL_CALENDAR_WRITE_CREATE,
  GCAL_CALENDAR_WRITE_UPDATE,
  GCAL_CALENDAR_WRITE_REMOVE,
  GCAL_CALENDAR_WRITE_MOVE,
  GCAL_CALENDAR_WRITE_RECEIVE_REPLY,
} GcalCalendarWriteKind;

typedef struct
{
  GcalCalendarWriteOutcome outcome;
  char *source_uid;
  char *source_event_uid;
  char *destination_uid;
  char *destination_event_uid;
  GError *diagnostic;
  /* A "this and future" split EDS made from a UTC RECURRENCE-ID starts its
   * new series in UTC (#19). EDS does not tell that series' UID, and a
   * series found by search is no proof (#29 R1). The split's own write
   * knows it only when it is the one recurring master at the edited meeting
   * that was not there just before the split was sent (#47), and then puts
   * it back. Otherwise it reports G_IO_ERROR_EXISTS (a series found that may
   * be it) or G_IO_ERROR_NOT_FOUND, with no UID. A later try given the UID
   * (rezone_future_async) puts it back too. Either reports that UID and,
   * when it is still in UTC, why: G_IO_ERROR_NETWORK_UNREACHABLE (offline),
   * E_CLIENT_ERROR_OUT_OF_SYNC (changed since read), G_IO_ERROR_NOT_SUPPORTED
   * (unsafe) or G_IO_ERROR_NOT_FOUND; NULL when nothing is left. The split
   * itself is the outcome. */
  char *future_event_uid;
  GError *future_zone_pending;
  /* The digest of the stored series' meetings before the split
   * (gcal_conference_series_split_meetings_digest), when it was read
   * and the edit kept its recurrence. A later try must show the same
   * meetings. A retried write may still carry a legacy list of starts. */
  char *future_expected;
} GcalCalendarWriteResult;

#define GCAL_TYPE_CALENDAR_WRITE_RESULT (gcal_calendar_write_result_get_type ())
GType gcal_calendar_write_result_get_type (void);
GcalCalendarWriteResult *gcal_calendar_write_result_copy (const GcalCalendarWriteResult *);
void gcal_calendar_write_result_free (GcalCalendarWriteResult *);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GcalCalendarWriteResult, gcal_calendar_write_result_free)

#define GCAL_TYPE_CALENDAR_WRITE_BACKEND (gcal_calendar_write_backend_get_type ())
G_DECLARE_DERIVABLE_TYPE (GcalCalendarWriteBackend, gcal_calendar_write_backend, GCAL, CALENDAR_WRITE_BACKEND, GObject)

struct _GcalCalendarWriteBackendClass
{
  GObjectClass parent_class;

  /* Implementations return GTasks tagged with the corresponding public async
   * method. They must retain borrowed snapshots/calendars for pending work. */
  void (*run_async) (GcalCalendarWriteBackend *, GcalCalendarWriteKind, GcalCalendar *,
                    ESource *, ECalComponent *, GcalRecurrenceModType,
                    GCancellable *, GAsyncReadyCallback, gpointer);
  void (*lookup_async) (GcalCalendarWriteBackend *, GcalCalendar *, const char *, const char *,
                       GCancellable *, GAsyncReadyCallback, gpointer);
  void (*lookup_series_async) (GcalCalendarWriteBackend *, GcalCalendar *, const char *,
                              GCancellable *, GAsyncReadyCallback, gpointer);
  /* Optional: as run_async, refused when the object changed since read. */
  void (*run_guarded_async) (GcalCalendarWriteBackend *, GcalCalendarWriteKind, GcalCalendar *,
                            ESource *, ECalComponent *, GcalRecurrenceModType,
                            GCancellable *, GAsyncReadyCallback, gpointer);
  /* As run_async, never queued while the calendar cannot reach its server. */
  void (*run_online_async) (GcalCalendarWriteBackend *, GcalCalendarWriteKind, GcalCalendar *,
                           ESource *, ECalComponent *, GcalRecurrenceModType,
                           GCancellable *, GAsyncReadyCallback, gpointer);
  /* Optional (NULL: always TRUE): whether run_online_async would send now. */
  gboolean (*can_send_now) (GcalCalendarWriteBackend *, GcalCalendar *, GError **);
  void (*rezone_future_async) (GcalCalendarWriteBackend *, GcalCalendar *, const char *, ECalComponent *, const char *,
                              GCancellable *, GAsyncReadyCallback, gpointer);
};

GcalCalendarWriteBackend *gcal_calendar_write_backend_new (GListModel *calendars);
void gcal_calendar_write_backend_run_async (GcalCalendarWriteBackend *, GcalCalendarWriteKind,
                                           GcalCalendar *, ESource *nullable_destination,
                                           ECalComponent *immutable_snapshot, GcalRecurrenceModType,
                                           GCancellable *, GAsyncReadyCallback, gpointer);
GcalCalendarWriteResult *gcal_calendar_write_backend_run_finish (GcalCalendarWriteBackend *, GAsyncResult *, GError **);
/* As run_async, but the calendar refuses the write, rather than overwrite it,
 * when the stored object changed on the server since this computer last read
 * it (E_CAL_OPERATION_FLAG_CONFLICT_FAIL). A refusal comes back as an UNKNOWN
 * outcome whose diagnostic is E_CLIENT_ERROR_OUT_OF_SYNC: nothing was written.
 * An online CalDAV (and Google) calendar honors it. A local calendar has no
 * server copy to guard against, and writes as run_async does. Writing nothing,
 * the call fails with G_IO_ERROR_NETWORK_UNREACHABLE while a CalDAV/Google
 * calendar cannot reach its server (as run_online_async), and with
 * G_IO_ERROR_NOT_SUPPORTED for other servers. As run_online_async, it first
 * waits, up to 30 s, for a calendar only disconnected or connecting to
 * connect. Finish with run_finish. */
void gcal_calendar_write_backend_run_guarded_async (GcalCalendarWriteBackend *, GcalCalendarWriteKind,
                                                   GcalCalendar *, ESource *nullable_destination,
                                                   ECalComponent *immutable_snapshot, GcalRecurrenceModType,
                                                   GCancellable *, GAsyncReadyCallback, gpointer);
/* As run_async, but never left for EDS to send later. A server calendar's
 * backend keeps a write it cannot send at once (offline, or failing to
 * connect) in its offline cache, reports it written, and replays it once
 * connected with KEEP_SERVER, which drops it over any newer server change.
 * So it is sent only while the calendar is online and connected. Online but
 * disconnected or connecting (back from suspend, a network back up), it asks
 * EDS to connect and waits for that, up to 30 s in all (#49); then it sends,
 * or, writing nothing, fails with G_IO_ERROR_NETWORK_UNREACHABLE ("This
 * calendar is not connected"). So it does at once while offline, and while
 * the calendar awaits credentials or a trusted certificate (then asking EDS
 * to connect, for a later try). Cancelled during the wait, it fails with
 * G_IO_ERROR_CANCELLED, writing nothing. A move to another calendar needs
 * both calendars to reach their servers (#26), waited for under the same
 * bound. A local calendar is always written. EDS's view can change after
 * this check: see gcal-calendar-write.c. Finish with run_finish. */
void gcal_calendar_write_backend_run_online_async (GcalCalendarWriteBackend *, GcalCalendarWriteKind,
                                                  GcalCalendar *, ESource *nullable_destination,
                                                  ECalComponent *immutable_snapshot, GcalRecurrenceModType,
                                                  GCancellable *, GAsyncReadyCallback, gpointer);
/* Whether run_online_async would send a write to @calendar now, checked
 * before anything else the save changes (a meeting room's schedule, #24): TRUE
 * for a local calendar, and for a server calendar online and connected.
 * Otherwise FALSE with G_IO_ERROR_NETWORK_UNREACHABLE, the error
 * run_online_async would give, and, online but not connected, it asks EDS to
 * connect, for a later try. Synchronous: it reads cached state only, and
 * never waits, where run_online_async waits up to 30 s for a calendar only
 * disconnected or connecting (#49): a save refused here is refused before
 * the write would have waited. EDS's view can change before the write,
 * which run_online_async checks again. */
gboolean gcal_calendar_write_backend_can_send_now (GcalCalendarWriteBackend *, GcalCalendar *, GError **error);
/* Whether an update or a move of @snapshot, before the change
 * @nullable_before, must go out through run_online_async: it changes a
 * repeating event (one meeting, this and future ones, or the whole series),
 * which EDS would otherwise queue while the calendar cannot reach its server
 * and replay later over whatever changed meanwhile (#20, #22). A move to
 * another calendar removes the stored series there: queued, that delete is
 * replayed unconditionally, and the event shows in both calendars until
 * then (#26). */
gboolean gcal_calendar_write_backend_needs_online (GcalCalendarWriteKind kind, ECalComponent *nullable_before, ECalComponent *snapshot);
/* Puts the new series of an earlier "this and future" split of @calendar,
 * made from @edit (the meeting as sent) with its UTC RECURRENCE-ID, back in
 * @edit's zone, as run_async does after such a split: found by
 * @nullable_future_uid only. Without it, a series EDS starts at that
 * RECURRENCE-ID in UTC with @edit's summary, under another UID, is no proof
 * the split made it (#29 R1): nothing is written and no UID is reported
 * (one or several found: G_IO_ERROR_EXISTS; none: G_IO_ERROR_NOT_FOUND).
 * run_async's own confirmed split learns that UID only as the one series
 * that appeared across its modify (#47), and so does not need this call
 * then. Already in its
 * zone, nothing is written. Nor is it when the zoned series would not show
 * @nullable_expected_meetings (the digest of the stored series before the
 * split, or the legacy space-separated list), or, without them, when its rule is
 * finer than daily (it cannot be checked): G_IO_ERROR_NOT_SUPPORTED. The
 * write is guarded and online-only
 * (run_guarded_async). Finish
 * with run_finish: CONFIRMED, with future_event_uid and future_zone_pending
 * as above. */
/* Whether a write of @snapshot (with @mod) to @calendar may leave a new series
 * to put back in its zone: journal that before the write, so a crash before
 * its receipt cannot leave it in UTC unnoticed. */
gboolean gcal_calendar_write_backend_may_rezone (GcalCalendar *calendar, ECalComponent *snapshot, GcalRecurrenceModType mod);
void gcal_calendar_write_backend_rezone_future_async (GcalCalendarWriteBackend *, GcalCalendar *,
                                                     const char *nullable_future_uid, ECalComponent *edit,
                                                     const char *nullable_expected_meetings,
                                                     GCancellable *, GAsyncReadyCallback, gpointer);
/* Whether lookup_async's OBJECT_NOT_FOUND from @calendar proves the object
 * is not there. Only for a local calendar, which reads its own store. A
 * server calendar's backend (e-cal-meta-backend.c, ecmb_get_object_sync)
 * answers a cache miss by trying its server, ignoring any error doing so, and
 * then OBJECT_NOT_FOUND: offline or after a failed read (an HTTP 5xx) while
 * still online, the same answer as a real absence (#32). */
gboolean gcal_calendar_write_backend_absence_is_authoritative (GcalCalendar *calendar);
/* The same rule for a client's source, where no GcalCalendar is at hand
 * (a reminder's ECalClient). */
gboolean gcal_calendar_write_source_absence_is_authoritative (ESource *source);
/* RID lookups resolve the authoritative UID set into the same generated
 * occurrence projection as the monitor, or return the exact stored exception.
 * A failed/missing projection is unknown, not evidence of remote absence. */
void gcal_calendar_write_backend_lookup_async (GcalCalendarWriteBackend *, GcalCalendar *,
                                              const char *uid, const char *nullable_rid,
                                              GCancellable *, GAsyncReadyCallback, gpointer);
ICalComponent *gcal_calendar_write_backend_lookup_finish (GcalCalendarWriteBackend *, GAsyncResult *, GError **);

/* Returns the complete authoritative UID set, including cancelled/detached
 * exceptions. Caller frees the GSList with g_object_unref for each component.
 * A calendar that has no such series gives G_IO_ERROR_NOT_FOUND, never EDS's
 * raw E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND: from a server calendar that may be
 * a failed read, so it is proof of absence only where
 * gcal_calendar_write_backend_absence_is_authoritative holds (#29 R8). */
void gcal_calendar_write_backend_lookup_series_async (GcalCalendarWriteBackend *, GcalCalendar *, const char *uid,
                                                     GCancellable *, GAsyncReadyCallback, gpointer);
GSList *gcal_calendar_write_backend_lookup_series_finish (GcalCalendarWriteBackend *, GAsyncResult *, GError **);

typedef enum
{
  GCAL_CALENDAR_OCCURRENCES_PRESENT,
  GCAL_CALENDAR_OCCURRENCES_ABSENT,
} GcalCalendarOccurrencesState;

/* Whether the series @uid of @calendar still holds the occurrences a removal
 * with @rid and @mod addresses (#38), judged from its complete UID set
 * (lookup_series_async), never from a lookup of @rid alone. THIS_AND_FUTURE:
 * any occurrence at or after @rid, generated by the master and not replaced
 * by a stored one, or stored and not cancelled. Otherwise the one at @rid:
 * the stored one with that RECURRENCE-ID, or else the master's projection
 * (its DTSTART too, when it no longer repeats); a cancelled one counts as
 * gone. Without a master, only the stored ones count. Pass a @rid that names
 * its instant (UTC, from a RECURRENCE-ID in a zone), a date, or floating time
 * only for an occurrence that had none: a floating @rid is read in its
 * master's zone, and is never ABSENT then (it may have named another zone),
 * nor compared without a master with stored RECURRENCE-IDs of another kind.
 * ABSENT is read from the series itself, not from a miss. A series the
 * calendar does not have gives G_IO_ERROR_NOT_FOUND, as lookup_series_async
 * does: proof only where gcal_calendar_write_backend_absence_is_authoritative
 * holds. A set that cannot be judged (a RANGE override, several masters or
 * several matches, a UID mismatch, an invalid @rid, an unknown TZID, a
 * floating @rid not found in its master's zone, stored RECURRENCE-IDs without
 * a master of another kind than @rid, or an unbounded rule with no
 * occurrence in a century) gives G_IO_ERROR_NOT_SUPPORTED. Read errors pass
 * through unchanged. Nothing is written. */
void gcal_calendar_write_backend_check_occurrences_async (GcalCalendarWriteBackend *, GcalCalendar *, const char *uid,
                                                         const char *rid, GcalRecurrenceModType mod,
                                                         GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_calendar_write_backend_check_occurrences_finish (GcalCalendarWriteBackend *, GAsyncResult *,
                                                              GcalCalendarOccurrencesState *out_state, GError **);

G_END_DECLS
