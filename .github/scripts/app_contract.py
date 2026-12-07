"""Check server/api/app-contract.json against the routes the core registers.

The contract lists every endpoint the Dice!Next App calls, with the methods it
uses, and response models for the endpoints whose fields the App reads by
name. The App repository generates its Dart models from the same file and
checks that it calls nothing outside it, so a route or field removed here
breaks a test on both sides instead of breaking the App at runtime.

Run directly to list problems:  python .github/scripts/app_contract.py
"""
from __future__ import annotations

import json
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "server/src"
CONTRACT = ROOT / "server/api/app-contract.json"

METHODS = ("GET", "POST", "PUT", "PATCH", "DELETE")
SCALARS = {"string", "int", "double", "num", "bool", "map", "any"}
_REGISTER = re.compile(r"\bregisterHandler(ViaRegex)?\s*\(")
_METHOD = re.compile(r"\bdrogon\s*::\s*(Get|Post|Put|Patch|Delete)\b")
_FIELD_TYPE = re.compile(r"^(list<)?([A-Za-z]\w*)(>)?(\?)?$")


@dataclass
class Route:
    path: str
    regex: bool
    methods: set[str]  # empty: drogon accepts every method
    body: str          # source text of the registration call
    file: str
    line: int
    fields_from: list[str] = field(default_factory=list)


def _skip_literal(text: str, i: int) -> int:
    """Return the index after the string/char literal or comment starting at i."""
    if text.startswith("//", i):
        end = text.find("\n", i)
        return len(text) if end < 0 else end
    if text.startswith("/*", i):
        end = text.find("*/", i + 2)
        return len(text) if end < 0 else end + 2
    if text[i] == '"' and i > 0 and text[i - 1] == "R":
        m = re.compile(r'"([^(\s]*)\(').match(text, i)
        if m:
            end = text.find(")" + m.group(1) + '"', m.end())
            return len(text) if end < 0 else end + len(m.group(1)) + 2
    quote = text[i]
    j = i + 1
    while j < len(text) and text[j] != quote:
        j += 2 if text[j] == "\\" else 1
    return j + 1


def _call_end(text: str, open_paren: int) -> int:
    """Index of the parenthesis closing the call opened at open_paren."""
    depth, i = 0, open_paren
    while i < len(text):
        c = text[i]
        if c in "\"'" or text.startswith("//", i) or text.startswith("/*", i):
            if c == "'" and i > 0 and (text[i - 1].isalnum()):  # digit separator 1'000
                i += 1
                continue
            i = _skip_literal(text, i)
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return len(text)


def _last_top_level_arg(call: str) -> str:
    depth, start, i = 0, 0, 0
    while i < len(call):
        c = call[i]
        if c in "\"'" or call.startswith("//", i) or call.startswith("/*", i):
            if c == "'" and i > 0 and call[i - 1].isalnum():
                i += 1
                continue
            i = _skip_literal(call, i)
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif c == "," and depth == 0:
            start = i + 1
        i += 1
    return call[start:].strip()


def registered_routes(source: Path = SOURCE) -> list[Route]:
    routes = []
    for path in sorted(p for p in source.rglob("*") if p.suffix in {".h", ".cpp"}):
        text = path.read_text(encoding="utf-8", errors="replace")
        for m in _REGISTER.finditer(text):
            open_paren = m.end() - 1
            end = _call_end(text, open_paren)
            call = text[open_paren + 1:end]
            first = re.match(r'\s*"([^"]+)"', call)
            if not first or not first.group(1).startswith("/api/"):
                continue
            last = _last_top_level_arg(call)
            methods = set()
            if last.startswith("{"):
                methods = {name.upper() for name in _METHOD.findall(last)}
            routes.append(Route(first.group(1), bool(m.group(1)), methods, call,
                                path.relative_to(source).as_posix(),
                                text.count("\n", 0, m.start()) + 1))
    return routes


def template(path: str) -> str:
    """'/api/x/{id}' and drogon's '/api/x/{1}' both become '/api/x/{}'."""
    return re.sub(r"\{[^}]*\}", "{}", path)


def find_routes(routes: list[Route], path: str) -> list[Route]:
    want = template(path)
    sample = want.replace("{}", "x")
    found = []
    for route in routes:
        if route.regex:
            if re.fullmatch(route.path, sample):
                found.append(route)
        elif template(route.path) == want:
            found.append(route)
    return found


def _type_problems(where: str, type_name: str, models: dict) -> list[str]:
    m = _FIELD_TYPE.match(type_name)
    if not m or bool(m.group(1)) != bool(m.group(3)):
        return [f"{where}: type '{type_name}' is not valid"]
    base = m.group(2)
    if base not in SCALARS and base not in models:
        return [f"{where}: type '{base}' is neither a scalar nor a model"]
    return []


def check(contract: dict, routes: list[Route], source_root: Path = ROOT) -> list[str]:
    problems = []
    models = contract.get("models", {})
    for name, model in models.items():
        for key, type_name in model.get("fields", {}).items():
            problems += _type_problems(f"model {name}.{key}", type_name, models)
    seen = set()
    for endpoint in contract.get("endpoints", []):
        path = endpoint["path"]
        methods = endpoint.get("methods", [])
        if (path, tuple(methods)) in seen:
            problems.append(f"{path}: listed twice")
        seen.add((path, tuple(methods)))
        bad = [m for m in methods if m not in METHODS]
        if bad or not methods:
            problems.append(f"{path}: methods must be a non-empty subset of {METHODS}")
            continue
        found = find_routes(routes, path)
        if not found:
            problems.append(f"{path}: the core registers no such route")
            continue
        for method in methods:
            if not any(not r.methods or method in r.methods for r in found):
                allowed = sorted(set().union(*(r.methods for r in found)))
                problems.append(f"{method} {path}: the core route accepts only {allowed}")
        response = endpoint.get("response")
        if response is None:
            continue
        model_name = re.sub(r"^list<(\w+)>$", r"\1", response)
        model = models.get(model_name)
        if model is None:
            problems.append(f"{path}: response model '{response}' is not defined")
            continue
        # Field names must appear as string literals in the handler or in the
        # files the model (or a model nesting it) names as its builders.
        texts = [r.body for r in found]
        problems += _field_problems(path, model_name, models, texts, source_root, set())
    return problems


def _field_problems(path: str, name: str, models: dict, texts: list[str],
                    source_root: Path, visiting: set[str]) -> list[str]:
    if name in visiting:
        return []
    visiting = visiting | {name}
    model = models[name]
    problems, texts = [], list(texts)
    for extra in model.get("sources", []):
        extra_path = source_root / extra
        if not extra_path.is_file():
            problems.append(f"model {name}: source '{extra}' does not exist")
            continue
        texts.append(extra_path.read_text(encoding="utf-8", errors="replace"))
    blob = "\n".join(texts)
    for key, type_name in model.get("fields", {}).items():
        if f'"{key}"' not in blob:
            problems.append(f"{path}: response field '{key}' of {name} "
                            "is not produced by the handler")
        m = _FIELD_TYPE.match(type_name)
        if m and m.group(2) in models:
            problems += _field_problems(path, m.group(2), models, texts, source_root, visiting)
    return problems


def load_contract(path: Path = CONTRACT) -> dict:
    return json.loads(path.read_text(encoding="utf-8"))


def main() -> int:
    problems = check(load_contract(), registered_routes())
    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
