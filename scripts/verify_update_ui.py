#!/usr/bin/env python3
"""Real browser smoke of update UI with explicitly isolated HTTP fixtures."""
import argparse
import json
from pathlib import Path
from urllib.parse import urlsplit
from playwright.sync_api import sync_playwright, expect


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--url", default="http://127.0.0.1:5179/admin/#/updates")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--browser", type=Path, help="Explicit existing Chromium executable")
    args = parser.parse_args()
    if urlsplit(args.url).hostname not in {"127.0.0.1", "localhost"}:
        parser.error("This fixture check only accepts a local development URL")
    args.output.mkdir(parents=True, exist_ok=True)
    user = dict(_id="fixture-admin", username="fixture.owner", role="admin", status="active",
                displayName="Fixture Owner", email=None, firstName=None, lastName=None,
                createdAt=1, updatedAt=1, lastLoginAt=None)
    calls = []
    def respond(route):
        path = urlsplit(route.request.url).path
        headers = {"access-control-allow-origin": "http://127.0.0.1:5179", "access-control-allow-headers": "authorization,content-type", "access-control-allow-methods": "GET,POST,OPTIONS"}
        if route.request.method == "OPTIONS":
            route.fulfill(status=204, headers=headers); return
        calls.append((route.request.method, path))
        payload = {}
        if path == "/auth/setup-state": payload = dict(needsSetup=False)
        elif path == "/auth/login": payload = dict(accessToken="ui-fixture-token", tokenType="bearer", expiresIn=600, user=user)
        elif path == "/auth/me": payload = user
        elif path == "/system/lifecycle":
            payload = dict(current_version="0.5.3", installation_authority="local_os_administrator",
                maintenance=dict(stage="running"), service=dict(available=True, state="running"), errors=[],
                commands=dict(doctor="sudo nexoradb update doctor --json", download="nexoradb update download --version VERSION", install="sudo nexoradb update install --id UPDATE_ID", recover="sudo nexoradb update recover --inspect --json"),
                release_lifecycle=dict(updated_at=1794052800, maintenance_state="idle", updates=[
                    dict(id="fixture-request-"+"a"*32, version="0.5.4", state="awaiting_approval", last_step="native_verified", scope="/opt/nexoradb",
                    requirements=dict(restart=True, backup=True, migration_count=0), downloaded_bytes=1048576, total_bytes=1048576,
                    compatibility=dict(status="compatible", reasons=["Persisted formats match the signed release."]), release_notes="Fixture release notes; no production release is implied.")],
                    history=[dict(id="fixture-request", step="staged", at=1794052800)]))
        elif path == "/system/lifecycle/check":
            body = route.request.post_data_json
            payload = dict(source=body["source"], checked_at=1794052800, cached=body["offline"], update_available=True,
                releases=[dict(version="0.5.4", notes="Fixture release notes", trusted_for_installation=False, newer_than_installed=True)])
        route.fulfill(status=200, content_type="application/json", headers=headers, body=json.dumps(payload))
    with sync_playwright() as playwright:
        browser = playwright.chromium.launch(headless=True, executable_path=str(args.browser.resolve(strict=True)) if args.browser else None)
        page = browser.new_page(viewport=dict(width=1440, height=1000))
        errors = []
        page.on("pageerror", lambda error: errors.append(str(error)))
        page.on("console", lambda message: print("Browser:", message.text) if message.type == "error" else None)
        page.route("http://localhost:8000/**", respond)
        page.goto(args.url)
        page.get_by_label("Username", exact=True).fill("fixture.owner")
        page.get_by_label("Password", exact=True).fill("fixture-only-password")
        page.get_by_role("button", name="Sign in", exact=True).click()
        expect(page.get_by_role("heading", name="Software updates", exact=True)).to_be_visible()
        expect(page.get_by_text("awaiting approval", exact=False)).to_be_visible()
        page.get_by_role("button", name="Check releases", exact=True).click()
        expect(page.get_by_text("A newer release is available from this source.")).to_be_visible()
        page.screenshot(path=str(args.output / "updates-desktop.png"), full_page=True)
        page.set_viewport_size(dict(width=390, height=844))
        expect(page.get_by_role("heading", name="Software updates", exact=True)).to_be_visible()
        assert page.evaluate("document.documentElement.scrollWidth <= innerWidth"), "Mobile horizontal overflow"
        page.screenshot(path=str(args.output / "updates-mobile.png"), full_page=True)
        assert not errors, errors
        assert not any(path.endswith(("/install", "/apply", "/recover")) for _, path in calls)
        browser.close()
    print("Browser login/deep-link, status, release check, mobile layout and host-only approval passed (HTTP fixtures).")


if __name__ == "__main__": main()
