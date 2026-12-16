/* gcal-event-invitees.c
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

#include "gcal-event-invitees.h"

#include "gcal-event-attendee.h"
#include "gcal-event-organizer.h"
#include "gcal-reminder-utils.h"

#include <glib/gi18n.h>
#include <libedataserver/libedataserver.h>

void
gcal_invitee_free (GcalInvitee *invitee)
{
  if (!invitee)
    return;

  g_free (invitee->name);
  g_free (invitee->address);
  g_free (invitee);
}

gchar *
gcal_address_normalize (const gchar *value)
{
  g_autofree gchar *copy = NULL;

  if (!value)
    return g_strdup ("");

  copy = g_strstrip (g_strdup (value));
  if (g_ascii_strncasecmp (copy, "mailto:", 7) == 0)
    return g_ascii_strdown (g_strstrip (copy + 7), -1);

  return g_ascii_strdown (copy, -1);
}

gboolean
gcal_address_is_mine (const gchar         *value,
                      const gchar * const *my_addresses)
{
  g_autofree gchar *address = NULL;

  if (!value || !my_addresses)
    return FALSE;

  address = gcal_address_normalize (value);
  if (!*address)
    return FALSE;

  for (guint i = 0; my_addresses[i]; i++)
    {
      g_autofree gchar *mine = gcal_address_normalize (my_addresses[i]);

      if (*mine && g_str_equal (mine, address))
        return TRUE;
    }

  return FALSE;
}

static GcalInvitee *
invitee_new (const gchar                *name,
             const gchar                *address,
             GcalEventAttendeePartStat   status,
             gboolean                    is_organizer,
             gboolean                    is_person,
             const gchar * const        *mine)
{
  GcalInvitee *invitee = g_new0 (GcalInvitee, 1);

  invitee->address = g_strdup (address);
  invitee->name = g_strdup (name && *name ? name : address);
  invitee->status = status;
  invitee->is_organizer = is_organizer;
  invitee->is_person = is_person;
  invitee->is_you = gcal_address_is_mine (address, mine);
  return invitee;
}

static gboolean
attendee_is_person (GcalEventAttendee *attendee)
{
  GcalEventAttendeeType type = gcal_event_attendee_get_attendee_type (attendee);

  return type != GCAL_EVENT_ATTENDEE_TYPE_ROOM &&
         type != GCAL_EVENT_ATTENDEE_TYPE_RESOURCE;
}

GPtrArray *
gcal_event_dup_invitees (GcalEvent           *event,
                         const gchar * const *my_addresses)
{
  g_autoptr (GPtrArray) result = g_ptr_array_new_with_free_func ((GDestroyNotify) gcal_invitee_free);
  g_autoptr (GPtrArray) places = g_ptr_array_new_with_free_func ((GDestroyNotify) gcal_invitee_free);
  GcalEventOrganizer *organizer;
  GListModel *attendees;
  g_autofree gchar *organizer_address = NULL;
  GcalInvitee *organizer_row = NULL;
  guint n;

  g_return_val_if_fail (GCAL_IS_EVENT (event), NULL);

  organizer = gcal_event_get_organizer (event);
  attendees = gcal_event_get_attendees (event);
  n = attendees ? g_list_model_get_n_items (attendees) : 0;

  if (organizer)
    {
      organizer_address = gcal_address_normalize (gcal_event_organizer_get_uri (organizer));
      if (*organizer_address)
        organizer_row = invitee_new (gcal_event_organizer_get_name (organizer),
                                     organizer_address, GCAL_EVENT_ATTENDEE_PART_NONE,
                                     TRUE, TRUE, my_addresses);
    }

  /* Organizer first, so reserve the slot; people next, rooms and resources last */
  if (organizer_row)
    g_ptr_array_add (result, organizer_row);

  for (guint i = 0; i < n; i++)
    {
      g_autoptr (GcalEventAttendee) attendee = g_list_model_get_item (attendees, i);
      g_autofree gchar *address = gcal_address_normalize (gcal_event_attendee_get_uri (attendee));
      gboolean person = attendee_is_person (attendee);

      if (organizer_row && g_strcmp0 (address, organizer_row->address) == 0)
        {
          const gchar *cn = gcal_event_attendee_get_name (attendee);

          organizer_row->status = gcal_event_attendee_get_part_status (attendee);
          if (cn && *cn && g_strcmp0 (organizer_row->name, organizer_row->address) == 0)
            {
              g_free (organizer_row->name);
              organizer_row->name = g_strdup (cn);
            }
          continue;
        }

      g_ptr_array_add (person ? result : places,
                       invitee_new (gcal_event_attendee_get_name (attendee), address,
                                    gcal_event_attendee_get_part_status (attendee),
                                    FALSE, person, my_addresses));
    }

  for (guint i = 0; i < places->len; i++)
    g_ptr_array_add (result, g_steal_pointer (&places->pdata[i]));
  places->len = 0;

  return g_steal_pointer (&result);
}

guint
gcal_invitees_count_people (GPtrArray *invitees)
{
  guint count = 0;

  for (guint i = 0; invitees && i < invitees->len; i++)
    {
      GcalInvitee *invitee = g_ptr_array_index (invitees, i);

      if (invitee->is_person && invitee->status != GCAL_EVENT_ATTENDEE_PART_NONE)
        count++;
    }

  return count;
}

gchar *
gcal_invitees_dup_heading (GPtrArray *invitees)
{
  guint yes = 0, maybe = 0, no = 0, pending = 0;
  g_autoptr (GPtrArray) parts = g_ptr_array_new_with_free_func (g_free);
  g_autofree gchar *list = NULL;

  for (guint i = 0; invitees && i < invitees->len; i++)
    {
      GcalInvitee *invitee = g_ptr_array_index (invitees, i);

      if (!invitee->is_person || invitee->status == GCAL_EVENT_ATTENDEE_PART_NONE)
        continue;

      switch (invitee->status)
        {
        case GCAL_EVENT_ATTENDEE_PART_ACCEPTED:  yes++; break;
        case GCAL_EVENT_ATTENDEE_PART_TENTATIVE: maybe++; break;
        case GCAL_EVENT_ATTENDEE_PART_DECLINED:  no++; break;
        default:                                 pending++; break;
        }
    }

  /* Translators: counts of invitees' replies, e.g. "2 yes, 1 maybe, 1 no reply" */
  if (yes)
    g_ptr_array_add (parts, g_strdup_printf (ngettext ("%u yes", "%u yes", yes), yes));
  if (maybe)
    g_ptr_array_add (parts, g_strdup_printf (ngettext ("%u maybe", "%u maybe", maybe), maybe));
  if (no)
    g_ptr_array_add (parts, g_strdup_printf (ngettext ("%u no", "%u no", no), no));
  if (pending)
    g_ptr_array_add (parts, g_strdup_printf (ngettext ("%u no reply", "%u no reply", pending), pending));

  if (parts->len == 0)
    return g_strdup (_("Invitees"));

  g_ptr_array_add (parts, NULL);
  /* Translators: separates the reply counts in "2 yes, 1 maybe" */
  list = g_strjoinv (_(", "), (gchar **) parts->pdata);
  /* Translators: %s is a list of reply counts, e.g. "Invitees · 2 yes, 1 maybe" */
  return g_strdup_printf (_("Invitees · %s"), list);
}

static void
add_address (GPtrArray   *out,
             const gchar *raw)
{
  g_autofree gchar *address = NULL;
  const gchar *open, *close;

  if (!raw)
    return;

  open = strchr (raw, '<');
  close = open ? strchr (open, '>') : NULL;
  if (open && close)
    {
      g_autofree gchar *inner = g_strndup (open + 1, close - open - 1);
      address = gcal_address_normalize (inner);
    }
  else
    {
      address = gcal_address_normalize (raw);
    }

  if (!strchr (address, '@'))
    return;

  for (guint i = 0; i < out->len; i++)
    if (g_strcmp0 (g_ptr_array_index (out, i), address) == 0)
      return;

  g_ptr_array_add (out, g_steal_pointer (&address));
}

static void
add_aliases (GPtrArray   *out,
             const gchar *aliases)
{
  g_auto (GStrv) split = NULL;

  if (!aliases)
    return;

  split = g_strsplit_set (aliases, ",;\n", -1);
  for (guint i = 0; split[i]; i++)
    add_address (out, split[i]);
}

gchar **
gcal_calendar_dup_my_addresses (GcalCalendar *calendar)
{
  g_autoptr (GPtrArray) out = g_ptr_array_new_with_free_func (g_free);
  g_autofree gchar *account = NULL;
  ESource *sources[2];

  g_return_val_if_fail (GCAL_IS_CALENDAR (calendar), NULL);

  sources[0] = gcal_calendar_get_source (calendar);
  sources[1] = gcal_calendar_get_parent_source (calendar);
  for (guint i = 0; i < G_N_ELEMENTS (sources); i++)
    {
      ESource *source = sources[i];

      if (!source || (i == 1 && source == sources[0]))
        continue;

      if (e_source_has_extension (source, E_SOURCE_EXTENSION_MAIL_IDENTITY))
        {
          ESourceMailIdentity *identity = e_source_get_extension (source, E_SOURCE_EXTENSION_MAIL_IDENTITY);

          add_address (out, e_source_mail_identity_get_address (identity));
          add_aliases (out, e_source_mail_identity_get_aliases (identity));
        }

      if (e_source_has_extension (source, E_SOURCE_EXTENSION_COLLECTION))
        {
          ESourceCollection *collection = e_source_get_extension (source, E_SOURCE_EXTENSION_COLLECTION);

          add_address (out, e_source_collection_get_identity (collection));
        }

      if (e_source_has_extension (source, E_SOURCE_EXTENSION_AUTHENTICATION))
        {
          ESourceAuthentication *auth = e_source_get_extension (source, E_SOURCE_EXTENSION_AUTHENTICATION);

          add_address (out, e_source_authentication_get_user (auth));
        }

      if (e_source_has_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND))
        {
          ESourceWebdav *webdav = e_source_get_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND);

          add_address (out, e_source_webdav_get_email_address (webdav));
        }
    }

  /* Include the backend's own email address cached during async calendar init
   * (zero D-Bus round trips on the main thread). */
  add_address (out, gcal_calendar_get_email_address (calendar));

  /* Reading the backend property synchronously is a D-Bus round trip, and the
   * popover resolves this for every preview. Fall back to it only when neither
   * the source nor the cached backend property identified the account. */
  if (out->len == 0)
    {
      account = gcal_reminder_dup_account_email (gcal_calendar_get_client (calendar));
      add_address (out, account);
    }

  g_ptr_array_add (out, NULL);
  return (gchar **) g_ptr_array_free (g_steal_pointer (&out), FALSE);
}
