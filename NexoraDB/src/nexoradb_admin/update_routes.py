"""Thin bridge to the C++ management executable; no privileged HTTP actions."""
from __future__ import annotations

import asyncio
import json
import os
from contextlib import suppress
from pathlib import Path
from typing import Literal

from fastapi import APIRouter, Depends, HTTPException
from pydantic import BaseModel, ConfigDict

from nexoradb._version import __version__


class CheckReleaseRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")
    source: Literal["github", "pypi"]
    offline: bool = False
    prerelease: bool = False


class LifecycleBridge:
    def __init__(self):
        # Operator configuration only. No executable/path comes from HTTP input.
        self.executable = Path(os.getenv("NEXORADB_UPDATER_PATH", "/usr/local/bin/nexora-updater"))
        self.view = Path(os.getenv("NEXORADB_UPDATE_STATUS_PATH", "/var/lib/nexoradb-updates/status.json"))
        cache = os.getenv("NEXORADB_RELEASE_CACHE_DIR")
        self.cache = Path(cache) if cache else None
        self.slots = asyncio.Semaphore(1)

    async def run(self, *arguments: str):
        if not self.executable.is_absolute() or not self.executable.is_file():
            raise HTTPException(503, "C++ lifecycle tools are not installed on this host")
        # Bound concurrent registry operations separately from database workers.
        try:
            await asyncio.wait_for(self.slots.acquire(), timeout=0.1)
        except TimeoutError as exc:
            raise HTTPException(429, "A lifecycle operation is already running") from exc
        process = None
        try:
            process = await asyncio.create_subprocess_exec(
                str(self.executable), *arguments,
                stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
                limit=64 * 1024,
            )
            async def collect(stream):
                output = bytearray()
                while chunk := await stream.read(64 * 1024):
                    output.extend(chunk)
                    if len(output) > 16 * 1024 * 1024:
                        raise HTTPException(502, "Lifecycle output exceeded its limit")
                return bytes(output)
            async def finish():
                stdout, stderr = await asyncio.gather(collect(process.stdout), collect(process.stderr))
                await process.wait()
                return stdout, stderr
            stdout, stderr = await asyncio.wait_for(finish(), timeout=180)
            if process.returncode:
                raise HTTPException(502, "Lifecycle command failed; inspect host logs")
            return json.loads(stdout)
        except (TimeoutError, OSError, json.JSONDecodeError) as exc:
            raise HTTPException(503, "Lifecycle tools are unavailable or returned invalid output") from exc
        finally:
            if process is not None and process.returncode is None:
                # This is only our read-only discovery child, never the DB/updater installer.
                with suppress(ProcessLookupError):
                    process.kill()
                await process.wait()
            self.slots.release()


def install_update_routes(app, require_session):
    router = APIRouter(prefix="/system/lifecycle", tags=["Software lifecycle"])
    bridge = LifecycleBridge()

    def administrator(claims=Depends(require_session)):
        if claims.get("role") != "admin" or claims.get("service"):
            raise HTTPException(403, "Software lifecycle requires an interactive administrator session")
        return claims

    @router.get("")
    async def status(_=Depends(administrator)):
        result = {
            "current_version": __version__,
            "installation_authority": "local_os_administrator",
            "maintenance": app.state.lifecycle.report(),
            "updates": [],
            "errors": [],
            "commands": {
                "doctor": "sudo nexoradb update doctor --json",
                "download": "nexoradb update download --version VERSION",
                "install": "sudo nexoradb update install --id UPDATE_ID",
                "recover": "sudo nexoradb update recover --inspect --json",
            },
        }
        if bridge.view.is_file():
            try:
                result["release_lifecycle"] = await bridge.run("status", "--view", str(bridge.view))
            except HTTPException as error:
                result["errors"].append({"component": "updater_status", "message": error.detail})
        try:
            result["service"] = await bridge.run("service-status")
        except HTTPException as error:
            result["service"] = {"available": False, "error": error.detail}
            result["errors"].append({"component": "service", "message": error.detail})
        return result

    @router.post("/check")
    async def check(payload: CheckReleaseRequest, _=Depends(administrator)):
        if bridge.cache is None or not bridge.cache.is_absolute() or not bridge.cache.is_dir():
            raise HTTPException(503, "Configure an existing NEXORADB_RELEASE_CACHE_DIR for release discovery")
        return await bridge.run(
            "discover", "--source", payload.source, "--cache-dir", str(bridge.cache),
            "--offline", str(payload.offline).lower(), "--prerelease", str(payload.prerelease).lower(),
            "--current-version", __version__,
        )

    app.include_router(router)
