"""Runs the html5lib tests.

Usage: html5lib_test.py HTML5LIB_DUMP DATA_DIRECTORY tree|tokenizer|encoding

Fails on every difference from the failures listed in expected-failures.txt, in
either direction.
"""

import glob
import json
import os
import re
import subprocess
import sys

# These need scripts to run.
SCRIPTED = "scripted_"


def tree_cases(directory):
    """Yields (name, fields, expected result, readable form)."""
    for path in sorted(glob.glob(os.path.join(directory, "tree-construction", "*.dat"))):
        file = os.path.basename(path)
        if file.startswith(SCRIPTED):
            continue
        with open(path, "rb") as f:
            text = f.read().rstrip(b"\n")
        tests = re.split(rb"\n\n(?=#(?:data|description)\n)", text)
        for number, test in enumerate(tests, 1):
            test = re.sub(rb"\A#description\n.*?(?=^#data\n)", b"", test, flags=re.S | re.M)
            data, rest = test.removeprefix(b"#data").split(b"\n#errors\n", 1)
            data = data.removeprefix(b"\n")
            header, document = (b"\n" + rest).split(b"\n#document\n", 1)
            context = re.search(rb"\n#document-fragment\n(.*)", header)
            context = context[1].hex() if context else ""
            for scripting in "01":
                if f"\n#script-{'off' if scripting == '1' else 'on'}\n" in header.decode() + "\n":
                    continue
                name = f"tree {file}:{number}" + (" scripting" if scripting == "1" else "")
                yield name, (scripting, context, data.hex()), (document + b"\n").hex()


def tokenizer_cases(directory):
    def unescape(value, double):
        if isinstance(value, list):
            return [unescape(v, double) for v in value]
        if isinstance(value, dict):
            return {unescape(k, double): unescape(v, double) for k, v in value.items()}
        if double and isinstance(value, str):
            return re.sub(r"\\u([0-9A-Fa-f]{4})", lambda m: chr(int(m[1], 16)), value)
        return value

    def to_hex(s):
        # Joins surrogate pairs. Single ones cannot occur in a real page.
        s = s.encode("utf-16", "surrogatepass").decode("utf-16", "surrogatepass")
        return s.encode("utf-8", "surrogatepass").hex()

    def token(t):
        kind, *values = t
        if kind == "DOCTYPE":
            name, public, system, correct = values
            ids = ["null" if i is None else to_hex(i) for i in (public, system)]
            return ":".join(["doctype", to_hex(name or "")] + ids + ([] if correct else ["quirks"]))
        if kind == "StartTag":
            closing = "/" if len(values) > 2 and values[2] else ""
            attributes = [f":{to_hex(k)}={to_hex(v)}" for k, v in values[1].items()]
            return f"start:{to_hex(values[0])}{closing}" + "".join(attributes)
        names = {"EndTag": "end", "Comment": "comment", "Character": "text",
                 "ProcessingInstruction": "pi"}
        return ":".join([names[kind]] + [to_hex(v) for v in values])

    for path in sorted(glob.glob(os.path.join(directory, "tokenizer", "*.test"))):
        file = os.path.basename(path)
        with open(path, encoding="utf-8") as f:
            tests = json.load(f).get("tests")
        # xmlViolation.test is for parsers that produce XML.
        for number, t in enumerate(tests or [], 1):
            double = t.get("doubleEscaped", False)
            output = []
            for item in unescape(t["output"], double):
                if item[0] == "Character" and output and output[-1][0] == "Character":
                    output[-1] = ["Character", output[-1][1] + item[1]]
                else:
                    output.append(item)
            for state in t.get("initialStates", ["Data state"]):
                fields = (state.removesuffix(" state"), to_hex(t.get("lastStartTag", "")),
                          to_hex(unescape(t["input"], double)))
                yield f"tokenizer {file}:{number} {state}", fields, \
                    "".join(" " + token(o) for o in output)


def encoding_cases(directory):
    for path in sorted(glob.glob(os.path.join(directory, "encoding", "*.dat"))):
        with open(path, "rb") as f:
            tests = f.read().rstrip(b"\n").split(b"#data\n")[1:]
        for number, test in enumerate(tests, 1):
            data, encoding = test.split(b"\n#encoding\n")
            yield f"encoding {os.path.basename(path)}:{number}", (data.hex(),), \
                encoding.decode().strip().lower()


def main(program, directory, suite):
    cases = {"tree": tree_cases, "tokenizer": tokenizer_cases, "encoding": encoding_cases}[suite]
    tests = list(cases(directory))
    with open(os.path.join(os.path.dirname(__file__), "expected-failures.txt")) as f:
        expected_failures = {l.strip() for l in f if l.startswith(suite + " ")}
    output = subprocess.run([program, suite], stdout=subprocess.PIPE, check=True,
                            input="".join("\t".join(fields) + "\n" for _, fields, _ in tests),
                            encoding="ascii").stdout.splitlines()
    if not tests or len(output) != len(tests):
        sys.exit(f"{len(output)} results for {len(tests)} tests")

    def readable(s):
        return re.sub(r"(?<![\w-])(?:[0-9a-f]{2})+\b",
                      lambda m: bytes.fromhex(m[0]).decode(errors="replace"), s)

    bad = 0
    for (name, fields, expected), got in zip(tests, output):
        if suite == "encoding":
            got = got.split(" ")[0].lower()
        passed = got == expected
        if passed == (name in expected_failures):
            bad += 1
            print(f"unexpected {'pass' if passed else 'failure'}: {name}\n"
                  f"--- input\n{readable(fields[-1])}\n--- got\n{readable(got)}\n"
                  f"--- expected\n{readable(expected)}")
    for name in expected_failures - {name for name, _, _ in tests}:
        bad += 1
        print(f"no such test: {name}")
    print(f"{suite}: {len(tests)} tests, {len(expected_failures)} expected failures, "
          f"{bad} unexpected")
    return 1 if bad else 0


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    sys.exit(main(*sys.argv[1:]))
