# Synchronization with revision bundles

A **revision bundle** carries one branch's committed history between
independent repositories: by file with the `aowis-dvmdb-sync` CLI, or over
HTTP. Import verifies everything before writing and then only creates the
branch or fast-forwards it; it never merges or overwrites divergent work.
Branch and revision UUIDv7s, nullable HEADs and fork provenance arrive
unchanged. Drafts are never part of a bundle. Wire format:
[storage formats](storage-formats.md#revision-bundles-aowrev21aowrev24).

## What a bundle contains

* the project UUIDv7, the branch UUIDv7, its HEAD revision and record hash;
* for a **full** bundle, every object reachable from the HEAD; for an
  **incremental** bundle, the revisions not reachable from a recipient base
  revision and, per revision, only the trie objects that differ from a parent
  (the rest must already be in the recipient);
* the branch's origin branch and fork revision, if it has them
  (`AOWREV23`/`AOWREV24`; without provenance `AOWREV21`/`AOWREV22`).

An unborn branch has no revision and cannot be bundled; copy it with
`POST /projects/{id}/unborn-checkout` instead
([private repositories](private-working-repositories.md#what-is-implemented)).

## Import rules

Before anything is written the importer checks:

* the bundle's project equals the expected project (the CLI argument or the
  URL's project);
* every object's SHA-256, every revision record, parent binding and the full
  ancestry down to revisions the recipient already trusts;
* trie structure and, for every model-indexed revision (including locally
  borrowed ancestors of a delta), the exact reverse-reference index;
* provenance: a fork revision needs an origin branch and must be an ancestor
  of the HEAD; importing into an existing branch must not change its recorded
  provenance;
* the configured byte, object and per-object limits.

Then it creates the local branch with the bundle's branch UUIDv7, fast-forwards
it, or reports that it is already up to date. A local HEAD that is not an
ancestor of the bundle's HEAD is a conflict, and so is a branch UUID that
already exists under another local name. Objects are fsynced and revision
bindings written before the branch record moves. Scratch tables live in the
repository's `tmp/`, not in memory.

## CLI

`REPOSITORY` is one project's repository directory
(`<root>/projects/<uuid>/repository`). Stop the server or other users of that
root first, or work on a copy.

```bash
project="<project-uuidv7>"
./build-linux/aowis-dvmdb-sync head      /src "$project" main        # HEAD revision UUIDv7
./build-linux/aowis-dvmdb-sync branch-id /src "$project" main        # branch UUIDv7

./build-linux/aowis-dvmdb-sync export /src "$project" main /tmp/main.aowbundle
./build-linux/aowis-dvmdb-sync import /dst "$project" /tmp/main.aowbundle main

base="$(./build-linux/aowis-dvmdb-sync head /dst "$project" main)"
./build-linux/aowis-dvmdb-sync export-incremental /src "$project" main "$base" /tmp/update.aowbundle
./build-linux/aowis-dvmdb-sync import /dst "$project" /tmp/update.aowbundle main
```

Exports never replace an existing file or follow a symlink; the bundle appears
under its name only when complete and fsynced. The import prints `created`,
`fast-forward` or `up-to-date`, the HEAD and the number of objects imported.

## Native API

```cpp
repository.exportRevisionBundle(project, "main", "/tmp/main.aowbundle");
repository.exportIncrementalRevisionBundle(project, "main", base, "/tmp/update.aowbundle");
const RevisionBundleImport result =
    repository.importRevisionBundle(project, fd, "main", limits);
// At most maxBytes; continue with base = chunk.head until chunk.complete.
const RevisionBundleChunk chunk =
    repository.exportRevisionBundleChunk(project, "main", base, maxBytes, fd, limits);
```

Path forms publish atomically with no replace; descriptor forms write to an
empty caller-owned regular file and leave it empty on failure. `BundleLimits`
caps total bytes, objects and object size; hard ceilings are 64 GiB,
1,000,000 objects and 64 MiB per object.

## HTTP

* `GET /dvmdb/v1/projects/{id}/branches/{branch}/bundle` — full bundle;
  `?base={revision}` for an incremental one. Streamed from a scratch file.
* `POST` to the same path — import into `{branch}`; `201` when the branch was
  created, `200` for fast-forward or up to date, with `status`, `head` and
  `objectsImported`.

* `GET .../bundle?maxBytes={n}[&base={revision}][&upTo={revision}]` — a
  **chunk**, see below. `X-AOWIS-Bundle-Head` names its tip,
  `X-AOWIS-Bundle-Complete` is `true` when the tip is the branch HEAD, or the
  `upTo` revision.
* `upTo` (push of part of a branch) ends the transfer at that revision
  instead of HEAD; it needs `maxBytes`. It must be HEAD or on HEAD's
  first-parent chain, not below a forked branch's fork revision (`400`). A
  `base` that is not an ancestor of it — the recipient already has that
  revision or newer history — is `409`; a `base` this database does not have
  (the recipient committed on its own) is `404`. Nothing is exported then.

`GET /dvmdb/v1/repository` reports `transferLimits.maxBundleBytes`. Every
transfer reserves `max_transfer_mib` of the server-wide staging budget for its
duration (`503 staging_busy` when none is left); a bundle over the limit is
`413 transfer_too_large`. Bundle hashes prove integrity, not authorship or
permission to change the project. Uploads, `clone-target` and
`unborn-checkout` honour `X-AOWIS-Expected-Repository-Id` (409
`repository_mismatch`), so a copy cannot land in the wrong repository.

## Chunked transfer

A branch larger than the transfer limit is moved as a sequence of bundles.
Each chunk's tip is the **newest revision on HEAD's first-parent chain** whose
bundle (full for the first chunk, delta from the previous tip afterwards) fits
`maxBytes` and the server's own limits. Importing the chunks in order creates
the branch at the first tip and fast-forwards it to each following one; the
recipient ends at exactly the source HEAD with the same branch and revision
UUIDv7s. Bundle size never shrinks along the chain, so the server finds the
tip by bisection: about log2(n) size computations of the candidate bundle,
then one export.

Limits of the split:

* A merge and the side history it brings in are one step; they are never split.
* No chunk of a forked branch ends before its fork revision (a bundle's fork
  revision must be an ancestor of its tip). A clone therefore first copies the
  origin branch and creates the fork with `POST .../branches`
  (`fromBranchId`, `revision`, `id`), then sends deltas from the fork revision.
* A `base` that is reachable only through a second parent allows only the HEAD
  bundle.
* `413` when not even the smallest candidate fits; one object over the limit
  cannot be split at all.

An unborn branch has no revisions to bundle. A clone recreates it with
`POST .../branches` (`unborn: true`, `id`, `description`, `tags`), which works
in private and shared repositories and is idempotent for the same UUIDv7.

## Collaboration today

Bundles move history one way and only fast-forward. Because a branch keeps its
UUIDv7, the same branch cannot be imported a second time under another local
name. When two repositories have both committed to the same branch, the import
is refused; instead the remote history is **fetched** (stored without moving
any branch, recorded as a tracking ref) and merged by revision, see
[repository tracking](repository-tracking.md#fetch). Different branches (say a `feature` made in another repository)
import side by side and can then be merged with the hydraulic merge. Compaction keeps every
revision that was ever bound, so imported revision UUIDs stay readable even
when no branch points at them.

The server side of the personal/shared repository workflow exists: Fetch
into tracking refs, merge by revision, and the conditional Publish
precondition (`X-AOWIS-Expected-Branch-Head`). The client orchestration
(GUI) is described in
[private working repositories](private-working-repositories.md). Its rules already constrain bundles: a logical branch keeps its
UUIDv7 in every repository, while each repository moves its own HEAD; an absent
remote branch is not the same as an unborn one; nothing invents a fork point or
a synthetic first revision.
