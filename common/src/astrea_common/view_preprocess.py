"""Parameters of the per-view depth clean-up and helpers around its result.

The clean-up itself (depth range, crop to the scan cylinder, flying pixels, small components) and the per-pixel
fusion weights are implemented in C (`fusion/`); see `astrea_common.fusion` for how to run them on views. Every step
looks at one view only and uses no randomness, so a view gives the same cleaned depth on any node and the exact merge
of partial volumes still equals single-node fusion. The plate is removed with the plane given by the ArUco pose
(z = 0 in the plate frame) instead of fitting one per view.
"""

from __future__ import annotations

from dataclasses import dataclass

import numpy as np

from astrea_common.point_cloud import BackProject
from astrea_common.view_package import ViewPackage


@dataclass(frozen=True)
class PreprocessParams:
    minDepthMm: float = 200.0
    maxDepthMm: float = 500.0
    plateMarginMm: float = 4.0
    maxHeightMm: float = 230.0
    cylinderRadiusMm: float = 100.0
    supportDepthMm: float = 8.0
    minSupportPixels: int = 3
    minComponentPixels: int = 30
    minIncidenceCosine: float = 0.1
    referenceDepthMm: float = 300.0


def PlatePoints(view: ViewPackage, cleanedDepthMm: np.ndarray) -> np.ndarray:
    """Nx3 points (mm, plate frame) of the pixels that survived preprocessing."""
    pointsCamera, _ = BackProject(cleanedDepthMm, view.intrinsics)
    return (pointsCamera - view.translationMm) @ view.rotation
