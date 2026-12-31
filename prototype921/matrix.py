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
        first = json.loads(first)
    try:
        obj = json.loads(raw)
    except ValueError:
        obj = {"invalid_raw": raw}
    if op == "save":
        assert isinstance(obj["providers"]["p"]["updated_at"], int)
        obj["providers"]["p"]["updated_at"] = "now"
    return [first, obj]


scenes = []
for label, doc in [
    (
        "combined",
        {"q": {"models": ["cmd", "cmd", 8, "ok"]}, "p": {"models": ["m", "m", ""]}, "z": {}},
    ),
    ("missing", {}),
    ("bad time", {"q": {"models": ["x", "cmd"], "updated_at": "bad"}}),
]:
    s = json.dumps({"providers": doc, "future": True})
    row = {k: run("/tmp/" + k + "/app", "scenes", s) for k in ["main", "draft", "lean"]}
    assert row["main"] == row["lean"]
    assert [m["full_id"] for m in row["lean"][0] if m["active_for_command"]] == ["q/cmd"]
    scenes.append(dict(row, label=label, input=s))
pathlib.Path("probe-results/scenes.json").write_text(json.dumps(scenes))
records = []
for kind, label, s in cases:
    a, b, c = [run(x, kind, s) for x in ["/tmp/main/app", "/tmp/draft/app", "/tmp/candidate"]]
    if label in ("models", "providers", "adapters", "triggers", "receivers"):
        assert len(a[1]) == len(json.loads(s)["items"]) and a[0] == ""
        print("catalog", label, len(a[1]))
    typed = run("/tmp/typed", kind, s)
    lean = run("/tmp/lean/app", kind, s)
    res = dict(
        kind=kind, label=label, main=a, draft=b, candidate=c, typed=typed, lean=lean, input=s
    )
    records.append(res)
    if a != c:
        print("MISMATCH", str(res)[:500])
pathlib.Path("probe-results/matrix.json").write_text(json.dumps(records, ensure_ascii=False))
for key in ["draft", "candidate", "typed", "lean"]:
    mismatch = [r["kind"] + "/" + r["label"] for r in records if r[key] != r["main"]]
    print(key, len(records) - len(mismatch), "/", len(records), "mismatches", mismatch)
assert all(r["main"] == r["candidate"] == r["typed"] == r["lean"] for r in records)
