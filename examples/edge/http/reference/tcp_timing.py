"""Aggregate the native-endian per-worker histograms from tcp_timing.hpp."""
from array import array


def timing_values(directory, requests):
    # Combine bucket counts before taking quantiles, weighting each response equally.
    bins = 8192
    merged = [0] * (bins * 3)
    for path in directory.glob("tcp-times-*"):
        counts = array("Q", path.read_bytes())
        if len(counts) != len(merged):
            raise ValueError(f"invalid histogram size in {path}")
        for i, count in enumerate(counts):
            merged[i] += count
    values = []
    for offset in range(0, len(merged), bins):
        histogram = merged[offset:offset + bins]
        if sum(histogram) != requests:
            raise ValueError(f"expected {requests} timed replies, got {sum(histogram)}")
        for q in (50, 99):
            rank = requests * q // 100
            for i, count in enumerate(histogram):
                rank -= count
                if rank < 0:
                    if i == bins - 1:
                        raise ValueError(f"p{q} exceeds histogram range")
                    values.append(f"{(i + 1) / 4:.2f}")
                    break
    return "," + ",".join(values)
