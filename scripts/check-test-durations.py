#!/usr/bin/env python3
"""Warns about the test executables whose run takes longer than a budget, with their slowest tests.

Usage: check-test-durations.py [--budget SECONDS] <junit.xml>

<junit.xml> is written by ctest --output-junit. Pass --test-output-size-passed to ctest too: it truncates the output of
the passed tests, where the durations of the GoogleTest cases are read, to 1 KiB by default. The durations of the shards
of an executable (SHARDS in tests/CMakeLists.txt) are added up. The exit status does not depend on the durations.
"""

import argparse
import os
import re
import xml.etree.ElementTree as ET

SHARD_RE = re.compile(r"_shard\d+$")  # _aeronet_add_sharded_test() of cmake/AddUnitTest.cmake
CASE_RE = re.compile(r"^\[       OK \] (\S+?),? .*\((\d+) ms\)$", re.MULTILINE)
NB_SLOWEST_CASES = 3


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("junit")
    parser.add_argument("--budget", type=float, default=10, help="in seconds (default: %(default)g)")
    args = parser.parse_args()

    seconds, cases = {}, {}
    for test in ET.parse(args.junit).getroot().iter("testcase"):
        name = SHARD_RE.sub("", test.get("name"))
        seconds[name] = seconds.get(name, 0) + float(test.get("time"))
        cases.setdefault(name, []).extend(
            (int(ms), case) for case, ms in CASE_RE.findall(test.findtext("system-out") or ""))

    # An annotation of the workflow run on GitHub Actions.
    prefix = "::warning title=Slow test executable::" if os.environ.get("GITHUB_ACTIONS") == "true" else "warning: "
    slow = sorted((name for name in seconds if seconds[name] > args.budget), key=seconds.get, reverse=True)
    for name in slow:
        slowest = ", ".join(f"{case} ({ms / 1000:.1f} s)" for ms, case in sorted(cases[name], reverse=True)[:NB_SLOWEST_CASES])
        print(f"{prefix}{name} took {seconds[name]:.1f} s (budget: {args.budget:g} s)"
              + (f", slowest tests: {slowest}" if slowest else ""))
    print(f"{len(slow)} of {len(seconds)} test executables over the budget of {args.budget:g} s")


if __name__ == "__main__":
    main()
