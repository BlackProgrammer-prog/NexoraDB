# Single-node implementation and validation record

Validated locally on Ubuntu 22.04 / WSL, CPython 3.10 and GCC 11 on 2026-11-07.
The existing service manager, controller, trust model and durable journal were
extended. The admin dashboard and Textual/TUI update surfaces are implemented.
Passing local tests does not certify the engine or deployment as production-ready.

## Architecture and delivered behavior

The existing Python argparse command delegates update operations to the independent
C++ updater. Installation requires explicit host ownership, signed metadata and exact
local approval. It prepares and verifies a fresh inactive runtime, gracefully stops
the server, verifies an offline backup, activates atomically, restarts and checks
structured native health. The previous runtime remains retained.

| Area | Implemented | Boundary / qualification |
| --- | --- | --- |
| Terminal CLI | `nexoradb update check`, `status`, `download`, `install`, `history`, `doctor`, `recover`; JSON, offline checks, source selection, exact preview confirmation and stable exit codes | Dashboard/TUI status and discovery; installation remains local OS authority |
| Inventory | Actual distribution/interpreter/native paths, installer, editable/venv/container/OS ownership, canonical base Python and explicit delegated server ownership | Application dependencies remain check-only; pip/uv availability never implies ownership |
| Managed pip/uv | Fresh final-path venv; authenticated complete wheel closure; offline binary-only hash-locked install; dependency/native CRUD checks; fixed launcher; sealed files/links; atomic activation | Linux only; administrator-provisioned Python/uv; active/application environments are not mutated |
| Standalone | Existing complete signed ELF64 provider and retained previous executable | Repository C++ main is a test executable; self-contained production ELF packaging is not claimed |
| Release pipeline | Wheelhouse builder, hashing, manifest validation, Ed25519 signing/verification, durable publisher sequence, authenticated bootstrap locks and explicit publication helper | Tests use disposable keys; no production signing root, release or publication was created |
| Discovery / compatibility | Independent GitHub/PyPI results/cache; explicit upgrade edges; platform/Python/provider/disk/rollout and actual component format contracts; separate policies/permissions | Registry version availability never authorizes installation |
| Storage inventory | Actual persisted manifest/document/index/graph/WAL/IAM versions and migration fence; offline locks and live native evidence | Supported does not mean installed; unknown/missing formats reject activation; no invented vector format |
| Maintenance / backup | Authenticated loopback health; exact package/native versions and database/graph scope; admission/index/storage/migration state; offline scoped copy with source locks, hashes, SST checks, age/completeness verification | File-only verification remains distinct from an actual private restore/recover/reopen drill; graph-enabled Linux builds support both |
| Migrations | Trusted registered handlers; exact versions, source/target and dependencies; preflight; explicit authorization; metadata/data separation; durable checkpoints and supported idempotent resume | No production handler is registered; unknown migrations reject before shutdown; irreversible work requires verified backup/recovery plan |
| Recovery / journal | Global recovery gate; crash reconciliation; progress/error checkpoints; evidence-gated commit or aborted-attempt closure; fresh retry IDs/approval; bounded history retaining replay/trust state | No blind replay, automatic data restore, executable downgrade or evidence-free marker removal |
| Service / packaging | Existing Linux sd-bus and Windows SCM source; hardened separate units; ownership/settings examples; external probe; CMake install components | Native Windows SCM read-only smoke passed with MSVC; privileged Linux transitions and Windows update filesystem operations remain deployment gates |

## Added and modified files

Principal source groups and their purpose:

- `core/lifecycle/Installation.h`, `inventory/Installation.cpp`, `platform/Process.cpp`:
  runtime/ownership inventory, signed wheel closure and bounded argv execution.
- `core/lifecycle/Migration.h`, `migration/Migration.cpp`: trusted migration framework.
- `core/lifecycle/coordinator/Controller.cpp`, `persistence/Persistence.cpp`,
  `compatibility/Compatibility.cpp`: staging, safe explicit retries, replay/history,
  exact approval and actual storage formats.
- `tools/nexora-updater/include/` and `src/{Supervisor,ManagedPython,Standalone,Configuration,Terminal,Health}.cpp`:
  environment preparation, installation, host health and evidence-based recovery.
- `tools/nexora-updater/src/{ReleaseTool,NativeMaintenance,MaintenanceTool}.cpp`:
  signing/sequence/bootstrap-lock tools and actual offline inventory/backup adapters.
- `NexoraDB/src/nexoradb/commands/update.py`, `commands/__init__.py`, `maintenance.py`:
  existing CLI registration and packaged/external inventory/native probe.
- `core/security/SecureDatabase.{h,cpp}`, `bindings/secure_bindings.cpp`,
  `NexoraDB/src/nexoradb_admin/maintenance_routes.py`, `app.py`: native maintenance
  evidence and separately authenticated, data-free local health endpoint.
- `scripts/build_managed_release.py`, `scripts/publish_signed_release.py`:
  managed wheel packaging and explicit verified publishing workflow.
- `packaging/linux/systemd/`: units, configuration, service environment and ownership.
- `core/lifecycle/tests/`, `tools/nexora-updater/tests/`,
  `tests/test_{update_cli,maintenance_health,release_tooling,managed_update_integration}.py`:
  security, CLI, real native installer success/failure, migration and crash coverage.
- Root/lifecycle/tool CMake files, `scripts/native_prerequisites.sh`,
  `.github/workflows/{native-quality,publish-pypi}.yml`: builds, components and CI.
- `docs/lifecycle/`, `docs/architecture/SERVICE_LIFECYCLE.md` and README links:
  audit, schemas, operational provisioning, release, support and recovery runbooks.

Existing FastAPI status/check integration stays compatible. Service-control and
installer business logic remain outside the database process.

## Security guarantees and limitations

Root installations validate root-owned configuration, interpreter/tool paths,
the active runtime tree and exact service executable scope. Subprocesses use
absolute executables, argv arrays, sanitized environment, output/time limits and
private installer process groups. Candidates are verified before shutdown and
activation and after activation. Signed dependency hashes, exact approval binding,
expiry, sequence floors and retained request identities prevent silent substitution
and replay. Runtime, updater state, data and backup scopes are checked for overlap.

The health credential is independent of IAM user credentials and accepted only on
loopback. Reports contain no documents, users or collection names. Offline helpers
run as the storage owner. The updater unit uses SETUID/SETGID for the fixed
service-user helper and DAC_READ_SEARCH for scope inspection; DAC_OVERRIDE is
absent. It does not delegate arbitrary commands through sudo.

The host administrator, base interpreter, uv and signing root remain trusted.
Online revocation/TUF is not implemented. Documented filesystem/key ownership is
required. Event history is bounded while replay/trust records remain retained;
long-term offline journal archival is an operator task. An abruptly killed updater
can leave an inactive installer process; recovery inspects evidence rather than
claiming every process or service was stopped.

## Build and test evidence

- Affected Release targets built: updater, release tool, maintenance tool, native
  Python module, old-release fixture, integration driver and lifecycle tests.
- **52 C++ tests passed** through `ctest -R cpp.ServiceLifecycle`: ten real
  child-process crash checkpoints, authorization, staging, failure handling,
  provider boundaries, migration resume, replay/history and scope rejection.
- The same **52 tests passed with AddressSanitizer + UndefinedBehaviorSanitizer**.
- **209 Python tests passed** in the final combined run (80.81 seconds), covering
  managed upgrades, release tools, maintenance health, CLI, existing lifecycle API,
  query contracts, transport safety, cursor/pool ACL, native IAM HTTP, execution
  lifecycle, command import and prerequisite checks.
- Python explicitly selected the Release native module/IAM binary. Bundled native
  artifacts were synchronized with the build.
- **Ten managed-upgrade scenarios passed**: pip and uv success; wrong native
  version; malformed authenticated dependency; corrupt artifact; wrong interpreter;
  corrupt backup; interrupted environment creation; interrupted dependency install;
  successful activation gated by an actual restore drill.
- Integrations used real native storage, signatures, wheel installers, subprocesses,
  backups, retained previous runtimes, activation and restart. A retained document
  survived. Public artifact delivery and SCM were fixture adapters; these are not
  privileged systemd end-to-end tests.
- Failure cases retained the old environment. Aborted recovery required unchanged
  complete previous-runtime identity and verified previous health before closure.
- Signing tests exercised changed-byte rejection, private-key permissions and
  monotonic publisher sequence. Managed tests exercised authenticated lock generation.
- CI definitions were extended; remote CI was not executed in this session.
- All three CMake components (`lifecycle`, `release-tools`, `service-units`)
  installed into a temporary prefix; the installed updater reported its version.
  Actual unprivileged CLI status/recovery inspection and unavailable-service
  doctor returned valid JSON. Live PyPI discovery and offline cache replay worked.

Ordinary tests used disposable fixtures. No production database, installed user
runtime or OS service was modified. WSL has no systemd PID 1; unavailable-service
diagnostics are intentional.

## Remaining production gates

1. Provision the explicitly owned Linux host, independent lifecycle tools, actual
   trusted signed release/wheelhouse, IAM and host-health credential. Old releases
   without structured native health require manual/offline initial adoption.
2. Validate real privileged systemd stop/start, hardening, permissions, IAM-enabled
   backup and power-loss recovery in an isolated deployment matching production.
   Privileged integration remains opt-in and restricted to its disposable fixture.
3. The native document/index/IAM/graph restore-and-reopen drill is now implemented
   and tested. Run it on deployment backups and add application-specific checks
   before certifying that deployment's complete recovery plan.
4. Register and validate any actual future storage migration and its recovery plan;
   the framework does not authorize unknown handlers.
5. Windows SCM compiled and passed native read-only validation with MSVC 2026.
   Native privileged transition tests and Windows durable filesystem installation
   remain unsupported/unvalidated; Linux compilation is not evidence for them.
6. Supply complete standalone ELF packaging if needed; the managed Python release
   pipeline is available, but relocatable/self-contained ELF packaging is not claimed.

See [OPERATIONS.md](OPERATIONS.md) for the dedicated-server end-to-end provisioning,
bootstrap, signing, CLI, backup and recovery procedure. See
[UI and restore completion](UI_AND_RESTORE_COMPLETION.md) for this follow-up phase.

## Follow-up UI and restore validation

- Dashboard `#/updates` and the admin TUI Software updates tab now show independent
  source checks, update availability, literal release notes, service/maintenance
  diagnostics, staged request requirements, compatibility, progress, errors and history.
- All **137 frontend tests passed**; production build, test TypeScript and lint passed.
- Real Chromium desktop/mobile checks passed using isolated HTTP fixtures, including
  sign-in/deep-link, release checking, no horizontal overflow and no remote install.
- Two actual backup/restore cases (legacy and native IAM) passed with persisted graph
  nodes, document/index integrity, IAM checks, graph/WAL recovery and a second reopen.
  Source and bundle bytes remained unchanged; corruption/overlap/overwrite rejected.
  Tests include persisted edges, a real secondary index and owner login/data access
  after restoring native IAM. Two additional native SemVer discovery tests passed.
- `nexora-maintenance restore` publishes only a new disjoint destination. A required
  restore drill copies and validates privately and returns evidence; it is not a flag
  inferred from file checks or operator claims. No restore helper is exposed in Python.
- Native Windows SCM read-only smoke compiled and ran with MSVC 2026. Restart now
  follows bounded stop/wait/start; actual privileged Windows transitions are not claimed.
- Standalone service-only CMake validation and an explicitly opt-in disposable hosted
  VM/systemd workflow were added. This WSL has no systemd PID 1; Docker Desktop
  is not running, so privileged Linux validation was not executed locally.
