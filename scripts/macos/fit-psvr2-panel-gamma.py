#!/usr/bin/env python3
# Copyright 2026, Nick Kennedy
# SPDX-License-Identifier: BSL-1.0

"""Fit one measured headset brightness setting to the Metal panel profile."""

import argparse
import csv
import math
import statistics
import sys


def read_measurements(path):
    """Average repeat readings at each code before fitting."""
    measurements = {}
    with open(path, newline="", encoding="utf-8") as stream:
        for row in csv.DictReader(stream):
            code = float(row["code"])
            nits = float(row["nits"])
            if not 0 <= code <= 1 or not math.isfinite(nits) or nits < 0:
                raise ValueError(f"invalid code or luminance: {row}")
            measurements.setdefault(code, []).append(nits)
    return {code: statistics.mean(nits) for code, nits in measurements.items()}


def fit_profile(measurements, paper_white, source_peak):
    if 0 not in measurements or 1 not in measurements:
        raise ValueError("measure code 0 and code 1 to establish black and peak")
    black, peak = measurements[0], measurements[1]
    if not 0 <= black < paper_white < peak <= source_peak <= 10000:
        raise ValueError("expected black < paper white < measured peak <= source peak <= 10000")
    dynamic_range = peak - black
    samples = [
        (math.log(code), math.log((measured - black) / dynamic_range))
        for code, measured in measurements.items()
        if 0 < code < 1 and black < measured < peak
    ]
    if len(samples) < 3:
        raise ValueError("need at least three interior readings strictly between black and peak")
    gamma = math.fsum(x * y for x, y in samples) / math.fsum(x * x for x, _ in samples)
    if not 0.1 <= gamma <= 10:
        raise ValueError(f"fitted gamma is out of range: {gamma:g}")
    for code, measured in sorted(measurements.items()):
        predicted = black + dynamic_range * code**gamma
        print(f"{code:.5f}: measured {measured:.4f} nits, fitted {predicted:.4f}, "
              f"residual {measured - predicted:+.4f}", file=sys.stderr)
    return {
        "black_nits": black,
        "peak_nits": peak,
        "gamma": gamma,
        "paper_white_nits": paper_white,
        "source_peak_nits": source_peak,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("measurements", help="CSV with code,nits columns, for one brightness setting")
    parser.add_argument("--paper-white", type=float, required=True, help="desired diffuse white in nits")
    parser.add_argument("--source-peak", type=float, required=True, help="source highlight peak in nits")
    args = parser.parse_args()
    try:
        profile = fit_profile(read_measurements(args.measurements), args.paper_white, args.source_peak)
    except (OSError, ValueError, KeyError) as error:
        parser.error(str(error))
    for name, value in profile.items():
        print(f"{name} {value:.9g}")


if __name__ == "__main__":
    main()
