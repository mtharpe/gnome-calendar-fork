# Zoom save refusal diagnostics (#59)

When Zoom refuses to add a meeting before saving anything, Calendar now records
which of its checks refused. It is diagnostics only. Success, retry, cleanup and
ownership still follow the operation's `GcalConferenceError` reason alone. The
code adds no retry, no Zoom write and no change to the calendar.

## What is recorded

`GcalConferenceRefusal` (`src/conferencing/gcal-conference-types.h`) is a
closed list of numbered checks:

- Calendar's own checks of the event: title, start, end, time zone, duration,
  whole-minute start.
- Zoom's account page.
- Zoom's scheduling page: page, scheduler module (missing, duplicate or
  classic), import, reviewed save function.
- The account's settings and meeting defaults: calendar sync, draft schema,
  date format, title, request syntax, time zone, personal meeting ID, recurring
  policy, invitees, channel, alternative hosts, registration.
- Each named missing or locked form field.

Only these refusals carry a code:

- `UNSUPPORTED`, as provider error code 3.
- `INELIGIBLE`, as provider error code 2. This covers Zoom's two-way calendar
  sync.

The rules for each part are:

- **Page scripts.** They send a fixed `detail` constant with a refusal. The
  native side keeps it only when it exactly matches an allowlisted constant.
  Any other value maps to `UNSPECIFIED`, and nothing from the page is kept.
  That includes a value of another JSON type, an unknown or oversized string,
  and one shaped like an address, a link or an identifier.
- **Journal.** The code is saved with the same transition that records the
  refusal, as the operation's optional `refusal` number.
  - A non-split create saves it with `DONE`.
  - A split saves it with `NEEDS_ATTENTION`, which can resume to `PREPARED`.
  - Each new create attempt clears it.
- **Reading old and new journals.**
  - A journal without the field reads as `NONE`.
  - A number or type this build does not know reads as `UNSPECIFIED`. The
    journal stays readable.
  - Builds from before #59 ignore the field and drop it when they save again.
  - Code 8, the module check, is no longer written. It is split by what the
    scheduling page holds instead of exactly one module script that loads
    the scheduler module:
    - 38: no script at the module's place (missing). Before #71 this also
      meant that a Zoom redeploy had renamed the pinned module.
    - 39: more than one module script there (duplicate).
    - 40: only classic, non-module scripts there (classic).

    A row from an older build that holds 8 reads and shows as before. Older
    builds read 38-40 as `UNSPECIFIED`.
- **Errors.** The code travels beside the error (task data), never inside the
  message. It reaches the event editor through the shared event save.
- **Editor.** The editor shows a fixed, translated sentence for each known
  check. `NONE`, `UNSPECIFIED` and every other error keep the existing generic
  messages. A sentence names the check, never a cause Calendar cannot know:
  it never claims what exists at Zoom, or that Zoom changed. Each one ends
  with "Your changes are still here."

## What it does not show

A recorded refusal says which check refused, as Calendar saw it. It does not
prove the following:

- That no room exists at Zoom.
- What a retry would do.
- That anything may be cleaned up.

Update, removal and inspection refusals are not journaled with a code: the
manager treats a failed update as an unknown outcome.

The SDK test run skips the WebKit targets. Its green result proves the mapping
and the journal, not the browser path. `conference-zoom-web`, run natively,
carries refusals through the real page script against loopback fixtures:
calendar sync, a default alternative host, and a scheduler module that is
missing, duplicated, only a classic script or has a changed request wrapper,
all with no save request; a renamed module saves once. It still uses
synthetic pages, not Zoom's. `conference-zoom-web-protocol`, in the SDK run,
runs the same page script with the module's import replaced by a test loader.

## Reading it in a later, separately authorized run

The editor message is the primary signal. Reading the stored number needs an
explicit authorization. Read only that field of the affected operation. Never
dump the journal, the profile or any credentials.

## When Zoom redeploys the scheduler (#71)

Zoom renames the scheduling page's module (`app.<hash>.js`) when it
redeploys. Calendar no longer pins that name. Before any API read, the page
script:

1. Finds the one module script whose URL, without query or fragment, is
   `GCAL_ZOOM_WEB_SCHEDULER_MODULE_PREFIX`, an 8-character content hash and
   `.js`. Otherwise it refuses with 38, 39 or 40.
2. Imports it: the page's own instance, already loaded, cache query included.
   It refuses with 9 if that fails.
3. Reads the source of each function the module exports, with
   `Function.prototype.toString`, and calls none of them. Calendar uses the
   one export whose fingerprint is in `GCAL_ZOOM_WEB_SCHEDULER_WRAPPERS`,
   under whatever letter the bundler gave it. With none, or with two
   different functions, it refuses with 10.

A fingerprint is the SHA-256 of the function's source after `normalizeSource`
(`zoom-web-protocol.js`). Names of up to three characters, the ones a
minifier picks, are renamed in order of first use. Everything else counts:
the code's shape, literals, property names and longer names such as `JSON`.
A redeploy that leaves the request wrapper alone, as between the two builds
below, keeps working without a Calendar release. A changed wrapper is refused
until it is reviewed.

The fingerprint does not cover the code the wrapper calls (its request
defaults, HTTP client, reply handling and form encoding), or whether the
page's own saves still call it. A change there is not caught before the
request. It can leave the outcome unknown, never a false success: create
reads the meeting back, update needs the reply to name the same meeting, and
removal needs Zoom's `status: true`. No outcome is retried.

### Reviewing a changed wrapper

1. Take the new module URL from the page's script list, as the account owner
   captured it in their own browser. Agents don't load zoom.us pages.
2. Fetch the new module, and the last reviewed one if Zoom still serves it,
   anonymously: public static files, no cookies and no session, on the
   Sprite or in CI.
3. Read the bundle, don't run it. Check three things:
   - Its `export{…}` still exports Zoom's POST wrapper
     `Ie(url, json, whole, blob)`, under any letter.
   - The wrapper still resolves the same way: the body with `whole`,
     otherwise `result` on error code 0.
   - The page's own saves still call it as the protocol's two save calls do.
     The protocol test lists Calendar's calls. Its delete call,
     `/meeting/delete`, is not in the scheduler's bundle, so this check
     can't cover it. It was seen working live on build 5.1.2217 (see
     "Live result, 2026-12-05").
4. `gjs -m tools/zoom-scheduler-fingerprints.js app.<hash>.js` prints the
   fingerprint of each function the bundle exports and marks those already
   reviewed. Add the wrapper's to `GCAL_ZOOM_WEB_SCHEDULER_WRAPPERS`,
   comma-separated; keep the old ones while Zoom may still serve them. If the
   calls changed, change the protocol's calls, that test and the fixture
   module in `tests/test-conference-zoom-web.c` with them.

| Reviewed | Module | Zoom build | Wrapper |
| --- | --- | --- | --- |
| 2026-11-08 | `app.DwJAi8fy.js` | 5.1.2033, built 2026-10-15 | `Ie` as `K` |
| 2026-12-05 | `app.-BR1nhCH.js` | 5.1.2217, built 2026-11-13 | `Ie` as `K`, unchanged |

In both builds, the wrapper's fingerprint is `187e0ae1…23385`, the one in
`GCAL_ZOOM_WEB_SCHEDULER_WRAPPERS`. It is the only one of each module's 10
exported function declarations with that fingerprint.

Between those two builds, the app module changed elsewhere: webinar options,
the free-trial guide, the time item's banners, and where the form takes its
AI Companion query and summary defaults. The request wrapper, `cleanWithData`
and the save calls were the same apart from minified names.

## Live result, 2026-12-05

The account owner tried Calendar Devel 43388aeb, which carries the
2026-12-05 pin, with their work account on Zoom build 5.1.2217. They added
Zoom to an event, then deleted the event. At their request, an agent then
read the journal: read-only, integers and flags only, no identifiers.

- **Create worked.** The create operation (journal row 9) ended `DONE` with
  no refusal, and its calendar write committed. It recorded a Zoom meeting
  with the create, update and delete capabilities.
- **Delete worked.** The remove operation (row 10) ended `DONE` through the
  Zoom call in `cleanup()`, for the same event and meeting record. The page
  script returns `deleted: true` only when Zoom answers `/meeting/delete`
  with `status: true` and error code 0 or none, and the native side accepts
  nothing else. Nothing was left pending.
- **Not excluded:** a false success, where Zoom answers `status: true` but
  keeps the meeting. Only the owner's own Zoom meeting list could rule it
  out, and it was not checked.

### Reading a removal's outcome

The ownership table can't show whether Zoom deleted a meeting. When a
non-recurring event is removed (`preserve_ownership` false), its ownership
row is dropped as soon as the calendar deletion commits, before Zoom is
asked. The row is gone whatever Zoom does, and **Meetings Created by
Calendar**, which lists ownership rows, no longer shows the meeting. A
cleanup still pending keeps the meeting in its operation
(`previous_resource`) and shows under Needs Attention.

A remove operation in `DONE` proves that Zoom confirmed the deletion when
all of these hold:

- `calendar_committed` is true and `cancel_requested` is false.
- `previous_resource` is present and `resource` is absent.
- The stored capabilities include delete and not calendar event.
- `retained_space` is false.

Without them, `DONE` can come from a route that makes no Zoom call. Don't
judge by `reason` 0: a later success never resets the reason, and "sign-in
needed" (`AUTH_REQUIRED`) is also 0.
