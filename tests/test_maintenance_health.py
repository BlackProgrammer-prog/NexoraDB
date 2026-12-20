import json
from pathlib import Path
from types import SimpleNamespace
import pytest

from fastapi import FastAPI
from fastapi.testclient import TestClient

from nexoradb_admin.maintenance_routes import install_maintenance_routes
if (Path(__file__).resolve().parents[1] / "nexoradb.cpython-310-x86_64-linux-gnu.so").is_file():
    from test_native_iam_http import iam
else:
    @pytest.fixture
    def iam():
        pytest.skip("Native IAM binaries are not built")


def application(monkeypatch, tmp_path, gateway=True):
    import nexoradb
    monkeypatch.setattr(nexoradb, "build_info", lambda: {"project_version": "0.5.3"}, raising=False)
    token = tmp_path / "token"
    token.write_text("a" * 64)
    monkeypatch.setenv("NEXORADB_MAINTENANCE_TOKEN_FILE", str(token))
    app = FastAPI()
    app.state.lifecycle = SimpleNamespace(report=lambda: {"stage": "running"})
    native = SimpleNamespace(maintenance_status=lambda: json.dumps(dict(
        schema=1, native_initialized=True, storage_open=True, storage_healthy=True,
        indexes_ready=True, active_transactions=0, migration_status="idle",
        format_inventory=dict(installed=True, versions=dict(indexes=3)))))
    app.state.engine = SimpleNamespace(gateway=native) if gateway else object()
    install_maintenance_routes(app)
    return app


def test_maintenance_requires_separate_credential(monkeypatch, tmp_path):
    app = application(monkeypatch, tmp_path)
    client = TestClient(app)
    assert client.get("/health/maintenance").status_code == 403
    assert client.get("/health/maintenance", headers={"Authorization": "Bearer admin"}).status_code == 403
    result = client.get("/health/maintenance", headers={"X-Nexora-Maintenance": "a" * 64})
    assert result.status_code == 200
    assert result.json()["native_initialized"] is True
    assert "native_version" in result.json()
    assert "documents" not in result.json()


def test_maintenance_is_loopback_only(monkeypatch, tmp_path):
    client = TestClient(application(monkeypatch, tmp_path), client=("192.0.2.1", 1234))
    assert client.get("/health/maintenance", headers={"X-Nexora-Maintenance": "a" * 64}).status_code == 403


def test_missing_native_capability_and_credentials_are_explicit(monkeypatch, tmp_path):
    client = TestClient(application(monkeypatch, tmp_path, False))
    assert client.get("/health/maintenance", headers={"X-Nexora-Maintenance": "a" * 64}).status_code == 503
    monkeypatch.delenv("NEXORADB_MAINTENANCE_TOKEN_FILE")
    assert client.get("/health/maintenance").status_code == 503


def test_native_iam_maintenance_reports_real_persisted_formats(iam, monkeypatch, tmp_path):
    client, service, native, owner = iam
    token = tmp_path / "host.token"
    token.write_text("b" * 64)
    monkeypatch.setenv("NEXORADB_MAINTENANCE_TOKEN_FILE", str(token))
    response = client.get("/health/maintenance", headers={"X-Nexora-Maintenance": "b" * 64})
    assert response.status_code == 200
    report = response.json()
    assert report["native_initialized"] and report["storage_open"] and report["indexes_ready"]
    assert report["format_inventory"]["installed"] is True
    assert report["format_inventory"]["versions"]["iam"] == 1
    assert report["migration_status"] == "idle"
    assert "users" not in report and "collections" not in report and "documents" not in report
