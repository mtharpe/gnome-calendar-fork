/* test-event-sequence.c
 *
 * i_cal_property_as_ical_string() returns a full string; SEQUENCE settling
 * must take that reference instead of duplicating it and dropping the
 * original.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include <libecal/libecal.h>

#include "gcal-event.h"
#include "gcal-stub-calendar.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ECalComponent, g_object_unref)

#define EVENT_ICS "BEGIN:VEVENT\n"              \
                  "UID:sequence@example\n"       \
                  "DTSTAMP:20261101T000000Z\n"   \
                  "DTSTART:20261120T100000Z\n"   \
                  "DTEND:20261120T110000Z\n"     \
                  "SUMMARY:Team sync\n"          \
                  "END:VEVENT\n"

/* Every string the comparison creates, and how many were released. */
static GPtrArray *strings;
static guint strings_freed;

gchar *__real_i_cal_property_as_ical_string (ICalProperty *property);
gchar *
__wrap_i_cal_property_as_ical_string (ICalProperty *property)
{
  gchar *string = __real_i_cal_property_as_ical_string (property);

  if (strings && string)
    g_ptr_array_add (strings, string);

  return string;
}

void __real_g_free (gpointer data);
void
__wrap_g_free (gpointer data)
{
  if (strings && data)
    {
      for (guint i = 0; i < strings->len; i++)
        {
          if (g_ptr_array_index (strings, i) == data)
            {
              strings_freed++;
              break;
            }
        }
    }

  __real_g_free (data);
}

static GcalEvent *
make_event (GcalCalendar *calendar)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (EVENT_ICS);
  g_autoptr (GError) error = NULL;
  GcalEvent *event;

  g_assert_nonnull (component);
  event = gcal_event_new (calendar, component, &error);
  g_assert_no_error (error);
  return event;
}

static void
settle_sequence_releases_the_property_strings (void)
{
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);
  g_autoptr (GcalEvent) edited = make_event (calendar);
  g_autoptr (GcalEvent) original = make_event (calendar);

  strings = g_ptr_array_new ();

  gcal_event_settle_sequence (edited, original);

  g_assert_cmpuint (strings->len, >, 0);
  /* The comparison owns each string it creates, not just a copy. */
  g_assert_cmpuint (strings_freed, ==, strings->len);

  g_clear_pointer (&strings, g_ptr_array_unref);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/event/settle-sequence-releases-strings",
                   settle_sequence_releases_the_property_strings);

  return g_test_run ();
}
