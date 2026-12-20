# UI, TUI and offline restore completion

This follow-up adds the update dashboard and TUI previously deferred, and replaces
the missing restore-drill adapter with actual native recovery validation.

## Delivered surfaces

- Dashboard: **Software updates**, `/admin/#/updates`, restricted to interactive
  administrators. It shows version/service/maintenance state, independent release
  checks, SemVer update availability, source/cache timestamps and warnings, literal
  release notes, staged request scope/digest/requirements, compatibility, download
  progress, pending approval, last error and history. It supports refresh and copying
  the local host commands. The page is lazy-loaded and included in packaged assets.
- TUI: administrator **Software updates** tab, the same status/check contract,
  explicit source/cache/prerelease controls, bounded status polling and task/client
  cancellation on unmount. Rich markup in notes/errors is displayed literally.
- A missing host tool is an explicit degraded diagnostic, without losing the
  running server version. Ordinary users and service identities cannot use this API.
- Install and recovery approvals remain local OS authority. There is no privileged
  HTTP install endpoint and neither UI sends arbitrary commands or paths to a host.

## Actual restore and recovery validation

`nexora-maintenance verify-backup ... --require-restore true` validates bundle
integrity/scope/freshness, creates a private copy, opens the real native engine,
checks document/index integrity and IAM, recovers persisted graphs/WAL without
source rebuild, shuts down cleanly, reopens and compares logical counts/formats.
Only a completed drill returns `restore_validated=true`. File/SST-only verification
continues to report false. The example managed-server policy now requires a drill.

`nexora-maintenance restore ... --output NEW_COPY` retains the same validated copy
at a new disjoint destination, with a restore report. It rejects existing targets,
source/destination overlap, links, missing files and corrupt bundles. Original
database/graph trees and the original bundle are never repaired or overwritten.
Failed persistent restores retain `.incomplete` evidence. The helper is Linux-only
and requires a graph-enabled build; no offline bypass is exposed through Python.

These checks certify native fixture recovery, not external application invariants,
power-loss behavior on every filesystem or a particular production deployment.

## Platform work and evidence

- Windows SCM compiled and ran natively with MSVC 2026. Read-only validation covered
  actual service metadata/state, availability, missing service, invalid names,
  allowlists and missing-service wait errors. No real service was modified.
- SCM restart now uses bounded stop/wait/start. Privileged Windows transition and
  filesystem installer tests remain separate; Windows updates still fail explicitly.
- `core/platform/service_manager/tests/native-smoke` builds independently from the
  database and dependencies. Linux read-only validation passed as well.
- `lifecycle-platform-validation.yml` adds native Windows read-only CI and opt-in
  systemd transitions on a disposable hosted Linux VM. The fixture script refuses
  ordinary hosts and existing fixture units and cleans up only its own fixed unit.
- This WSL's PID 1 is not systemd and Docker Desktop is unavailable. Consequently
  real privileged Linux transitions were not run locally; no result is fabricated.

## Validation record

- 209 Python tests passed in the combined regression run, including ten managed
  upgrade scenarios, native IAM HTTP and existing TUI/security/query coverage.
- Two additional native SemVer discovery cases verify availability without granting
  installation trust; these were run after the combined regression suite.
- All 137 frontend tests passed; production build, test TypeScript and lint passed.
- Real Chromium desktop/mobile fixture checks passed: sign-in, protected deep-link,
  status, release checks, no horizontal overflow and no privileged HTTP requests.
  Screenshots: `build/update-ui-validation/updates-desktop.png` and `updates-mobile.png`.
- Both real restore scenarios passed: enrolled IAM and legacy stores, persisted
  graph nodes and retained documents, unchanged source/bundle hashes, rejected
  overwrite/overlap/corruption, and a second native reopen.
- The 52 C++ lifecycle tests passed in Release and ASAN/UBSAN builds.
- No production database or installed user runtime was modified. Remote CI has not
  been triggered; the new workflow is concrete automation for a separate test host.

See [OPERATIONS.md](OPERATIONS.md) for commands and provisioning, and
[IMPLEMENTATION_STATUS.md](IMPLEMENTATION_STATUS.md) for remaining deployment gates.
