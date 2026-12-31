"""Throwaway differential runner. Test data and XDG directories are isolated."""

import json
import os
import pathlib
import subprocess
import tempfile

cases = []


def add(kind, label, value):
    cases.append(
        (kind, label, value if isinstance(value, str) else json.dumps(value, ensure_ascii=False))
    )


for k in ["models", "providers", "adapters", "triggers", "receivers"]:
    add(
        "model" if k == "models" else "script",
        k,
        pathlib.Path("/tmp/catalog/" + k + ".json").read_text(),
    )
for kind, key in [("script", "script_urls"), ("model", "urls")]:
    one = {"id": "demo", "command": "sh", key: ["x"]}

    def row(label, kind=kind, one=one, key=key, **kw):
        add(
            kind,
            label,
            {"items": [dict(one, **kw), None, {"id": "sibling", "command": "bash", key: ["keep"]}]},
        )

    row("mixed", **{key: ["a", 42, "", False, "b"]})
    row("no links", **{key: []})
    row("optional", short_id=123, language=False, version=1)
    row("empty id", id="")
    row("extensions", unknown={"x": [1, False, None]}, vinput_model={"family": "中文", "new": True})
    row("zero", size_bytes=0)
    for label, s in [
        ("missing", "{}"),
        ("invalid items", '{"items":42}'),
        ("empty", '{"items":[]}'),
        ("broken nested", '{"items":[{"id":}]}'),
        ("escaped key", r'{"it\u0065ms":[]}'),
        ("escaped id", json.dumps({"items": [one]}).replace('"id"', r'"\u0069d"')),
        ("trailing", '{"items":[]} trailing'),
        ("invalid", "{corrupt"),
        ("root array", "[]"),
    ]:
        add(kind, label, s)
    if kind == "script":
        row("envs", envs=[42, {"name": "K", "required": 1}, {"name": "Z", "required": True}])
        row("no command", command="")
        row("wrong bool", stream=1, supports_token_timestamps="yes")
        row("receiver", id="receiver.demo", envs=[{"name": "K", "required": True}])
        row("bad envs", envs=42)
    else:
        for n in [12.5, 1700000000.0, None, 1e80, -1, "bad", 2**64 - 1, 42]:
            row("size " + str(n), size_bytes=n)
for n in [12.5, 1700000000.0, None, 1e80, -1, "bad", 2**64 - 1, 42]:
    add("manifest", "time " + str(n), {"resources": {"p": {"kind": "provider", "installed_at": n}}})
add("manifest", "bad field", {"resources": {"p": {"kind": 123, "version": "1.2"}, "broken": 1}})
add(
    "manifest",
    "mixed",
    {"resources": {"p": {"id": "fake", "version": "ok"}, "扩展": {"kind": "adapter", "extra": 1}}},
)
for s in ["", "{corrupt", "{}", '{"resources":42}']:
    add("manifest", "file " + s, s)
for op in ["load", "save", "remove"]:
    for label, prov in [
        (
            "extras",
            {
                "p": {"models": ["a", "b"]},
                "q": {"models": ["c"], "updated_at": 123.0, "ext": {"z": None}},
            },
        ),
        ("prune", {"orphan": {"models": ["dead"]}, "q": {"models": ["c"], "other": True}}),
        (
            "bad time",
            {
                "p": {"models": ["m"], "updated_at": "bad"},
                "q": {"models": ["q1"], "updated_at": "bad"},
            },
        ),
        ("mixed", {"p": {"models": ["a", None, 42, "", "b", "a"]}, "q": {"models": ["c", 1, "d"]}}),
        ("bad sibling", {"p": {"models": ["p"]}, "q": 42}),
        ("empty", {}),
        ("invalid", 42),
    ]:
        add(op, label, {"providers": prov, "extra_root": {"token": 1}})
    for s in ["", "{broken", "{}"]:
        add(op, "file " + s, s)


def unique(pairs):
    assert len(dict(pairs)) == len(pairs)
    return dict(pairs)


def run(binary, op, s):
    with tempfile.TemporaryDirectory() as t:
        result = subprocess.run(
            [binary, op],
            env=dict(os.environ, XDG_CACHE_HOME=t, HOME=t),
            input=s,
            text=True,
            capture_output=True,
            check=True,
        )
    raw = result.stdout
    first = None
    if op in ("load", "script", "model", "scenes"):
        first, raw = raw.split("\n", 1)
        first = json.loads(first, object_pairs_hook=unique)
    try:
        obj = json.loads(raw, object_pairs_hook=unique)
    except ValueError:
        obj = {"invalid_raw": raw}
    if op == "save":
        assert type(obj["providers"]["p"]["updated_at"]) is int
        obj["providers"]["p"]["updated_at"] = "now"
    return [first, obj]


for label, doc in [
    (
        "combined",
        {"q": {"models": ["cmd", "cmd", 8, "ok"]}, "p": {"models": ["m", "m", ""]}, "z": {}},
    ),
    ("missing", {}),
    ("bad time", {"q": {"models": ["x", "cmd"], "updated_at": "bad"}}),
]:
    s = json.dumps({"providers": doc, "future": True})
    add("scenes", label, s)
for kind, key in [("script", "script_urls"), ("model", "urls")]:
    row0 = {"id": "a", "command": "sh", key: ["u"], "sha256": "s"}
    for label, fields in [
        (
            "pointer",
            {
                "id/b": "h",
                "~01": "no",
                "envs/0/name": "foo",
                "command/1": "x",
                "stream/0": True,
                "": False,
            },
        ),
        (
            "odd scalar",
            {
                "stream": 1,
                "supports_token_timestamps": {},
                "short_id": False,
                "readme_url": 42,
                "size_bytes": True,
                "envs": [{"name": False}, {"name": "okay", "required": True}],
            },
        ),
        ("number as text", {"size_bytes": "5", "stream": "false", "version": None}),
        ("embedded nul", {"id": "before\0after", "sha256": "s\0tail"}),
        (
            "nested",
            {
                "vinput_model": {"extra": {"a": [0, False, None]}, "id": 1},
                "envs": [{"name": "K", "required": []}],
            },
        ),
    ]:
        add(kind, label, {"items": [dict(row0, **fields)]})
    add(
        kind,
        "duplicate key",
        json.dumps({"items": [row0]}).replace('"id": "a"', '"id": "x", "id": "a"'),
    )
    add(kind, "huge invalid", {"items": [0] * 50000 + [row0]})
add(
    "manifest",
    "map key wins",
    {
        "resources": {
            "r": {"id": "fake", "kind": "k", "version": True, "installed_at": 12.5},
            "a/b": {"version": "x"},
        }
    },
)
add("manifest", "escaped", r'{"resou\u0072ces":{"p":{"k\u0069nd":"provider"}}}')
add(
    "load",
    "scalar provider",
    {"providers": {"p": False, "q": {"models": ["m", False, "m", "c"], "updated_at": None}}},
)
names = [
    x
    for x in ["main", "members", "tuple", "seek", "native"]
    if pathlib.Path("/tmp/" + x + "/app").is_file()
]
assert "main" in names
results = []
for kind, label, s in cases:
    outputs = {name: run("/tmp/" + name + "/app", kind, s) for name in names}
    if kind == "scenes":
        assert [m["full_id"] for m in outputs["main"][0] if m["active_for_command"]] == ["q/cmd"]
    results.append(
        dict(
            kind=kind,
            label=label,
            input=s if len(s) < 30000 else "50000 zeros and one valid item",
            **outputs,
        )
    )
pathlib.Path("probe-results/strict.json").write_text(json.dumps(results, ensure_ascii=False))
errors = 0
for name in names:
    diff = [
        r["kind"] + "/" + r["label"]
        for r in results
        if json.dumps(r["main"], sort_keys=True) != json.dumps(r[name], sort_keys=True)
    ]
    print(name, len(results) - len(diff), "/", len(results), diff)
    if name != "native":
        errors += len(diff)
assert not errors
