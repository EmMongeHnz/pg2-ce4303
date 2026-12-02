"""Helpers to run the C fusion program (`astrea-fuse`) from the tests and read back its raw volume."""

import json
import os
import subprocess
from pathlib import Path

import numpy as np

from astrea_common.net_daemon import FindProgram
from astrea_common.tsdf import GridSpec, TsdfVolume
from astrea_common.view_package import WriteRawView

FUSION_DIRECTORY = Path(__file__).resolve().parents[2] / "fusion"


def FuseProgram() -> Path:
    return FindProgram("astrea-fuse", "ASTREA_FUSE", FUSION_DIRECTORY)


def RunFuse(views, grid: GridSpec, directory: Path, extraArguments: list[str] | None = None, truncationMm: float | None = None) -> tuple[TsdfVolume, dict]:
    viewPaths = [str(WriteRawView(directory / f"{view.index:04d}.avw", view)) for view in views]
    out = directory / "volume"
    out.mkdir()
    command = [str(FuseProgram()), "--out", str(out), "--origin", ",".join(repr(value) for value in grid.originMm), "--voxel-mm", repr(grid.voxelMm), "--shape", ",".join(str(v) for v in grid.shape)]
    if truncationMm is not None:
        command += ["--truncation-mm", repr(truncationMm)]
    result = subprocess.run(command + (extraArguments or []) + viewPaths, capture_output=True, text=True, env=os.environ)
    assert result.returncode == 0, result.stderr
    return ReadRawVolume(out)


def ReadRawVolume(directory: Path) -> tuple[TsdfVolume, dict]:
    description = json.loads((directory / "volume.json").read_text())
    grid = GridSpec(tuple(description["originMm"]), description["voxelMm"], tuple(description["shape"]))
    volume = TsdfVolume(grid, truncationMm=description["truncationMm"])
    volume.tsdf = np.fromfile(directory / "tsdf.f32", dtype="<f4").reshape(grid.shape)
    volume.weight = np.fromfile(directory / "weight.f32", dtype="<f4").reshape(grid.shape)
    volume.color = np.fromfile(directory / "color.f32", dtype="<f4").reshape(*grid.shape, 3)
    return volume, description
