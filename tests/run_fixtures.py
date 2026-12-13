#!/usr/bin/env python3
"""Run the official OpenUI conformance fixtures (thesysdev/openui,
spec/fixtures/1.0, pinned commit in scripts/fetch-deps.sh) against the
native client via tests/fixture_dump.

Compares the evaluated root tree (and, secondarily, error codes and
final $state) with expected.json. Fixtures that need host-provided
library custom functions (declared in the fixture LibrarySpec's
schema.functions) are reported as excluded, not passed.
"""
import json
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


class Sexpr:
    def __init__(self, text):
        self.s = text
        self.i = 0

    def peek(self):
        return self.s[self.i] if self.i < len(self.s) else ""

    def parse(self):
        v = self.value()
        return v

    def value(self):
        self.ws()
        c = self.peek()
        if c == '"':
            return self.string()
        if c == "[":
            # could be array literal or Action[...] form: Action is
            # emitted by the dumper as Action[...] so a bare [ is array
            self.i += 1
            out = []
            self.ws()
            if self.peek() == "]":
                self.i += 1
                return out
            while True:
                out.append(self.value())
                self.ws()
                if self.peek() == ",":
                    self.i += 1
                    continue
                break
            self.ws()
            assert self.peek() == "]", f"expected ] at {self.i} in {self.s!r}"
            self.i += 1
            return out
        if c == "{":
            self.i += 1
            out = {}
            self.ws()
            if self.peek() == "}":
                self.i += 1
                return out
            while True:
                key = self.value()
                self.ws()
                if self.peek() == ":":
                    self.i += 1
                out[key if isinstance(key, str) else str(key)] = self.value()
                self.ws()
                if self.peek() == ",":
                    self.i += 1
                    continue
                break
            self.ws()
            assert self.peek() == "}", f"expected }} at {self.i}"
            self.i += 1
            return out
        # bare word: number, true/false/null, Component(...), Action[...]
        start = self.i
        while self.i < len(self.s) and self.s[self.i] not in "(),[]{}=: \t\n":
            # '=' separates prop names; stop before it
            if self.s[self.i] == "=":
                break
            self.i += 1
        word = self.s[start:self.i]
        if word == "Action" and self.peek() == "[":
            self.i += 1
            acts = []
            self.ws()
            if self.peek() != "]":
                while True:
                    acts.append(self.action_call())
                    self.ws()
                    if self.peek() == ",":
                        self.i += 1
                        continue
                    break
            self.ws()
            assert self.peek() == "]"
            self.i += 1
            return {"actions": acts}
        if self.peek() == "(":
            self.i += 1
            props = {}
            self.ws()
            if self.peek() != ")":
                while True:
                    self.ws()
                    # prop name up to '='
                    ks = self.i
                    while self.i < len(self.s) and self.s[self.i] != "=":
                        self.i += 1
                    key = self.s[ks:self.i].strip()
                    assert self.peek() == "=", f"expected = after {key!r}"
                    self.i += 1
                    props[key] = self.value()
                    self.ws()
                    if self.peek() == ",":
                        self.i += 1
                        continue
                    break
            self.ws()
            assert self.peek() == ")", f"expected ) at {self.i} in {self.s!r}"
            self.i += 1
            return {"type": word, "props": props}
        if word == "true":
            return True
        if word == "false":
            return False
        if word == "null":
            return None
        try:
            return int(word)
        except ValueError:
            return float(word)

    def action_call(self):
        self.ws()
        start = self.i
        while self.i < len(self.s) and self.s[self.i] not in "(":
            self.i += 1
        name = self.s[start:self.i].strip()
        assert self.peek() == "("
        self.i += 1
        args = []
        self.ws()
        if self.peek() != ")":
            while True:
                args.append(self.value())
                self.ws()
                if self.peek() == ",":
                    self.i += 1
                    continue
                break
        self.ws()
        assert self.peek() == ")"
        self.i += 1
        return {"action": name, "args": args}

    def string(self):
        assert self.peek() == '"'
        self.i += 1
        out = []
        while True:
            c = self.s[self.i]
            if c == "\\":
                n = self.s[self.i + 1]
                out.append({"n": "\n", "t": "\t"}.get(n, n))
                self.i += 2
            elif c == '"':
                self.i += 1
                break
            else:
                out.append(c)
                self.i += 1
        return "".join(out)

    def ws(self):
        while self.i < len(self.s) and self.s[self.i] in " \t\n":
            self.i += 1


def typed_state(s):
    if s == "":
        return None
    if s == "true":
        return True
    if s == "false":
        return False
    try:
        return int(s)
    except ValueError:
        pass
    try:
        return float(s)
    except ValueError:
        return s


def run_dump(binary, mode, payload, patch=None):
    if mode == "chunks":
        data = b"".join(struct.pack("<I", len(c.encode())) + c.encode()
                        for c in payload)
        cmd = [str(binary), "--chunks"]
        inp = data
    elif mode == "merge":
        cmd = [str(binary), "--merge", str(patch)]
        inp = payload
    else:
        cmd = [str(binary)]
        inp = payload
    r = subprocess.run(cmd, input=inp, capture_output=True, timeout=30)
    if r.returncode != 0:
        raise RuntimeError(f"dump failed rc={r.returncode}: {r.stderr[:400]!r}")
    return r.stdout.decode("utf-8", "replace")


def main():
    spec_dir = Path(sys.argv[1]) if len(sys.argv) > 1 else \
        ROOT / "build/openui-spec/spec/fixtures/1.0"
    binary = ROOT / "build/test/fixture_dump"
    library = json.loads((spec_dir / "library.json").read_text())
    custom_fns = set(library.get("schema", {}).get("functions", {}).keys())

    results = []
    for case in sorted(spec_dir.rglob("input.oui")):
        d = case.parent
        name = str(d.relative_to(spec_dir))
        expected = json.loads((d / "expected.json").read_text())
        src = case.read_text()
        if custom_fns and any(f"@{fn}(" in src for fn in custom_fns):
            results.append((name, "excluded-custom-function", "", ""))
            continue
        patch = d / "patch.oui"
        chunks = d / "chunks.json"
        try:
            if patch.exists():
                out = run_dump(binary, "merge", src.encode(), patch)
            elif chunks.exists():
                out = run_dump(binary, "chunks",
                               json.loads(chunks.read_text()), None)
            else:
                out = run_dump(binary, "batch", src.encode(), None)
        except Exception as e:  # noqa: BLE001
            results.append((name, "harness-error", str(e), ""))
            continue
        tree_s = state_s = None
        err_codes = []
        state = {}
        for line in out.splitlines():
            if line.startswith("TREE "):
                tree_s = line[5:]
            elif line.startswith("ERR "):
                err_codes.append(line[4:].split(":", 1)[0].strip())
            elif line.startswith("STATE "):
                parts = line[6:].split("\t")
                nm = parts[0]
                if len(parts) >= 3:
                    kind = int(parts[1])
                    val = parts[2]
                    state[nm] = {0: None, 1: val == "true",
                                 3: val}.get(kind, typed_state(val))
                else:
                    state[nm] = typed_state(parts[1] if len(parts) > 1 else "")
        try:
            got_root = Sexpr(tree_s).parse() if tree_s else None
        except Exception as e:  # noqa: BLE001
            results.append((name, "parse-error", str(e), tree_s or ""))
            continue
        want_root = expected.get("root")
        root_ok = got_root == want_root
        want_codes = sorted(e.get("code", "") for e in expected.get("errors", []))
        codes_ok = sorted(err_codes) == want_codes
        state_ok = True
        if "state" in expected:
            for k, v in expected["state"].items():
                if state.get(k) != v:
                    state_ok = False
                    break
        status = "pass" if root_ok else "fail"
        detail = ""
        if not root_ok:
            detail = f"want={json.dumps(want_root)[:160]} got={json.dumps(got_root)[:160]}"
        results.append((name, status, detail,
                        f"errors {'ok' if codes_ok else 'DIFF want='+str(want_codes)+' got='+str(sorted(err_codes))}"
                        f" state {'ok' if state_ok else 'DIFF'}"))

    passed = [r for r in results if r[1] == "pass"]
    for name, status, detail, extra in results:
        print(f"{status:26s} {name}  {extra}")
        if detail:
            print(f"    {detail}")
    print(f"TOTAL {len(results)} pass={len(passed)} "
          f"fail={len([r for r in results if r[1]=='fail'])} "
          f"excluded={len([r for r in results if r[1].startswith('excluded')])} "
          f"harness={len([r for r in results if r[1] in ('harness-error','parse-error')])}")
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
