"""Remote lifecycle evidence; installation authority stays on the database host."""
import json
from datetime import datetime, timezone

from textual.app import ComposeResult
from textual.containers import ScrollableContainer, Horizontal
from textual.widgets import Button, Checkbox, Select, Static

from .console_api import ConsoleApi
from .tasks import ScreenTasks


def timestamp(value):
    try:
        return datetime.fromtimestamp(value, timezone.utc).isoformat()
    except (TypeError, ValueError, OverflowError, OSError):
        return "Not recorded"


def status_text(status):
    view = status.get("release_lifecycle", {})
    service = status.get("service", {})
    lines = [
        "Server version: " + status.get("current_version", "Unknown"),
        "Service: " + service.get("state", "Unavailable" if not service.get("available") else "Unknown"),
        "Maintenance: " + view.get("maintenance_state", status.get("maintenance", {}).get("stage", "Unknown")),
        "Snapshot: " + timestamp(view.get("updated_at")),
    ]
    if service.get("error"):
        lines.append("Service diagnostic: " + service["error"])
    if view.get("last_error"):
        lines.append("Last update error: " + view["last_error"])
    for error in status.get("errors", []):
        if error.get("component") != "service":
            lines.append(error.get("message", "Status unavailable"))
    updates = view.get("updates", [])
    lines.append("\nUpdate requests" if updates else "\nNo published update requests.")
    for item in updates[-50:]:
        lines.append(f"{item.get('version', '?')} | {item.get('state', '?')} | {item.get('id', '?')}")
        if item.get("state") in {"recovery_required", "installing", "verifying_installation"}:
            lines.append("Recovery inspection required before a new installation.")
        if item.get("last_step"):
            lines.append("Step: " + item["last_step"])
        for field in ("scope", "artifact_digest", "requirements"):
            if field in item:
                lines.append(field + ": " + json.dumps(item[field], ensure_ascii=False))
        if item.get("total_bytes"):
            lines.append(f"Download: {item.get('downloaded_bytes', 0)}/{item['total_bytes']} bytes")
        if item.get("compatibility"):
            lines.append("Compatibility: " + json.dumps(item["compatibility"], ensure_ascii=False))
        if item.get("error"):
            lines.append("Error: " + item["error"])
        if item.get("release_notes"):
            lines.append("Release notes: " + item["release_notes"][:4000])
    lines.append("\nHistory (latest 100)")
    for event in reversed(view.get("history", [])[-100:]):
        lines.append(f"{timestamp(event.get('at'))} | {event.get('id', '?')} | {event.get('step', '?')}")
    lines.append("\nRun on the database host; review VERSION/UPDATE_ID and the exact approval preview:")
    lines.extend(status.get("commands", {}).values())
    return "\n".join(lines)


def release_text(result):
    lines = [f"{result.get('source', 'Unknown source')} | {'Cached' if result.get('cached') else 'Live'} | {timestamp(result.get('checked_at'))}"]
    if result.get("warning"):
        lines.append(result["warning"])
    if "update_available" in result:
        lines.append("A newer release is available." if result["update_available"] else "No newer release from this source.")
    releases = result.get("releases", [])
    if not releases:
        lines.append("No matching releases published by this source.")
    for release in releases[:20]:
        lines.append(release.get("version", "Unknown") + "\n" + release.get("notes", "")[:4000])
    lines.append("Registry availability does not authorize installation. A signed release and compatibility checks are required.")
    return "\n\n".join(lines)


class UpdatePanel(ScreenTasks, ScrollableContainer):
    DEFAULT_CSS = """
    UpdatePanel { padding: 1; }
    UpdatePanel Horizontal { height: auto; }
    UpdatePanel Select { width: 20; }
    UpdatePanel Button { margin: 0 1 1 0; }
    UpdatePanel Static { height: auto; margin-bottom: 1; }
    """
    def __init__(self, url, token):
        super().__init__()
        self.api = ConsoleApi(url, token)
        self._init_tasks()
        self._poll = None

    def compose(self) -> ComposeResult:
        yield Static("Software updates", classes="title")
        yield Static("Inspect this server and check independent release sources. Installation and recovery approval require local OS authority.")
        with Horizontal():
            yield Button("Refresh status", id="updates-refresh")
            yield Select([("PyPI", "pypi"), ("GitHub", "github")], value="pypi", allow_blank=False, id="updates-source")
            yield Button("Check releases", id="updates-check", variant="primary")
        yield Checkbox("Offline cache", id="updates-offline")
        yield Checkbox("Include prereleases", id="updates-prerelease")
        yield Static("", id="updates-error", markup=False)
        yield Static("Loading status...", id="updates-status", markup=False)
        yield Static("", id="updates-releases", markup=False)

    def on_mount(self):
        self.refresh_status()
        self._poll = self.set_interval(10, self.refresh_status)

    def refresh_status(self):
        if self.display and not self._tasks:
            self._launch("lifecycle", self._status)

    async def _status(self):
        result = await self.api.client.request("GET", "/system/lifecycle")
        if not self._closing and not self._leaving:
            self.query_one("#updates-status", Static).update(status_text(result))
            self.query_one("#updates-error", Static).update("")

    async def _check(self):
        body = dict(source=self.query_one("#updates-source", Select).value,
                    offline=self.query_one("#updates-offline", Checkbox).value,
                    prerelease=self.query_one("#updates-prerelease", Checkbox).value)
        result = await self.api.client.request("POST", "/system/lifecycle/check", body)
        if not self._closing and not self._leaving:
            self.query_one("#updates-releases", Static).update(release_text(result))
            self.query_one("#updates-error", Static).update("")

    def on_button_pressed(self, event: Button.Pressed):
        event.stop()
        if event.button.id == "updates-refresh":
            self.refresh_status()
        elif event.button.id == "updates-check":
            self._launch("lifecycle", self._check)

    def _busy_changed(self, name, busy):
        for button in self.query(Button):
            button.disabled = busy

    def _task_error(self, name, error):
        self.query_one("#updates-error", Static).update(str(error))

    async def on_unmount(self):
        if self._poll:
            self._poll.stop()
        await self._close_tasks()
        await self.api.close()
