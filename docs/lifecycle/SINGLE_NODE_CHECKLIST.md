# Single-node completion checklist

The existing Service Manager, pinned Ed25519 trust model, lifecycle controller,
approval binding and durable journal are retained. Ordinary terminal subcommands
are implemented, with dashboard and Textual/TUI update surfaces added in the follow-up.

Repository audit found working `DocEngine::FormatVersions`, `CreateCheckpoint`,
`IntegrityCheck`, index copy migration and `scripts/nexora_admin.py` offline
backup/restore. The component manifest is persisted at `meta:format:components`;
its supported versions must not be confused with installed versions. A legacy
store without that manifest must remain unknown to automatic installation.
The server is Python/Uvicorn with existing admission/drain/flush shutdown; native
IAM is enforced by `SecureDatabase`. Existing backup tooling predates IAM and
cannot be assumed to open an enrolled database without adaptation. No vector
index persistence format was found; no version will be invented for one.

Completed implementation sequence (evidence in
[IMPLEMENTATION_STATUS.md](IMPLEMENTATION_STATUS.md)):

1. Register argparse `nexoradb update` contracts and stable JSON/exit codes.
2. Add actual Python/distribution/native inventory and explicit managed ownership.
3. Add bounded structured process invocation and managed pip/uv providers using
   authenticated, fully locked wheelhouses. Build in the final inactive path;
   never copy/move an activated venv or mutate an application environment.
4. Package the runtime inventory helper, probe and fixed managed launcher.
5. Add an offline C++ release signing/verification utility and publishing procedure.
6. Adapt persisted native format inventory, not software-version guesses.
7. Extend maintenance with structured readiness, authenticated format evidence
   and existing shutdown. Add migration registry/checkpoints and backup adapters.
8. Extend journal reconciliation with evidence-gated recovery inspection/clearance.
9. Add isolated real-wheel upgrade, failure and crash tests; rerun existing tests,
   Release and sanitizer builds; update the operating/status documents.

Safety constraints: embedded/application installations check only; managed scopes
must have explicit ownership metadata and service binding. Root configuration,
interpreter/tool paths and approvals are validated separately. Privileged service
tests remain opt-in in a disposable systemd host. Windows filesystem installation
remains Unsupported; native SCM validation does not certify filesystem activation.

All nine phases above are implemented and locally exercised. The migration
registry has no invented production handlers. Graph-enabled Linux restore drills
now validate an actual private restored copy.
Unsupported platform/provider operations fail explicitly. Privileged deployment
and application-specific recovery certification remain external validation gates.
