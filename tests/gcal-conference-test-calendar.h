/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "gcal-calendar-write.h"
#include "gcal-stub-calendar.h"
#include "gcal-utils.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ICalComponent, g_object_unref)

typedef struct
{
  guint creates;
  guint updates;
  guint removes;
  ECalObjModType last_remove_mod;
  guint lookups;
  guint uid_set_lookups;
  GTask *identity_task;
  gboolean scheduling_enabled;
  GTask *create_task;
  GTask *update_task;
  GTask *remove_task;
  GTask *lookup_task;
  ICalComponent *created_component;
  /* What the last modify sent, and its scope. */
  ICalComponent *updated_component;
  ECalObjModType last_update_mod;
  ECalOperationFlags last_update_flags;
  char *last_lookup_uid, *last_lookup_rid, *last_remove_rid;
  /* e_cal_client_get_object_list_as_comps: the pending query and its text. */
  GTask *query_task;
  guint queries;
  char *last_query;
} GcalTestCalendarTransport;

extern GcalTestCalendarTransport gcal_test_calendar_transport;

GListStore *gcal_test_calendar_model_new (void);
GcalEvent *gcal_test_calendar_event_new (GListModel *model);
void gcal_test_calendar_complete_create (const char *server_uid);
void gcal_test_calendar_complete_update (gboolean success);
/* Completes the pending update with this error, as EDS reports it. */
void gcal_test_calendar_fail_update (GQuark domain, gint code);
/* Answers the pending object-list query with these events (NULL-terminated). */
void gcal_test_calendar_complete_query (const char *const *events);
void gcal_test_calendar_complete_remove (gboolean success);
void gcal_test_calendar_complete_lookup (const char *ics);
void gcal_test_calendar_fail_lookup (GQuark domain, gint code);
void gcal_test_calendar_transport_clear (void);
/* Give each calendar a fresh client, as after a restart: its timezone cache is empty. */
void gcal_test_calendar_renew_clients (void);

void gcal_test_calendar_complete_identity (const char *email);
