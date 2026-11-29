"""Publishes a release's latest.json from the updater signatures uploaded to it.

Each build job used to merge its own platforms into latest.json while the others did the same, so
jobs overwrote each other's entries (1.0.1 lost every macOS entry this way). This runs once, after
all builds, and keeps the entries of platforms that were not rebuilt.

    python3 updater_json.py v1.0.1 [--dry-run]
"""

import json
import os
import subprocess
import sys
from datetime import datetime, timezone

REPO = os.environ.get("GITHUB_REPOSITORY", "Zfinix/another")


def gh(*args: str) -> str:
    return subprocess.run(["gh", *args, "--repo", REPO], check=True, capture_output=True, text=True).stdout


def asset_names(product: str, version: str) -> dict[str, str]:
    """The update file each updater platform key points at, named as tauri-action names them."""
    mac_arm = f"{product}_aarch64.app.tar.gz"
    mac_intel = f"{product}_x64.app.tar.gz"
    appimage = f"{product}_{version}_amd64.AppImage"
    msi = f"{product}_{version}_x64_en-US.msi"
    return {
        "darwin-aarch64": mac_arm,
        "darwin-aarch64-app": mac_arm,
        "darwin-x86_64": mac_intel,
        "darwin-x86_64-app": mac_intel,
        "linux-x86_64": appimage,
        "linux-x86_64-appimage": appimage,
        "linux-x86_64-deb": f"{product}_{version}_amd64.deb",
        "linux-x86_64-rpm": f"{product}-{version}-1.x86_64.rpm",
        "windows-x86_64": msi,
        "windows-x86_64-msi": msi,
        "windows-x86_64-nsis": f"{product}_{version}_x64-setup.exe",
    }


def main() -> None:
    tag = sys.argv[1]
    dry_run = "--dry-run" in sys.argv[2:]
    version = tag.removeprefix("v")
    with open("src-tauri/tauri.conf.json") as f:
        product = json.load(f)["productName"]

    release = json.loads(gh("release", "view", tag, "--json", "assets,body"))
    uploaded = {asset["name"] for asset in release["assets"]}

    existing: dict = {}
    if "latest.json" in uploaded:
        existing = json.loads(gh("release", "download", tag, "--pattern", "latest.json", "--output", "-"))
        if existing.get("version") != version:
            existing = {}

    platforms = dict(existing.get("platforms", {}))
    for platform, name in asset_names(product, version).items():
        if name in uploaded and f"{name}.sig" in uploaded:
            signature = gh("release", "download", tag, "--pattern", f"{name}.sig", "--output", "-").strip()
            platforms[platform] = {
                "signature": signature,
                "url": f"https://github.com/{REPO}/releases/download/{tag}/{name}",
            }
    if not platforms:
        sys.exit(f"No signed update files on {tag}")

    latest = {
        "version": version,
        "notes": existing.get("notes") or release["body"],
        "pub_date": existing.get("pub_date") or datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.000Z"),
        "platforms": dict(sorted(platforms.items())),
    }
    print(f"{tag}: {', '.join(latest['platforms'])}")
    if dry_run:
        print(json.dumps(latest, indent=2))
        return
    with open("latest.json", "w") as f:
        json.dump(latest, f, indent=2)
    gh("release", "upload", tag, "latest.json", "--clobber")


if __name__ == "__main__":
    main()
