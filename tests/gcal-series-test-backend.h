/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-calendar-write.h"
G_BEGIN_DECLS

/* A complete-UID-set backend, with deterministic lost replies at every write.
 * It models stored detached records separately from generated occurrences.
 * Events are keyed "UID|RECURRENCE-ID" (empty RID for the master). */
typedef struct
{
  GcalCalendarWriteBackend parent;
  GHashTable *events;
  guint writes, fail_at;
  gboolean apply_lost;
  /* An edit made elsewhere: called once, right after write number
   * edit_after_write was applied, before its receipt arrives. */
  guint edit_after_write;
  void (*outside_edit) (GHashTable *events);
  /* Or right after series lookup number edit_after_lookup copied its records,
   * or right before write number edit_before_write is applied. */
  guint edit_after_lookup, edit_before_write;
  /* Guarded writes (CONFLICT_FAIL), like CalDAV's If-Match: refused, unwritten
   * and uncounted in writes, when the UID's records changed since the last
   * series lookup of it. guard_unsupported: refuse every one as unsupported.
   * guarded counts every guarded write asked for. guard_local: written as
   * a local calendar does, without a guard. */
  GHashTable *seen;
  guint guarded, refused;
  gboolean guard_unsupported, guard_local;
  /* The calendar is offline: every guarded or online-only write is refused
   * as such (nothing written), unless guard_local. offline_after_write: it
   * goes offline once write number offline_after_write was applied. */
  gboolean offline;
  guint offline_after_write;
  /* Online-only writes asked for. */
  guint online_only;
  /* #49: guarded and online-only writes first pass the native backend's own
   * online check (gcal_calendar_write_backend_await_reachable_async), which
   * reads the calendar's real online and connection state and may wait for
   * it to connect; refused there, nothing is written. */
  gboolean native_gate;
  /* can_send_now checks asked for: refused as an online-only write would be.
   * offline_after_send_check: it goes offline once check number
   * offline_after_send_check passed (EDS dropping between check and write). */
  guint send_checks, offline_after_send_check;
  /* Like EDS, bump the written UID's master SEQUENCE and LAST-MODIFIED. */
  gboolean native_revisions;
  /* When non-zero, series lookups fail once this many writes happened. */
  guint fail_lookups_from;
  /* Like EDS's own THIS_AND_FUTURE modify of a later meeting: split the saved
   * occurrence into "native-future@example.org" and truncate the master. */
  gboolean native_future_split;
  /* Series lookups so far. After lookup number change_after_lookup returns
   * its copies, the stored master of that UID is renamed "Changed elsewhere",
   * as an edit landing between a read and the next write. */
  guint lookups, change_after_lookup;
  /* #19: a native split (native_future_split) also reports its new series
   * still in UTC, for this reason, when rezone_left_domain is set; so does a
   * later rezone_future try. rezones counts those tries. */
  GQuark rezone_left_domain;
  gint rezone_left_code;
  guint rezones;
  /* That receipt names the new series (as a journal holding its UID would);
   * unset, as the native backend, which never learns it from a split
   * (#29 R1). */
  gboolean future_uid_known;
  /* The kind and scope of the most recent write. */
  GcalCalendarWriteKind last_kind;
  GcalRecurrenceModType last_mod;
  /* The destination calendar UID of the most recent move, else NULL. */
  char *last_destination;
} SeriesBackend;
typedef GcalCalendarWriteBackendClass SeriesBackendClass;
GType series_backend_get_type (void);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (SeriesBackend, g_object_unref)

SeriesBackend *series_backend_new (void);
char *series_backend_key_for (ECalComponent *component);
/* Stores a clone of @component under its UID/RID key. */
void series_backend_put (SeriesBackend *backend, ECalComponent *component);
/* EDS's CalDAV/Google backend (e-cal-meta-backend.c) applying a "this and
 * future" modify of @sent to @master: @sent as it arrives over D-Bus, split
 * at its RECURRENCE-ID exactly as sent. Returns the truncated master and sets
 * @future to the new series; both NULL when EDS would replace the master. */
ICalComponent *series_backend_meta_split (ICalComponent *master, ICalComponent *sent, ICalComponent **future);
/* The UTC starts of @component's meetings in 2026 and 2027, space-separated. */
char *series_backend_meetings (ICalComponent *component);
G_END_DECLS
