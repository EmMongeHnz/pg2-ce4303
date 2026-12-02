"""Runs the C host service (`astrea-host`) as a subprocess for the tests, the way the host machine starts it."""

import asyncio
import os
import signal
import subprocess
import threading
import time
from pathlib import Path

from astrea_common.config import ClusterConfig
from astrea_common.net_daemon import FindProgram

HOST_DIRECTORY = Path(__file__).resolve().parents[2] / "host" / "service"
STOP_TIMEOUT_S = 5.0
STARTED_LINE = "astrea-host listening on"


def HostProgram() -> Path:
    return FindProgram("astrea-host", "ASTREA_HOST", HOST_DIRECTORY)


def ListModelIds(modelsDir: Path) -> list[str]:
    result = subprocess.run([str(HostProgram()), "--models-dir", str(modelsDir), "--list-models"], capture_output=True, text=True, check=True)
    return result.stdout.split()


class HostProcess:
    """Collects the lines the service prints ("agent connected", "pushed model", "button ..."), which tests wait on."""

    def __init__(self, config: ClusterConfig, directory: Path, modelsDir: Path, socketPath: Path, models: str | None = None) -> None:
        configPath = directory / "host-config.toml"
        configPath.write_text(config.ToToml())
        command = [str(HostProgram()), "--config", str(configPath), "--models-dir", str(modelsDir), "--renderer-socket", str(socketPath)]
        if models is not None:
            command += ["--models", models]
        self.lines: list[str] = []
        self.process = subprocess.Popen(command, stdout=subprocess.PIPE, text=True, env=os.environ)
        self._reader = threading.Thread(target=self._Read, daemon=True)
        self._reader.start()

    def _Read(self) -> None:
        for line in self.process.stdout:
            self.lines.append(line.rstrip("\n"))

    def Count(self, prefix: str) -> int:
        return sum(1 for line in list(self.lines) if line.startswith(prefix))

    def HasLine(self, prefix: str) -> bool:
        return self.Count(prefix) > 0

    @property
    def isRunning(self) -> bool:
        return self.process.poll() is None

    def Stop(self) -> int | None:
        if self.isRunning:
            self.process.send_signal(signal.SIGTERM)
            try:
                self.process.wait(STOP_TIMEOUT_S)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self._reader.join(2.0)
        return self.process.returncode


STATE_WAIT_S = 8.0


async def ReadState(reader):
    from render_records import STATE_STRUCT, DecodeState

    return DecodeState(await asyncio.wait_for(reader.readexactly(STATE_STRUCT.size), timeout=STATE_WAIT_S))


async def ReadUntil(reader, predicate, attempts: int = 800):
    for _ in range(attempts):
        state = await ReadState(reader)
        if predicate(state):
            return state
    raise AssertionError("the expected state never arrived")


async def DrainStates(reader, quietS: float = 0.25) -> list:
    """Every state that arrives until nothing comes for `quietS` seconds (the host only sends when something changed)."""
    from render_records import STATE_STRUCT, DecodeState

    states = []
    while True:
        try:
            states.append(DecodeState(await asyncio.wait_for(reader.readexactly(STATE_STRUCT.size), timeout=quietS)))
        except asyncio.TimeoutError:
            return states


async def WaitForSocket(path: Path, timeout: float = STATE_WAIT_S):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if path.exists():
            try:
                return await asyncio.open_unix_connection(str(path))
            except OSError:
                pass
        await asyncio.sleep(0.02)
    raise AssertionError(f"{path} never accepted a connection")
