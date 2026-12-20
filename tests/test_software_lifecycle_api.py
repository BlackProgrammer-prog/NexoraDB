"""Administrative bridge authorization; never controls a system service."""
import asyncio
from types import SimpleNamespace

from fastapi import FastAPI, HTTPException
from fastapi.testclient import TestClient
import pytest

from nexoradb_admin.update_routes import LifecycleBridge, install_update_routes
from nexoradb._version import __version__


def client_for(claims, monkeypatch, tmp_path):
    monkeypatch.setenv("NEXORADB_RELEASE_CACHE_DIR", str(tmp_path))
    app = FastAPI()
    app.state.lifecycle = SimpleNamespace(report=lambda: {"stage": "running"})

    def session():
        if claims is None:
            raise HTTPException(401, "Login required")
        return claims

    calls = []

    async def run(self, *arguments):
        calls.append(arguments)
        return {"source": "fixture", "releases": [], "available": False}

    monkeypatch.setattr(LifecycleBridge, "run", run)
    install_update_routes(app, session)
    return TestClient(app), calls


@pytest.mark.parametrize("claims, expected", [
    (None, 401), ({"role": "user"}, 403), ({"role": "admin", "service": True}, 403),
])
def test_lifecycle_denies_non_admin_sessions(claims, expected, monkeypatch, tmp_path):
    client, calls = client_for(claims, monkeypatch, tmp_path)
    assert client.get("/system/lifecycle").status_code == expected
    assert client.post("/system/lifecycle/check", json={"source": "github"}).status_code == expected
    assert calls == []


def test_lifecycle_check_only_passes_fixed_arguments(monkeypatch, tmp_path):
    client, calls = client_for({"role": "admin", "service": False}, monkeypatch, tmp_path)
    result = client.post("/system/lifecycle/check", json={"source": "pypi", "offline": True})
    assert result.status_code == 200
    assert calls == [("discover", "--source", "pypi", "--cache-dir", str(tmp_path), "--offline", "true", "--prerelease", "false", "--current-version", __version__)]
    assert client.post("/system/lifecycle/check", json={"source": "github; reboot"}).status_code == 422
    assert client.post("/system/lifecycle/check", json={"source": "github", "executable": "/bin/sh"}).status_code == 422
    assert client.post("/system/lifecycle/install").status_code == 404


def test_lifecycle_status_reports_existing_shutdown_and_fixed_service(monkeypatch, tmp_path):
    client, calls = client_for({"role": "admin"}, monkeypatch, tmp_path)
    response = client.get("/system/lifecycle")
    assert response.status_code == 200
    assert response.json()["maintenance"]["stage"] == "running"
    assert response.json()["installation_authority"] == "local_os_administrator"
    assert calls[-1] == ("service-status",)


def test_missing_cpp_tool_fails_explicitly(monkeypatch, tmp_path):
    monkeypatch.setenv("NEXORADB_UPDATER_PATH", str(tmp_path / "missing"))
    with pytest.raises(HTTPException) as error:
        asyncio.run(LifecycleBridge().run("service-status"))
    assert error.value.status_code == 503


def test_status_retains_version_and_guidance_when_host_tool_is_unavailable(monkeypatch, tmp_path):
    client, calls = client_for({"role": "admin"}, monkeypatch, tmp_path)
    async def unavailable(self, *arguments):
        raise HTTPException(503, "Host lifecycle tool unavailable")
    monkeypatch.setattr(LifecycleBridge, "run", unavailable)
    response = client.get("/system/lifecycle")
    assert response.status_code == 200
    result = response.json()
    assert result["current_version"] == __version__
    assert result["service"]["available"] is False
    assert result["errors"][0]["component"] == "service"
    assert "UPDATE_ID" in result["commands"]["install"]
