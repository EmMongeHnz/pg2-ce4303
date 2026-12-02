"""Fusion of views into one TSDF volume, done by the C programs of `fusion/` (`astrea-fuse`).

The depth clean-up, the per-pixel weights and the integration are implemented once, in C, and shared by the single
node pipeline, the workers and the coordinator, so every path fuses a view the same way. This module writes the views
in the raw format those programs read (`WriteRawView`), runs them and reads back the raw volume they produce.
"""

from __future__ import annotations

import json
import subprocess
import tempfile
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Iterable

import numpy as np

from astrea_common.net_daemon import REPO_ROOT, FindProgram
from astrea_common.tsdf import GridSpec, TsdfVolume
from astrea_common.view_package import ViewPackage, WriteRawView
from astrea_common.view_preprocess import PreprocessParams

DEFAULT_TRUNCATION_MM = 5.2
FUSION_DIRECTORY = REPO_ROOT / "fusion"
FUSE_ENVIRONMENT_VARIABLE = "ASTREA_FUSE"


@dataclass(frozen=True)
class FusionSettings:
    truncationMm: float = DEFAULT_TRUNCATION_MM
    weights: bool = True
    bilinear: bool = True
    preprocess: bool = True


class FusionError(RuntimeError):
    pass


def FuseProgram() -> Path:
    return FindProgram("astrea-fuse", FUSE_ENVIRONMENT_VARIABLE, FUSION_DIRECTORY)


def GridArguments(grid: GridSpec) -> list[str]:
    origin = ",".join(repr(float(value)) for value in grid.originMm)
    shape = ",".join(str(int(value)) for value in grid.shape)
    return ["--origin", origin, "--voxel-mm", repr(float(grid.voxelMm)), "--shape", shape]


def ParameterArguments(params: PreprocessParams, settings: FusionSettings) -> list[str]:
    """Every parameter is passed explicitly, so the defaults of the C programs never matter."""
    values = asdict(params)
    flags = {
        "minDepthMm": "--min-depth-mm",
        "maxDepthMm": "--max-depth-mm",
        "plateMarginMm": "--plate-margin-mm",
        "maxHeightMm": "--max-height-mm",
        "cylinderRadiusMm": "--cylinder-radius-mm",
        "supportDepthMm": "--support-depth-mm",
        "minSupportPixels": "--min-support-pixels",
        "minComponentPixels": "--min-component-pixels",
        "minIncidenceCosine": "--min-incidence-cosine",
        "referenceDepthMm": "--reference-depth-mm",
    }
    arguments = ["--truncation-mm", repr(float(settings.truncationMm))]
    for name, flag in flags.items():
        arguments += [flag, repr(values[name])]
    if not settings.weights:
        arguments.append("--no-weights")
    if not settings.bilinear:
        arguments.append("--no-bilinear")
    if not settings.preprocess:
        arguments.append("--no-preprocess")
    return arguments


def WriteRawViews(views: Iterable[ViewPackage], directory: Path) -> list[str]:
    """One file per view, named by position, so views that repeat an index (several sessions) stay distinct."""
    return [str(WriteRawView(Path(directory) / f"{position:05d}.avw", view)) for position, view in enumerate(views)]


def RunFuseProgram(arguments: list[str]) -> None:
    result = subprocess.run([str(FuseProgram()), *arguments], capture_output=True, text=True)
    if result.returncode != 0:
        raise FusionError(result.stderr.strip() or f"astrea-fuse exited with code {result.returncode}")


def ReadRawVolume(directory: Path) -> tuple[TsdfVolume, dict]:
    """The volume written by `astrea-fuse` or `astrea-dispatch` and the statistics next to it."""
    directory = Path(directory)
    description = json.loads((directory / "volume.json").read_text())
    grid = GridSpec(tuple(description["originMm"]), description["voxelMm"], tuple(description["shape"]))
    volume = TsdfVolume(grid, truncationMm=description["truncationMm"], allocate=False)
    volume.tsdf = np.fromfile(directory / "tsdf.f32", dtype="<f4").reshape(grid.shape)
    volume.weight = np.fromfile(directory / "weight.f32", dtype="<f4").reshape(grid.shape)
    volume.color = np.fromfile(directory / "color.f32", dtype="<f4").reshape(*grid.shape, 3)
    return volume, description


def FuseViews(views: Iterable[ViewPackage], params: PreprocessParams, grid: GridSpec, settings: FusionSettings = FusionSettings()) -> tuple[TsdfVolume, list[float]]:
    """Preprocesses and integrates every view into one volume; also returns the percentage of depth kept per view."""
    with tempfile.TemporaryDirectory(prefix="astrea-fuse-") as scratch:
        scratchDir = Path(scratch)
        paths = WriteRawViews(views, scratchDir)
        if not paths:
            raise FusionError("there are no views to fuse")
        out = scratchDir / "volume"
        out.mkdir()
        RunFuseProgram(["--out", str(out), *GridArguments(grid), *ParameterArguments(params, settings), *paths])
        volume, description = ReadRawVolume(out)
    return volume, list(description["keptPercent"])


def _ReadPerView(directory: Path, suffix: str, views: list[ViewPackage]) -> list[np.ndarray]:
    return [np.fromfile(directory / f"{position}.{suffix}.f32", dtype="<f4").reshape(view.depthM.shape) for position, view in enumerate(views)]


def CleanedDepthsMm(views: Iterable[ViewPackage], params: PreprocessParams) -> list[np.ndarray]:
    """Depth in millimetres after the clean-up of the workers, float32, with 0 where a pixel was removed."""
    return _Diagnostics(views, params, "depth")


def ViewWeights(views: Iterable[ViewPackage], params: PreprocessParams) -> list[np.ndarray]:
    """Per-pixel fusion weights of the cleaned views."""
    return _Diagnostics(views, params, "weights")


def _Diagnostics(views: Iterable[ViewPackage], params: PreprocessParams, suffix: str) -> list[np.ndarray]:
    viewList = list(views)
    if not viewList:
        return []
    with tempfile.TemporaryDirectory(prefix="astrea-clean-") as scratch:
        scratchDir = Path(scratch)
        paths = WriteRawViews(viewList, scratchDir)
        flag = "--clean-out" if suffix == "depth" else "--weights-out"
        RunFuseProgram([flag, scratch, *ParameterArguments(params, FusionSettings()), *paths])
        return _ReadPerView(scratchDir, suffix, viewList)
