/* test-weather.c
 *
 * The asynchronous Geoclue stop callback unrefs its user data. The service must
 * hand it an owned reference, because it clears its own field immediately after
 * starting the stop.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <geoclue.h>

#include "gcal-weather-service.h"

/* A plain GClueSimple stand-in: the creation callback connects notify::location. */
typedef struct
{
  GObject parent_instance;
  GObject *location;
} FakeSimple;
typedef GObjectClass FakeSimpleClass;
G_DEFINE_TYPE (FakeSimple, fake_simple, G_TYPE_OBJECT)

static void
fake_simple_get_property (GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  if (id == 1)
    {
      g_value_set_object (value, ((FakeSimple *) object)->location);
      return;
    }
  G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec);
}

static void
fake_simple_class_init (FakeSimpleClass *klass)
{
  G_OBJECT_CLASS (klass)->get_property = fake_simple_get_property;
  g_object_class_install_property (G_OBJECT_CLASS (klass), 1,
    g_param_spec_object ("location", NULL, NULL, G_TYPE_OBJECT, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
}

static void
fake_simple_init (FakeSimple *self)
{
}

/* A plain client stand-in: the creation callback connects notify::active. */
typedef struct
{
  GObject parent_instance;
  gboolean active;
} FakeClient;
typedef GObjectClass FakeClientClass;
G_DEFINE_TYPE (FakeClient, fake_client, G_TYPE_OBJECT)

static void
fake_client_get_property (GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  if (id == 1)
    {
      g_value_set_boolean (value, ((FakeClient *) object)->active);
      return;
    }
  G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec);
}

static void
fake_client_class_init (FakeClientClass *klass)
{
  G_OBJECT_CLASS (klass)->get_property = fake_client_get_property;
  g_object_class_install_property (G_OBJECT_CLASS (klass), 1,
    g_param_spec_boolean ("active", NULL, NULL, FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
}

static void
fake_client_init (FakeClient *self)
{
}

static GObject *fake_simple;
static GObject *fake_client;
static GAsyncReadyCallback stop_callback;
static gpointer stop_user_data;
static GAsyncReadyCallback create_callback;
static gpointer create_user_data;
static gboolean defer_create;
static guint location_queries;
static guint finalized;

void __real_gclue_simple_new (const char *, GClueAccuracyLevel, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_gclue_simple_new (const char *desktop_id, GClueAccuracyLevel accuracy, GCancellable *cancellable,
                         GAsyncReadyCallback callback, gpointer data)
{
  if (defer_create)
    {
      create_callback = callback;
      create_user_data = data;
      return;
    }
  g_autoptr (GTask) task = g_task_new (NULL, cancellable, callback, data);
  g_task_return_pointer (task, g_object_ref (fake_simple), g_object_unref);
}

GClueSimple *__real_gclue_simple_new_finish (GAsyncResult *, GError **);
GClueSimple *
__wrap_gclue_simple_new_finish (GAsyncResult *result, GError **error)
{
  return g_task_propagate_pointer (G_TASK (result), error);
}

GClueLocation *__real_gclue_simple_get_location (GClueSimple *);
GClueLocation *
__wrap_gclue_simple_get_location (GClueSimple *simple)
{
  location_queries++;
  return NULL;
}

GClueClient *__real_gclue_simple_get_client (GClueSimple *);
GClueClient *
__wrap_gclue_simple_get_client (GClueSimple *simple)
{
  return (GClueClient *) fake_client;
}

void __real_gclue_client_call_stop (GClueClient *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_gclue_client_call_stop (GClueClient *client, GCancellable *cancellable,
                               GAsyncReadyCallback callback, gpointer data)
{
  stop_callback = callback;
  stop_user_data = data;
}

gboolean __real_gclue_client_call_stop_finish (GClueClient *, GAsyncResult *, GError **);
gboolean
__wrap_gclue_client_call_stop_finish (GClueClient *client, GAsyncResult *result, GError **error)
{
  return TRUE;
}

void __real_gcal_weather_service_update (GcalWeatherService *);
void
__wrap_gcal_weather_service_update (GcalWeatherService *self)
{
}

static void
on_simple_finalized (gpointer data, GObject *where_the_object_was)
{
  finalized++;
}

static void
stop_holds_a_reference_until_the_callback (void)
{
  g_autoptr (GcalWeatherService) service = gcal_weather_service_new ();
  g_autoptr (GTask) completion = g_task_new (NULL, NULL, NULL, NULL);

  g_object_weak_ref (fake_simple, on_simple_finalized, NULL);

  gcal_weather_service_start (service);
  while (g_main_context_iteration (NULL, FALSE))
    ;

  gcal_weather_service_stop (service);
  g_assert_nonnull (stop_callback);
  g_assert_nonnull (stop_user_data);

  /* The service cleared its field; the async operation must keep its own ref. */
  g_assert_cmpuint (finalized, ==, 0);
  stop_callback (G_OBJECT (fake_client), G_ASYNC_RESULT (completion), stop_user_data);
  /* Only the reference held by this test remains. */
  g_assert_cmpuint (finalized, ==, 0);

  g_clear_object (&fake_simple);
  g_assert_cmpuint (finalized, ==, 1);
  fake_simple = g_object_new (fake_simple_get_type (), NULL);
  finalized = 0;
}

static void
notify_signals_and_properties_safe (void)
{
  g_autoptr (GcalWeatherService) service = gcal_weather_service_new ();
  g_autoptr (GTimeZone) tz = g_time_zone_new_utc ();
  GWeatherLocation *world = gweather_location_get_world ();
  g_autoptr (GWeatherLocation) got = NULL;

  /* Setting timezone before any GWeatherInfo exists must not crash. */
  gcal_weather_service_set_time_zone (service, tz);

  /* PROP_LOCATION uses object value getters/setters and refs its location. */
  if (world)
    {
      g_object_set (service, "location", world, NULL);
      g_object_get (service, "location", &got, NULL);
      g_assert_true (got == world);
      g_object_set (service, "location", NULL, NULL);
    }

  location_queries = 0;
  gcal_weather_service_start (service);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_cmpuint (location_queries, ==, 1);

  /* notify::location on GClueSimple and notify::active on GClueClient carry
   * GParamSpec as their second argument. */
  g_object_notify (fake_simple, "location");
  g_assert_cmpuint (location_queries, ==, 2);

  g_object_notify (fake_client, "active");

  gcal_weather_service_stop (service);
  if (stop_callback)
    {
      g_autoptr (GTask) completion = g_task_new (NULL, NULL, NULL, NULL);
      stop_callback (G_OBJECT (fake_client), G_ASYNC_RESULT (completion), stop_user_data);
      stop_callback = NULL;
      stop_user_data = NULL;
    }
}

static void
finalize_during_gclue_creation_is_safe (void)
{
  GcalWeatherService *service = gcal_weather_service_new ();
  g_autoptr (GTask) completion = g_task_new (NULL, NULL, NULL, NULL);

  defer_create = TRUE;
  create_callback = NULL;
  create_user_data = NULL;

  gcal_weather_service_start (service);
  g_assert_nonnull (create_callback);

  /* Finalize the service before gclue_simple_new completes. */
  g_object_unref (service);

  /* Deliver a non-cancelled result after finalize: must not UAF. */
  g_task_return_pointer (completion, g_object_ref (fake_simple), g_object_unref);
  create_callback (NULL, G_ASYNC_RESULT (completion), create_user_data);

  defer_create = FALSE;
  create_callback = NULL;
  create_user_data = NULL;
}

int
main (int argc, char **argv)
{
  int status;

  g_test_init (&argc, &argv, NULL);

  fake_simple = g_object_new (fake_simple_get_type (), NULL);
  fake_client = g_object_new (fake_client_get_type (), NULL);
  g_test_add_func ("/weather/stop-holds-location-reference", stop_holds_a_reference_until_the_callback);
  g_test_add_func ("/weather/notify-signals-and-properties", notify_signals_and_properties_safe);
  g_test_add_func ("/weather/finalize-during-gclue-creation", finalize_during_gclue_creation_is_safe);

  status = g_test_run ();
  g_clear_object (&fake_client);
  g_clear_object (&fake_simple);
  return status;
}
