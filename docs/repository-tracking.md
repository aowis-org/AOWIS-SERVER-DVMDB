# Repository identity, role and remote tracking

Every DVMDB catalogue root has its own identity and, once configured, a role.
It can also remember which remote repositories it knows and the last HEAD it
observed for each of their branches. Fetch and the Publish precondition
build on it (below); the client-side Fetch/Publish workflow between a
personal and a shared DVMDB is described in
[private working repositories](private-working-repositories.md). The file formats are in
[storage formats](storage-formats.md#catalogue-root).

**None of this is security.** A repository UUID, a role or a configured
endpoint proves nothing about who is on the other end. Matching repository
IDs is a wrong-target check, not authentication. Deploy unauthenticated
writable services only on trusted networks
([security backlog](security-permissions-design.md)).

## Identity

* `repositoryId` — UUIDv7 of the catalogue root, created on the first
  `ProjectService` open and kept across restarts and offline backups.
  `ProjectService::repositoryId()`, `GET /dvmdb/v1/repository`.
* `projectId`, `branchId` — logical UUIDv7s. They stay the same when a project
  or branch is cloned or fetched into another repository.
* Each repository keeps its **own** mutable HEAD for every branch. A HEAD is
  never shared by copying or moving a tracking entry; the full key of a ref is
  `(repositoryId, projectId, branchId)`.

## Role

The role starts as `unconfigured` and can be set **once** to `private`
(personal working repository: drafts and local commits) or `shared`.
Repeating the same assignment is accepted; changing it is a conflict.

`POST /dvmdb/v1/repository/role` with `{"expectedRepositoryId", "role"}`.
The caller must echo the repository UUID it just read, so a client cannot
configure an unrelated database by mistake. Native:
`ProjectService::configureRepositoryRole`.

## Remote registry and tracking refs

* A remote is registered by its repository UUIDv7 with an endpoint (an
  `http(s)://` URL or an absolute `file:///` location; no user info, fragment
  or control characters; no credentials are stored). Registration is
  idempotent; an existing UUID is never silently rebound to another endpoint.
* A tracking entry `(remoteRepositoryId, projectId, branchId)` holds the last
  **observed** remote HEAD, which may be an explicit null (the remote branch
  is unborn). A **missing** entry means "never observed" — not the same as an
  observed unborn branch. Clients must likewise distinguish a remote 404 from
  a successful read with a null HEAD.
* Updates are compare-and-swap on the previous observation (absent, null, or
  a revision); a mismatch is a conflict. Callers must only record what they
  actually read from a verified remote; the service does not verify it.

`GET /dvmdb/v1/repository/tracking` returns `repositoryId`, `role`, `remotes`
and `tracking` (with JSON `null` for observed unborn HEADs). Native:
`registerRemoteRepository`, `recordRemoteTrackingRef`, `remoteRepositories`,
`remoteTrackingRefs`.

* `POST /dvmdb/v1/repository/remotes` `{repositoryId, endpoint}` registers a
  remote (idempotent; 409 on an implicit rebind). With `expectedEndpoint`
  equal to the current endpoint a registered remote moves to a new endpoint
  (a server that changed its address); its tracking refs are kept.
* `POST /dvmdb/v1/repository/tracking` records an observation:
  `observedHead` (null = unborn) and `expectedObservedHead` (key missing =
  never observed, null = observed unborn, UUID = that observation). A
  revision must already be held in this repository (404 otherwise), so every
  tracking ref can be merged. Used after a Publish and for unborn branches.

## Fetch

`POST /dvmdb/v1/projects/{id}/remote-fetches` takes a revision bundle of a
registered remote's branch (headers `X-AOWIS-Remote-Repository-Id`,
`X-AOWIS-Remote-Branch-Id`, `X-AOWIS-Expected-Tracking-Head`: `absent`,
`unborn` or the previously observed revision). It verifies the bundle exactly
like an import, stores its objects and revision UUIDs, creates or moves **no**
branch, and then records the bundle HEAD as the tracking ref
(compare-and-swap; 409 `tracking_mismatch`). A remote branch that diverged
from the local one is thus held side by side. An incremental bundle may use
any revision held here as its base, typically the previous tracking HEAD.
Native: `Repository::fetchRevisionBundle`.

`GET /dvmdb/v1/projects/{id}/revision-relation?from=&to=` tells how two held
revisions relate (`equal`, `ancestor`, `descendant`, `diverged`), for example
the local branch HEAD and the fetched remote HEAD: `ancestor` means the local
branch can fast-forward, `descendant` that it has commits to Publish.

The fetched HEAD is merged into the local branch with `POST
.../hydraulic-merges` and `sourceRevision` instead of `source` (native:
`MergeOptions::sourceRevision`); the preview (`dryRun`) works the same way.

## Publish precondition

A bundle upload (`POST .../branches/{branch}/bundle`) with
`X-AOWIS-Expected-Branch-Head` (`absent`, `unborn` or a revision UUIDv7)
applies only while the target branch is exactly in that state, checked in
the same project operation as the import; otherwise 409 `head_mismatch` and
nothing is imported. Import itself still only creates or fast-forwards.

Writes are serialized by the catalogue lock and published atomically; an
uncertain publication stops further writes until restart. Offline backup and
restore validate and preserve the exact file. Tracking metadata never changes
a branch ref or revision.
