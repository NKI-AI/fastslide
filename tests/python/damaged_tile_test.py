# Copyright 2026 Jonas Teuwen. All Rights Reserved.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Reads of damaged Aperio tiles fail, as in OpenSlide, instead of reading as background."""

import os
import shutil
import struct
from pathlib import Path

import numpy as np
import pytest

import fastslide

SAMPLE_SLIDE_CANDIDATES = [
    "tests/test_data/CMU-1-Small-Region.svs",
    "CMU-1-Small-Region.svs",
    str(Path(__file__).resolve().parents[1] / "test_data" / "CMU-1-Small-Region.svs"),
]
TILE_OFFSETS = 324
TILE_BYTE_COUNTS = 325
DAMAGED_TILE = 50


def _first_page_tiles(path: Path) -> tuple[int, int, list[int], list[int], int]:
    """Tile width, height, offsets and byte counts of page 0 of a little-endian classic TIFF, and
    the file offset of the byte-count array."""
    data = path.read_bytes()
    assert data[:4] == b"II*\0"
    (ifd,) = struct.unpack_from("<I", data, 4)
    (count,) = struct.unpack_from("<H", data, ifd)
    tags = {}
    for i in range(count):
        tag, kind, n, value = struct.unpack_from("<HHII", data, ifd + 2 + 12 * i)
        tags[tag] = (kind, n, value)
    width = tags[322][2]
    height = tags[323][2]
    offsets = list(struct.unpack_from(f"<{tags[TILE_OFFSETS][1]}I", data, tags[TILE_OFFSETS][2]))
    counts = list(struct.unpack_from(f"<{tags[TILE_BYTE_COUNTS][1]}I", data, tags[TILE_BYTE_COUNTS][2]))
    return width, height, offsets, counts, tags[TILE_BYTE_COUNTS][2]


@pytest.fixture
def slide_copy(tmp_path: Path) -> Path:
    source = next((c for c in SAMPLE_SLIDE_CANDIDATES if os.path.exists(c)), None)
    if source is None:
        pytest.skip("CMU-1-Small-Region.svs not available")
    copy = tmp_path / "slide.svs"
    shutil.copyfile(source, copy)
    return copy


def _tile_origin(path: Path, tile: int) -> tuple[int, int, int, int]:
    tile_w, tile_h, _, _, _ = _first_page_tiles(path)
    with fastslide.FastSlide.from_file_path(str(path)) as slide:
        level_width = slide.level_dimensions[0][0]
    across = -(-level_width // tile_w)
    return (tile % across) * tile_w, (tile // across) * tile_h, tile_w, tile_h


def _read(path: Path, x: int, y: int, w: int, h: int) -> np.ndarray:
    with fastslide.FastSlide.from_file_path(str(path)) as slide:
        return np.asarray(slide.read_region((x, y), 0, (w, h)).to_interleaved().numpy()).copy()


def _overwrite(path: Path, offset: int, data: bytes) -> None:
    with open(path, "r+b") as fh:
        fh.seek(offset)
        fh.write(data)


def test_zeroed_tile_fails_the_read(slide_copy: Path) -> None:
    # GIVEN a slide whose tile data is zeroed after the JPEG start marker
    _, _, offsets, counts, _ = _first_page_tiles(slide_copy)
    _overwrite(slide_copy, offsets[DAMAGED_TILE] + 2, b"\0" * (counts[DAMAGED_TILE] - 2))
    x, y, w, h = _tile_origin(slide_copy, DAMAGED_TILE)

    # WHEN the damaged tile is read
    # THEN the read fails instead of returning a blank tile
    with pytest.raises(RuntimeError, match="Failed to read region"):
        _read(slide_copy, x, y, w, h)


def test_corrupt_tile_data_fails_the_read(slide_copy: Path) -> None:
    # GIVEN a slide with random bytes in the middle of a tile's entropy-coded data
    _, _, offsets, counts, _ = _first_page_tiles(slide_copy)
    rng = np.random.default_rng(0)
    third = counts[DAMAGED_TILE] // 3
    _overwrite(slide_copy, offsets[DAMAGED_TILE] + third, rng.integers(0, 256, third, dtype=np.uint8).tobytes())
    x, y, w, h = _tile_origin(slide_copy, DAMAGED_TILE)

    # WHEN the damaged tile is read
    # THEN the read fails
    with pytest.raises(RuntimeError, match="Failed to read region"):
        _read(slide_copy, x, y, w, h)


def test_other_tiles_still_read(slide_copy: Path) -> None:
    # GIVEN a slide with one zeroed tile, and the pixels of another tile before the damage
    _, _, offsets, counts, _ = _first_page_tiles(slide_copy)
    x, y, w, h = _tile_origin(slide_copy, 0)
    expected = _read(slide_copy, x, y, w, h)
    _overwrite(slide_copy, offsets[DAMAGED_TILE] + 2, b"\0" * (counts[DAMAGED_TILE] - 2))

    # WHEN an undamaged tile is read
    # THEN its pixels are unchanged
    np.testing.assert_array_equal(_read(slide_copy, x, y, w, h), expected)


def test_tile_not_stored_reads_as_background(slide_copy: Path) -> None:
    # GIVEN a slide in which one tile is not stored (byte count 0), as OpenSlide reads as transparent
    _, _, _, _, counts_offset = _first_page_tiles(slide_copy)
    _overwrite(slide_copy, counts_offset + 4 * DAMAGED_TILE, struct.pack("<I", 0))
    x, y, w, h = _tile_origin(slide_copy, DAMAGED_TILE)

    # WHEN that tile is read
    region = _read(slide_copy, x, y, w, h)

    # THEN it reads as white background
    assert (region[..., :3] == 255).all()
