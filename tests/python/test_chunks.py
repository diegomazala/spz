"""Tests for chunked SPZ 4 files and their SPZ_NIANTIC_chunk_index record."""

import struct

import numpy as np
import pytest

import spz

if not spz.has_extension_support():
    pytest.skip("built without extension support", allow_module_level=True)

HEADER = struct.Struct("<IIIBBBBI12x")
INDEX_HEAD = struct.Struct("<BBHIIIQ")
ZSTD_MAGIC = 0xFD2FB528
CHUNK_INDEX_TYPE = 0x4E530003
SAFE_ORBIT_CAMERA_TYPE = 0xADBE0002
FLAG_HAS_EXTENSIONS = 0x2
FIELDS = ("positions", "scales", "rotations", "alphas", "colors", "sh")
FRACTIONAL_BITS = 12


def _make_cloud(num_points, sh_degree=1, seed=0):
    rng = np.random.default_rng(seed)
    cloud = spz.GaussianCloud()
    cloud.sh_degree = sh_degree
    cloud.positions = rng.uniform(-4.0, 4.0, size=num_points * 3).astype(np.float32)
    cloud.scales = rng.uniform(-2.0, 2.0, size=num_points * 3).astype(np.float32)
    cloud.rotations = rng.uniform(-1.0, 1.0, size=num_points * 4).astype(np.float32)
    cloud.alphas = rng.uniform(-1.0, 1.0, size=num_points).astype(np.float32)
    cloud.colors = rng.uniform(0.0, 1.0, size=num_points * 3).astype(np.float32)
    sh_dim = {0: 0, 1: 3, 2: 8, 3: 15}[sh_degree]
    cloud.sh = rng.uniform(-0.5, 0.5, size=num_points * sh_dim * 3).astype(np.float32)
    return cloud


def _save(cloud, version=4):
    options = spz.PackOptions()
    options.version = version
    return spz.save_spz_to_buffer(cloud, options)


def _rows(cloud):
    """The cloud's points as rows of every attribute, sorted, so that order doesn't matter."""
    n = cloud.num_points
    table = np.hstack([np.asarray(getattr(cloud, f)).reshape(n, -1) for f in FIELDS if len(getattr(cloud, f))])
    return table[np.lexsort(table.T[::-1])]


def _parse(data):
    magic, version, num_points, sh_degree, frac, flags, num_streams, tbo = HEADER.unpack_from(data)
    toc = [struct.unpack_from("<QQ", data, tbo + 16 * i) for i in range(num_streams)]
    starts, offset = [], tbo + 16 * num_streams
    for compressed, _ in toc:
        starts.append(offset)
        offset += compressed
    records, pos = [], 32
    while pos < tbo:
        rtype, length = struct.unpack_from("<II", data, pos)
        records.append((rtype, data[pos + 8:pos + 8 + length]))
        pos += 8 + length
    return {"num_points": num_points, "flags": flags, "num_streams": num_streams, "toc": toc,
            "starts": starts, "records": records, "end": offset}


def _int24(payload, at):
    return int.from_bytes(payload[at:at + 3], "little", signed=True)


def _index(info):
    """The chunk index, parsed from the record's bytes as extensions/README.md lays them out."""
    payload = next(p for t, p in info["records"] if t == CHUNK_INDEX_TYPE)
    version, num_streams, entry_bytes, chunk_count, root_count, _, extra_offset = INDEX_HEAD.unpack_from(payload)
    assert version == 1 and entry_bytes == 36 + 4 * num_streams
    assert len(payload) == INDEX_HEAD.size + chunk_count * entry_bytes
    chunks = []
    for i in range(chunk_count):
        at = INDEX_HEAD.size + i * entry_bytes
        (count,) = struct.unpack_from("<I", payload, at)
        box = [_int24(payload, at + 4 + 3 * k) for k in range(6)]
        flags, _, error, first_child, child_count = struct.unpack_from("<BBfII", payload, at + 22)
        sizes = struct.unpack_from(f"<{num_streams}I", payload, at + 36)
        chunks.append({"count": count, "min": box[:3], "max": box[3:], "flags": flags, "error": error,
                       "first_child": first_child, "child_count": child_count, "sizes": sizes})
    return {"num_streams": num_streams, "root_count": root_count, "extra_offset": extra_offset,
            "chunks": chunks}


@pytest.mark.parametrize("sh_degree", [0, 1, 3])
def test_chunked_file_loads_as_the_same_points(sh_degree):
    plain = _save(_make_cloud(1050, sh_degree))
    chunked = spz.chunk_spz(plain, 100)
    np.testing.assert_array_equal(_rows(spz.load_spz_from_buffer(chunked)),
                                  _rows(spz.load_spz_from_buffer(plain)))


def test_index_accounts_for_every_point_and_frame():
    info = _parse(spz.chunk_spz(_save(_make_cloud(1050)), 100))
    index = _index(info)
    chunks = index["chunks"]

    assert info["flags"] & FLAG_HAS_EXTENSIONS
    assert info["records"][0][0] == CHUNK_INDEX_TYPE
    assert index["num_streams"] == info["num_streams"] == 6
    assert [c["count"] for c in chunks] == [100] * 10 + [50]
    assert index["root_count"] == len(chunks) and index["extra_offset"] == 0
    assert all(c["flags"] == 0 and c["error"] == 0 and c["child_count"] == 0 for c in chunks)
    for s, (compressed, uncompressed) in enumerate(info["toc"]):
        assert sum(c["sizes"][s] for c in chunks) == compressed
        assert uncompressed % info["num_points"] == 0


def test_every_chunk_frame_starts_a_zstd_frame():
    data = spz.chunk_spz(_save(_make_cloud(1050)), 100)
    info = _parse(data)
    offsets = list(info["starts"])
    for chunk in _index(info)["chunks"]:
        for s, size in enumerate(chunk["sizes"]):
            assert struct.unpack_from("<I", data, offsets[s])[0] == ZSTD_MAGIC
            offsets[s] += size
    assert offsets == info["starts"][1:] + [info["end"]] and info["end"] == len(data)


def test_boxes_are_the_exact_boxes_of_each_chunk():
    data = spz.chunk_spz(_save(_make_cloud(1050)), 100)
    positions = np.asarray(spz.load_spz_from_buffer(data).positions).reshape(-1, 3)
    # Positions load as code / 2^fractionalBits, exactly; the default coordinate system flips nothing.
    codes = np.round(positions.astype(np.float64) * (1 << FRACTIONAL_BITS)).astype(np.int64)
    start = 0
    for chunk in _index(_parse(data))["chunks"]:
        rows = codes[start:start + chunk["count"]]
        assert rows.min(axis=0).tolist() == chunk["min"]
        assert rows.max(axis=0).tolist() == chunk["max"]
        start += chunk["count"]
    assert start == len(codes)


def test_chunks_are_compact_regions():
    data = spz.chunk_spz(_save(_make_cloud(4000, sh_degree=0)), 500)
    chunks = _index(_parse(data))["chunks"]
    scene = np.prod(np.max([c["max"] for c in chunks], axis=0) - np.min([c["min"] for c in chunks], axis=0))
    volumes = [np.prod(np.subtract(c["max"], c["min"])) for c in chunks]
    # Eight chunks of uniform points: each box is about an eighth of the scene, and they don't overlap.
    assert max(volumes) < 0.25 * scene and sum(volumes) <= scene


def test_single_chunk_when_the_cloud_is_smaller_than_a_chunk():
    plain = _save(_make_cloud(50))
    chunked = spz.chunk_spz(plain)
    assert [c["count"] for c in _index(_parse(chunked))["chunks"]] == [50]
    np.testing.assert_array_equal(_rows(spz.load_spz_from_buffer(chunked)),
                                  _rows(spz.load_spz_from_buffer(plain)))


def test_chunking_is_reproducible():
    plain = _save(_make_cloud(1050))
    assert spz.chunk_spz(plain, 100) == spz.chunk_spz(plain, 100)


def test_other_records_are_kept_after_the_index():
    cloud = _make_cloud(300)
    camera = spz.SpzExtensionSafeOrbitCameraAdobe()
    camera.safe_orbit_elevation_min = 0.25
    cloud.extensions = [camera]
    chunked = spz.chunk_spz(_save(cloud), 100)

    assert [t for t, _ in _parse(chunked)["records"]] == [CHUNK_INDEX_TYPE, SAFE_ORBIT_CAMERA_TYPE]
    loaded = spz.load_spz_from_buffer(chunked)
    assert len(loaded.extensions) == 1
    assert loaded.extensions[0].safe_orbit_elevation_min == pytest.approx(0.25)


def test_saving_a_loaded_chunked_file_drops_the_index():
    chunked = spz.chunk_spz(_save(_make_cloud(300)), 100)
    resaved = _parse(_save(spz.load_spz_from_buffer(chunked)))
    assert resaved["records"] == [] and not resaved["flags"] & FLAG_HAS_EXTENSIONS


def test_per_point_extension_data_is_refused():
    cloud = _make_cloud(300)
    attribute = spz.SpzExtensionCustomAttributeNiantic()
    attribute.name = "roughness"
    attribute.dim = 1
    attribute.values = np.linspace(0.0, 1.0, 300, dtype=np.float32)
    cloud.extensions = [attribute]
    with pytest.raises(RuntimeError):
        spz.chunk_spz(_save(cloud), 100)


@pytest.mark.parametrize("data", [b"", b"not an spz file"])
def test_bytes_that_are_not_spz_are_refused(data):
    with pytest.raises(RuntimeError):
        spz.chunk_spz(data, 100)


def test_legacy_gzip_files_are_refused():
    with pytest.raises(RuntimeError):
        spz.chunk_spz(_save(_make_cloud(300), version=3), 100)


def test_chunk_size_must_be_positive():
    with pytest.raises(RuntimeError):
        spz.chunk_spz(_save(_make_cloud(300)), 0)
