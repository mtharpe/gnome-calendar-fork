/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-http.h"
#include <libsoup/soup.h>
#include <string.h>

static void
realistic_headers (void)
{
  g_autoptr (SoupMessageHeaders) headers = soup_message_headers_new (SOUP_MESSAGE_HEADERS_RESPONSE);
  g_autoptr (GHashTable) collected = NULL;
  g_autoptr (GError) error = NULL;

  /* 30 headers of 100 bytes each: an 11-byte name and an 89-byte value. */
  for (guint i = 0; i < 30; i++)
    {
      g_autofree char *name = g_strdup_printf ("X-Header-%02u", i);
      g_autofree char *value = g_strdup_printf ("%089u", i);
      soup_message_headers_append (headers, name, value);
    }

  collected = gcal_conference_http_collect_headers (headers, &error);

  g_assert_no_error (error);
  g_assert_nonnull (collected);
  g_assert_cmpuint (g_hash_table_size (collected), ==, 30);
  g_assert_nonnull (g_hash_table_lookup (collected, "x-header-00"));
  g_assert_nonnull (g_hash_table_lookup (collected, "x-header-29"));
  g_assert_null (g_hash_table_lookup (collected, "X-Header-00"));
}

static void
too_many_headers (void)
{
  g_autoptr (SoupMessageHeaders) headers = soup_message_headers_new (SOUP_MESSAGE_HEADERS_RESPONSE);
  g_autoptr (GHashTable) collected = NULL;
  g_autoptr (GError) error = NULL;

  for (guint i = 0; i <= GCAL_CONFERENCE_HTTP_MAX_HEADERS; i++)
    {
      g_autofree char *name = g_strdup_printf ("X-Many-%03u", i);
      soup_message_headers_append (headers, name, "v");
    }

  collected = gcal_conference_http_collect_headers (headers, &error);

  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  g_assert_null (collected);
}

static void
too_large_header (void)
{
  g_autoptr (SoupMessageHeaders) headers = soup_message_headers_new (SOUP_MESSAGE_HEADERS_RESPONSE);
  g_autoptr (GHashTable) collected = NULL;
  g_autoptr (GError) error = NULL;
  g_autofree char *value = g_malloc (GCAL_CONFERENCE_HTTP_MAX_HEADER_BYTES + 2);

  memset (value, 'a', GCAL_CONFERENCE_HTTP_MAX_HEADER_BYTES + 1);
  value[GCAL_CONFERENCE_HTTP_MAX_HEADER_BYTES + 1] = '\0';
  soup_message_headers_append (headers, "X-Big", value);

  collected = gcal_conference_http_collect_headers (headers, &error);

  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  g_assert_null (collected);
}

/* The first header alone exceeds the byte cap; the many headers that follow
 * must not keep doing strlen/byte accounting once collection has failed. */
static void
too_large_first_header_with_many_following (void)
{
  g_autoptr (SoupMessageHeaders) headers = soup_message_headers_new (SOUP_MESSAGE_HEADERS_RESPONSE);
  g_autoptr (GHashTable) collected = NULL;
  g_autoptr (GError) error = NULL;
  g_autofree char *value = g_malloc (GCAL_CONFERENCE_HTTP_MAX_HEADER_BYTES + 2);

  memset (value, 'a', GCAL_CONFERENCE_HTTP_MAX_HEADER_BYTES + 1);
  value[GCAL_CONFERENCE_HTTP_MAX_HEADER_BYTES + 1] = '\0';
  soup_message_headers_append (headers, "X-First-Big", value);
  for (guint i = 0; i < 50; i++)
    {
      g_autofree char *name = g_strdup_printf ("X-After-%02u", i);
      soup_message_headers_append (headers, name, "v");
    }

  collected = gcal_conference_http_collect_headers (headers, &error);

  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  g_assert_null (collected);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/conference-http/headers/realistic", realistic_headers);
  g_test_add_func ("/conference-http/headers/too-many", too_many_headers);
  g_test_add_func ("/conference-http/headers/too-large", too_large_header);
  g_test_add_func ("/conference-http/headers/too-large-first-with-many-following",
                   too_large_first_header_with_many_following);
  return g_test_run ();
}
