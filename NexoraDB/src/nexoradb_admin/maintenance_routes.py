"""Data-free host readiness, protected by a separate root-provisioned secret."""
import hmac
import hashlib
import json
import os
from pathlib import Path

from fastapi import HTTPException, Request
from nexoradb._version import __version__


def install_maintenance_routes(app):
    @app.get("/health/maintenance")
    def maintenance_health(request: Request):
        if not request.client or request.client.host not in {"127.0.0.1", "::1", "testclient"}:
            raise HTTPException(403, "Host maintenance is loopback only")
        configured = os.getenv("NEXORADB_MAINTENANCE_TOKEN_FILE")
        if not configured:
            raise HTTPException(503, "Host maintenance credential is not provisioned")
        path = Path(configured)
        if not path.is_absolute() or path.is_symlink():
            raise HTTPException(503, "Invalid host maintenance credential path")
        try:
            secret = path.read_text().strip()
        except OSError as error:
            raise HTTPException(503, "Host maintenance credential is unavailable") from error
        provided = request.headers.get("X-Nexora-Maintenance", "")
        if len(secret) < 32 or not hmac.compare_digest(provided.encode(), secret.encode()):
            raise HTTPException(403, "Host maintenance credential rejected")
        service = app.state.engine  # No lazy initialization caused by a health probe.
        gateway = getattr(service, "gateway", None)
        if gateway is None or not hasattr(gateway, "maintenance_status"):
            raise HTTPException(503, "Native maintenance inventory is unsupported")
        status = json.loads(gateway.maintenance_status())
        import nexoradb
        status.update(version=__version__, native_version=nexoradb.build_info()["project_version"],
                      lifecycle=app.state.lifecycle.report()["stage"])
        settings = getattr(app.state, "settings", None)
        if settings is not None:
            status["graph_identity"] = hashlib.sha256(str(settings.graph_dir.resolve()).encode()).hexdigest()
        # Migration framework state belongs to the updater; it independently checks its journal.
        return status
