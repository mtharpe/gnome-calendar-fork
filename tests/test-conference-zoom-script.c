/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-zoom-web.h"
#include <json-glib/json-glib.h>
#include <string.h>

/* A valid JSON argument string whose topic holds the text a hostile meeting
 * title could: markup, both characters that end or escape a JavaScript
 * literal, and the two line separators a page script treats as newlines. */
static const char hostile_parameters[] =
  "{\"topic\":\"a</script>\\\"\\\\ b\xe2\x80\xa8\xe2\x80\xa9\"}";

static void
uses_json_parse (void)
{
  g_autofree char *script = gcal_conference_zoom_web_build_script ("PROTOCOL", strlen ("PROTOCOL"),
                                                                   "OPERATION", strlen ("OPERATION"),
                                                                   "{}");

  g_assert_nonnull (strstr (script, "const args=JSON.parse(\""));
}

static void
escapes_hostile_text (void)
{
  const char *marker = "const args=JSON.parse(";
  g_autofree char *script = gcal_conference_zoom_web_build_script ("PROTOCOL", strlen ("PROTOCOL"),
                                                                   "OPERATION", strlen ("OPERATION"),
                                                                   hostile_parameters);
  const char *literal = strstr (script, marker);
  const char *literal_end;
  g_autofree char *wrapped = NULL;
  g_autoptr (JsonNode) parsed = NULL;
  JsonArray *array;

  g_assert_nonnull (literal);
  literal += strlen (marker);
  g_assert_cmpint (*literal, ==, '"');
  g_assert_null (strstr (script, "</script>"));
  g_assert_null (strstr (script, "\xe2\x80\xa8"));
  g_assert_null (strstr (script, "\xe2\x80\xa9"));

  /* Every quote inside the literal is escaped, so the next one closes it. */
  literal_end = strchr (literal + 1, '"');
  g_assert_nonnull (literal_end);
  wrapped = g_strdup_printf ("[%.*s]", (int) (literal_end - literal + 1), literal);
  parsed = json_from_string (wrapped, NULL);
  g_assert_nonnull (parsed);
  g_assert_true (JSON_NODE_HOLDS_ARRAY (parsed));
  array = json_node_get_array (parsed);
  g_assert_cmpuint (json_array_get_length (array), ==, 1);
  g_assert_cmpstr (json_array_get_string_element (array, 0), ==, hostile_parameters);
}

static void
rejects_null_parameters (void)
{
  g_test_expect_message (NULL, G_LOG_LEVEL_CRITICAL, "*parameters_json*");
  g_autofree char *script = gcal_conference_zoom_web_build_script ("PROTOCOL", strlen ("PROTOCOL"),
                                                                   "OPERATION", strlen ("OPERATION"),
                                                                   NULL);
  g_assert_null (script);
  g_test_assert_expected_messages ();
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/conference-zoom-script/uses-json-parse", uses_json_parse);
  g_test_add_func ("/conference-zoom-script/escapes-hostile-text", escapes_hostile_text);
  g_test_add_func ("/conference-zoom-script/rejects-null-parameters", rejects_null_parameters);
  return g_test_run ();
}
