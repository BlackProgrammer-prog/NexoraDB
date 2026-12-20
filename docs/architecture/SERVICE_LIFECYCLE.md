# Service and release lifecycle: architecture assessment

## Initial repository investigation (historical, before implementation)

NexoraDB 0.5.3 has a C++20 engine (`nexora_core`, `nexora_query`, graph
libraries), pybind11 extension, and a Python 3.10 Linux x86_64 distribution.
`NexoraDB` in the root build is a test executable, **not a standalone server**.
The deployed server is `nexoradb server` / `ControlledServer` in
`NexoraDB/src/nexoradb/commands/server.py`. Embedded engine use remains supported.
The existing `commands/service.py` is a developer PID-file launcher, not an OS
service abstraction. There is no service registration or update implementation.

Reuse:

- `nexoradb_admin/lifecycle.py`: admission stop, request/worker drain, graph
  shutdown, document `prepare_shutdown`, and resource release.
- `core/DocEngine.*`, `Maintenance.cpp`: RocksDB initialization, WAL/flush and
  shutdown; never bypass or replace recovery here.
- FastAPI `create_app`, native IAM session/role enforcement, `/health`,
  `/api/v1/health`, monitoring and execution reports.
- Python CLI, Textual client and React dashboard as administrative surfaces.
- nlohmann JSON, libsodium, Threads, CTest and GoogleTest; vcpkg/CMake presets,
  setuptools wheel packaging and offline IAM provisioning.

Missing: an OS service backend, signed release metadata, a lifecycle journal,
approved installation requests, installation ownership metadata, an independent
updater, and backup/migration attestations. Existing storage/recovery formats
must not be inferred from package versions. Windows wheels are not supported.

## Proposed targets and boundaries

- `nexora_service_manager`: typed service interface; Linux sd-bus backend;
  Windows native SCM backend; explicit unsupported fallback elsewhere.
- `nexora_lifecycle`: SemVer, signed manifests, GitHub/PyPI discovery, bounded
  HTTPS, compatibility and policy checks, durable journal and staging.
- `nexora_update_supervisor`: approval/installation orchestration and maintenance
  contracts, linked by the external `nexora-updater` executable.
- `nexora_lifecycle_tests`: unprivileged fixtures and failure injection.

Service management has no dependency on lifecycle or database storage. Release
checks/downloads run outside query execution. Privileged updater operations are
local only and require administrator-owned configuration and exact approval.
The database daemon cannot provision services or authorize itself to install.
No system service will be changed during development or ordinary tests.

Systemd units use the existing foreground Python server with SIGTERM and its
ordered shutdown. The updater has no `PartOf`/`BindsTo` relationship with it.
Installation providers must identify their scope explicitly: standalone versioned
trees and dedicated Python environments are different installation models.
Unsupported providers and missing recovery attestations fail closed.

## Trust model

Use libsodium Ed25519 signatures over the **exact manifest bytes**, with a
locally provisioned pinned public key, expiry, monotonically increasing sequence
and persistent replay protection. This is a deliberately limited pinned-key
model, not a TUF implementation: key rotation/revocation is offline provisioning,
not an unimplemented promise of online threshold trust. Public GitHub/PyPI data
is discovery information only and cannot authorize installation. A public API
hash does not authenticate a release. Without signed compatibility information,
discovery can notify but cannot approve an installation.

## Single-node completion architecture

The follow-up [checklist](../lifecycle/SINGLE_NODE_CHECKLIST.md) identified existing
persisted format inventory, RocksDB checkpoints/checksum verification, IAM and
offline backup/recovery utilities. The original service manager, journal and trust
model are extended in place. The follow-up dashboard and TUI update surfaces use
the same read-only administrative bridge, without remote installation authority.

The argparse `nexoradb update` group is a terminal adapter to the independent C++
updater. Python provides distribution/interpreter probes and existing HTTP routing;
C++ owns discovery, compatibility/policy, download, approval, process execution,
provider preparation, backup coordination, migrations and reconciliation.

New pieces:

- `core/lifecycle/Installation.h`, inventory/platform modules: typed installation
  ownership, canonical runtime and bounded/sanitized argument-array execution.
- Managed pip/uv providers: authenticated complete wheel closures, final-path
  inactive venvs, dependency/native probes, immutable file/link verification and
  the existing durable `current` activation mechanism.
- `nexora-release`: manifest generation, sequence reservation, signing, verification
  and verified offline requirement locks; publishing tooling remains outside runtime.
- `nexora_native_maintenance` / `nexora-maintenance`: offline native locks,
  actual persisted component inventory, quiescent bundle copy/file/SST verification,
  and private document/index/IAM/graph restore/recover/reopen validation.
- Migration registry: trusted versioned handlers and durable checkpoints; no
  production handler is registered automatically.
- A data-free native maintenance report, loopback host-secret endpoint and strict
  health adapter bind native/package version, persisted formats, indexes and hashed
  data/graph scope. Ordinary HTTP 200 is insufficient.
- Evidence-gated recovery can commit an already healthy exact target, or abort an
  unchanged healthy previous environment when the signed plan contains no storage
  migration. It does not restore snapshots or perform executable/data downgrades.

The root updater configuration and ownership tree are distinct from the service's
non-root data and backup directories. The fixed offline helper runs as their
filesystem owner. Service code cannot write the installation or authorize updates.
No root package installer runs in a database worker. Windows durable installation
remains Unsupported; privileged systemd validation requires a disposable host.

The managed distribution consists of a native wheel, Python server, authenticated
dependency wheelhouse, fixed entrypoint and version/format metadata in a dedicated
runtime. It is not advertised as relocatable or as a self-contained ELF server.
See [operations](../lifecycle/OPERATIONS.md) for provisioning and the exact limits.
