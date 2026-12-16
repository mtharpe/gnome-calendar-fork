# Zoom SSO stage diagnosis (#59)

The observed failure is in Regular Calendar: work SSO completes in Zoom's page,
but Zoom remains absent from **Your Accounts** after Calendar's **Continue**
returns a generic error roughly 30 seconds later. This is a diagnostic plan,
not a report from the user's account.

## Synthetic cases

Use loopback pages with invented profile data only. The `conference-web-flow`
fixture can hold a subresource after rendering a valid profile page, leaving
the top-level load pending. A second fixture can complete the top-level load,
start the page-world script, then leave its returned promise unresolved. The
held-resource case must return the valid identity once the exact target is
committed and its DOM is ready, before `WEBKIT_LOAD_FINISHED`. The pending
callback case must end at Continue's bounded timeout without returning an
identity. Neither case may submit a meeting or inspect a real session. Together
they distinguish a visible page, a finished load and a completed callback.

## Stage-only evidence for a later, separately authorized local run

If a diagnostic build and another sign-in are authorized later, record elapsed
monotonic time from Continue rounded to 100 ms.
Emit only these allowlisted states and booleans:

| Boundary | Allowed state | What it distinguishes |
| --- | --- | --- |
| Continue | `pressed`, `timeout_armed` | The 30-second interval began. |
| Navigation | `target_requested`, `target_committed`, `dom_ready`, `target_finished`, `redirect_finished`, `load_failed`, `interrupted_load` | A visible page may precede the exact target's finished event. Record only `exact_target` and `loading` booleans. |
| Script | `invoked`, `returned`, `failed`, `pending_at_timeout` | The callback may start after the target is committed and its DOM is ready, before the full load finishes. |
| Profile | `accepted`, `auth_required`, `identity_mismatch`, `unsupported` | The script returned, and the provider parsed only its allowlisted result class. |
| Store | `commit_succeeded`, `commit_failed`, `model_refresh_succeeded`, `model_refresh_failed` | SQLite persistence and model notification are separate boundaries. |
| Settings | `connected`, `failed`, `cancelled` | The final Calendar UI result. |

At timeout, record one pending-stage enum plus `confirmed`, `invoked`,
`loading`, and `exact_target` booleans. The source's 30-second timer starts at
Continue (`gcal-conference-web-flow.c`); a completed redirect away from the
exact target clears it and re-enables Continue. An early identity result that
is not accepted is retried every 500 ms while the exact target document is
still loading, so a page model that fills in after `DOMContentLoaded` is read
even when the page holds `WEBKIT_LOAD_FINISHED` back. Only a script callback
that stays pending, or a target load that never commits, leaves the timer
armed. These markers would distinguish those paths without retaining provider
data.

## Fixed, 2026-12-07

The one-shot early read was the gap: the probe ran once when the target
document's DOM was ready, and an error there was retried only at
`WEBKIT_LOAD_FINISHED`, which a page holding a subresource never sends. The
flow now re-probes during the load. `conference-web-flow` covers it with
`/profile-with-late-model` (the model arrives after DOM-ready while a
subresource is held; the identity must still be returned) and
`/profile-without-model` (nothing ever provides one; the flow's own timeout
must still end it). The deadline stays the flow's single timer; no new
provider call or write is added.

Do not log URLs, hostnames, query strings, page text, JavaScript values,
identifiers, email addresses, cookies, tokens, SQLite rows, error messages from
the provider, or screenshots. Keep the record local and ephemeral; do not send
it to a remote service. This plan does not authorize installing a diagnostic
build, accessing the work account, or asking the user to sign in again.
