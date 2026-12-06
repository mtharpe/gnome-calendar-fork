/* gcal-event-invitees.h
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

#pragma once

#include "gcal-calendar.h"
#include "gcal-enums.h"
#include "gcal-event.h"

G_BEGIN_DECLS

typedef struct
{
  gchar                     *name;      /* CN, else the address */
  gchar                     *address;   /* lower-case, without mailto: */
  GcalEventAttendeePartStat  status;    /* NONE for an organizer with no attendee entry */
  gboolean                   is_organizer;
  gboolean                   is_you;
  gboolean                   is_person;  /* CUTYPE is not ROOM/RESOURCE */
} GcalInvitee;

void        gcal_invitee_free                 (GcalInvitee          *invitee);
GPtrArray  *gcal_event_dup_invitees           (GcalEvent            *event,
                                               const gchar * const  *my_addresses);
gchar      *gcal_invitees_dup_heading         (GPtrArray            *invitees);
guint       gcal_invitees_count_people        (GPtrArray            *invitees);
gchar     **gcal_calendar_dup_my_addresses    (GcalCalendar         *calendar);

/* The one address matcher for "You" and replies: @value (an ATTENDEE or
 * ORGANIZER value, or a bare address) is trimmed, loses any "mailto:" and is
 * compared case-insensitively with @my_addresses. */
gchar      *gcal_address_normalize            (const gchar          *value);
gboolean    gcal_address_is_mine              (const gchar          *value,
                                               const gchar * const  *my_addresses);

G_END_DECLS
