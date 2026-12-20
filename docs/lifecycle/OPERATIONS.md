# Single-node service and update operations

Scope: one database host, its existing Python API/C++ engine, and an independent
C++ updater. Dashboard and TUI surfaces share its administrative status/check API.
There is no cluster,
Kubernetes, distributed or rolling-upgrade implementation. Passing tests is not
production certification; see [implementation status](IMPLEMENTATION_STATUS.md).

## Supported deployment types

| Installation | Check / notes | Installation |
| --- | --- | --- |
| Application dependency installed with pip/uv | Supported without root or systemd | Server updater refuses application ownership; use the app's dependency workflow |
| Explicitly delegated versioned Linux server venv | Supported | pip and uv prepare a fresh inactive environment; root-approved external updater activates it |
| Complete signed standalone ELF64 server | Supported | Existing versioned executable provider; the repository's C++ `main` is a test executable |
| OS package / container / unknown owner | Discovery and diagnostics | Delegate installation to its package/image owner; no in-place mutation |
| Windows | SCM source preserved | Filesystem update installation remains explicitly unsupported and not Windows-validated |

Presence of Python/uv does not establish ownership. `installation.json` must bind
the exact scope, canonical base interpreter, provider and `nexoradb.service`.
The service executable must be that scope's `current/bin/nexoradb`. Root execution
validates the root-owned, non-group/world-writable installation tree before
executing its interpreter. Embedded environments are never adopted implicitly.

## Build and installation components

```bash
bash scripts/native_prerequisites.sh --install
cmake --preset release
cmake --build build/release --target nexora-updater nexora-release nexora-maintenance nexora_lifecycle_tests --parallel 2
ctest --test-dir build/release -R cpp.ServiceLifecycle --output-on-failure

# Review a temporary installation before provisioning a host.
DESTDIR="$PWD/build/service-package" cmake --install build/release --prefix /usr/local --component lifecycle
DESTDIR="$PWD/build/service-package" cmake --install build/release --prefix /usr/local --component release-tools
DESTDIR="$PWD/build/service-package" cmake --install build/release --prefix /usr --component service-units
```

The lifecycle component installs `nexora-updater`, `nexora-maintenance`, and the
trusted external `share/nexoradb/maintenance_probe.py`. That probe supports
inventory/import checks for an older wheel lacking the packaged maintenance
module, without adding files to its active venv. Python is used for existing
packaging/CLI/HTTP adaptation; lifecycle decisions and installation orchestration
remain C++. Disable these targets with `NEXORA_BUILD_LIFECYCLE=OFF` if desired.
Additional Linux build dependencies are libcurl and libsystemd development files.
Service control without systemd headers returns Unsupported.

## Terminal commands

```bash
nexoradb update check
nexoradb update check --source github --prerelease --json
nexoradb update check --source pypi --offline --json
nexoradb update status --json
nexoradb update history --json
nexoradb update doctor --json
nexoradb update download --version VERSION
nexoradb update install --version VERSION
nexoradb update install --id UPDATE_ID --yes
nexoradb update recover --inspect --json
sudo nexoradb update recover --complete --id UPDATE_ID
```

Every command accepts `--config` and `--json`. `NEXORADB_UPDATE_CONFIG` sets the
default host configuration; `NEXORADB_UPDATER_PATH` must be an absolute executable
path. Discovery does not require host configuration, root, or systemd. It uses
the invoked interpreter's actual distribution inventory when there is no managed
host configuration. A valid host configuration selects the actual server package
instead. GitHub and PyPI results remain independent; version numbers do not prove
that the other source has published an artifact. Cached checks retain source,
filter and original check time. Registry errors can fall back to an explicitly
marked cache. Cache data never authorizes installation.

`download` verifies an authenticated envelope and selects a unique matching
OS/architecture/provider artifact, checks compatibility and stages it. Use
`--envelope FILE --artifact ID` for an explicitly supplied signed release.
Otherwise configure `release_envelopes_directory` containing
`VERSION.envelope.json`, or `release_envelope_url` with `{version}`. The default
example uses GitHub `nexoradb-VERSION.envelope.json` assets, even when PyPI is the
discovery source. A missing envelope is a verification failure, not permission to
install the matching PyPI filename. Production releases/envelopes are not created
or published by this implementation's tests.

Progress events go to stderr; final JSON remains a single stdout document.
`install` first displays version, exact scope/digests, restart, migration and backup
requirements. Confirmation is bound to the exact preview. `--yes` skips only that
prompt, including in a non-interactive terminal. It cannot bypass root authorization,
host policy, signatures, storage compatibility, migrations or backups. The database
process never invokes a privileged package installer. No unrestricted sudo rule
or remote HTTP installation capability is introduced.

Exit codes: 0 success; 10 no update; 11 update available; 20 unsupported/unprovisioned
installation; 21 permission/confirmation denied; 22 incompatibility; 23 network,
rate limit or offline failure; 24 trust/signature/expiry/rollback failure;
27 installation/process/IO failure; 28 recovery required; 29 invalid metadata/config.
Argparse usage errors retain exit code 2. `doctor` returns 20 when installation
prerequisites are incomplete and 28 for unresolved recovery. A healthy check-only
embedded environment is not reported as ready for managed server installation.

## Dedicated Linux server: initial provisioning

Use a dedicated non-root `nexoradb` account. Install the lifecycle tools separately
from the server environment. Provision these paths explicitly:

- `/opt/nexoradb`, `versions/`, `installation.json`: root-owned, no group/other write.
- `/etc/nexoradb/updater.json`: root-owned; use the supplied example and provision
  its public key/expiry/sequence. It defaults to notify-only with installation off.
- `/etc/nexoradb/maintenance.token`: a random secret of at least 32 printable
  characters, root-owned, group `nexoradb`, mode 0640. Set its path in server.env.
- `/var/lib/nexoradb`: service-owned, 0700; initialize IAM offline as that account.
- `/var/lib/nexoradb-updates`: root-owned, 0755; private journal/locks 0600 and
  staging 0700. Sanitized status and native inventory views are readable separately.
- `/var/lib/nexoradb-backups`: service-owned, 0700, disjoint from data and graphs.

For the first version, obtain the signed envelope, all its wheels and trusted
public key through the release procedure below. Do not run a copied or relocated
venv. Create it in its permanent final version directory. An initial, explicitly
authorized bootstrap can use these commands with reviewed values:

```bash
nexora-release locks --trust TRUST.json --envelope ENVELOPE.json --artifact ARTIFACT_ID \
  --wheelhouse /srv/verified-wheelhouse --output-dir /srv/verified-locks

# VERSION, interpreter and paths are reviewed local administrator configuration.
sudo install -d -m 0755 /opt/nexoradb/versions/VERSION/bin
sudo /usr/bin/python3.10 -I -B -m venv --copies /opt/nexoradb/versions/VERSION/venv
sudo /opt/nexoradb/versions/VERSION/venv/bin/python -I -B -m pip --isolated install \
  --no-index --no-deps --require-hashes --only-binary=:all: \
  --find-links /srv/verified-wheelhouse -r /srv/verified-locks/dependencies.lock
sudo /opt/nexoradb/versions/VERSION/venv/bin/python -I -B -m pip --isolated install \
  --no-index --no-deps --require-hashes --only-binary=:all: \
  --find-links /srv/verified-wheelhouse -r /srv/verified-locks/application.lock
sudo /opt/nexoradb/versions/VERSION/venv/bin/python -I -B -m pip --isolated check
sudo /opt/nexoradb/versions/VERSION/venv/bin/python -I -B \
  /usr/local/share/nexoradb/maintenance_probe.py probe --expected-version VERSION
```

Provision `versions/VERSION/bin/nexoradb` as a fixed executable launcher with
shebang `/opt/nexoradb/versions/VERSION/venv/bin/python -B`, importing and calling
`nexoradb.commands.main`. Save the verified payload as that version's `release.json`.
Create the relative `current -> versions/VERSION` symlink once, and install the
reviewed ownership file from `installation.json.example` at the root. The uv
bootstrap equivalent uses an explicitly trusted uv executable, `uv venv --python
/usr/bin/python3.10 --no-python-downloads --no-cache`, and `uv pip install --python
FINAL/venv/bin/python --no-index --no-deps --require-hashes` with the same locks.
The automated provider performs these steps on subsequent approved upgrades.

The release must contain the extended server health contract for automatic
installation. The external probe can inspect older wheels, but an old server
without `/health/maintenance` does not magically gain native online readiness;
its first adoption needs an explicit offline/manual maintenance upgrade. Missing
health/inventory is reported as unsupported/incomplete, never as HTTP-200 health.

Initialize/adopt the data with the existing IAM procedure and save recovery factors.
Copy the reviewed units to `/etc/systemd/system`, install server.env, then explicitly:

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now nexoradb.service
nexora-updater service-status
sudo nexoradb update doctor --json
```

The units use the existing foreground server, SIGTERM, admission stop, worker and
transaction drain, graph/document durability barriers and actual process termination.
`SendSIGKILL=no` prevents a short stop deadline from killing native writes. Failed
shutdown blocks activation. Timeouts are configurable by systemd drop-in and host
updater config. The updater is an independent root oneshot, not a child/PartOf/
BindsTo dependency of the DB service. Its SETUID/SETGID capabilities permit the
fixed `runuser --user nexoradb` offline helper. DAC_READ_SEARCH permits scope
inspection through service-owned directories; DAC_OVERRIDE is absent. The helper
acquires database locks while running as the database owner.
Its writable paths include the installation, journal, backup and data LOCK paths.

For APT/DNF packaging, registration/removal belongs in the package manager. An
ordinary developer build never registers or starts a service. To remove integration,
explicitly stop/disable, remove only the unit files and daemon-reload; retain data,
recovery factors, previous environments and journals. The old developer PID-file
`nexoradb run --service` remains compatible and must not control the same instance.

## Authenticated managed environments

The signed `python_environment.wheels` array contains **every transitive dependency**
with name, pinned version, filename, size, URL and SHA256. The selected artifact
is the NexoraDataBase wheel itself. The signed payload authenticates all bytes;
a top-level wheel signature alone does not authenticate dependencies.

The C++ provider verifies each wheel again, creates the venv at its final inactive
path, installs dependencies and the product separately using no-index/no-deps/
require-hashes/only-binary, runs pip/uv dependency checks and a native version/import/
CRUD/shutdown probe in a temporary store. It verifies the inactive file/symlink
inventory before shutdown and again before activation. It uses explicit absolute
interpreter/tool paths, argument arrays and a scrubbed environment; no shell, PATH
interpreter guessing or user pip/uv configuration is used. Python `-I -B` prevents
active-environment bytecode writes. pip/uv installer timeouts kill only their private
installer process group, never the database.

The previous environment remains available. The activation link and completed
inactive tree are synced durably. There is no automatic executable/environment or
storage rollback. Artifacts/old environments are not automatically deleted. A
manual CLI process killed outside systemd can leave an installer finishing in an
inactive directory; inspect child processes before offline cleanup. Reconciliation
never blindly reruns that installation or activates its unverified output.

## Release engineering and signing

Build the wheel through the existing native/wheel pipeline, retaining its actual
Linux x86_64/CPython 3.10 requirements. Assemble its closure with the exact target
runtime:

```bash
python scripts/build_managed_release.py --wheel dist/PRODUCT.whl --output build/managed-release \
  --base-url https://github.com/OWNER/REPO/releases/download/vVERSION
```

This resolves a binary-only wheelhouse and records immutable artifact metadata.
The optional existing-wheelhouse input is an operator-provided resolved closure;
release engineering must validate it, including optional extras, before signing.
This is a managed Python server distribution, **not a relocatable venv or an ELF
standalone artifact**. It includes the native engine, Python API/CLI, dependencies,
entrypoint and version/inventory manifests at the final runtime path. A future
self-contained ELF build must bundle its Python runtime and native libraries with
a packaging mechanism that actually supports relocation; the updater will not
interpret a wheel/archive as that artifact.

Put the generated dependency plan into the release template's `python_environment`.
Declare upgrade edges, complete actual component formats, backup/migration policy,
platforms, expiry and changelog in the [schema](release-manifest.schema.json).
Signing happens outside the database runtime:

```bash
# Explicit operator key creation only. No production private key is supplied by this repo.
nexora-release keygen --key-id KEY_ID --secret /secure/release.secret \
  --public /secure/release.public.json --expires-at UNIX_EXPIRY
nexora-release manifest --template TEMPLATE.json --artifact-dir build/managed-release/wheelhouse \
  --sequence-ledger /secure/release-sequences.json --output release.json
nexora-release validate --manifest release.json
nexora-release sign --manifest release.json --secret /secure/release.secret --key-id KEY_ID \
  --output nexoradb-VERSION.envelope.json
nexora-release verify --trust /secure/release.public.json --envelope nexoradb-VERSION.envelope.json
```

The sequence ledger uses a private lock and atomic durable reservation. Reserved
numbers may be skipped; never reuse a sequence for changed bytes. Back it up and
retain its monotonic floor across key rotation. `sequence --ledger FILE` reserves
a number independently. Keys are Ed25519 through libsodium; private key files
must be owner-private and are never printed. Protect production keys offline.

`scripts/publish_signed_release.py` verifies the envelope and all wheel bytes,
shows the explicit `gh release upload` invocation by default, and publishes only
when its operator supplies `--publish`. It uses explicit gh/verifier paths. It
does not publish from the DB or assume GitHub/PyPI are synchronized. No release
was published while developing this feature.

Trust is a pinned key ID/public key/expiry/minimum sequence, not TUF. Provision the
public trust in host updater.json through an offline authenticated channel. To
rotate/revoke, replace that root-owned trust configuration, advance the minimum
sequence as appropriate and preserve the journal high-water mark. There is no
online revocation feed, threshold signing or automatic key fallback. A signed hash
from an untrusted manifest is never accepted as authenticity. Metadata expiry,
withdrawal, sequence rollback/equivocation and significant clock regression are
rejected. GitHub prereleases use strict SemVer; non-SemVer PyPI version spellings
are skipped by discovery, and managed installation requires an exact package/native
version match. There is no untested PEP-440-to-native-version migration.

## Actual storage, migration and backup evidence

Native `format_versions()` reports the existing persisted component manifest,
not merely the engine's supported values. `component_formats` covers every
installed component: manifest, min_reader fence, document_keys, document_envelope,
indexes, graph_storage, graph_wal and IAM when enrolled. Current component versions
are defined in core/Maintenance.cpp and NativeIam.cpp. No separate NexoraDB RocksDB
WAL, catalog, protocol, vector-index or query-metadata version is invented. Legacy
`formats` remains readable for compatibility with the original controller API;
managed installations use actual component inventory. Unknown/missing components
block automatic compatibility. A legacy store without a persisted manifest needs
the existing explicit offline migration/adoption procedure and a verified backup;
the updater never initializes or rewrites its format markers to make a check pass.

The loopback `/health/maintenance` contract requires a separate root-provisioned
host secret. It returns no documents, names or IAM identities. It checks engine
initialization, storage health, index readiness, native migration idleness, package
and native versions, admission state, and persisted formats. Hashed database/graph
identities bind configured backup scope to the live instance. The updater checks
its own migration/recovery journal too. Missing checks are unsupported/incomplete;
basic `/health` alone is insufficient. This does not claim a full storage integrity
scan on every health request.

After verified graceful shutdown, `nexora-maintenance` takes the native RocksDB
LOCK, graph lease and existing standalone graph storage locks, copies an offline
bundle, verifies file inventory/hashes and RocksDB SST checksums, and records source
paths, sequence, formats and freshness. It runs as the filesystem owner via the
fixed service-user helper. It refuses to create an empty source, overwrite a
backup, copy symlinks/special files or place backups inside source trees.

```bash
sudo -u nexoradb nexora-maintenance inventory --db /var/lib/nexoradb/data
sudo -u nexoradb nexora-maintenance backup --db /var/lib/nexoradb/data \
  --graphs /var/lib/nexoradb/graphs --output /var/lib/nexoradb-backups/POINT_ID
sudo -u nexoradb nexora-maintenance verify-backup --bundle /var/lib/nexoradb-backups/POINT_ID \
  --db /var/lib/nexoradb/data --graphs /var/lib/nexoradb/graphs --max-age-seconds 86400
```

File/SST verification alone is **not restore validation** and reports
`restore_validated: false`. With `backup.require_restore_validation: true`, the
graph-enabled Linux helper restores into a private temporary copy, opens the real
engine, checks documents/indexes and IAM, recovers stored graphs/WAL without source
rebuild, and repeats a clean reopen with matching counts/formats. Only then is
`restore_validated: true` returned. No production source or original bundle is
modified. Build without graph support rejects this validation explicitly. Existing
backup tooling remains intact. Application-specific integrity is an additional
deployment responsibility.

To keep a restored copy for operator review, run as the storage/backup owner:

```bash
nexora-maintenance verify-backup --bundle /backup/BUNDLE --db /original/data \
  --graphs /original/graphs --max-age-seconds 86400 --require-restore true
nexora-maintenance restore --bundle /backup/BUNDLE --db /original/data \
  --graphs /original/graphs --max-age-seconds 86400 --output /recovery/NEW_COPY
```

The `--db`/`--graphs` paths bind the original bundle scope; originals may be absent.
The output must be a new disjoint destination under an existing owner-controlled
directory. Existing targets are never replaced. Failed persistent restore attempts
leave an `.incomplete` directory for inspection. Successful output contains
`documents/`, `graphs/` and a data-free `restore-report.json`. Original backup file
checksums are verified before copying and again after recovery. Point a separately
reviewed isolated server at the new copy for application checks; there is no
automatic production-path replacement or IAM credential reset. Restores require
additional free space for a complete copy; allow sufficient helper time for scans
and two reopens. Non-managed legacy configurations can retain the
original conservative operator attestation when these capabilities are unavailable;
managed server updates require the structured contract and actual backup adapter.

The migration registry supports IDs/versions, dependency planning, exact source/
target formats, trusted registered handlers, preflight, metadata/data separation,
authorization, durable started/completed/error checkpoints and idempotent resume
only when the handler supports it. Irreversible handlers require verified backup
and a verified recovery plan. Remote scripts/commands are never executed. **No
production migration is registered**: requests for unknown handlers fail before
shutdown. Fixture tests use real isolated metadata updates solely to test this
framework. Existing engine copy migrations/recovery are not automatically rerun.

## Failure and recovery workflow

Inspect the journal/status/doctor and `journalctl -u nexoradb-updater -u nexoradb`.
Durable checkpoints distinguish environment creation, dependency/wheel installation,
native verification, shutdown, backup, activation, migrations, restart, health and
commit. Crashed preparation/install steps are never blindly replayed. After a
post-start failure the supervisor attempts a graceful protective stop and records
whether it succeeded. A process crash can leave a service running; inspection
does not pretend to have stopped it.

`recover --complete --id ID` requires local root authorization and verifies evidence:

- An already activated target must match the prepared file/link inventory, run
  from the expected service scope, pass structured target version/formats health,
  and have complete required migration/backup evidence before commit.
- An aborted pre-activation attempt can close as failed only when the complete
  previous runtime identity is unchanged, the signed plan has no storage migration,
  and that previous runtime's version/storage health is verified. If it is stopped,
  the operator must start the unchanged known service explicitly before clearance.

It never restores data, downgrades executables or clears a marker just because it
was requested. Incomplete/non-resumable migration, changed runtime, absent proof or
unhealthy storage requires manual recovery. Historic signature validation for
recovery uses the recorded successful verification time; current trusted key ID
and sequence floor still apply. New installations always require unexpired metadata
and approval. Previous installations remain retained after both success and failure.

History retention is configurable (128–100000 events, default 10000). Truncation is
explicitly counted; request IDs, migration checkpoints, installed results and trust
high-water state are retained. Archive the journal offline before it grows beyond
its bounded JSON capacity; there is no automatic deletion of the replay ledger.

## Validation and platform limits

Build `nexora_old_release_fixture`, `nexora-managed-integration`, `nexora-release`
and the normal native module to run `tests/test_managed_update_integration.py`.
The old test release uses real storage with a disposable binding; the target wheel
contains the actual current native engine. SCM and public artifact HTTP delivery
are fixture adapters; real pip/uv, signatures, processes, storage, backup, activation
and restart are exercised. No production service/data/environment is touched.

For privileged tests, provision only the existing disposable
`nexoradb-lifecycle-test.service` in a VM/container, configure
`NEXORA_ENABLE_SYSTEMD_INTEGRATION_TESTS=ON` and explicitly set
`NEXORA_SYSTEMD_TEST_AUTHORIZED=nexoradb-lifecycle-test.service`. WSL without systemd
returns BackendUnavailable and supports diagnostics/discovery without a kill
fallback. Native Windows SCM read-only validation compiled and ran with MSVC
2026. Windows update filesystem operations still return Unsupported; privileged
Windows transitions are not certified. IAM/document/index/persisted-graph restore
drills passed on isolated fixtures. Production systemd/power-loss/application
checks, actual signing operations and platform deployment validation remain gates.

`lifecycle-platform-validation.yml` provides native Windows read-only validation
and an explicitly authorized systemd fixture job on a disposable hosted Linux VM.
The service-only build needs no database dependencies:

```bash
cmake -S core/platform/service_manager/tests/native-smoke -B build/service-native
cmake --build build/service-native
ctest --test-dir build/service-native --output-on-failure
```

`scripts/validate_isolated_systemd.py` rejects this WSL and ordinary hosts; it only
provisions its previously absent fixed fixture in a systemd container or disposable
GitHub-hosted VM with explicit authorization. It always removes its own fixture.

The existing FastAPI `/system/lifecycle` status/check routes remain compatible and
read sanitized updater state. Open **Software updates** in the admin dashboard
(`/admin/#/updates`) or the administrator TUI tab for version availability, release
notes, compatibility, requirements, download progress, pending approval, service
state, errors and history. The dashboard has manual refresh; the TUI polls status
every ten seconds and cancels requests on unmount. Source checks are explicit,
independent and preserve their source/time/cache warnings. Degraded host tools do
not hide the running server version. These surfaces require an interactive admin
session; ordinary and service-token sessions are denied.

Installation approval remains local OS authority. Both surfaces display the exact
host-command workflow; neither submits install/recovery approvals over HTTP. The
dashboard supports copying commands; replace VERSION/UPDATE_ID with reviewed values.
UI release availability is a SemVer comparison in C++, not permission to install.
Release notes are literal text, never rendered as HTML or terminal markup.

To reproduce browser fixture validation, run the existing Vite dev server on
127.0.0.1:5179 and `python scripts/verify_update_ui.py --output build/update-ui-validation`
with Playwright/Chromium installed. `--browser` selects an explicit existing
Chromium executable. Screenshots are test artifacts, not production release evidence.
