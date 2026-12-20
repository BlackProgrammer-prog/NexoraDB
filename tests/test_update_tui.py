import asyncio
from textual.app import App
from textual.widgets import Button, Checkbox, Select, Static
from nexoradb.cli.update_panel import UpdatePanel


def test_updates_panel_uses_only_readonly_endpoints_and_displays_literal_evidence(monkeypatch):
    calls, closed = [], []
    class Api:
        def __init__(self, *_): self.client = self
        async def request(self, method, path, body=None):
            calls.append((method, path, body))
            if method == "GET":
                return dict(current_version="0.5.3", maintenance=dict(stage="running"),
                    service=dict(available=False, error="systemd unavailable"),
                    commands=dict(install="sudo nexoradb update install --id UPDATE_ID"),
                    release_lifecycle=dict(maintenance_state="recovery_required", updates=[
                        dict(id="attempt", version="0.5.4", state="recovery_required", error="[red]literal error[/red]")],
                        history=[dict(id="attempt", step="backup_verified", at=10)]))
            return dict(source="pypi:NexoraDataBase", cached=True, checked_at=20,
                releases=[dict(version="0.5.4", notes="[bold]literal notes[/bold]")])
        async def close(self): closed.append(True)
    monkeypatch.setattr("nexoradb.cli.update_panel.ConsoleApi", Api)
    class Console(App):
        def compose(self): yield UpdatePanel("http://127.0.0.1:8000", "admin-session")
    async def verify():
        async with Console().run_test(size=(100, 50)) as pilot:
            await pilot.pause(.1)
            panel = pilot.app.query_one(UpdatePanel)
            text = str(panel.query_one("#updates-status", Static).render())
            assert "Recovery inspection required" in text
            assert "[red]literal error[/red]" in text
            panel.query_one("#updates-offline", Checkbox).value = True
            panel.query_one("#updates-source", Select).value = "pypi"
            panel.query_one("#updates-check", Button).press()
            await pilot.pause(.1)
            assert calls[-1] == ("POST", "/system/lifecycle/check", dict(source="pypi", offline=True, prerelease=False))
            assert "[bold]literal notes[/bold]" in str(panel.query_one("#updates-releases", Static).render())
            assert all(path in {"/system/lifecycle", "/system/lifecycle/check"} for _, path, _ in calls)
        assert closed
    asyncio.run(verify())


def test_updates_panel_reports_failure_and_allows_retry(monkeypatch):
    class Api:
        def __init__(self, *_): self.client = self
        async def request(self, *_): raise RuntimeError("Access denied")
        async def close(self): pass
    monkeypatch.setattr("nexoradb.cli.update_panel.ConsoleApi", Api)
    class Console(App):
        def compose(self): yield UpdatePanel("http://localhost:8000", "session")
    async def verify():
        async with Console().run_test() as pilot:
            await pilot.pause(.1)
            panel = pilot.app.query_one(UpdatePanel)
            assert "Access denied" in str(panel.query_one("#updates-error", Static).render())
            assert not panel.query_one("#updates-refresh", Button).disabled
    asyncio.run(verify())
