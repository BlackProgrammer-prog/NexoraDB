import json
from pathlib import Path
from types import SimpleNamespace

import pytest

from nexoradb.commands import main
from nexoradb.commands import update
import nexoradb.maintenance


@pytest.fixture
def command(monkeypatch, tmp_path):
    binary = tmp_path / "updater"
    binary.write_text("fixture")
    monkeypatch.setenv("NEXORADB_UPDATER_PATH", str(binary))
    monkeypatch.setattr(nexoradb.maintenance, "inventory", lambda: dict(schema=1, version="0.5.3", provider="pip", owned_by_nexoradb=False))
    return binary


@pytest.mark.parametrize("name", ["check", "status", "download", "install", "history", "doctor"])
def test_existing_argparse_registers_update_commands(name, capsys):
    with pytest.raises(SystemExit) as stop:
        main(["update", name, "--help"])
    assert stop.value.code == 0
    assert "--json" in capsys.readouterr().out


def test_missing_binary_has_actionable_json(monkeypatch, tmp_path, capsys):
    monkeypatch.setenv("NEXORADB_UPDATER_PATH", str(tmp_path / "missing"))
    with pytest.raises(SystemExit) as stop:
        main(["update", "doctor", "--json"])
    assert stop.value.code == 20
    assert "C++ updater missing" in json.loads(capsys.readouterr().out)["error"]


def test_check_exit_code_json_and_fixed_argument_array(command, monkeypatch, capsys):
    calls = []
    def run(arguments, **kwargs):
        calls.append(arguments)
        return SimpleNamespace(returncode=11, stdout='{"update_available":true,"installable":false}', stderr="")
    monkeypatch.setattr(update.subprocess, "run", run)
    with pytest.raises(SystemExit) as stop:
        main(["update", "check", "--source", "pypi", "--prerelease", "--json"])
    assert stop.value.code == 11
    assert json.loads(capsys.readouterr().out)["update_available"] is True
    assert calls[0][:2] == [str(command), "update-check"]
    assert "--prerelease" in calls[0]
    assert "--source" in calls[0]


def preview_or_install(result_code=0):
    def run(arguments, **kwargs):
        if "--preview" in arguments:
            return SimpleNamespace(returncode=0, stdout='{"version":"0.5.4","scope":"/opt/nexoradb","approval_binding":"exact-digest"}', stderr="")
        assert arguments[-2:] == ["--approval-binding", "exact-digest"]
        return SimpleNamespace(returncode=result_code, stdout=json.dumps({"installed": result_code == 0}), stderr="")
    return run


def test_noninteractive_install_requires_confirmation(command, monkeypatch, capsys):
    monkeypatch.setattr(update.subprocess, "run", preview_or_install())
    monkeypatch.setattr(update.sys.stdin, "isatty", lambda: False)
    with pytest.raises(SystemExit) as stop:
        main(["update", "install", "--version", "0.5.4", "--json"])
    assert stop.value.code == 21
    assert "Explicit confirmation" in json.loads(capsys.readouterr().out)["error"]


@pytest.mark.parametrize("answer, expected", [("y", 0), ("n", 21)])
def test_interactive_install_is_bound_to_exact_preview(command, monkeypatch, capsys, answer, expected):
    monkeypatch.setattr(update.subprocess, "run", preview_or_install())
    monkeypatch.setattr(update.sys.stdin, "isatty", lambda: True)
    monkeypatch.setattr("builtins.input", lambda _: answer)
    with pytest.raises(SystemExit) as stop:
        main(["update", "install", "--version", "0.5.4"])
    assert stop.value.code == expected


def test_yes_cannot_bypass_os_authorization(command, monkeypatch, capsys):
    monkeypatch.setattr(update.subprocess, "run", preview_or_install(21))
    monkeypatch.setattr("builtins.input", lambda _: pytest.fail("--yes should skip only the prompt"))
    with pytest.raises(SystemExit) as stop:
        main(["update", "install", "--yes", "--json"])
    assert stop.value.code == 21


def test_unknown_source_and_recovery_action_are_rejected():
    for args in (["update", "check", "--source", "shell"], ["update", "recover"]):
        with pytest.raises(SystemExit) as stop:
            main(args)
        assert stop.value.code == 2


def test_failed_preview_does_not_prompt_or_submit(command, monkeypatch, capsys):
    calls = []
    def run(args, **kwargs):
        calls.append(args)
        return SimpleNamespace(returncode=24, stdout='{"error":"signature rejected"}', stderr="")
    monkeypatch.setattr(update.subprocess, "run", run)
    monkeypatch.setattr("builtins.input", lambda _: pytest.fail("Invalid metadata cannot be approved"))
    with pytest.raises(SystemExit) as stop:
        main(["update", "install", "--yes", "--json"])
    assert stop.value.code == 24
    assert len(calls) == 1
