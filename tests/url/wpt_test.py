"""Runs the URL tests of the Web Platform Tests.

Usage: wpt_test.py URL_DUMP DATA_DIRECTORY EXPECTED_FAILURES

Fails on every difference from the list of expected failures, in either direction.
"""

import json
import os
import subprocess
import sys

PARTS = ["href", "protocol", "username", "password", "hostname", "port", "pathname", "search",
         "hash", "origin"]


def load(directory, name):
    with open(os.path.join(directory, name), encoding="utf-8") as f:
        return [case for case in json.load(f) if isinstance(case, dict)]


def cases(directory):
    """Yields (name, url, base or None, expected parts or None for failure)."""
    for t in load(directory, "urltestdata.json"):
        name = "urltestdata " + json.dumps([t["input"], t["base"]])
        yield name, t["input"], t["base"], None if t.get("failure") else t
    for file in ("toascii.json", "IdnaTestV2.json"):
        for t in load(directory, file):
            if not t["input"]:
                continue  # https:///x is https://x/
            # An empty result is no failure of domain to ASCII, but no URL can have it.
            expected = {"hostname": t["output"]} if t["output"] else None
            yield f"{file.split('.')[0]} {json.dumps(t['input'])}", f"https://{t['input']}/x", \
                None, expected
    for t in load(directory, "percent-encoding.json"):
        yield "percent-encoding " + json.dumps(t["input"]), \
            f"https://doesnotmatter.invalid/?{t['input']}#{t['input']}", None, \
            {"hash": "#" + t["output"]["utf-8"], "search": "?" + t["output"]["utf-8"]}


def to_hex(s):
    # JSON can hold lone surrogates, which JavaScript turns into U+FFFD for URLs.
    return s.encode("utf-16", "surrogatepass").decode("utf-16", "replace").encode().hex()


def main(program, directory, expected_file):
    with open(expected_file, encoding="utf-8") as f:
        expected_failures = {l.rstrip("\n") for l in f if l.strip() and not l.startswith("#")}
    # Some cases come more than once.
    tests = {name: (url, base, parts) for name, url, base, parts in cases(directory)}
    lines = [to_hex(url) + ("" if base is None else "\t" + to_hex(base))
             for url, base, _ in tests.values()]
    output = subprocess.run([program], input="\n".join(lines) + "\n", encoding="utf-8",
                            stdout=subprocess.PIPE, check=True).stdout.splitlines()
    if len(output) != len(tests):
        sys.exit(f"{len(output)} results for {len(tests)} tests")

    bad = 0
    for (name, (_, _, expected)), line in zip(tests.items(), output):
        got = None if line == "failure" else dict(zip(PARTS, line.split("\t")))
        if expected is None or got is None:
            passed = expected is got
        else:
            passed = all(got[k] == expected[k] for k in PARTS if k in expected)
        if passed == (name in expected_failures):
            bad += 1
            print(f"unexpected {'pass' if passed else 'failure'}: {name}\n  got {line}\n"
                  f"  expected {expected}")
    for name in expected_failures - tests.keys():
        bad += 1
        print(f"no such test: {name}")
    print(f"{len(tests)} tests, {len(expected_failures)} expected failures, {bad} unexpected")
    return 1 if bad else 0


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    sys.exit(main(*sys.argv[1:]))
