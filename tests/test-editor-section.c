/* test-editor-section.c
 *
 * gcal_event_editor_section_get_event() is documented (transfer none): the
 * dialog owns the event. Reading it must not hand out a reference nobody
 * releases.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <adwaita.h>
#include <libecal/libecal.h>

#include "gcal-application.h"
#include "gcal-event-editor-section.h"
#include "gcal-notes-section.h"
#include "gcal-stub-calendar.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ECalComponent, g_object_unref)

#define EVENT_ICS "BEGIN:VEVENT\nUID:section@example\nDTSTAMP:20261101T000000Z\nDTSTART:20261120T100000Z\nDTEND:20261120T110000Z\nSUMMARY:Team sync\nEND:VEVENT\n"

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
  N_TEST_PROPS,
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

static void
section_event_getter_is_borrowed (void)
{
  GcalEvent *event = make_event ();
  GtkWidget *dialog = g_object_new (test_dialog_get_type (), "event", event, NULL);
  GcalEventEditorSection *section = g_object_new (GCAL_TYPE_NOTES_SECTION, NULL);

  g_object_ref_sink (section);
  g_object_ref_sink (dialog);
  gcal_event_editor_section_set_dialog (section, dialog);

  for (guint i = 0; i < 3; i++)
    {
      GcalEvent *borrowed = gcal_event_editor_section_get_event (section);

      g_assert_true (borrowed == event);
    }

  g_object_add_weak_pointer (G_OBJECT (event), (gpointer *) &event);
  g_object_unref (event); /* the reference held by this test */
  g_object_unref (section);
  g_object_unref (dialog);

  /* The dialog owned the only reference; nothing may keep the event alive. */
  g_assert_null (event);
}

int
main (int argc, char **argv)
{
  int status;

  gtk_test_init (&argc, &argv, NULL);
  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/editor-section/event-getter-is-borrowed", section_event_getter_is_borrowed);

  status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
