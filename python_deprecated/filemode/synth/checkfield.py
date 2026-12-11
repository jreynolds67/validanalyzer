"""Exact 10-bit 4:2:2 encoding of the SDI check-field background.

The synthetic clock is rendered as full-range luma (tests/support); this
writes the background's RP 178/198 code values exactly, which 8-bit luma
cannot represent.
"""

from __future__ import annotations

import numpy as np

from tests.support.valid_signal import (
    CHECKFIELD_EQ, CHECKFIELD_PLL, SynthConfig, full8_to_y10,
)


def clock_mask(cfg: SynthConfig) -> np.ndarray:
    """Pixels the clock artwork draws over (everything else is background)."""
    h, w = cfg.height, cfg.width
    cx, cy = (w - 1) / 2.0, (h - 1) / 2.0
    yy, xx = np.mgrid[0:h, 0:w]
    dist = np.hypot(xx - cx, yy - cy)
    return dist <= 1.06 * cfg.ring_radius_fraction * h


def checkfield_planes(
    cfg: SynthConfig, luma_full8: np.ndarray, clock: np.ndarray
) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """One frame as exact 10-bit 4:2:2 planes (Y, Cb, Cr), uint16.

    Background pixels get the check-field codes exactly; clock pixels are
    converted from the rendered luma, with neutral chroma. Chroma is
    co-sited with even luma samples, so a chroma sample is background only
    if both luma samples it covers are.
    """
    y = np.rint(full8_to_y10(luma_full8)).astype(np.uint16)
    half = cfg.height // 2
    bg = ~clock
    y[:half][bg[:half]] = CHECKFIELD_EQ["y"]
    y[half:][bg[half:]] = CHECKFIELD_PLL["y"]

    c = np.full((cfg.height, cfg.width // 2), 0x200, dtype=np.uint16)
    bg_c = bg[:, 0::2] & bg[:, 1::2]
    c[:half][bg_c[:half]] = CHECKFIELD_EQ["c"]
    c[half:][bg_c[half:]] = CHECKFIELD_PLL["c"]
    return y, c, c.copy()
