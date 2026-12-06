/* tests/test-settings.c */
#include <gio/gio.h>

static void
hide_declined_defaults_to_true (void)
{
  GSettingsSchemaSource *source = g_settings_schema_source_get_default ();
  GSettingsSchema *schema = g_settings_schema_source_lookup (source, "org.gnome.calendar", TRUE);
  g_autoptr (GVariant) value = NULL;
  g_autoptr (GSettingsSchemaKey) key = NULL;

  g_assert_nonnull (schema);
  g_assert_true (g_settings_schema_has_key (schema, "hide-declined-events"));
  key = g_settings_schema_get_key (schema, "hide-declined-events");
  value = g_settings_schema_key_get_default_value (key);
  g_assert_true (g_variant_is_of_type (value, G_VARIANT_TYPE_BOOLEAN));
  g_assert_true (g_variant_get_boolean (value));
  g_settings_schema_unref (schema);
}

static void
muted_notification_sources_defaults_to_empty (void)
{
  GSettingsSchemaSource *source = g_settings_schema_source_get_default ();
  GSettingsSchema *schema = g_settings_schema_source_lookup (source, "org.gnome.calendar", TRUE);
  g_autoptr (GVariant) value = NULL;
  g_autoptr (GSettingsSchemaKey) key = NULL;

  g_assert_nonnull (schema);
  g_assert_true (g_settings_schema_has_key (schema, "muted-notification-sources"));
  key = g_settings_schema_get_key (schema, "muted-notification-sources");
  g_assert_true (g_variant_type_equal (g_settings_schema_key_get_value_type (key),
                                       G_VARIANT_TYPE_STRING_ARRAY));
  value = g_settings_schema_key_get_default_value (key);
  g_assert_true (g_variant_is_of_type (value, G_VARIANT_TYPE_STRING_ARRAY));
  g_assert_cmpuint (g_variant_n_children (value), ==, 0);
  g_settings_schema_unref (schema);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/settings/hide-declined-default", hide_declined_defaults_to_true);
  g_test_add_func ("/settings/muted-notification-sources-default", muted_notification_sources_defaults_to_empty);
  return g_test_run ();
}
