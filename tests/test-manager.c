/* test-manager.c
 *
 * The manager owns one cancellable for legacy writes: it must exist, and it
 * must be cancelled when the manager goes away.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <libecal/libecal.h>

#include "gcal-calendar-write.h"
#include "gcal-event.h"
#include "gcal-manager.h"
#include "gcal-stub-calendar.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ECalComponent, g_object_unref)

#define EVENT_ICS "BEGIN:VEVENT\nUID:manager@example\nDTSTAMP:20261101T000000Z\nDTSTART:20261120T100000Z\nDTEND:20261120T110000Z\nSUMMARY:Team sync\nEND:VEVENT\n"

static GCancellable *write_cancellable;

/* A backend that records the cancellable the manager hands to a write. */
typedef struct
{
  GcalCalendarWriteBackend parent;
} ManagerTestBackend;

typedef struct
{
  GcalCalendarWriteBackendClass parent_class;
} ManagerTestBackendClass;

G_DEFINE_TYPE (ManagerTestBackend, manager_test_backend, GCAL_TYPE_CALENDAR_WRITE_BACKEND)

static void
manager_test_backend_run_async (GcalCalendarWriteBackend *backend,
                                GcalCalendarWriteKind     kind,
                                GcalCalendar             *calendar,
                                ESource                  *destination,
                                ECalComponent            *snapshot,
                                GcalRecurrenceModType     mod,
                                GCancellable             *cancellable,
                                GAsyncReadyCallback       callback,
                                gpointer                  data)
{
  g_autoptr (GTask) task = g_task_new (backend, cancellable, callback, data);
  GcalCalendarWriteResult *receipt;

  g_task_set_source_tag (task, gcal_calendar_write_backend_run_async);

  g_clear_object (&write_cancellable);
  write_cancellable = cancellable ? g_object_ref (cancellable) : NULL;

  receipt = g_new0 (GcalCalendarWriteResult, 1);
  receipt->outcome = GCAL_CALENDAR_WRITE_CONFIRMED;
  receipt->source_uid = g_strdup (e_source_get_uid (gcal_calendar_get_source (calendar)));
  receipt->source_event_uid = g_strdup (e_cal_component_get_uid (snapshot));

  g_task_return_pointer (task, receipt, (GDestroyNotify) gcal_calendar_write_result_free);
}

static void
manager_test_backend_class_init (ManagerTestBackendClass *klass)
{
  klass->parent_class.run_async = manager_test_backend_run_async;
}

static void
manager_test_backend_init (ManagerTestBackend *self)
{
}

static GcalEvent *
make_event (void)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (EVENT_ICS);
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);

  g_assert_nonnull (component);
  g_assert_nonnull (calendar);
  return gcal_event_new (calendar, component, NULL);
}

static void
legacy_write_can_be_cancelled (void)
{
  g_autoptr (GcalCalendarWriteBackend) backend = g_object_new (manager_test_backend_get_type (), NULL);
  GcalManager *manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", backend, NULL);
  g_autoptr (GcalEvent) event = make_event ();

  gcal_manager_update_event (manager, event, GCAL_RECURRENCE_MOD_THIS_ONLY);

  /* The manager hands its own cancellable to every legacy write. */
  g_assert_nonnull (write_cancellable);
  g_assert_false (g_cancellable_is_cancelled (write_cancellable));

  while (g_main_context_iteration (NULL, FALSE))
    ;

  g_object_unref (manager);

  /* Tearing the manager down cancels outstanding legacy writes. */
  g_assert_true (g_cancellable_is_cancelled (write_cancellable));
  g_clear_object (&write_cancellable);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/manager/legacy-write-can-be-cancelled", legacy_write_can_be_cancelled);

  return g_test_run ();
}
