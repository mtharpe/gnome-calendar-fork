/* test-reminders-section.c
 *
 * set_up_alarms() owns the ECalComponentAlarm objects returned by
 * gcal_event_get_alarms(), and the add-alarm button owns the alarm it
 * creates. Both must be released.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <adwaita.h>
#include <libecal/libecal.h>

#include "gcal-application.h"
#include "gcal-event-editor-section.h"
#include "gcal-reminders-section.h"
#include "gcal-stub-calendar.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ECalComponent, g_object_unref)

#define EVENT_ICS "BEGIN:VEVENT\nUID:reminders@example\nDTSTAMP:20261101T000000Z\nDTSTART:20261120T100000Z\nDTEND:20261120T110000Z\nSUMMARY:Team sync\nEND:VEVENT\n"

GDBusProxy *__real_g_dbus_proxy_new_for_bus_sync (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GError **);
GDBusProxy *
__wrap_g_dbus_proxy_new_for_bus_sync (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info,
                                      const char *name, const char *path, const char *interface,
                                      GCancellable *cancel, GError **error)
{
  return __real_g_dbus_proxy_new_for_bus_sync (bus, flags | G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                                               info, name, path, interface, cancel, error);
}

void __real_g_dbus_proxy_new_for_bus (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_g_dbus_proxy_new_for_bus (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info,
                                 const char *name, const char *path, const char *interface,
                                 GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  if (bus == G_BUS_TYPE_SYSTEM)
    bus = G_BUS_TYPE_SESSION;
  __real_g_dbus_proxy_new_for_bus (bus, flags | G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                                   info, name, path, interface, cancel, callback, data);
}

/* The reload path: replace the event's alarms with one alarm we can watch. */
static gboolean fake_alarms;
static ECalComponentAlarm *sentinel;
static guint sentinel_freed;

/* The add path: capture the alarm the callback creates. */
static ECalComponentAlarm *added_alarm;
static guint added_freed;

void __real_e_cal_component_alarm_free (gpointer alarm);
void
__wrap_e_cal_component_alarm_free (gpointer alarm)
{
  if (alarm == sentinel)
    sentinel_freed++;
  if (alarm == added_alarm)
    added_freed++;
  __real_e_cal_component_alarm_free (alarm);
}

GList *__real_gcal_event_get_alarms (GcalEvent *event);
GList *
__wrap_gcal_event_get_alarms (GcalEvent *event)
{
  if (!fake_alarms)
    return __real_gcal_event_get_alarms (event);

  return g_list_append (NULL, sentinel);
}

void __real_gcal_event_add_alarm (GcalEvent *event, ECalComponentAlarm *alarm);
void
__wrap_gcal_event_add_alarm (GcalEvent *event, ECalComponentAlarm *alarm)
{
  added_alarm = alarm;
  __real_gcal_event_add_alarm (event, alarm);
}

/* A minimal dialog exposing the "event" property sections read. */
typedef struct
{
  GtkWidget parent;

  GcalEvent *event;
} TestDialog;

typedef struct
{
  GtkWidgetClass parent_class;
} TestDialogClass;

G_DEFINE_TYPE (TestDialog, test_dialog, GTK_TYPE_WIDGET)

enum
{
  TEST_PROP_EVENT = 1,
};

static void
test_dialog_set_property (GObject      *object,
                          guint         prop_id,
                          const GValue *value,
                          GParamSpec   *pspec)
{
  switch (prop_id)
    {
    case TEST_PROP_EVENT:
      g_set_object (&((TestDialog *) object)->event, g_value_get_object (value));
      g_object_notify_by_pspec (object, pspec);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
test_dialog_get_property (GObject    *object,
                          guint       prop_id,
                          GValue     *value,
                          GParamSpec *pspec)
{
  switch (prop_id)
    {
    case TEST_PROP_EVENT:
      g_value_set_object (value, ((TestDialog *) object)->event);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
test_dialog_finalize (GObject *object)
{
  g_clear_object (&((TestDialog *) object)->event);

  G_OBJECT_CLASS (test_dialog_parent_class)->finalize (object);
}

static void
test_dialog_class_init (TestDialogClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->set_property = test_dialog_set_property;
  object_class->get_property = test_dialog_get_property;
  object_class->finalize = test_dialog_finalize;

  g_object_class_install_property (object_class, TEST_PROP_EVENT,
                                   g_param_spec_object ("event", NULL, NULL,
                                                        GCAL_TYPE_EVENT,
                                                        G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
}

static void
test_dialog_init (TestDialog *self)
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

static ECalComponentAlarm *
make_alarm (guint minutes)
{
  ICalDuration *duration = i_cal_duration_new_null_duration ();
  ECalComponentAlarmTrigger *trigger;
  ECalComponentAlarm *alarm;

  i_cal_duration_set_is_neg (duration, TRUE);
  i_cal_duration_set_minutes (duration, minutes);
  trigger = e_cal_component_alarm_trigger_new_relative (E_CAL_COMPONENT_ALARM_TRIGGER_RELATIVE_START, duration);
  g_clear_object (&duration);

  alarm = e_cal_component_alarm_new ();
  e_cal_component_alarm_take_trigger (alarm, trigger);
  e_cal_component_alarm_set_action (alarm, E_CAL_COMPONENT_ALARM_DISPLAY);

  return alarm;
}

static void
reminders_release_the_alarm_list (void)
{
  GcalEvent *event = make_event ();
  GtkWidget *dialog = g_object_new (test_dialog_get_type (), "event", event, NULL);
  GcalEventEditorSection *section = g_object_new (GCAL_TYPE_REMINDERS_SECTION, NULL);

  g_object_ref_sink (section);
  g_object_ref_sink (dialog);
  gcal_event_editor_section_set_dialog (section, dialog);

  sentinel = make_alarm (5);
  sentinel_freed = 0;
  fake_alarms = TRUE;
  g_object_set (dialog, "event", event, NULL);
  fake_alarms = FALSE;

  /* set_up_alarms() owns the returned alarm objects, not just the nodes. */
  g_assert_cmpuint (sentinel_freed, ==, 1);

  g_object_unref (section);
  g_object_unref (dialog);
  g_object_unref (event);
}

static void
add_alarm_button_releases_the_created_alarm (void)
{
  GcalEvent *event = make_event ();
  GtkWidget *dialog = g_object_new (test_dialog_get_type (), "event", event, NULL);
  GcalEventEditorSection *section = g_object_new (GCAL_TYPE_REMINDERS_SECTION, NULL);
  GtkWidget *button;

  g_object_ref_sink (section);
  g_object_ref_sink (dialog);
  gcal_event_editor_section_set_dialog (section, dialog);
  g_object_set (dialog, "event", event, NULL);

  button = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (section),
                                                      GCAL_TYPE_REMINDERS_SECTION,
                                                      "five_minutes_button"));
  g_assert_nonnull (button);

  added_alarm = NULL;
  added_freed = 0;
  g_signal_emit_by_name (button, "clicked");
  g_assert_nonnull (added_alarm);

  /* Rows and the event copy the alarm; the callback owns the original. */
  g_assert_cmpuint (added_freed, ==, 1);

  g_object_unref (section);
  g_object_unref (dialog);
  g_object_unref (event);
}

int
main (int argc, char **argv)
{
  int status;

  gtk_test_init (&argc, &argv, NULL);
  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/reminders-section/releases-alarm-list", reminders_release_the_alarm_list);
  g_test_add_func ("/reminders-section/releases-added-alarm", add_alarm_button_releases_the_created_alarm);

  status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
