"""The C fusion core (`astrea-fuse`): reference numbers and command line.

The reference numbers were recorded from the NumPy implementation this core was ported from; the C core reproduced
that implementation bit for bit (weights, tsdf, colour and kept percentages) on clean and noisy scenes, with and without
bilinear sampling and weights. They are compared with a small tolerance because a different libm may differ in the last
bit of a threshold decision.
"""

import subprocess

import numpy as np
import pytest

from astrea_common.fusion import FuseProgram, FuseViews, GridArguments, ParameterArguments, FusionSettings, WriteRawViews
from astrea_common.view_preprocess import PreprocessParams
from sphere_scene import SMALL_GRID, Views

REFERENCE_OBSERVED_VOXELS = 88904
REFERENCE_WEIGHT_SUM = 230224.45260190964
REFERENCE_TSDF_SUM = 82976.20647586281
REFERENCE_COLOR_SUM = 29126069.07133075
REFERENCE_KEPT_SUM = 125.6875


def test_the_scan_of_the_sphere_reproduces_the_numpy_reference():
    volume, kept = FuseViews(Views(), PreprocessParams(), SMALL_GRID)
    observed = volume.weight > 0
    assert int(observed.sum()) == REFERENCE_OBSERVED_VOXELS
    assert float(volume.weight.astype(np.float64).sum()) == pytest.approx(REFERENCE_WEIGHT_SUM, rel=1e-9)
    assert float(volume.tsdf[observed].astype(np.float64).sum()) == pytest.approx(REFERENCE_TSDF_SUM, rel=1e-9)
    assert float(volume.color.astype(np.float64).sum()) == pytest.approx(REFERENCE_COLOR_SUM, rel=1e-9)
    assert sum(kept) == pytest.approx(REFERENCE_KEPT_SUM, rel=1e-9)


def test_the_volume_and_the_statistics_follow_the_order_of_the_views(tmp_path):
    views = Views()[:4]
    paths = WriteRawViews(views, tmp_path)
    out = tmp_path / "volume"
    out.mkdir()
    subprocess.run([str(FuseProgram()), "--out", str(out), *GridArguments(SMALL_GRID), *ParameterArguments(PreprocessParams(), FusionSettings()), *paths], check=True)
    import json

    description = json.loads((out / "volume.json").read_text())
    assert description["viewIndices"] == [view.index for view in views]
    assert description["shape"] == list(SMALL_GRID.shape)
    assert (out / "tsdf.f32").stat().st_size == SMALL_GRID.voxelCount * 4
    assert (out / "color.f32").stat().st_size == SMALL_GRID.voxelCount * 12


def test_a_missing_option_is_a_usage_error():
    result = subprocess.run([str(FuseProgram()), "--out", "/nonexistent"], capture_output=True, text=True)
    assert result.returncode == 2 and "usage" in result.stderr


def test_a_damaged_view_file_is_reported_and_no_volume_is_written(tmp_path):
    (tmp_path / "bad.avw").write_bytes(b"AVW1 not really")
    out = tmp_path / "volume"
    out.mkdir()
    result = subprocess.run([str(FuseProgram()), "--out", str(out), *GridArguments(SMALL_GRID), str(tmp_path / "bad.avw")], capture_output=True, text=True)
    assert result.returncode == 1 and "not a valid view file" in result.stderr
    assert not (out / "volume.json").exists()
