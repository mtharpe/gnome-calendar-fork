/* test-range-tree.c
 *
 * Copyright 2020 Georges Basile Stavracas Neto <georges.stavracas@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "gcal-range-tree.h"

/*********************************************************************************************************************/

static void
range_tree_new (void)
{
  g_autoptr (GcalRangeTree) range_tree = NULL;

  range_tree = gcal_range_tree_new ();
  g_assert_nonnull (range_tree);
}

/*********************************************************************************************************************/

static void
range_tree_insert (void)
{
  g_autoptr (GcalRangeTree) range_tree = NULL;
  g_autoptr (GcalRange) range = NULL;
  g_autoptr (GDateTime) start = NULL;
  g_autoptr (GDateTime) end = NULL;

  range_tree = gcal_range_tree_new ();
  g_assert_nonnull (range_tree);

  start = g_date_time_new_local (2020, 3, 17, 9, 30, 0);
  end = g_date_time_add_hours (start, 1);
  range = gcal_range_new (start, end, GCAL_RANGE_DEFAULT);

  gcal_range_tree_add_range (range_tree, range, (gpointer) 0xdeadbeef);
  g_assert_cmpint (gcal_range_tree_count_entries_at_range (range_tree, range), ==, 1);

  gcal_range_tree_add_range (range_tree, range, (gpointer) 0x8badf00d);
  g_assert_cmpint (gcal_range_tree_count_entries_at_range (range_tree, range), ==, 2);

  gcal_range_tree_add_range (range_tree, range, (gpointer) 0x0badcafe);
  g_assert_cmpint (gcal_range_tree_count_entries_at_range (range_tree, range), ==, 3);
}

/*********************************************************************************************************************/


static struct {
  const gchar *start;
  const gchar *end;
} ranges[] = {
  { "2020-03-05T00:00:00", "2020-03-10T00:00:00" },
  { "2020-03-05T00:00:00", "2020-03-10T00:00:00" },
  { "2020-03-18T00:00:00", "2020-03-20T00:00:00" },
  { "2020-03-05T00:00:00", "2020-03-20T00:00:00" },
  { "2020-03-05T00:00:00", "2020-03-28T00:00:00" },
  { "2020-03-12T00:00:00", "2020-03-20T00:00:00" },
  { "2020-03-22T00:00:00", "2020-03-28T00:00:00" },
};

static gboolean
traverse_func (GcalRange *range,
               gpointer   data,
               gpointer   user_data)
{
  g_assert_cmpint (GPOINTER_TO_INT (data), >=, 0);
  g_assert_cmpint (GPOINTER_TO_INT (data), <, G_N_ELEMENTS (ranges));
  return GCAL_TRAVERSE_CONTINUE;
}

static void
range_tree_traverse (void)
{
  g_autoptr (GcalRangeTree) range_tree = NULL;
  g_autoptr (GTimeZone) utc = NULL;
  gint i;

  range_tree = gcal_range_tree_new ();
  g_assert_nonnull (range_tree);

  utc = g_time_zone_new_utc ();
  for (i = 0; i < G_N_ELEMENTS (ranges); i++)
    {
      g_autoptr (GcalRange) range = NULL;

      range = gcal_range_new_take (g_date_time_new_from_iso8601 (ranges[i].start, utc),
                                   g_date_time_new_from_iso8601 (ranges[i].end, utc),
                                   GCAL_RANGE_DEFAULT);

      gcal_range_tree_add_range (range_tree, range, GINT_TO_POINTER (i));
    }

  gcal_range_tree_traverse (range_tree, G_PRE_ORDER, traverse_func, NULL);
  gcal_range_tree_traverse (range_tree, G_IN_ORDER, traverse_func, NULL);
  gcal_range_tree_traverse (range_tree, G_POST_ORDER, traverse_func, NULL);
}

/*********************************************************************************************************************/

static void
range_tree_smaller_range (void)
{
  g_autoptr (GcalRangeTree) range_tree = NULL;
  g_autoptr (GDateTime) range_start = NULL;
  g_autoptr (GDateTime) range_end = NULL;
  g_autoptr (GcalRange) range1 = NULL;
  g_autoptr (GcalRange) range2 = NULL;
  g_autoptr (GDateTime) start = NULL;
  g_autoptr (GDateTime) end = NULL;

  range_tree = gcal_range_tree_new ();
  g_assert_nonnull (range_tree);

  start = g_date_time_new_local (2020, 3, 17, 9, 30, 0);
  end = g_date_time_add_hours (start, 1);
  range1 = gcal_range_new (start, end, GCAL_RANGE_DEFAULT);

  gcal_range_tree_add_range (range_tree, range1, (gpointer) 0xdeadbeef);
  g_assert_cmpint (gcal_range_tree_count_entries_at_range (range_tree, range1), ==, 1);

  range_start = g_date_time_new_local (2020, 3, 20, 9, 30, 0);
  range_end = g_date_time_add_hours (range_start, 1);
  range2 = gcal_range_new (range_start, range_end, GCAL_RANGE_DEFAULT);

  g_assert_cmpint (gcal_range_tree_count_entries_at_range (range_tree, range2), ==, 0);
}

/*********************************************************************************************************************/

static void
range_tree_remove_data (void)
{
  g_autoptr (GcalRangeTree) range_tree = NULL;
  g_autoptr (GcalRange) range = NULL;
  g_autoptr (GDateTime) start = NULL;
  g_autoptr (GDateTime) end = NULL;

  range_tree = gcal_range_tree_new ();
  g_assert_nonnull (range_tree);

  start = g_date_time_new_local (2020, 3, 17, 9, 30, 0);
  end = g_date_time_add_hours (start, 1);
  range = gcal_range_new (start, end, GCAL_RANGE_DEFAULT);

  gcal_range_tree_add_range (range_tree, range, (gpointer) 0xdeadbeef);
  g_assert_cmpint (gcal_range_tree_count_entries_at_range (range_tree, range), ==, 1);

  gcal_range_tree_add_range (range_tree, range, (gpointer) 0xdeadbeef);
  g_assert_cmpint (gcal_range_tree_count_entries_at_range (range_tree, range), ==, 2);

  gcal_range_tree_add_range (range_tree, range, (gpointer) 0xbadcafe);
  g_assert_cmpint (gcal_range_tree_count_entries_at_range (range_tree, range), ==, 3);

  /* Remove the 2 deadbeefs */
  gcal_range_tree_remove_data (range_tree, (gpointer) 0xdeadbeef);
  g_assert_cmpint (gcal_range_tree_count_entries_at_range (range_tree, range), ==, 2);

  gcal_range_tree_remove_data (range_tree, (gpointer) 0xdeadbeef);
  g_assert_cmpint (gcal_range_tree_count_entries_at_range (range_tree, range), ==, 1);

  /* Try again */
  gcal_range_tree_remove_data (range_tree, (gpointer) 0xdeadbeef);
  g_assert_cmpint (gcal_range_tree_count_entries_at_range (range_tree, range), ==, 1);

  /* Remove bad cafe */
  gcal_range_tree_remove_data (range_tree, (gpointer) 0xbadcafe);
  g_assert_cmpint (gcal_range_tree_count_entries_at_range (range_tree, range), ==, 0);
}

/*********************************************************************************************************************/

static void
range_tree_deep_remove (void)
{
  static struct
  {
    const gchar *start;
    const gchar *end;
  } ranges[] = {
    { "2026-03-05T00:00:00", "2026-03-10T00:00:00" },
    { "2026-03-07T00:00:00", "2026-03-18T00:00:00" },
    { "2026-03-19T00:00:00", "2026-04-02T00:00:00" },
  };

  g_autoptr (GcalRangeTree) range_tree = NULL;
  g_autoptr (GcalRange) range = NULL;
  g_autoptr (GTimeZone) utc = NULL;
  gint i;

  g_test_bug ("1615");

  range_tree = gcal_range_tree_new ();
  g_assert_nonnull (range_tree);

  utc = g_time_zone_new_utc ();
  for (i = 0; i < G_N_ELEMENTS (ranges); i++)
    {
      g_clear_pointer (&range, gcal_range_unref);

      range = gcal_range_new_take (g_date_time_new_from_iso8601 (ranges[i].start, utc),
                                   g_date_time_new_from_iso8601 (ranges[i].end, utc),
                                   GCAL_RANGE_DEFAULT);

      gcal_range_tree_add_range (range_tree, range, GINT_TO_POINTER (i));
    }

  i--;

  g_assert_true (gcal_range_tree_has_entries_at_range (range_tree, range));

  gcal_range_tree_remove_range (range_tree, range, GINT_TO_POINTER (i));

  g_assert_false (gcal_range_tree_has_entries_at_range (range_tree, range));
}

/*********************************************************************************************************************/

/*
 * Randomized insert/remove churn shared by the invariant and brute-force
 * tests. g_test_rand_*() uses a fixed seed unless the --seed option is given,
 * so a failing run is reproducible.
 *
 * The generator reproduces the range shapes the application stores: zero-length
 * DEFAULT ranges (an event with DTSTART == DTEND), DATE_ONLY ranges (all-day
 * events, built at UTC midnight) and timed ranges in a non-UTC zone. The
 * brute-force oracle always asks gcal_range_calculate_overlap().
 */
typedef struct
{
  GcalRange *range;
  gpointer   data;
} ChurnEntry;

typedef struct
{
  GcalRangeTree *tree;
  GDateTime     *base;           /* DEFAULT ranges and queries */
  GDateTime     *date_only_base; /* DATE_ONLY ranges and queries */
  GTimeZone     *zone;           /* zone of @base; NULL means UTC */
  GPtrArray     *entries;
  guint          next_data;
  guint          repeated_ranges;
  gboolean       date_only;
  gboolean       mixed_types;
  gboolean       zero_length;
} Churn;

static void
churn_entry_free (ChurnEntry *entry)
{
  g_clear_pointer (&entry->range, gcal_range_unref);
  g_free (entry);
}

static void
churn_free (Churn *churn)
{
  g_clear_pointer (&churn->tree, gcal_range_tree_unref);
  g_clear_pointer (&churn->base, g_date_time_unref);
  g_clear_pointer (&churn->date_only_base, g_date_time_unref);
  g_clear_pointer (&churn->zone, g_time_zone_unref);
  g_clear_pointer (&churn->entries, g_ptr_array_unref);
  g_free (churn);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Churn, churn_free)

static Churn *
churn_new_full (GTimeZone *zone,
                gboolean   date_only,
                gboolean   mixed_types,
                gboolean   zero_length)
{
  Churn *churn;

  churn = g_new0 (Churn, 1);
  churn->tree = gcal_range_tree_new ();
  churn->zone = zone ? g_time_zone_ref (zone) : g_time_zone_new_utc ();
  churn->base = g_date_time_new (churn->zone, 2026, 1, 1, 0, 0, 0);
  /* All-day events are built at UTC midnight, timed ones in a local zone. */
  churn->date_only_base = mixed_types
                          ? g_date_time_new_utc (2026, 1, 1, 0, 0, 0)
                          : g_date_time_ref (churn->base);
  churn->entries = g_ptr_array_new_with_free_func ((GDestroyNotify) churn_entry_free);
  churn->next_data = 1;
  churn->date_only = date_only;
  churn->mixed_types = mixed_types;
  churn->zero_length = zero_length;

  return churn;
}

static Churn *
churn_new (void)
{
  return churn_new_full (NULL, FALSE, FALSE, FALSE);
}

static GcalRange *
churn_random_default_range (Churn *churn)
{
  /* 30 minutes to 10 days; half-hour start steps make repeats likely. */
  static const gint durations[] = {
    30, 60, 90, 120, 180, 240, 360, 720,
    1440, 2880, 4320, 7200, 10080, 14400,
  };

  g_autoptr (GDateTime) start = NULL;
  g_autoptr (GDateTime) end = NULL;
  gint duration;
  gint start_minutes;

  start_minutes = g_test_rand_int_range (0, 30 * 24 * 2) * 30;
  duration = durations[g_test_rand_int_range (0, (gint32) G_N_ELEMENTS (durations))];

  start = g_date_time_add_minutes (churn->base, start_minutes);

  /* Zero-length markers are valid iCalendar (DTSTART == DTEND). */
  if (churn->zero_length && g_test_rand_int_range (0, 4) == 0)
    end = g_date_time_ref (start);
  else
    end = g_date_time_add_minutes (start, duration);

  return gcal_range_new (start, end, GCAL_RANGE_DEFAULT);
}

/*
 * Timed range that stays within one local day. Used for the mixed tree so a
 * timed range never shares its (start_date, end_date) key with a whole-day
 * DATE_ONLY range: the tree stores one range per node, and ranges that compare
 * equal share a node, which is only sound when they are interchangeable.
 */
static GcalRange *
churn_random_same_day_range (Churn *churn)
{
  static const gint durations[] = { 30, 60, 90, 120, 180, 240, 360 };

  g_autoptr (GDateTime) day_start = NULL;
  g_autoptr (GDateTime) start = NULL;
  g_autoptr (GDateTime) end = NULL;
  gint duration;
  gint start_minutes;

  day_start = g_date_time_add_days (churn->base, g_test_rand_int_range (0, 30));
  start_minutes = (8 * 60) + (g_test_rand_int_range (0, 13) * 30); /* 08:00-14:00 */
  duration = durations[g_test_rand_int_range (0, (gint32) G_N_ELEMENTS (durations))];

  start = g_date_time_add_minutes (day_start, start_minutes);
  end = g_date_time_add_minutes (start, duration);

  return gcal_range_new (start, end, GCAL_RANGE_DEFAULT);
}

static GcalRange *
churn_random_date_only_range (Churn *churn,
                              gboolean zero_length)
{
  g_autoptr (GDateTime) start = NULL;
  g_autoptr (GDateTime) end = NULL;
  gint duration_days;
  gint start_days;

  start_days = g_test_rand_int_range (0, 30);

  if (zero_length && g_test_rand_int_range (0, 4) == 0)
    duration_days = 0;
  else
    duration_days = g_test_rand_int_range (1, 8);

  start = g_date_time_add_days (churn->date_only_base, start_days);
  end = g_date_time_add_days (start, duration_days);

  return gcal_range_new (start, end, GCAL_RANGE_DATE_ONLY);
}

static GcalRange *
churn_random_range (Churn *churn)
{
  if (churn->mixed_types)
    {
      if (g_test_rand_int_range (0, 2) == 0)
        return churn_random_date_only_range (churn, FALSE);

      return churn_random_same_day_range (churn);
    }

  if (churn->date_only)
    return churn_random_date_only_range (churn, churn->zero_length);

  return churn_random_default_range (churn);
}

static void
churn_add_range (Churn     *churn,
                 GcalRange *range)
{
  ChurnEntry *entry;

  entry = g_new0 (ChurnEntry, 1);
  entry->range = gcal_range_ref (range);
  entry->data = GUINT_TO_POINTER (churn->next_data++);

  gcal_range_tree_add_range (churn->tree, range, entry->data);
  g_ptr_array_add (churn->entries, entry);
}

static void
churn_insert (Churn *churn)
{
  g_autoptr (GcalRange) range = NULL;

  /* Reuse an existing range now and then, so some nodes get hits above one. */
  if (churn->entries->len > 0 && g_test_rand_int_range (0, 5) == 0)
    {
      ChurnEntry *existing;

      existing = g_ptr_array_index (churn->entries,
                                    g_test_rand_int_range (0, (gint32) churn->entries->len));
      range = gcal_range_ref (existing->range);
      churn->repeated_ranges++;
    }
  else
    {
      range = churn_random_range (churn);
    }

  churn_add_range (churn, range);
}

static void
churn_remove (Churn *churn)
{
  ChurnEntry *entry;
  guint index;

  g_assert_cmpuint (churn->entries->len, >, 0);

  index = g_test_rand_int_range (0, (gint32) churn->entries->len);
  entry = g_ptr_array_index (churn->entries, index);

  gcal_range_tree_remove_range (churn->tree, entry->range, entry->data);

  g_ptr_array_remove_index (churn->entries, index);
}

static void
churn_step (Churn *churn)
{
  /* 60% inserts, 40% removals of a previously inserted range. */
  if (g_test_rand_int_range (0, 100) < 60 || churn->entries->len == 0)
    churn_insert (churn);
  else
    churn_remove (churn);
}

static GcalRange *
churn_random_date_only_query (Churn *churn)
{
  g_autoptr (GDateTime) start = NULL;
  g_autoptr (GDateTime) end = NULL;
  gint duration_days;
  gint start_days;

  start_days = g_test_rand_int_range (0, 30);

  if (churn->zero_length && g_test_rand_int_range (0, 4) == 0)
    duration_days = 0;
  else
    duration_days = g_test_rand_int_range (1, 4);

  start = g_date_time_add_days (churn->date_only_base, start_days);
  end = g_date_time_add_days (start, duration_days);

  return gcal_range_new (start, end, GCAL_RANGE_DATE_ONLY);
}

static GcalRange *
churn_random_query (Churn *churn)
{
  static const gint durations[] = { 30, 60, 240, 1440, 2880 };

  g_autoptr (GDateTime) start = NULL;
  g_autoptr (GDateTime) end = NULL;
  gint duration;
  gint start_minutes;

  if (churn->mixed_types && g_test_rand_int_range (0, 2) == 0)
    return churn_random_date_only_query (churn);

  if (churn->date_only)
    return churn_random_date_only_query (churn);

  start_minutes = g_test_rand_int_range (0, 30 * 24 * 2) * 30;
  duration = durations[g_test_rand_int_range (0, (gint32) G_N_ELEMENTS (durations))];

  start = g_date_time_add_minutes (churn->base, start_minutes);

  if (churn->zero_length && g_test_rand_int_range (0, 4) == 0)
    end = g_date_time_ref (start);
  else
    end = g_date_time_add_minutes (start, duration);

  return gcal_range_new (start, end, GCAL_RANGE_DEFAULT);
}

static gint
compare_data_pointers (gconstpointer a,
                       gconstpointer b)
{
  gsize data_a = (gsize) *(gpointer *) a;
  gsize data_b = (gsize) *(gpointer *) b;

  if (data_a < data_b)
    return -1;
  if (data_a > data_b)
    return 1;

  return 0;
}

static void
churn_check_query (Churn     *churn,
                   GcalRange *query,
                   guint      operation)
{
  g_autoptr (GPtrArray) expected = g_ptr_array_new ();
  g_autoptr (GPtrArray) actual = NULL;
  gboolean has_entries;
  guint64 count;
  guint i;

  for (i = 0; i < churn->entries->len; i++)
    {
      ChurnEntry *entry = g_ptr_array_index (churn->entries, i);

      if (gcal_range_calculate_overlap (entry->range, query, NULL) != GCAL_RANGE_NO_OVERLAP)
        g_ptr_array_add (expected, entry->data);
    }

  count = gcal_range_tree_count_entries_at_range (churn->tree, query);
  has_entries = gcal_range_tree_has_entries_at_range (churn->tree, query);
  actual = gcal_range_tree_get_data_at_range (churn->tree, query);

  if (count != expected->len)
    g_test_message ("operation %u: counted %" G_GUINT64_FORMAT ", expected %u",
                    operation, count, expected->len);

  g_assert_cmpuint (count, ==, expected->len);
  g_assert_cmpint (has_entries, ==, expected->len > 0);

  if (!actual)
    {
      g_assert_cmpuint (expected->len, ==, 0);
      return;
    }

  g_ptr_array_sort (actual, compare_data_pointers);
  g_ptr_array_sort (expected, compare_data_pointers);

  if (actual->len != expected->len)
    g_test_message ("operation %u: gathered %u entries, expected %u",
                    operation, actual->len, expected->len);

  g_assert_cmpuint (actual->len, ==, expected->len);

  for (i = 0; i < actual->len; i++)
    g_assert_true (g_ptr_array_index (actual, i) == g_ptr_array_index (expected, i));
}

static void
range_tree_invariants_after_churn (void)
{
  g_autoptr (Churn) churn = churn_new ();
  guint i;

  for (i = 0; i < 2000; i++)
    {
      churn_step (churn);

      if (!gcal_range_tree_check_invariants (churn->tree))
        {
          g_test_message ("invariants broken after operation %u", i);
          g_assert_not_reached ();
        }
    }

  /* The churn must exercise hit counts above one. */
  g_assert_cmpuint (churn->repeated_ranges, >, 0);
}

/*********************************************************************************************************************/

/*
 * Churns @churn and, every 50 operations, checks the three range-tree queries
 * against a brute-force gcal_range_calculate_overlap() scan.
 */
static void
churn_run_query_batches (Churn *churn,
                         guint  operations,
                         guint  queries_per_batch)
{
  guint i;
  guint q;

  for (i = 0; i < operations; i++)
    {
      churn_step (churn);

      if ((i + 1) % 50 != 0)
        continue;

      for (q = 0; q < queries_per_batch; q++)
        {
          g_autoptr (GcalRange) query = churn_random_query (churn);

          churn_check_query (churn, query, i + 1);
        }
    }
}

static void
range_tree_query_matches_brute_force (void)
{
  g_autoptr (Churn) churn = churn_new ();
  g_autoptr (Churn) zero_length = churn_new_full (NULL, FALSE, FALSE, TRUE);

  churn_run_query_batches (churn, 2000, 20);
  churn_run_query_batches (zero_length, 1000, 20);
}

/*********************************************************************************************************************/

/*
 * A zero-length stored range at exactly the query start overlaps the query in
 * gcal_range_calculate_overlap(). The pruned walk must visit it instead of
 * treating "subtree max == query_start" as non-overlapping. This is the week
 * view case where a second event is placed on top of a zero-duration one.
 */
static void
range_tree_zero_length_overlap (void)
{
  g_autoptr (GcalRangeTree) range_tree = gcal_range_tree_new ();
  g_autoptr (GTimeZone) utc = g_time_zone_new_utc ();
  g_autoptr (GDateTime) t = NULL;
  g_autoptr (GDateTime) hour_end = NULL;
  g_autoptr (GDateTime) query_end = NULL;
  g_autoptr (GcalRange) zero = NULL;
  g_autoptr (GcalRange) hour = NULL;
  g_autoptr (GcalRange) query = NULL;
  g_autoptr (GPtrArray) actual = NULL;
  gpointer zero_data = GINT_TO_POINTER (1);
  gpointer hour_data = GINT_TO_POINTER (2);

  t = g_date_time_new (utc, 2026, 5, 1, 10, 0, 0);
  hour_end = g_date_time_add_hours (t, 1);
  query_end = g_date_time_add_minutes (t, 30);

  zero = gcal_range_new (t, t, GCAL_RANGE_DEFAULT);
  hour = gcal_range_new (t, hour_end, GCAL_RANGE_DEFAULT);
  query = gcal_range_new (t, query_end, GCAL_RANGE_DEFAULT);

  /*
   * Insert the one-hour range first: it becomes the root, so the zero-length
   * range is its left child and the old "subtree max <= query_start" check
   * prunes that whole subtree before visiting it.
   */
  gcal_range_tree_add_range (range_tree, hour, hour_data);
  gcal_range_tree_add_range (range_tree, zero, zero_data);

  /* The oracle: both ranges overlap [t, t + 30m). */
  g_assert_cmpint (gcal_range_calculate_overlap (zero, query, NULL), !=, GCAL_RANGE_NO_OVERLAP);
  g_assert_cmpint (gcal_range_calculate_overlap (hour, query, NULL), !=, GCAL_RANGE_NO_OVERLAP);

  g_assert_true (gcal_range_tree_has_entries_at_range (range_tree, query));
  g_assert_cmpuint (gcal_range_tree_count_entries_at_range (range_tree, query), ==, 2);

  actual = gcal_range_tree_get_data_at_range (range_tree, query);
  g_assert_nonnull (actual);
  g_assert_cmpuint (actual->len, ==, 2);
  g_ptr_array_sort (actual, compare_data_pointers);

  g_assert_true (g_ptr_array_index (actual, 0) == zero_data);
  g_assert_true (g_ptr_array_index (actual, 1) == hour_data);
}

/*********************************************************************************************************************/

/*
 * Mixed DATE_ONLY / DEFAULT tree with the zone combination from the review:
 * an all-day event is stored at UTC midnight, a timed event in a zone ahead
 * of it. The all-day event's instant start lies after the queried day, but by
 * date stamps it sorts before the timed event that does overlap. The instant
 * based in-order STOP used to skip the timed event and lose the dot.
 */
static void
range_tree_date_only_zone_disagreement (void)
{
  g_autoptr (GTimeZone) user_zone = g_time_zone_new_offset (5 * 3600);   /* +05:00 */
  g_autoptr (GTimeZone) event_zone = g_time_zone_new_offset (14 * 3600); /* +14:00 */
  g_autoptr (Churn) churn = churn_new_full (user_zone, FALSE, TRUE, FALSE);
  g_autoptr (GDateTime) query_start = NULL;
  g_autoptr (GDateTime) query_end = NULL;
  g_autoptr (GDateTime) all_day_start = NULL;
  g_autoptr (GDateTime) all_day_end = NULL;
  g_autoptr (GDateTime) timed_start = NULL;
  g_autoptr (GDateTime) timed_end = NULL;
  g_autoptr (GcalRange) query = NULL;
  g_autoptr (GcalRange) all_day = NULL;
  g_autoptr (GcalRange) timed = NULL;

  /* The queried day is 2026-01-15 in +05:00. */
  query_start = g_date_time_new (user_zone, 2026, 1, 15, 0, 0, 0);
  query_end = g_date_time_add_days (query_start, 1);
  query = gcal_range_new (query_start, query_end, GCAL_RANGE_DEFAULT);

  /* All-day event on 2026-01-16, at UTC midnight. */
  all_day_start = g_date_time_new_utc (2026, 1, 16, 0, 0, 0);
  all_day_end = g_date_time_add_days (all_day_start, 1);
  all_day = gcal_range_new (all_day_start, all_day_end, GCAL_RANGE_DATE_ONLY);

  /* Timed event in +14:00 starting 2026-01-16 00:30 local (2026-01-15 10:30Z),
   * spanning into 2026-01-18 local: it overlaps the queried day. */
  timed_start = g_date_time_new (event_zone, 2026, 1, 16, 0, 30, 0);
  timed_end = g_date_time_new (event_zone, 2026, 1, 18, 0, 0, 0);
  timed = gcal_range_new (timed_start, timed_end, GCAL_RANGE_DEFAULT);

  /*
   * Insert the all-day range first so it is the root: the instant STOP then
   * fires before the timed range in its right subtree is visited.
   */
  churn_add_range (churn, all_day);
  churn_add_range (churn, timed);

  churn_check_query (churn, query, 0);
}

/*
 * Churn over DATE_ONLY ranges and a mixed DATE_ONLY + DEFAULT tree in a
 * non-UTC zone. After every batch the three queries must equal the
 * brute-force overlap scan.
 */
static void
range_tree_date_only_matches_brute_force (void)
{
  g_autoptr (GTimeZone) zone = g_time_zone_new_offset (5 * 3600 + 1800); /* +05:30 */
  g_autoptr (Churn) date_only = churn_new_full (zone, TRUE, FALSE, TRUE);
  g_autoptr (Churn) mixed = churn_new_full (zone, FALSE, TRUE, FALSE);

  range_tree_date_only_zone_disagreement ();

  churn_run_query_batches (date_only, 1000, 20);
  churn_run_query_batches (mixed, 1000, 20);
}

/*********************************************************************************************************************/

/*********************************************************************************************************************/

/*
 * gcal_range_calculate_overlap() compares whole unix seconds, but the pruned
 * walk used to compare GDateTime sub-second instants. Querying a zero-length
 * range with sub-second components must not prune a subtree whose max is in
 * the same second as the query start: a zero-length stored range in that
 * second is counted as EQUAL by the overlap check, and the one-hour range
 * starting in that second overlaps too.
 */
static void
range_tree_zero_length_query_upper_bound (void)
{
  g_autoptr (GcalRangeTree) range_tree = gcal_range_tree_new ();
  g_autoptr (GTimeZone) utc = g_time_zone_new_utc ();
  g_autoptr (GDateTime) t = NULL;
  g_autoptr (GDateTime) hour_end = NULL;
  g_autoptr (GDateTime) query_time = NULL;
  g_autoptr (GcalRange) hour = NULL;
  g_autoptr (GcalRange) zero = NULL;
  g_autoptr (GcalRange) query = NULL;
  g_autoptr (GPtrArray) actual = NULL;
  gpointer hour_data = GINT_TO_POINTER (1);
  gpointer zero_data = GINT_TO_POINTER (2);

  t = g_date_time_new (utc, 2026, 5, 1, 10, 0, 0); /* whole second */
  hour_end = g_date_time_add_hours (t, 1);
  query_time = g_date_time_add (t, 300 * G_TIME_SPAN_MILLISECOND);

  hour = gcal_range_new (t, hour_end, GCAL_RANGE_DEFAULT);
  zero = gcal_range_new (t, t, GCAL_RANGE_DEFAULT);
  query = gcal_range_new (query_time, query_time, GCAL_RANGE_DEFAULT);

  /*
   * Insert the one-hour range first so it is the root; the zero-length range
   * at the same second becomes its left child with max == t. The old
   * sub-second "subtree max < query_start" check pruned that child even though
   * both ranges share the query's unix second and are counted by the overlap
   * check.
   */
  gcal_range_tree_add_range (range_tree, hour, hour_data);
  gcal_range_tree_add_range (range_tree, zero, zero_data);

  g_assert_cmpint (gcal_range_calculate_overlap (hour, query, NULL), !=, GCAL_RANGE_NO_OVERLAP);
  g_assert_cmpint (gcal_range_calculate_overlap (zero, query, NULL), !=, GCAL_RANGE_NO_OVERLAP);

  g_assert_cmpuint (gcal_range_tree_count_entries_at_range (range_tree, query), ==, 2);

  actual = gcal_range_tree_get_data_at_range (range_tree, query);
  g_assert_nonnull (actual);
  g_assert_cmpuint (actual->len, ==, 2);
  g_ptr_array_sort (actual, compare_data_pointers);
  g_assert_true (g_ptr_array_index (actual, 0) == hour_data);
  g_assert_true (g_ptr_array_index (actual, 1) == zero_data);
}

/*********************************************************************************************************************/

/*
 * The mirror of the upper bound: a range starting later in the query's second
 * is counted by the overlap check, so the sub-second "node starts after
 * query_end" stop must not prune it. A range starting a whole second later is
 * still pruned correctly.
 */
static void
range_tree_zero_length_query_lower_bound (void)
{
  g_autoptr (GcalRangeTree) range_tree = gcal_range_tree_new ();
  g_autoptr (GTimeZone) utc = g_time_zone_new_utc ();
  g_autoptr (GDateTime) t = NULL;
  g_autoptr (GDateTime) same_second = NULL;
  g_autoptr (GDateTime) same_second_end = NULL;
  g_autoptr (GDateTime) later = NULL;
  g_autoptr (GDateTime) later_end = NULL;
  g_autoptr (GDateTime) query_time = NULL;
  g_autoptr (GDateTime) half_end = NULL;
  g_autoptr (GcalRange) same_second_range = NULL;
  g_autoptr (GcalRange) later_range = NULL;
  g_autoptr (GcalRange) query = NULL;
  g_autoptr (GcalRange) query_with_end = NULL;
  g_autoptr (GPtrArray) actual = NULL;
  gpointer same_second_data = GINT_TO_POINTER (1);
  gpointer later_data = GINT_TO_POINTER (2);

  t = g_date_time_new (utc, 2026, 5, 1, 10, 0, 0); /* whole second */
  same_second = g_date_time_add (t, 700 * G_TIME_SPAN_MILLISECOND);
  same_second_end = g_date_time_add_hours (same_second, 1);
  later = g_date_time_add_seconds (t, 1);
  later_end = g_date_time_add_hours (later, 1);
  query_time = g_date_time_add (t, 300 * G_TIME_SPAN_MILLISECOND);
  half_end = g_date_time_add (t, 500 * G_TIME_SPAN_MILLISECOND);

  same_second_range = gcal_range_new (same_second, same_second_end, GCAL_RANGE_DEFAULT);
  later_range = gcal_range_new (later, later_end, GCAL_RANGE_DEFAULT);
  query = gcal_range_new (query_time, query_time, GCAL_RANGE_DEFAULT);
  query_with_end = gcal_range_new (t, half_end, GCAL_RANGE_DEFAULT);

  gcal_range_tree_add_range (range_tree, same_second_range, same_second_data);
  gcal_range_tree_add_range (range_tree, later_range, later_data);

  /* The zero-length query and the short query both stay in second t. */
  g_assert_cmpint (gcal_range_calculate_overlap (same_second_range, query, NULL), !=, GCAL_RANGE_NO_OVERLAP);
  g_assert_cmpint (gcal_range_calculate_overlap (later_range, query, NULL), ==, GCAL_RANGE_NO_OVERLAP);
  g_assert_cmpint (gcal_range_calculate_overlap (same_second_range, query_with_end, NULL), !=, GCAL_RANGE_NO_OVERLAP);
  g_assert_cmpint (gcal_range_calculate_overlap (later_range, query_with_end, NULL), ==, GCAL_RANGE_NO_OVERLAP);

  g_assert_cmpuint (gcal_range_tree_count_entries_at_range (range_tree, query), ==, 1);
  actual = gcal_range_tree_get_data_at_range (range_tree, query);
  g_assert_nonnull (actual);
  g_assert_cmpuint (actual->len, ==, 1);
  g_assert_true (g_ptr_array_index (actual, 0) == same_second_data);

  /* .5s on the query end still prunes the range starting one second later. */
  g_clear_pointer (&actual, g_ptr_array_unref);
  g_assert_cmpuint (gcal_range_tree_count_entries_at_range (range_tree, query_with_end), ==, 1);
  actual = gcal_range_tree_get_data_at_range (range_tree, query_with_end);
  g_assert_nonnull (actual);
  g_assert_cmpuint (actual->len, ==, 1);
  g_assert_true (g_ptr_array_index (actual, 0) == same_second_data);
}

gint
main (gint   argc,
      gchar *argv[])
{
  g_setenv ("TZ", "UTC", TRUE);

  g_test_init (&argc, &argv, NULL);
  g_test_bug_base ("https://gitlab.gnome.org/GNOME/gnome-calendar/-/issues/");

  g_test_add_func ("/range-tree/new", range_tree_new);
  g_test_add_func ("/range-tree/insert", range_tree_insert);
  g_test_add_func ("/range-tree/traverse", range_tree_traverse);
  g_test_add_func ("/range-tree/smaller-range", range_tree_smaller_range);
  g_test_add_func ("/range-tree/remove-data", range_tree_remove_data);
  g_test_add_func ("/range-tree/deep-remove", range_tree_deep_remove);
  g_test_add_func ("/range-tree/invariants-after-churn", range_tree_invariants_after_churn);
  g_test_add_func ("/range-tree/query-matches-brute-force", range_tree_query_matches_brute_force);
  g_test_add_func ("/range-tree/zero-length-overlap", range_tree_zero_length_overlap);
  g_test_add_func ("/range-tree/zero-length-query-upper-bound", range_tree_zero_length_query_upper_bound);
  g_test_add_func ("/range-tree/zero-length-query-lower-bound", range_tree_zero_length_query_lower_bound);
  g_test_add_func ("/range-tree/date-only-matches-brute-force", range_tree_date_only_matches_brute_force);

  return g_test_run ();
}
