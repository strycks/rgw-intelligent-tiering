# SPDX-License-Identifier: LGPL-2.1-or-later
"""Verify that docs/configuration.md matches the keys accepted by every config parser."""

from pathlib import Path
import re
import sys


def section_keys(doc: str, heading: str) -> list[str]:
    match = re.search(rf"^## {re.escape(heading)}\n(.*?)(?=^## |\Z)", doc, re.S | re.M)
    if not match:
        raise AssertionError(f"missing section '## {heading}' in docs/configuration.md")
    keys = []
    for line in match.group(1).splitlines():
        row = re.match(r"^\|\s*`([^`]+)`\s*\|", line)
        if row:
            keys.append(row.group(1))
    return keys


def source(path: Path) -> str:
    comments = r"--\[\[.*?\]\]|--[^\n]*" if path.suffix == ".lua" else r"/\*.*?\*/|//[^\n]*"
    quoted = r"""("(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*')"""
    return re.sub(quoted + "|" + comments, lambda m: m[1] or " ", path.read_text(), flags=re.S)


def optional_keys(text: str) -> set[str]:
    return set(re.findall(r'\.\s*optional\s*\(\s*"([^"]+)"', text))


def agent_parser_keys(root: Path) -> set[str]:
    keys = optional_keys(source(root / "agent/src/config.cc"))
    config_h = source(root / "agent/include/tiering/agent/config.h")
    ranges = re.search(r"kRanges\s*\[\s*\]\s*=\s*\{(.*?)\}\s*;", config_h, re.S)
    assert ranges, "kRanges not found in agent config.h"
    keys.update(re.findall(r'\{\s*"([^"]+)"', ranges.group(1)))
    return keys


def policy_parser_keys(root: Path) -> tuple[set[str], set[str]]:
    text = source(root / "core/src/policy_json.cc")
    loop = re.search(r"for\s*\(\s*const\s+auto\s*&\s*entry\s*:\s*tiers\s*\)", text)
    assert loop, "tier loop not found in core/src/policy_json.cc"
    return optional_keys(text[:loop.start()]), optional_keys(text[loop.end():])


def ingress_parser_keys(root: Path) -> set[str]:
    return optional_keys(source(root / "ingress/src/config.cc"))


def transitiond_parser_keys(root: Path) -> set[str]:
    text = source(root / "transitiond/daemon/config.cc")
    block = re.search(r"k_allowed_keys\s*=\s*\{(.*?)\}\s*;", text, re.S)
    assert block, "k_allowed_keys not found in transitiond/daemon/config.cc"
    return set(re.findall(r'"([^"]+)"', block.group(1)))


def sender_parser_keys(root: Path) -> set[str]:
    text = source(root / "sender/postrequest.lua")
    block = re.search(r"local\s+cfg\s*=\s*\{(.*?)\}", text, re.S)
    assert block, "local cfg not found in sender/postrequest.lua"
    keys = set(re.findall(r"(?:^|[,;])\s*([A-Za-z_]\w*)\s*=", block.group(1)))
    native = source(root / "sender/rgw_tiering_sender.c")
    field = r'(?:read_string|lua_getfield)\s*\(\s*state\s*,\s*2\s*,\s*"([^"]+)"'
    return keys.union(re.findall(field, native))


def main() -> int:
    root = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[1]
    doc = (root / "docs/configuration.md").read_text()
    policy_keys, tier_keys = policy_parser_keys(root)
    expected = {
        "Agent": agent_parser_keys(root),
        "Policy": policy_keys,
        "Policy tiers": tier_keys,
        "Ingress": ingress_parser_keys(root),
        "Transitiond": transitiond_parser_keys(root),
        "Sender": sender_parser_keys(root),
    }

    errors = []
    for heading, parser_keys in expected.items():
        doc_list = section_keys(doc, heading)
        if len(doc_list) != len(set(doc_list)):
            seen = set()
            dups = sorted({k for k in doc_list if k in seen or seen.add(k)})
            errors.append(f"{heading}: duplicate documented keys: {dups}")
        doc_keys = set(doc_list)
        missing = sorted(parser_keys - doc_keys)
        extra = sorted(doc_keys - parser_keys)
        if missing:
            errors.append(f"{heading}: missing from docs/configuration.md: {missing}")
        if extra:
            errors.append(f"{heading}: documented but not accepted by parser: {extra}")

    if errors:
        for line in errors:
            print(line, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
