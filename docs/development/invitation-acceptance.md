# Invitation acceptance fixture

Status: prepared scope; not authorized or executed. All tools run in the container.

Use the organizer's normal Google account and a controlled recipient mailbox.
`tools/verify-calendar-lifecycle` reads them from `CALENDAR_INVITATION_ACCOUNT`
and `CALENDAR_INVITATION_RECIPIENT`; the built-in placeholders
(`organizer@example.com`, `user@example.com`) never pass the identity check. No administrator permission, new OAuth registration or password sharing
is required. Do not add other recipients or reuse an older lifecycle permission.

The proposed disposable Meet fixture is titled “GNOME Calendar invitation
compatibility test”, starting 2026-11-16 at 12:00 UTC for 15 minutes, repeating
weekly twice. Its only recipient is the controlled address in `CALENDAR_INVITATION_RECIPIENT`.
Create once, inspect the saved event and received invitation, update its title
and start/end time, inspect the update, then cancel/delete that exact series and
inspect the cancellation. Preserve durable operation identity and exact remote ID;
never retry an uncertain creation as a new event. Do not touch unrelated meetings.

Before execution, obtain explicit approval covering these real calendar writes
and messages. If recipient inspection requires a connector or browser sign-in,
obtain access through its normal flow; never request passwords or tokens in chat.

Record separately:

- Production adapter result and exact fixture phase, without publishing private
  event identifiers, account tokens or message content.
- Received calendar MIME structure and applicable iTIP METHOD, stable UID,
  revision/SEQUENCE, DTSTAMP, organizer and sole attendee.
- Correct 15-minute duration and local display of the specified UTC times;
  recurrence count and exceptions where exercised.
- Unicode, punctuation and multiline notes preserved without calendar-property
  injection, broken escaping or damaged links.
- Clickable public Meet URL; no host-management token or credential in the invite.
- Update modifies the same recipient event; cancellation removes/cancels that
  event and does not leave a second invitation or recurring series.
- Actual recipient client used and its rendered event details. Gmail verification
  alone does not establish Outlook, Apple Calendar or every CalDAV client.

Zoom needs a separate fixture through the normal Calendar/EDS scheduling path.
Its website meeting creation is not an invitation-delivery mechanism. Repeat the
recipient checks with a shared Zoom series link, including full-series deletion
and a single-occurrence edit/cancellation that leaves the shared meeting intact.
That fixture must be separately prepared and authorized before execution.

Local/contacts calendars and servers without a verified scheduling route must
reject invitation sending before any remote conference is created. Teams remains
disabled until an eligible account and live verification are available.

Protocol references checked 2026-11-09:

- [iTIP, RFC 5546](https://www.rfc-editor.org/rfc/rfc5546.html): scheduling methods,
  organizer/attendee semantics and matching requests/cancellations.
- [Google Events insert](https://developers.google.com/workspace/calendar/api/v3/reference/events/insert):
  attendee notification routing, conference data and recurrence/time-zone fields.
