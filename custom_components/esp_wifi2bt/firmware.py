"""Firmware images for the update entity: where they come from, and handing one to the unit.

Two sources, the newest version wins (on a tie the GitHub release, which has release notes):
- the latest GitHub release of FIRMWARE_REPO, with an asset ``esp_wifi2bt-<version>.bin`` and its checksum
  ``esp_wifi2bt-<version>.bin.sha256``;
- files ``esp_wifi2bt-<version>.bin`` in the folder ``<config>/esp_wifi2bt/`` (own builds; a ``.sha256`` next to it is
  checked when present).

The unit cannot use TLS next to Bluetooth, so Home Assistant downloads and checks the image itself and offers it on a
plain HTTP port (option "Firmware updates", default 8098, 0 = any free port) with a one-time address. The server stops when the update is over.
"""
from __future__ import annotations

from dataclasses import dataclass
import hashlib
import logging
from pathlib import Path
import re
import secrets
import socket
from typing import Any

from aiohttp import ClientError, ClientTimeout, web
from awesomeversion import AwesomeVersion, AwesomeVersionException

from homeassistant.core import HomeAssistant
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers.aiohttp_client import async_get_clientsession

from .const import FIRMWARE_ASSET_PREFIX, FIRMWARE_FOLDER, FIRMWARE_REPO

_LOGGER = logging.getLogger(__name__)

MAX_IMAGE = 4 * 1024 * 1024
ESP_IMAGE_MAGIC = 0xE9
_NAME_RE = re.compile(rf"^{re.escape(FIRMWARE_ASSET_PREFIX)}-v?(?P<version>[0-9][0-9A-Za-z.+-]*)\.bin$")


@dataclass
class FirmwareRelease:
    """One firmware image that can be installed."""

    version: str
    origin: str                          # "github" or "local"
    url: str | None = None               # GitHub: download address of the .bin
    sha256: str | None = None            # expected checksum (hex), if known beforehand
    path: Path | None = None             # local: the file
    release_url: str | None = None
    notes: str | None = None


def version_key(version: str) -> AwesomeVersion | None:
    try:
        parsed = AwesomeVersion(version.lstrip("vV"))
        parsed > AwesomeVersion("0")     # raises for strings it cannot compare  # noqa: B015
        return parsed
    except AwesomeVersionException:
        return None


def newest(releases: list[FirmwareRelease]) -> FirmwareRelease | None:
    """The newest release; a GitHub release wins a tie with a local file."""
    best: FirmwareRelease | None = None
    for rel in releases:
        key = version_key(rel.version)
        if key is None:
            continue
        if best is None:
            best = rel
            continue
        best_key = version_key(best.version)
        if key > best_key or (key == best_key and rel.origin == "github" and best.origin != "github"):
            best = rel
    return best


def parse_file_name(name: str) -> str | None:
    """'esp_wifi2bt-0.5.1.bin' -> '0.5.1'."""
    match = _NAME_RE.match(name)
    return match.group("version") if match else None


def scan_local_folder(folder: Path) -> list[FirmwareRelease]:
    """Firmware files placed in the folder (runs in the executor)."""
    if not folder.is_dir():
        return []
    found = []
    for path in sorted(folder.iterdir()):
        version = parse_file_name(path.name)
        if version is None or not path.is_file():
            continue
        sha = None
        sha_path = path.with_name(path.name + ".sha256")
        if sha_path.is_file():
            text = sha_path.read_text(encoding="utf-8").strip()
            sha = text.split()[0].lower() if text else None
        found.append(FirmwareRelease(version=version, origin="local", path=path, sha256=sha,
                                     notes=f"Own build from {path}."))
    return found


async def async_fetch_github_release(hass: HomeAssistant, repo: str = FIRMWARE_REPO) -> FirmwareRelease | None:
    """The latest (non pre-)release of the repository with a firmware asset, or None."""
    if not repo or "OWNER" in repo:
        return None                                      # repository not filled in yet
    session = async_get_clientsession(hass)
    try:
        async with session.get(
            f"https://api.github.com/repos/{repo}/releases/latest",
            headers={"Accept": "application/vnd.github+json"},
            timeout=ClientTimeout(total=20),
        ) as resp:
            if resp.status != 200:
                _LOGGER.debug("GitHub release check: HTTP %s", resp.status)
                return None
            data: dict[str, Any] = await resp.json()
        assets = {a.get("name"): a.get("browser_download_url") for a in data.get("assets", [])}
        bin_name = next((n for n in assets if n and parse_file_name(n)), None)
        if bin_name is None:
            return None
        sha = None
        sha_url = assets.get(bin_name + ".sha256")
        if sha_url:
            async with session.get(sha_url, timeout=ClientTimeout(total=20)) as resp:
                if resp.status == 200:
                    text = (await resp.text()).strip()
                    sha = text.split()[0].lower() if text else None
        return FirmwareRelease(
            version=str(data.get("tag_name") or parse_file_name(bin_name)).lstrip("vV"),
            origin="github",
            url=assets[bin_name],
            sha256=sha,
            release_url=data.get("html_url"),
            notes=data.get("body") or None,
        )
    except (ClientError, TimeoutError, ValueError, OSError) as err:
        _LOGGER.debug("GitHub release check failed: %s", err)
        return None


async def async_load_image(hass: HomeAssistant, release: FirmwareRelease) -> tuple[bytes, str]:
    """Download or read the image and check it. Returns (data, sha256 hex)."""
    if release.origin == "local" and release.path is not None:
        data = await hass.async_add_executor_job(release.path.read_bytes)
    elif release.url:
        session = async_get_clientsession(hass)
        try:
            async with session.get(release.url, timeout=ClientTimeout(total=300)) as resp:
                if resp.status != 200:
                    raise HomeAssistantError(f"Downloading the firmware failed: HTTP {resp.status}")
                data = await resp.read()
        except (ClientError, TimeoutError) as err:
            raise HomeAssistantError(f"Downloading the firmware failed: {err}") from err
    else:
        raise HomeAssistantError("No firmware image to install")
    return data, check_image(data, release.sha256)


def check_image(data: bytes, expected_sha256: str | None) -> str:
    """Size, ESP32 image header and checksum. Returns the sha256 (hex)."""
    if not data or len(data) > MAX_IMAGE:
        raise HomeAssistantError(f"The firmware image has an impossible size ({len(data)} bytes)")
    if data[0] != ESP_IMAGE_MAGIC:
        raise HomeAssistantError("The file is not an ESP32 application image (use firmware.bin, not a merged image)")
    digest = hashlib.sha256(data).hexdigest()
    if expected_sha256 and digest != expected_sha256.lower():
        raise HomeAssistantError("The firmware image does not match its checksum")
    return digest


class ImageServer:
    """A plain HTTP server on a free port that serves one image at a one-time address."""

    def __init__(self, data: bytes, port: int = 0) -> None:
        self._data = data
        self._want_port = port                   # 0: any free port
        self._token = secrets.token_urlsafe(16)
        self._runner: web.AppRunner | None = None
        self.port: int | None = None
        self.requests = 0

    @property
    def path(self) -> str:
        return f"/ota/{self._token}.bin"

    async def _handle(self, request: web.Request) -> web.Response:
        self.requests += 1
        return web.Response(body=self._data, content_type="application/octet-stream")

    async def async_start(self) -> None:
        app = web.Application()
        app.router.add_get(self.path, self._handle)
        self._runner = web.AppRunner(app, access_log=None)
        await self._runner.setup()
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            sock.bind(("0.0.0.0", self._want_port))
        except OSError as err:
            sock.close()
            await self._runner.cleanup()
            self._runner = None
            raise HomeAssistantError(
                f"Port {self._want_port} on Home Assistant is in use; choose another one in the integration's "
                "options (Firmware updates)"
            ) from err
        self.port = sock.getsockname()[1]
        await web.SockSite(self._runner, sock).start()

    async def async_stop(self) -> None:
        if self._runner is not None:
            await self._runner.cleanup()
            self._runner = None

    def url(self, host: str) -> str:
        return f"http://{host}:{self.port}{self.path}"


def local_folder(hass: HomeAssistant) -> Path:
    return Path(hass.config.path(FIRMWARE_FOLDER))
