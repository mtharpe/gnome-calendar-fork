# Unknown conference-create outcomes and orphaned meetings

## Vocabulary

- Confirmed rejection: the provider answers `AUTH_REQUIRED`, `INELIGIBLE`,
  `UNSUPPORTED` or `REMOTE_FAILURE` to a create. Nothing was created; the
  operation goes to `DONE` with that reason.
- Unknown outcome: any other failure of a create (`UNKNOWN_OUTCOME`, a lost
  reply, a non-conference error). The meeting may exist. The operation is
  journaled `CREATE_UNKNOWN` and is never retried as a fresh create.
- Orphan: a provider meeting that no journal entry or ownership record names,
  so nothing in Calendar can delete it later.

## Existing guarantees (unchanged)

- The operation UUID is the idempotency key sent to the provider and the key
  of `reconcile_async`, so a provider with `RECONCILE_CREATE` can find the
  meeting a lost create made.
- A reconciled meeting is journaled `REMOTE_READY` before anything else; the
  ownership record is only written with the calendar commit.
- A reconcile that fails, or a provider without `RECONCILE_CREATE`, leaves the
  operation in `NEEDS_ATTENTION` (reason `UNKNOWN_OUTCOME`) with its resume
  state. A refusal while reconciling does not prove the meeting was never made.

## The gap

Cancelling an operation that is `CREATE_UNKNOWN` (explicit user action) went
straight to `DONE` without asking the provider, even when the provider could
reconcile. A meeting the lost create had made was then forgotten: an orphan with
no record, found only in the provider's own site.

## Decision

Recovery of a cancelled `CREATING`/`CREATE_UNKNOWN` operation now depends on
whether anything can look:

| Provider can reconcile | Reconcile result | Outcome |
| --- | --- | --- |
| no, or its account is gone | not asked | `DONE` (the user chose to stop tracking; unchanged). The meeting, if it exists, is outside Calendar's reach. |
| yes | meeting found | journaled `REMOTE_READY` with the exact remote ID, then the existing cleanup deletes it and the operation ends `DONE`. |
| yes | any failure | stays `NEEDS_ATTENTION` (`UNKNOWN_OUTCOME`), keeping `cancel_requested` and the resume state. Nothing is deleted and nothing is forgotten; Retry asks again. |

Only the exact meeting the reconcile returned for this operation UUID is
deleted, and only after its identity is checked against the connection
(`owns_resource`), as for any other reconciled create. No ownership record is
needed because the meeting is never attached to an event.

Orphans that already have an ownership record (the event is gone) keep their
existing path: `check_owned` (read-only) and the explicitly confirmed
`cleanup_owned`.

## Not changed

Teams stays disabled. No new journal fields or states, so older and newer
builds read the same journal. The split's unknown room creation already
reconciles before it stops.

## Tests

`tests/test-conference-operation.c`:
`/conference-operation/unknown-create-cancel-removes-found` and
`/conference-operation/unknown-create-cancel-unresolved-lookup`, using
`conference-test-provider` (reconcile capability and one-shot reconcile
failure) and `conference-test-calendar`.
