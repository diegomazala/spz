"""The decompressed content of files, which the compressor's settings must not change."""

import gzip
import struct
import zlib
from pathlib import Path

import numpy as np
import pytest

import spz

DATA = Path(__file__).parent / "data"
FIELDS = ("positions", "scales", "rotations", "alphas", "colors", "sh")
SH_VALUES = {0: 0, 1: 9, 2: 24, 3: 45}
HEADER_BYTES = 16


def _make_cloud(num_points, sh_degree, seed=0):
    rng = np.random.default_rng(seed)
    cloud = spz.GaussianCloud()
    cloud.sh_degree = sh_degree
    cloud.positions = rng.uniform(-4.0, 4.0, size=num_points * 3).astype(np.float32)
    cloud.scales = rng.uniform(-6.0, -2.0, size=num_points * 3).astype(np.float32)
    cloud.rotations = rng.uniform(-1.0, 1.0, size=num_points * 4).astype(np.float32)
    cloud.alphas = rng.uniform(-1.0, 1.0, size=num_points).astype(np.float32)
    cloud.colors = rng.uniform(0.0, 1.0, size=num_points * 3).astype(np.float32)
    cloud.sh = rng.normal(0.0, 0.1, size=num_points * SH_VALUES[sh_degree]).astype(np.float32)
    return cloud


def _save(cloud, version):
    options = spz.PackOptions()
    options.version = version
    return spz.save_spz_to_buffer(cloud, options)


def _assert_same(actual, expected):
    assert actual.num_points == expected.num_points
    assert actual.sh_degree == expected.sh_degree
    for field in FIELDS:
        np.testing.assert_array_equal(getattr(actual, field), getattr(expected, field), err_msg=field)


def _one_member(data):
    """The content of a file that is a single gzip member."""
    member = zlib.decompressobj(wbits=31)
    content = member.decompress(data)
    assert member.eof and not member.unused_data
    return content


@pytest.mark.parametrize("sh_degree", [0, 1, 2, 3])
@pytest.mark.parametrize("num_points", [1, 1000, 100_000])
def test_versions_3_and_4_hold_the_same_points(num_points, sh_degree):
    cloud = _make_cloud(num_points, sh_degree)
    legacy = _save(cloud, 3)
    content = _one_member(legacy)
    assert len(content) == HEADER_BYTES + num_points * (20 + SH_VALUES[sh_degree])
    assert struct.unpack_from("<IIIB", content) == (0x5053474E, 3, num_points, sh_degree)

    points = spz.load_spz_from_buffer(legacy)
    np.testing.assert_allclose(points.positions, cloud.positions, atol=1 / 4096)
    np.testing.assert_allclose(points.scales, cloud.scales, atol=1 / 32)
    _assert_same(spz.load_spz_from_buffer(_save(cloud, 4)), points)


@pytest.mark.parametrize("version", [3, 4])
def test_streams_of_one_value_round_trip(version):
    n = 100_000
    cloud = _make_cloud(n, 1)
    cloud.scales = np.full(n * 3, -4.0, np.float32)
    cloud.rotations = np.tile(np.array([0, 0, 0, 1], np.float32), n)
    cloud.alphas = np.zeros(n, np.float32)
    cloud.colors = np.zeros(n * 3, np.float32)
    cloud.sh = np.zeros(n * 9, np.float32)
    points = spz.load_spz_from_buffer(_save(cloud, version))
    np.testing.assert_allclose(points.positions, cloud.positions, atol=1 / 4096)
    for field in ("scales", "alphas", "colors", "sh"):
        np.testing.assert_allclose(getattr(points, field), getattr(cloud, field), atol=1 / 64, err_msg=field)


@pytest.mark.parametrize("version", [3, 4])
def test_files_written_with_one_setting_for_every_stream_still_match(version):
    """data/level_default_v*.spz: _make_cloud(200, 3, seed=5) as saved before streams had settings
    of their own."""
    old = (DATA / f"level_default_v{version}.spz").read_bytes()
    new = _save(_make_cloud(200, 3, seed=5), version)
    _assert_same(spz.load_spz_from_buffer(old), spz.load_spz_from_buffer(new))
    if version == 3:
        assert gzip.decompress(old) == gzip.decompress(new)


@pytest.mark.parametrize("sh_degree", [0, 3])
def test_chunked_file_holds_the_points_of_the_plain_one(sh_degree):
    if not hasattr(spz, "chunk_spz_as"):
        pytest.skip("built without extension support")
    counts = [700, 1, 299, 1000]
    plain = _save(_make_cloud(sum(counts), sh_degree), 4)
    chunked = spz.chunk_spz_as(plain, list(range(sum(counts))), counts)
    points, expected = spz.load_spz_from_buffer(chunked), spz.load_spz_from_buffer(plain)

    def rows(cloud):
        table = np.hstack([np.asarray(getattr(cloud, f)).reshape(sum(counts), -1) for f in FIELDS])
        return table[np.lexsort(table.T[::-1])]

    np.testing.assert_array_equal(rows(points), rows(expected))
