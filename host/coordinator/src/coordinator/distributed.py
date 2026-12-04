"""Python side of the distributed fusion: runs the C coordinator `astrea-dispatch` and reads back what it produced.

`astrea-dispatch` (see `host/dispatcher/`) is the hub: it waits for the workers, hands them the views in round robin
over the TLS 1.3 links, merges the blocks they return with the exact weighted average and writes the volume. The grid,
the poses and the parameters are fixed here, so every worker integrates into the same voxel grid.

A worker that disconnects, refuses the job, answers with bad statistics or does not finish in time is dropped for the
rest of the run and its views go to the workers that are left in a new round; the result is the same as if nothing had
failed.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import threading
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

from astrea_common.config import ClusterConfig
from astrea_common.fusion import FusionSettings, GridArguments, ParameterArguments, ReadRawVolume, WriteRawViews
from astrea_common.net_daemon import REPO_ROOT, FindProgram
from astrea_common.tsdf import GridSpec, TsdfVolume
from astrea_common.view_package import ViewPackage
from astrea_common.view_preprocess import PreprocessParams

DEFAULT_JOB_TIMEOUT_S = 900.0
DEFAULT_WAIT_S = 120.0
DISPATCH_DIRECTORY = REPO_ROOT / "host" / "dispatcher"
DISPATCH_ENVIRONMENT_VARIABLE = "ASTREA_DISPATCH"
STATISTICS_NAME = "dispatch.json"
INTERRUPTED_EXIT_CODE = 130
FUSING_LINE_PREFIX = "fusing on "
ERROR_PREFIX = "astrea-dispatch: "


class DistributedError(RuntimeError):
    pass


@dataclass(frozen=True)
class WorkerStats:
    node: str
    views: int
    fusionSeconds: float
    roundTripSeconds: float
    blocks: int
    sentBytes: int
    receivedBytes: int
    positions: tuple[int, ...] = ()


@dataclass
class DistributedResult:
    volume: TsdfVolume
    keptPercent: list[float]
    workers: list[WorkerStats]
    wallSeconds: float
    mergeSeconds: float
    failures: list[str] = field(default_factory=list)


def DispatchProgram() -> Path:
    return FindProgram("astrea-dispatch", DISPATCH_ENVIRONMENT_VARIABLE, DISPATCH_DIRECTORY)


class DispatchRun:
    """One run of `astrea-dispatch`. It starts at once; `Result()` waits for it and reads the volume.

    `onLine` receives each line the program prints (hub listening, workers found); `fusing` is set when the workers
    were found and the fusion started, which is when a test can pull the plug on one of them.
    """

    def __init__(
        self,
        config: ClusterConfig,
        views: list[ViewPackage],
        grid: GridSpec,
        params: PreprocessParams,
        fusion: FusionSettings,
        minWorkers: int = 1,
        waitS: float = DEFAULT_WAIT_S,
        jobTimeoutS: float = DEFAULT_JOB_TIMEOUT_S,
        preferChacha: bool = False,
        verbose: bool = False,
        onLine: Callable[[str], None] | None = None,
    ) -> None:
        if not views:
            raise DistributedError("no views to fuse")
        self.fusing = threading.Event()
        self.lines: list[str] = []
        self._onLine = onLine
        self._scratch = tempfile.TemporaryDirectory(prefix="astrea-dispatch-")
        scratch = Path(self._scratch.name)
        (scratch / "config.toml").write_text(config.ToToml())
        self._out = scratch / "volume"
        self._out.mkdir()
        viewPaths = WriteRawViews(views, scratch)
        command = [
            str(DispatchProgram()),
            "--config", str(scratch / "config.toml"),
            "--out", str(self._out),
            "--min-workers", str(minWorkers),
            "--wait", repr(float(waitS)),
            "--job-timeout", repr(float(jobTimeoutS)),
            *GridArguments(grid),
            *ParameterArguments(params, fusion),
        ]
        if preferChacha:
            command.append("--prefer-chacha20")
        if verbose:
            command.append("--verbose")
        self.process = subprocess.Popen([*command, *viewPaths], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=os.environ)
        self._errors: list[str] = []
        self._readers = [threading.Thread(target=self._ReadOutput, daemon=True), threading.Thread(target=self._ReadErrors, daemon=True)]
        for reader in self._readers:
            reader.start()

    def _ReadOutput(self) -> None:
        for line in self.process.stdout:
            text = line.rstrip("\n")
            self.lines.append(text)
            if text.startswith(FUSING_LINE_PREFIX):
                self.fusing.set()
            if self._onLine is not None:
                self._onLine(text)

    def _ReadErrors(self) -> None:
        for line in self.process.stderr:
            self._errors.append(line.rstrip("\n"))
            print(line, end="", file=sys.stderr, flush=True)

    def Stop(self) -> None:
        if self.process.poll() is None:
            self.process.terminate()

    def Result(self) -> DistributedResult:
        try:
            code = self.process.wait()
            for reader in self._readers:
                reader.join()
            if code == INTERRUPTED_EXIT_CODE:
                raise KeyboardInterrupt
            if code != 0:
                message = next((line for line in reversed(self._errors) if line.strip()), f"astrea-dispatch exited with code {code}")
                raise DistributedError(message.removeprefix(ERROR_PREFIX))
            return self._ReadResult()
        finally:
            self.fusing.set()
            self._scratch.cleanup()

    def _ReadResult(self) -> DistributedResult:
        volume, _ = ReadRawVolume(self._out)
        statistics = json.loads((self._out / STATISTICS_NAME).read_text())
        workers = [
            WorkerStats(item["node"], item["views"], item["fusionSeconds"], item["roundTripSeconds"], item["blocks"], item["sentBytes"], item["receivedBytes"], tuple(item["positions"]))
            for item in statistics["workers"]
        ]
        return DistributedResult(volume, statistics["keptPercent"], workers, statistics["wallSeconds"], statistics["mergeSeconds"], statistics["failures"])


def FuseDistributed(config: ClusterConfig, views: list[ViewPackage], grid: GridSpec, params: PreprocessParams, fusion: FusionSettings, **options) -> DistributedResult:
    """Runs `astrea-dispatch` to completion; `options` are those of `DispatchRun`."""
    return DispatchRun(config, views, grid, params, fusion, **options).Result()
