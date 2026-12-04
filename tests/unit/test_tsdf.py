import numpy as np
import pytest

from sphere_scene import SMALL_GRID, AroundPoses, IntegrateAsGiven, SphereViews, WeightedMerge


@pytest.fixture(scope="module")
def fullVolume():
    return IntegrateAsGiven(SphereViews(AroundPoses()), SMALL_GRID)


def test_unobserved_voxels_keep_the_initial_value(fullVolume):
    unobserved = fullVolume.weight == 0
    assert unobserved.any()
    assert np.all(fullVolume.tsdf[unobserved] == 1.0)


def test_surface_voxels_carry_the_observed_colour(fullVolume):
    nearSurface = (fullVolume.weight > 0) & (np.abs(fullVolume.tsdf) < 0.5)
    assert nearSurface.sum() > 100
    assert np.all(fullVolume.color[nearSurface] == (200, 100, 50))


def test_merging_partial_volumes_equals_integrating_all_views(fullVolume):
    views = SphereViews(AroundPoses())
    merged = WeightedMerge(IntegrateAsGiven(views[::2], SMALL_GRID), IntegrateAsGiven(views[1::2], SMALL_GRID))
    assert np.array_equal(merged.weight, fullVolume.weight)
    assert np.abs(merged.tsdf - fullVolume.tsdf).max() < 1e-5
    assert np.abs(merged.color.astype(int) - fullVolume.color.astype(int)).max() <= 1
