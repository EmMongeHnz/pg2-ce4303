"""Runs the C worker (`astrea-worker`) as a subprocess for the tests, the way a node starts it."""

import os
import signal
import subprocess
import tempfile
from pathlib import Path

from astrea_common.config import ClusterConfig
from astrea_common.net_daemon import FindProgram

WORKER_DIRECTORY = Path(__file__).resolve().parents[2] / "worker"
STOP_TIMEOUT_S = 5.0
MIB = 1024**2


def WorkerProgram() -> Path:
    return FindProgram("astrea-worker", "ASTREA_WORKER", WORKER_DIRECTORY)


class WorkerProcess:
    """`delayS` makes the worker wait before fusing a job (the test-only `--debug-delay-s`), long enough for a test to
    pull the plug in the middle of the job or to make the worker look stuck."""

    def __init__(self, config: ClusterConfig, name: str, maxGridBytes: int | None = None, delayS: float | None = None, preferChacha: bool = False) -> None:
        self.name = name
        self._directory = tempfile.TemporaryDirectory(prefix="astrea-worker-test-")
        configPath = Path(self._directory.name) / "config.toml"
        configPath.write_text(config.ToToml())
        command = [str(WorkerProgram()), "--config", str(configPath), "--name", name]
        if maxGridBytes is not None:
            command += ["--max-grid-mib", repr(maxGridBytes / MIB)]
        if delayS is not None:
            command += ["--debug-delay-s", repr(delayS)]
        if preferChacha:
            command.append("--prefer-chacha20")
        self.process = subprocess.Popen(command, stdout=subprocess.DEVNULL, env=os.environ)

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
        self._directory.cleanup()
        return self.process.returncode

    def Kill(self) -> None:
        if self.isRunning:
            self.process.kill()
            self.process.wait()
