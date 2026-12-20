"""Real offline restore and reopen, including native IAM and persisted graph state."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import pytest

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.getenv("NEXORA_LIFECYCLE_BUILD", ROOT / "build/release"))

SETUP = r"""
import json, sys
import nexoradb as native
from nexoradb_admin.native_iam import NativeIamService
path, graphs, enrolled = sys.argv[1:]
if enrolled == "true":
    database = native.SecureDatabase(path)
    service = NativeIamService(native, database, graphs)
    token = database.login("selected.owner", "Terminal-secret-test-8931!")
    engine = service.bind(token)
    graph = lambda operation, *args: service.graph.gateway.call(token, operation, list(args))
else:
    engine = native.DocEngine(path)
    manager = native.GraphManager(engine, graphs)
    graph = lambda operation, *args: getattr(manager, operation)(*args)
assert engine.create_collection("items").success
for key in ("one", "two"):
    assert engine.insert_one("items", json.dumps(dict(_id=key, value=42))).success
assert engine.create_collection("links").success
assert engine.insert_one("links", json.dumps(dict(_id="edge", source="one", target="two"))).success
if enrolled != "true":
    assert engine.migrate_legacy_documents().success
    assert engine.upgrade_format_manifest().success
index = native.IndexDefinition()
index.index_name, index.fields = "value_index", ["value"]
index.type = native.IndexType.SingleField
assert engine.create_index("items", index).success
assert graph("startup")
definition = native.GraphDefinition(); definition.name = "persisted"
mapping = native.NodeMappingDef()
mapping.node_type, mapping.collection, mapping.key_path = "Item", "items", "_id"
definition.node_mappings = native.NodeMappingList([mapping])
edge = native.EdgeMappingDef()
edge.edge_type, edge.collection = "LINK", "links"
edge.source_path, edge.target_path = "source", "target"
edge.source_node_type = edge.target_node_type = "Item"
definition.edge_mappings = native.EdgeMappingList([edge])
assert graph("create_graph", definition)
assert graph("build_graph", "persisted").success
assert graph("get_stats", "persisted").active_nodes == 2
assert graph("get_stats", "persisted").active_edges == 1
if enrolled == "true":
    assert service.prepare_shutdown().success
else:
    assert manager.prepare_shutdown()
    assert engine.prepare_shutdown().success
"""


def hashes(root):
    return {str(path.relative_to(root)): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in root.rglob("*") if path.is_file()}


@pytest.mark.parametrize("enrolled", [False, True])
def test_native_document_graph_restore_and_drill(tmp_path, enrolled):
    tool = BUILD / "tools/nexora-updater/nexora-maintenance"
    module = BUILD / "nexoradb.cpython-310-x86_64-linux-gnu.so"
    cli = BUILD / "nexora_iam"
    if not all(path.is_file() for path in (tool, module, cli)):
        pytest.skip("Build graph-enabled maintenance, native module and IAM CLI")
    database, graphs, bundle = tmp_path / "database", tmp_path / "graphs", tmp_path / "bundle"
    if enrolled:
        spec = importlib.util.spec_from_file_location("restore_iam_fixture", ROOT / "scripts/verify_iam_cli.py")
        helper = importlib.util.module_from_spec(spec); spec.loader.exec_module(helper)
        helper.terminal_enroll(cli, database)
    env = dict(os.environ, PYTHONPATH=str(ROOT / "NexoraDB/src"), NEXORADB_NATIVE_MODULE_PATH=str(module))
    result = subprocess.run([sys.executable, "-c", SETUP, str(database), str(graphs), str(enrolled).lower()],
                            cwd="/tmp", env=env, capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, result.stdout + result.stderr
    def run(command, *args, ok=True):
        result = subprocess.run([str(tool), command, "--db", str(database), "--graphs", str(graphs), *map(str, args)],
                                capture_output=True, text=True, timeout=60)
        assert (result.returncode == 0) is ok, result.stdout + result.stderr
        return json.loads(result.stdout) if ok else result
    run("backup", "--output", bundle)
    source_before, bundle_before = (hashes(database), hashes(graphs)), hashes(bundle)
    verified = run("verify-backup", "--bundle", bundle, "--max-age-seconds", 3600, "--require-restore", "true")
    assert verified["restore_validated"]
    details = verified["restore_report"]["report"]
    assert details["graphs"]["persisted"]["nodes"] == 2
    assert details["graphs"]["persisted"]["edges"] == 1
    assert details["integrity"]["documents"] == 3
    assert details["integrity"]["indexes"] == 1
    assert details["integrity"]["index_entries"] == 2
    assert details["iam_validated"] is enrolled
    restored = tmp_path / "restored"
    report = run("restore", "--bundle", bundle, "--max-age-seconds", 3600, "--output", restored)
    assert report["engine_reopen_verified"] and report["graph_recovery_verified"]
    assert (restored / "restore-report.json").is_file()
    if enrolled:
        # A real retained owner credential still authorizes data access after restore.
        check = subprocess.run([sys.executable, "-c", '''
import sys
import nexoradb as native
from nexoradb_admin.native_iam import NativeIamService
database = native.SecureDatabase(sys.argv[1])
service = NativeIamService(native, database)
token = database.login("selected.owner", "Terminal-secret-test-8931!")
assert service.bind(token).find_by_id("items", "one").success
assert service.prepare_shutdown().success
''', str(restored / "documents")], cwd="/tmp", env=env, capture_output=True, text=True, timeout=20)
        assert check.returncode == 0, check.stdout + check.stderr
    run("restore", "--bundle", bundle, "--max-age-seconds", 3600, "--output", restored, ok=False)
    run("restore", "--bundle", bundle, "--max-age-seconds", 3600, "--output", database / "unsafe", ok=False)
    assert not (database / "unsafe").exists()
    assert (hashes(database), hashes(graphs)) == source_before
    assert hashes(bundle) == bundle_before
    assert not list(tmp_path.glob(".nexora-restore-drill-*"))
    run("verify-backup", "--bundle", bundle, "--max-age-seconds", 3600, "--require-restore", "tru", ok=False)
    manifest_path = bundle / "bundle.json"
    original_manifest = manifest_path.read_bytes()
    malformed = json.loads(original_manifest)
    malformed["created_at"] = -(2**63)
    manifest_path.write_text(json.dumps(malformed))
    run("verify-backup", "--bundle", bundle, "--max-age-seconds", 3600, ok=False)
    manifest_path.write_bytes(original_manifest)
    # Corruption must fail before a destination is published.
    (bundle / "graphs/unexpected").write_text("tampering")
    run("restore", "--bundle", bundle, "--max-age-seconds", 3600, "--output", tmp_path / "rejected", ok=False)
    assert not (tmp_path / "rejected").exists()
