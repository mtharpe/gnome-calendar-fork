/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <libecal/libecal.h>
G_BEGIN_DECLS

typedef struct
{
  gboolean whole_series;
  char *source_uid, *future_uid, *boundary_rid;
  /* Owned ECalComponent clones, master first, then canonical RID order. Past
   * retains the original UID; every future component has future_uid. */
  GPtrArray *source_before, *past, *future;
  /* Old canonical RID -> future canonical RID for each future detached event.
   * Timed identities use UTC; DATE identities remain YYYYMMDD. */
  GHashTable *future_rid_map;
  /* Set when the series has a fixed-time reminder and a past remains: when
   * the last past meeting ends (UTC seconds). Fixed-time reminders after it
   * belong to the future series, the others to the past. */
  gboolean has_fixed_alarm_cutoff;
  gint64 fixed_alarm_cutoff;
} GcalConferenceSeriesSplit;

GcalConferenceSeriesSplit *gcal_conference_series_split_new (const GSList *authoritative,
  ECalComponent *selected_before, ECalComponent *selected_desired, const char *new_future_uid,
  ECalRecurResolveTimezoneCb timezone_resolver, gpointer timezone_data,
  ICalTimezone *default_zone, GError **error);
void gcal_conference_series_split_free (GcalConferenceSeriesSplit *split);
/* Removes from @future each fixed-time reminder (absolute trigger) that
 * @past_master keeps, comparing definitions without X-EVOLUTION-ALARM-UID.
 * EDS fires such a reminder once per calendar object, so after a split only
 * the past series must carry it. Reminders relative to a meeting stay. */
void gcal_conference_series_split_drop_copied_fixed_alarms (ECalComponent *future, ECalComponent *past_master);
/* Whether @alarm_uid (X-EVOLUTION-ALARM-UID) of @event is a fixed-time
 * reminder that @master also keeps, compared as above. */
gboolean gcal_conference_series_split_keeps_fixed_alarm (ECalComponent *master, ECalComponent *event, const char *alarm_uid);
/* The definitions of the fixed-time reminders a past record may give up:
 * those @future carries, and those @desired removed from @before. */
GHashTable *gcal_conference_series_split_moved_fixed_alarms (ECalComponent *future, ECalComponent *before, ECalComponent *desired);
/* Removes from @past each fixed-time reminder dated after @cutoff (see
 * fixed_alarm_cutoff) whose definition is in @moved. Returns whether any was
 * removed. */
gboolean gcal_conference_series_split_strip_later_fixed_alarms (ECalComponent *past, gint64 cutoff, GHashTable *moved);
/* When EDS's truncation of a timed @master at @occurrence would miss it
 * because of a DATE UNTIL, rewrites that UNTIL as the DATE-TIME that yields
 * the same meetings in EDS (which reads it by the start's local date): UTC,
 * or floating for a floating start. Returns whether @master changed. */
gboolean gcal_conference_series_split_timed_until (ECalComponent *master, ECalComponent *occurrence,
  ECalRecurResolveTimezoneCb timezone_resolver, gpointer timezone_data, ICalTimezone *default_zone);
/* EDS's CalDAV backend, also behind Google calendars, splits a "this and
 * future" modify at the RECURRENCE-ID exactly as sent. In the UTC form EDS
 * gives a generated meeting, the new series starts in UTC: it moves an hour
 * at the next DST change, and a DATE UNTIL loses its last meeting (#14).
 * Returns a copy of @occurrence whose RECURRENCE-ID is in @master's zone when
 * that split, run here with EDS's own code, starts the new series at
 * @occurrence's own DTSTART and leaves the past with exactly @master's earlier
 * meetings. When the edit keeps the recurrence and DTSTART is still at the
 * RECURRENCE-ID, the simulated future must also match the next 400 days of
 * the stored series. An edited recurrence or moved start has no such
 * reference. Returns NULL to send @occurrence as it is. */
ECalComponent *gcal_conference_series_split_zoned_future (ECalComponent *master, ECalComponent *occurrence,
  ECalRecurResolveTimezoneCb timezone_resolver, gpointer timezone_data);
/* Whether @series and @edit have the same parsed rules and exception
 * instants. An exception that cannot be read makes the comparison fail. */
gboolean gcal_conference_series_split_keeps_recurrence (ECalComponent *series, ECalComponent *edit,
  ECalRecurResolveTimezoneCb timezone_resolver, gpointer timezone_data);
/* The new series EDS made from a UTC RECURRENCE-ID starts in UTC, and its
 * rule then runs there: BYDAY and BYHOUR move by the zone's offset, and its
 * meetings by an hour across DST (#19). Returns a copy of @future starting
 * (and ending) at the same instants as wall times in @tzid, with a newer
 * SEQUENCE and DTSTAMP, so every meeting keeps its wall time and weekday.
 * Its RRULE and exceptions name instants (a UTC UNTIL, UTC or zoned dates)
 * and stay. NULL when @future does not start in UTC or @tzid is unknown. */
ECalComponent *gcal_conference_series_split_rezone_future (ECalComponent *future, const char *tzid,
  ECalRecurResolveTimezoneCb timezone_resolver, gpointer timezone_data);
/* Whether EDS's "this and future" split of @sent, the meeting as sent with
 * its UTC RECURRENCE-ID, starts the new series at that RECURRENCE-ID in UTC
 * where its rule needs @sent's zone: @sent starts in a zone, its rule runs
 * daily or longer or names hours, days, months or positions, and EDS finds
 * one of @sent's meetings at the RECURRENCE-ID (otherwise, as when the edit
 * moves the meeting, EDS keeps @sent's own zoned start). */
gboolean gcal_conference_series_split_future_starts_in_utc (ECalComponent *sent);
/* The UTC starts of @series' meetings in the 400 days from @from (every DST
 * change of a year), space-separated as EDS expands them, or NULL when they
 * cannot be expanded. */
char *gcal_conference_series_split_meetings_from (ECalComponent *series, ICalTime *from,
  ECalRecurResolveTimezoneCb timezone_resolver, gpointer timezone_data);
/* The SHA-256 digest of meetings_from, prefixed with "sha256:", or NULL
 * when the meetings cannot be expanded. */
char *gcal_conference_series_split_meetings_digest (ECalComponent *series, ICalTime *from,
  ECalRecurResolveTimezoneCb timezone_resolver, gpointer timezone_data);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GcalConferenceSeriesSplit, gcal_conference_series_split_free)
G_END_DECLS
