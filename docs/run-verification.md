# Run verification

A run with `status: completed` and `stop_reason: end_turn` means the model
stopped talking. It does not mean the Blueprint changed, or that the change
compiles. Activation and quality reporting need a stricter count: runs that
made a change and left it compiling. `verification` is that signal.

It is computed in the plugin from the run's operation evidence (the P0-01
outcome ledger), sent in `run_end` telemetry, and shown in the `done` event's
`completion_summary`. It is a closed vocabulary: no asset path, no free text.

## Values

Checked in this order; the first that matches wins.

1. `failed`: a changed asset's latest compile failed, or its save failed. Also
   when nothing was applied but at least one edit the agent attempted was
   rejected.
2. `unverified`: a change has no proof. A Blueprint or material changed and no
   compile ran after the last change; a mutating call left no structured
   evidence (`unknown_operations`); or an atomic rollback was not verified.
3. `no_change`: nothing was applied and nothing was rejected. Questions,
   explanations and reads land here, and so does a run that failed before any
   tool ran.
4. `partial`: every change is verified, but the run did not complete
   (failed, cancelled, hit a limit or is waiting for the user), or an edit the
   agent attempted was rejected and never applied.
5. `verified`: at least one asset changed, every changed asset that needs a
   compile compiled after its last change, no save failed, every call has
   evidence, and the run completed.

`run_end` also sends `changed_asset_count`, the number of assets this run
changed. Both fields are allowlisted in `SafeProjection`; any other value of
`verification` is dropped.

**Verified success rate** = runs with `verification = verified` / runs with
`verification` in (`verified`, `partial`, `unverified`, `failed`), so runs
that only answered a question are left out.

## Evidence sources

All of it already exists in `FKismetAIRunOutcomeLedger`
(`KismetAIMutationOutcome.h`), built from each committed tool call's
`mutation_outcome`:

- `applied_in_memory` and the per-package mutation count decide whether the
  run changed an asset.
- `compile_status` after the last change, and whether the tool requires a
  compile (`compile_required`), decide `failed` and `unverified`.
- `save_status: failed` makes the run `failed`. A save that was never
  requested (eval mode, material edits that do not autosave, transient
  packages) is not a failure: persistence is reported separately
  (`unsaved_packages`), and the change itself can still be correct.
- `recovery_status` partially_restored / restore_failed makes it `unverified`.
- Failed operations that a later identical operation did not supersede make
  it `partial`, or `failed` when nothing else applied.
- The run outcome (`completed` versus anything else) separates `verified` from
  `partial`.

Only this run's evidence counts. In a resumed session, earlier runs'
unresolved packages, unknown operations and rejected edits stay in
`completion_summary` for the user, but `FKismetAIRunOutcomeLedger::MarkRunStart`
excludes them from this run's `verification`. Each earlier run already
reported its own value.

## Limits

- **Compiling is not correct.** `verified` means the Blueprint changed and
  compiles. It does not mean the graph does what the user asked: wrong pin,
  wrong default, extra nodes and logic errors all compile. Only evals (below)
  or user behaviour can measure that.
- **Asked-for is not checked.** The plugin cannot read intent. A run that
  changed the wrong asset cleanly is `verified`.
- **Undo is not seen.** The task's idea of "the user did not undo or roll back
  within N minutes" needs editor transaction tracking after the run ends. It is
  not in this version.
- **Workarounds read as partial.** A rejected edit is resolved only by the same
  operation succeeding. If the agent reached the goal another way, the run is
  `partial`, the same rule the completion summary uses.
- **Older plugins send nothing.** Runs from plugin versions before this change
  have no `verification`; dashboards must treat it as null, not as a failure.

## Calibrating with evals

`evals/kismet-ai-evals` scores each sample against snapshot assertions and sets
`task_success` (assertions passed, compiled, ran to completion). That is the
ground truth `verification` approximates. To calibrate:

1. Have the KismetAI adapter keep `completion_summary.verification` from the
   `done` event in the sample's score metadata.
2. Over a full run, tabulate `verification` against `task_success`.
3. Read two numbers. Precision: of `verified` runs, the share with
   `task_success`; this is how much "compiles" overstates "correct". Recall:
   of `task_success` runs, the share marked `verified`; a low value points at
   evidence gaps (for example tools that report no compile).
4. Publish verified-success figures with the latest precision next to them,
   and recheck after changes to tools or the ledger.

Eval runs keep edits in memory (`save_skip_reason: eval_mode`), so they
exercise the same rule production uses for unrequested saves.

## Storage

The backend stores `verification` and `changed_asset_count` on `runs` from
`/api/v1/telemetry/runs/end`. The frontend route accepts only the five values;
the column has a matching check constraint.
