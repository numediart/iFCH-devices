# Copyright (c) 2026-2026, ISIA Lab (UMONS)
# SPDX-License-Identifier: Apache-2.0

import copy
import logging

import pytest

from ifch_drivers.formats import esp_record


def make_chunk(timestamps, values=None):
    if values is None:
        values = [[t, t + 1, t + 2] for t in timestamps]
    return {
        "ACC": {"timestamps": list(timestamps), "ACC": values},
        "UTCTIME": {
            "timestamps": list(timestamps),
            "UTCTIME": [1_000_000 + t * 1000 for t in timestamps],
        },
    }


@pytest.mark.parametrize("async_read", [False, True])
async def test_read_merges_chunks_by_corrected_sensor_timestamp(
    tmp_path, monkeypatch, caplog, async_read
):
    chunks = {
        "001.sbem": make_chunk([1, 2, 3]),
        "001.bin": make_chunk([6, 7, 8]),
        "002.sbem": make_chunk([3, 4]),
        "002.bin": make_chunk([9, 10]),
    }
    for name in chunks:
        (tmp_path / name).touch()

    class FakeDecoder:
        def __init__(self, *args):
            pass

        def decode(self, path):
            return copy.deepcopy(chunks[path.name])

        read = decode

    monkeypatch.setattr(esp_record, "ESPBinReader", FakeDecoder)
    monkeypatch.setattr(esp_record, "SBEMDecoder", FakeDecoder)
    converter = esp_record.ESPRecordConverter(tmp_path)
    converter.checkpoints = {}
    converter.config = {"sensorPaths": []}
    converter.metadata = {}
    monkeypatch.setattr(converter, "_read_checkpoints", lambda: None)
    monkeypatch.setattr(
        converter,
        "_compute_time_corrections",
        lambda: converter._time_corrections.update({0: (10, 0)}),
    )

    with caplog.at_level(logging.WARNING):
        if async_read:
            await converter.read_async()
        else:
            converter.read()

    timestamps = [1, 2, 3, 4, 6, 7, 8, 9, 10]
    assert converter.record["ACC"] == {
        "timestamps": [t + 10 for t in timestamps],
        "ACC": [[t, t + 1, t + 2] for t in timestamps],
    }
    assert converter.record["UTCTIME"]["timestamps"] == [t + 10 for t in timestamps]
    assert not caplog.records

    converter.write(tmp_path / "output")
    saved, _, _ = esp_record.movesense_record.load(tmp_path / "output" / "record.h5", flatten=False)
    assert saved["ACC"]["timestamps"].tolist() == [t + 10 for t in timestamps]
    assert saved["ACC"]["ACC"].tolist() == [[t, t + 1, t + 2] for t in timestamps]


def test_overlap_conflicts_and_missing_timestamps_are_reported(tmp_path, caplog):
    converter = esp_record.ESPRecordConverter(tmp_path)
    converter.record = {}
    converter._time_corrections = {0: (0, 0)}
    converter._append_chunk(make_chunk([1, 3]))
    converter._append_chunk(make_chunk([2, 3, 4], [[2, 3, 4], [99, 99, 99], [4, 5, 6]]))

    with caplog.at_level(logging.WARNING):
        converter._merge_chunks()

    assert converter.record["ACC"] == {
        "timestamps": [1, 3, 4],
        "ACC": [[1, 2, 3], [3, 4, 5], [4, 5, 6]],
    }
    assert any("ACC" in record.message and "3" in record.message for record in caplog.records)
    assert any("ACC" in record.message and "2" in record.message for record in caplog.records)


def test_sorting_uses_corrected_timestamps(tmp_path):
    converter = esp_record.ESPRecordConverter(tmp_path)
    converter.record = {}
    converter._time_corrections = {0: (10, 0), 1: (0, 0)}
    first = make_chunk([1, 2])
    second = make_chunk([5, 6])
    second["UTCTIME"]["UTCTIME"] = [(60_000 + t) * 1000 for t in [5, 6]]

    converter._append_chunk(first)
    converter._append_chunk(second)
    converter._merge_chunks()

    assert converter.record["ACC"]["timestamps"] == [5, 6, 11, 12]
    assert converter.record["ACC"]["ACC"] == [
        [5, 6, 7],
        [6, 7, 8],
        [1, 2, 3],
        [2, 3, 4],
    ]


def test_chunks_are_sorted_independently_for_each_sensor(tmp_path):
    converter = esp_record.ESPRecordConverter(tmp_path)
    converter.record = {}
    converter._time_corrections = {0: (0, 0)}
    first = make_chunk([1, 2])
    second = make_chunk([3, 4])
    first["ACC"] = make_chunk([6, 7])["ACC"]

    converter._append_chunk(first)
    converter._append_chunk(second)
    converter._merge_chunks()

    assert converter.record["ACC"]["timestamps"] == [3, 4, 6, 7]
    assert converter.record["UTCTIME"]["timestamps"] == [1, 2, 3, 4]


@pytest.mark.parametrize(
    "sensor_data",
    [
        {"timestamps": [2, 1], "ACC": [[2], [1]]},
        {"timestamps": [1, 2], "ACC": [[1]]},
    ],
)
def test_invalid_sensor_chunk_is_rejected(tmp_path, sensor_data):
    converter = esp_record.ESPRecordConverter(tmp_path)
    converter.record = {}
    converter._time_corrections = {0: (0, 0)}
    chunk = make_chunk([1, 2])
    chunk["ACC"] = sensor_data

    with pytest.raises(ValueError):
        converter._append_chunk(chunk)

    assert not converter._chunks
