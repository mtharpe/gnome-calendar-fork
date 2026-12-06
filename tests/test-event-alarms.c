/* test-event-alarms.c
 *
 * gcal_event_alarms_equal() receives owned ECalComponentAlarm objects from
 * gcal_event_get_alarms(); it must release every element, not just the nodes.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include <libecal/libecal.h>

#include "gcal-event.h"
#include "gcal-stub-calendar.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ECalComponent, g_object_unref)

#define ALARM_EVENT(uid) "BEGIN:VEVENT\n"                \
                         "UID:" uid "@example\n"         \
                         "DTSTAMP:20261101T000000Z\n"    \
                         "DTSTART:20261120T100000Z\n"    \
                         "DTEND:20261120T110000Z\n"      \
                         "SUMMARY:Team sync\n"           \
                         "BEGIN:VALARM\n"                \
                         "ACTION:DISPLAY\n"              \
                         "DESCRIPTION:Reminder\n"        \
                         "TRIGGER:-PT5M\n"               \
                         "END:VALARM\n"                  \
                         "BEGIN:VALARM\n"                \
                         "ACTION:DISPLAY\n"              \
                         "DESCRIPTION:Reminder\n"        \
                         "TRIGGER:-PT30M\n"              \
                         "END:VALARM\n"                  \
                         "END:VEVENT\n"

/* gcal_event_get_alarms() runs inside gcal-event.c, so its call cannot be
 * wrapped; count the frees it should perform instead. */
static guint alarms_freed;

void __real_e_cal_component_alarm_free (gpointer alarm);
void
__wrap_e_cal_component_alarm_free (gpointer alarm)
{
  alarms_freed++;
  __real_e_cal_component_alarm_free (alarm);
}

static GcalEvent *
make_event (GcalCalendar *calendar,
            const gchar  *ics)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (ics);
  g_autoptr (GError) error = NULL;
  GcalEvent *event;

  g_assert_nonnull (component);
  event = gcal_event_new (calendar, component, &error);
  g_assert_no_error (error);
  return event;
}

static void
alarms_equal_releases_the_alarm_lists (void)
{
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);
  g_autoptr (GcalEvent) event1 = make_event (calendar, ALARM_EVENT ("one"));
  g_autoptr (GcalEvent) event2 = make_event (calendar, ALARM_EVENT ("two"));

  alarms_freed = 0;

  g_assert_true (gcal_event_alarms_equal (event1, event2));

  /* Two alarms from each event: every element, not just the nodes. */
  g_assert_cmpuint (alarms_freed, ==, 4);
}

int
main (int argc, char **argv)
{
  int status;

  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/event/alarms-equal-releases-alarms", alarms_equal_releases_the_alarm_lists);

  status = g_test_run ();
  return status;
}
