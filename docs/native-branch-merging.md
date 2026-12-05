# Branch merging and reconciliation

Merge behavior follows [version-control semantics](version-control-semantics.md).
It operates on immutable **committed** revision snapshots, not on the
uncommitted changes of arbitrary editor sessions.

## Required inputs

A merge specifies project UUIDv7, target branch UUIDv7, source branch UUIDv7,
**expected target HEAD** and **expected source HEAD**, both potentially null
only where the particular operation explicitly permits an unborn branch.
The merge engine validates revision ownership and complete two-parent ancestry.

## Outcomes

| Outcome | Semantics |
|---|---|
| Up to date | Source already incorporated; do not publish or move a ref |
| Fast-forward | Target can advance to an existing committed descendant after pinned-head and repository-integrity checks; the hydraulic API validates the source snapshot with the same rules as a Commit |
| Merged | Divergent compatible histories yield **one** new UUIDv7 immutable revision with ordered `(target, source)` parents |
| Stale | One or both expected HEADs changed; reject without modifying either ref |
| Conflict | Unresolved record/field edit collision or invalid repository structure; preserve both branches and all private working copies; hydraulic diagnostics alone are not future merge conflicts |

A successful merge updates only the **target** branch's committed HEAD;
the source remains unchanged. With `MergeOptions::dryRun` every outcome is
computed but nothing is written or published: `resultHead` stays empty and,
for model-indexed histories, `MergeResult::differences` lists the base,
target, source and result record of every touched key (see
native-hydraulic-merging.md, "Merge preview"). The merge base comes from actual revision
ancestry, not branch creation provenance or UUIDv7 time order.

### Criss-cross histories: virtual merge base

When two branches were merged into each other (or in other combinations),
the tips can have several independent lowest common ancestors. Picking one
of them as the base could silently undo an edit (an edit made on one
ancestor and reverted on one tip would come back). Instead the merge uses a
**virtual base**, like Git's recursive strategy: the ancestors are merged in
memory, pairwise against their own merge base (recursively, nested at most
32 levels), and that result is the base of the real three-way merge. The
virtual base is never stored, published or reported (`base` is `null`).

The ancestors are merged with the caller's domain rules but **without any
caller selection** (`MergeOptions::configureBaseMerge`): a selection answers
a conflict of the two tips, not of their ancestors. A record the ancestors
themselves cannot reconcile is *conflicted*: whenever the two tips differ
on it, the merge reports "the merge bases disagree on this record
(criss-cross history)" and needs an explicit object choice; it is never
resolved implicitly. Raw (not model-indexed) histories still refuse
several merge bases.

## Hydraulic-domain safety

A merge publishes **hydraulically unsolvable but referentially consistent
networks**. The hydraulic merge validates the merged candidate with exactly
the rules of a Commit (`annotations::validateAnnotationSnapshot`): canonical
MODEL encoding, MODEL value rules, existing correct-type UUID references,
object kind/identity, network and annotation-layer ownership, no orphaned
records. It runs no solver and no supply or connectivity check: missing
supply, disconnected topology and solver problems never block a merge.
Revision ancestry and pinned-HEAD CAS are enforced as for every merge.
Dangling or wrong-type hydraulic model references remain subject to the
strict rules pending a separate policy decision. Overlapping *edit
collisions* require explicit user choices; no last-writer-wins fallback or
silent force-overwrite is permissible.

An editor with a private working copy may reconcile it against the newly
committed target HEAD; this does not by itself publish a new revision. The
user must explicitly commit the reconciled model under a fresh expected-HEAD
check. A timeout or ambiguous response requires authoritative verification
before retrying.

Both native and REST frontends must implement equivalent integrity checks,
optional hydraulic diagnostics, concurrency checks, immutable revision
records and durable publication.

## API

`Repository::mergeBranches(project, target, source, metadata, expectedTarget,
expectedSource, options)` is the generic record-level three-way merge: domain
callbacks in `MergeOptions` can choose conflict sides, resolve records and
validate the candidate; both pins are checked under the publication lock, and
a conflicting merge leaves both heads and the pack unchanged. It does **no**
hydraulic validation of its own; the hydraulic-aware API is
`hydraulic::mergeHydraulicBranches` ([hydraulic merging](native-hydraulic-merging.md)),
whose validator is the Commit validator described above.

`MergeOptions::sourceRevision` merges a revision held in the repository
instead of a source branch (empty `source`), typically a remote HEAD brought
in by a Fetch ([repository tracking](repository-tracking.md#fetch)). HTTP:
`hydraulic-merges` with `sourceRevision` instead of `source`.

HTTP: `POST /dvmdb/v1/projects/{id}/merges` (generic) and
`POST /dvmdb/v1/projects/{id}/hydraulic-merges`, both with `target`, `source`,
`expectedTargetHead` and `expectedSourceHead`. The answer has `status`
(`up_to_date`, `fast_forward`, `merged` or `conflicts`), `base`,
`targetBefore`, `sourceHead`, `head` and `conflicts` (entity UUID, base,
target and source record hashes, reason); `conflicts` is returned with HTTP
409. A reference conflict's reason names the second record involved (the
missing reference target or the surviving referrer). Object choices
(`objectChoices`) also apply to records changed on one branch only. The
merge base is the unique lowest common ancestor, or a virtual base for a
criss-cross history (`base` is then `null`, see above).
