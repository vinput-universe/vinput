"""Disposable change exercise: extend only the archived production sources."""

import json
import pathlib
import subprocess
import sys


def replace(path, old, new):
    s = path.read_text()
    assert s.count(old) == 1
    path.write_text(s.replace(old, new))


def extend(name):
    root = pathlib.Path("/tmp") / name / "src/common/registry"
    # Two hypothetical members: one read from the registry, one computed locally.
    field = "  bool supports_token_timestamps = false;"
    replace(
        root / "registry_scripts.h",
        field,
        field + "\n  bool supports_punctuation = false;\n  bool verified_locally = false;",
    )
    parser = root / "registry_scripts.cpp"
    if name == "members":
        replace(
            parser,
            "&T::supports_token_timestamps,",
            "&T::supports_token_timestamps, &T::supports_punctuation,",
        )
    if name == "lean":
        replace(
            parser,
            "  entry.stream =",
            '  entry.supports_punctuation = vinput::json::Bool(item, "supports_punctuation");\n  entry.stream =',
        )


def observe():
    results = {}
    for name in ["lean", "members", "seek", "tuple"]:
        rows = []
        for label, fields in [
            ("absent", {}),
            ("enabled", {"supports_punctuation": True}),
            ("disabled", {"supports_punctuation": False}),
            ("malformed", {"supports_punctuation": 1}),
            ("wrong text", {"supports_punctuation": "true"}),
            ("local collision", {"supports_punctuation": True, "verified_locally": True}),
        ]:
            doc = {"items": [dict(id="demo", command="sh", script_urls=["ok"], **fields)]}
            output = subprocess.check_output(
                ["/tmp/" + name + "/app", "script"], input=json.dumps(doc), text=True
            )
            status, body = output.split("\n", 1)
            (entry,) = json.loads(body)
            assert json.loads(status) == "" and entry["id"] == "demo"
            assert entry["supports_punctuation"] is (fields.get("supports_punctuation") is True)
            rows.append([label, entry["supports_punctuation"], entry["verified_locally"]])
        results[name] = rows
        print(name, rows)
    pathlib.Path("probe-results/evolve.json").write_text(json.dumps(results))
    assert not any(row[-1] for row in results["members"])


if len(sys.argv) == 2:
    extend(sys.argv[1])
else:
    observe()
