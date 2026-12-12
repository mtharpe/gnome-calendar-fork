/* test-date-chooser-null-item.c
 *
 * GtkSortListModel and GtkFilterListModel can transiently report an index in
 * get_n_items() and still hand out NULL from get_item() while a refilter
 * settles. The date chooser's event-dot pass must skip such items instead of
 * passing the NULL on to gcal_event_get_range(), which dereferences it.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "gcal-application.h"
#include "gcal-date-chooser.h"
#include "gcal-event.h"
#include "gcal-stub-calendar.h"
#include "gcal-timeline-subscriber.h"

#include <libecal/libecal.h>

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ECalComponent, g_object_unref)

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

#define EVENT(uid, dtstart, dtend)              \
  "BEGIN:VEVENT\n"                              \
  "SUMMARY:Stub event\n"                        \
  "UID:" uid "\n"                               \
  "DTSTAMP:19970114T170000Z\n"                  \
  "DTSTART:" dtstart "\n"                       \
  "DTEND:" dtend "\n"                           \
  "END:VEVENT\n"

/*
 * A list model that reports every item it holds but hands out NULL for one
 * position, the way GTK's sort and filter models can while they refilter.
 */

#define TEST_TYPE_NULL_ITEM_MODEL (test_null_item_model_get_type ())
G_DECLARE_FINAL_TYPE (TestNullItemModel, test_null_item_model, TEST, NULL_ITEM_MODEL, GObject)

struct _TestNullItemModel
{
  GObject     parent_instance;

  GListStore *store;
  guint       null_position;
};

static void test_null_item_model_list_model_init (GListModelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE (TestNullItemModel, test_null_item_model, G_TYPE_OBJECT,
                               G_IMPLEMENT_INTERFACE (G_TYPE_LIST_MODEL, test_null_item_model_list_model_init))

static GType
test_null_item_model_get_item_type (GListModel *model)
{
  return GCAL_TYPE_EVENT;
}

static guint
test_null_item_model_get_n_items (GListModel *model)
{
  TestNullItemModel *self = TEST_NULL_ITEM_MODEL (model);

  return g_list_model_get_n_items (G_LIST_MODEL (self->store));
}

static gpointer
test_null_item_model_get_item (GListModel *model,
                               guint       position)
{
  TestNullItemModel *self = TEST_NULL_ITEM_MODEL (model);

  if (position == self->null_position)
    return NULL;

  return g_list_model_get_item (G_LIST_MODEL (self->store), position);
}

static void
test_null_item_model_list_model_init (GListModelInterface *iface)
{
  iface->get_item_type = test_null_item_model_get_item_type;
  iface->get_n_items = test_null_item_model_get_n_items;
  iface->get_item = test_null_item_model_get_item;
}

static void
test_null_item_model_finalize (GObject *object)
{
  TestNullItemModel *self = TEST_NULL_ITEM_MODEL (object);

  g_clear_object (&self->store);

  G_OBJECT_CLASS (test_null_item_model_parent_class)->finalize (object);
}

static void
test_null_item_model_class_init (TestNullItemModelClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = test_null_item_model_finalize;
}

static void
test_null_item_model_init (TestNullItemModel *self)
{
  self->store = g_list_store_new (GCAL_TYPE_EVENT);
  self->null_position = G_MAXUINT;
}

static TestNullItemModel *
test_null_item_model_new (void)
{
  return g_object_new (TEST_TYPE_NULL_ITEM_MODEL, NULL);
}

/*
 * Test
 */

static GcalEvent *
create_event (const gchar  *string,
              GError      **error)
{
  g_autoptr (ECalComponent) component = NULL;
  g_autoptr (GcalCalendar) calendar = NULL;

  component = e_cal_component_new_from_string (string);
  calendar = gcal_stub_calendar_new (NULL, error);

  return component ? gcal_event_new (calendar, component, error) : NULL;
}

static gboolean
quit_loop_cb (gpointer data)
{
  g_main_loop_quit (data);
  return G_SOURCE_REMOVE;
}

static void
run_with_null_item (void)
{
  g_autoptr (GcalDateChooser) chooser = NULL;
  g_autoptr (TestNullItemModel) model = NULL;
  g_autoptr (GMainLoop) loop = NULL;
  g_autoptr (GcalEvent) first = NULL;
  g_autoptr (GcalEvent) second = NULL;
  g_autoptr (GcalEvent) third = NULL;
  GError *error = NULL;

  first = create_event (EVENT ("first@example", "20261211T100000Z", "20261211T110000Z"), &error);
  g_assert_no_error (error);
  second = create_event (EVENT ("second@example", "20261212T100000Z", "20261212T110000Z"), &error);
  g_assert_no_error (error);
  third = create_event (EVENT ("third@example", "20261213T100000Z", "20261213T110000Z"), &error);
  g_assert_no_error (error);

  model = test_null_item_model_new ();
  model->null_position = 1;
  g_list_store_append (model->store, first);
  g_list_store_append (model->store, second);
  g_list_store_append (model->store, third);

  chooser = GCAL_DATE_CHOOSER (g_object_ref_sink (gcal_date_chooser_new ()));

  GCAL_TIMELINE_SUBSCRIBER_GET_IFACE (GCAL_TIMELINE_SUBSCRIBER (chooser))->set_model (GCAL_TIMELINE_SUBSCRIBER (chooser),
                                                                                       G_LIST_MODEL (model));

  /* The dot range tree is rebuilt from a G_PRIORITY_LOW idle queued by
   * set_model(); queue our quit behind it at the same priority. */
  loop = g_main_loop_new (NULL, FALSE);
  g_idle_add_full (G_PRIORITY_LOW, quit_loop_cb, g_main_loop_ref (loop), (GDestroyNotify) g_main_loop_unref);
  g_main_loop_run (loop);
}

static void
null_item_is_skipped (void)
{
  if (g_test_subprocess ())
    {
      run_with_null_item ();
      return;
    }

  g_test_trap_subprocess (NULL, 10 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

int
main (int argc,
      char **argv)
{
  g_test_init (&argc, &argv, NULL);

  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/date-chooser/null-item-is-skipped", null_item_is_skipped);

  return g_test_run ();
}
