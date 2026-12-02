"""The C fusion core must reproduce the NumPy reference it was ported from, view by view."""

import numpy as np
import pytest

from astrea_common.fusion import FuseViews
from astrea_common.view_preprocess import PreprocessParams
from fusion_native import RunFuse
from sphere_scene import SMALL_GRID
from test_distributed_equivalence import Views


@pytest.fixture(scope="module")
def reference():
    views = Views()
    volume, kept = FuseViews(views, PreprocessParams(), SMALL_GRID)
    return views, volume, kept


def test_c_fusion_matches_the_numpy_reference(reference, tmp_path):
    views, expected, expectedKept = reference
    volume, description = RunFuse(views, SMALL_GRID, tmp_path)
    assert np.allclose(volume.weight, expected.weight, rtol=1e-5, atol=1e-6)
    assert np.abs(volume.tsdf - expected.tsdf).max() < 1e-4
    assert np.abs(volume.color - expected.color).max() < 1e-2
    assert description["viewIndices"] == [view.index for view in views]
    assert np.allclose(description["keptPercent"], expectedKept, atol=1e-9)
