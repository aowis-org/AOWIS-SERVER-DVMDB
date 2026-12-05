# Hydraulic-aware three-way branch merges

`aowis::dvmdb::hydraulic::mergeHydraulicBranches(repository, project, target, source, selections, metadata)`
(HTTP: `POST /dvmdb/v1/projects/{id}/hydraulic-merges`) builds
on the native two-parent revision/merge API while validating the combined
hydraulic model **before any bytes are appended or the target branch ref moves**.
The operation returns `MergeStatus::Conflicts` with diagnostics on rejected
merges. It never changes the source branch. The candidate is validated with
exactly the rules of a Commit (see [Publication safety](#publication-safety-and-limitations)),
so a hydraulically unsolvable but referentially consistent network (no
supply, disconnected parts, solver failure) merges like any other.

For independently modified fields of the **same** canonical hydraulic entity,
all three historical model records are decoded and compared field by field.
UUID references (pipe endpoints, material, patterns, curves, control targets)
are ordinary fields: a rewire or material change on one branch combines with
other field changes on the other branch, and the merged entity's reference
index is derived from the merged payload. The reference preflight and the
complete candidate validation then check every target, as for a Commit. A
field changed on only one side is taken from that side. Identical changes on
both sides are accepted. Different changes to the same field are reported with
field names. Nested structs/lists remain atomic merge fields, except the
canonical seven-field metadata merge already defined by `ModelCodec`.

## Explicit conflict resolution

In the examples, `namespace hydraulic = aowis::dvmdb::hydraulic;`,
`project` is the selected project UUID, `targetHead` / `sourceHead`
are pinned during conflict preview, not refreshed after the user chooses, and
`metadata` is the author and message of the merge revision (HTTP: `author` and
an optional `message`, default "Merge <source> into <target>").

The mandatory fifth argument, `HydraulicMergeSelections`, allows the AOWIS UI to
resolve individual fields after previewing a conflict:

```cpp
hydraulic::HydraulicMergeSelections selections{targetHead, sourceHead, {}, {}};
selections.fields.push_back({pipeUuid, QStringLiteral("diameter_mm"),
    hydraulic::HydraulicMergeSide::Source});
const aowis::dvmdb::MergeResult result =
    hydraulic::mergeHydraulicBranches(repository, project, "main", "feature", selections, metadata);
```

Each selection identifies a canonical entity UUID, an **exact conflicting field
name** and whether to take the target or source branch's value. Unspecified
non-conflicting edits still merge automatically; unspecified conflicting fields
are reported, not guessed. A conflict on `metadata.description` can be selected
independently from other metadata fields.

**Both previewed branch head revision UUIDs are always required**, with or without choices.
The native repository checks them inside the same lock as publication. If either
branch has advanced, the operation throws without modifying the repository;
re-preview and obtain new conflict diagnostics before choosing again. Duplicate,
unknown, non-conflicting, or unconsumed selections also throw before any
pack objects are written, including attempts to replay selections after a
successful merge or to pass selections to a fast-forward merge.

### Explicit whole-object / structural choices

For a genuine concurrent change to the same UUID, including deletion versus
modification and incompatible topology rewires, AOWIS may instead choose one
**complete object** from either branch:

```cpp
hydraulic::HydraulicMergeSelections choices{targetHead, sourceHead, {}, {}};
choices.objects.push_back({pipeUuid, hydraulic::HydraulicMergeSide::Source});
const aowis::dvmdb::MergeResult merged =
    hydraulic::mergeHydraulicBranches(repository, project, "main", "feature", choices, metadata);
```

An object choice deliberately discards the other side's changes to *that one
UUID*, but does not select a whole branch: changes to other UUIDs are still
merged. It never applies automatically. Whole-object and field choices for the
same UUID are mutually exclusive. Duplicate, stale, irrelevant and unused
choices are rejected without writing objects.

An object choice also applies to a UUID changed on **one branch only**
(`MergeOptions::chooseOneSided`): choosing the unchanged side restores a
record the other branch deleted, or drops a record the other branch added.
This resolves conflicts that only the combination of two valid branches
creates.

### Conflicts created by the combination

Each such conflict names the records involved, so the UI can offer the
choices that resolve it:

| Conflict (key, reason) | Resolve with |
|---|---|
| referrer, `merged record has an invalid reference target <uuid>` (a new or changed reference to a record the other branch deleted) | object choice restoring `<uuid>` from the side that kept it, or an object choice of the referrer dropping or reverting it |
| deleted record, `merged deletion leaves a surviving incoming reference from <uuid>` | object choice keeping the deleted record |
| entity, `combined field changes violate a value rule: <rule>` (each side valid, the field-merged entity not, e.g. a raised initial tank level with a lowered maximum) | object choice of either side for that entity |

A rule between *different* entities broken only by the combination (for
example a demand point assigned to a pipe end that the other branch rewired)
is still reported by the complete candidate validation without a key; its
message names the entity path.

Choosing a deleted side means deletion. When a user explicitly selects a
surviving entity that the other branch removed from membership, it stays a
member of the network and collection where the **selected side** had it.
Other objects removed on either branch are not resurrected. This also works
with multiple chosen entities in the same merge. An entity chosen to survive
without any historical membership, invalid references or an invalid
hydraulic distribution network cause a conflict **before pack writes**; a
stale branch head cannot accept an old selection.

**Membership is a set merge and never conflicts.** Collections are sets
(MODEL canonical UUID order) and membership chunks are storage layout. Any
concurrent difference of a chunk record (both branches changed it, one
branch dropped it after deleting its last member, or both created it under
the same deterministic serial UUID) is only a placeholder;
`reconcileHydraulicMembership` then rebuilds the membership of every
network from the three tips: per collection, a member removed on either
branch is removed and a member added on either branch is kept. Chunks keep
the target's layout, then the source's; new members fill the last chunk and
then new chunks of at most 256 members. Chunk overflow, emptied chunks and
whole-network re-saves (which re-chunk everything) are therefore never merge
conflicts. Delete-versus-edit of the entity record itself still needs an
explicit object choice.

**Network-root metadata merges field by field.** When both branches changed
the network root, MODEL's `hydraulic.network_root` field merge combines
independent changes: each scalar root field, each field of the option groups
and the map backdrop (`options_hydraulic.accuracy`, `map_backdrop.file`, …),
`multi_species` as a whole, and the project units by name, source profile and
**per quantity** (`presentation_units.units.volumetric_flow_rate`). Only a
field changed differently on both sides conflicts; the conflict reason lists
those field names, and a field choice with the **network UUID** and that exact
name resolves it. Adding or removing the whole project-unit set while the
other branch changed it is the single field `presentation_units`. Choices for
root fields that do not conflict are rejected. The merged network is
revalidated as a whole before publication.

Field selections resolve true same-field conflicts of existing entities with
unchanged kinds, reference fields included (for example `node_uuid_to`).
Structural selections are whole-record decisions; they do not merge
different fields.

## Merge preview (dry run)

`HydraulicMergeSelections::dryRun` (HTTP: `"dryRun": true` on
`POST /projects/{id}/hydraulic-merges`) runs the complete merge with the
given choices — field merge, membership rebuild, combination checks,
whole-network validation — and stops before anything is written: no pack
object, no index object, no branch move. `MergeOptions::dryRun` is the
generic engine switch; `MergeResult::differences` then lists base, target,
source and result records of every key the merge touches, and `resultHead`
stays empty (also for a fast-forward).

`describeHydraulicMergePreview` turns those records into a per-entity
three-way diff: the change kind on each side (`Unchanged`, `Created`,
`Updated`, `Deleted`), the changed field names per side and of the result
(from MODEL `changedModelFields`, named exactly like conflicts and field
choices), the conflicting fields and reason of a conflicted entity, and the
canonical MODEL images. Network roots are compared on their settings image;
membership chunks, annotation layers and roots whose membership but not
settings changed are storage records and not listed. A conflicted entity
without a choice shows the target record as its result.

A preview answers 200 even with conflicts: they are its finding. The real
merge with the same choices and heads gives the same result, or a stale-head
error when a branch moved in between.

## Publication safety and limitations

Before publishing a divergent merge, the callback traverses the proposed
copy-on-write model snapshot without invoking repository APIs, reconstructs
every hydraulic distribution network from its chunks, checks identities and canonical model
bytes, detects cross-network ownership collisions and orphaned records, revalidates network rules
(including pipe-assigned demand endpoints), and compares stored reference edges
against canonically extracted model dependencies. Any failure blocks publication.

The plain `Repository::mergeBranches()` remains a Qt-free generic object merge
with no **implicit** hydraulic validation. The current AOWIS-specific
path uses the hydraulic-specific API for branches containing hydraulic
networks; its validator is the Commit validator
(`annotations::validateAnnotationSnapshot`), with no solver, supply or
connectivity check. **Fast-forwards validate the
complete immutable source snapshot before publishing the target reference**;
an invalid snapshot returns `Conflicts` and leaves both heads and the pack
unchanged. A source snapshot that is not model-indexed is rejected when a
validator is supplied. **Up-to-date** results (equal heads or a source already
incorporated in target history) are no-ops and deliberately do not revalidate
the existing target. Explicit pinned heads and unused-selection checks still
run before either result. A criss-cross history merges against a virtual
base ([branch merging](native-branch-merging.md)); its ancestors are merged
with the same hydraulic and annotation rules and an empty selection state.
This API does not implement unconstrained multi-object topology
reconciliation. It never runs a solver.
Candidate-wide semantic validation still takes O(network size) and is not an
indexed edit operation.
