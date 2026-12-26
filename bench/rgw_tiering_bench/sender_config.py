# SPDX-License-Identifier: LGPL-2.1-or-later
"""Patch native_module_path and socket_path in sender/postrequest.lua."""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
from pathlib import Path

_TRUSTED_BLOCK_RE = re.compile(
    r"(-- BEGIN TRUSTED CONFIG\s*\n)(.*?)(\n[ \t]*-- END TRUSTED CONFIG)",
    re.DOTALL,
)
_CFG_TABLE_RE = re.compile(
    r"([ \t]*local\s+cfg\s*=\s*\{\s*\n)(.*?)(\n[ \t]*\})",
    re.DOTALL,
)


def validate_lua_path(name: str, value: str) -> None:
    """Reject empty-relative paths or characters that would break Lua string literals."""
    if not value:
        return
    if not value.startswith("/") or any(ch in value for ch in ('"', "\\", "\n", "\r")):
        raise ValueError(
            f"{name} must be an absolute path and must not contain quotes, backslashes, "
            f"or newlines: {value!r}"
        )


def _validate_plain_string_key(block: str, key: str) -> re.Pattern[str]:
    matches = re.findall(rf"^[ \t]*(?:local\s+)?{re.escape(key)}\s*=", block, re.MULTILINE)
    if len(matches) != 1:
        raise RuntimeError(
            f"expected exactly 1 assignment of {key} in config block, got {len(matches)}"
        )
    # Require a single plain quoted string literal (no concatenation or escapes).
    pattern = re.compile(
        rf'^([ \t]*)(local\s+)?{re.escape(key)}\s*=\s*"[^"\\]*"([ \t]*,?[ \t]*(?:--.*)?)$',
        re.MULTILINE,
    )
    if pattern.search(block) is None:
        raise RuntimeError(f"expected plain quoted string assignment for {key}")
    return pattern


def _replace_key(block: str, key: str, new_val: str) -> str:
    pattern = _validate_plain_string_key(block, key)

    def _repl(match: re.Match[str]) -> str:
        indent, local_kw, suffix = match.group(1), match.group(2) or "", match.group(3)
        return f'{indent}{local_kw}{key} = "{new_val}"{suffix}'

    updated, count = pattern.subn(_repl, block, count=1)
    if count != 1:
        raise RuntimeError(f"expected plain quoted string assignment for {key}")
    return updated


def patch_sender_config_text(content: str, mod_path: str, sock_path: str) -> str:
    """Return content with native_module_path and socket_path updated inside the config block."""
    if mod_path != "-":
        validate_lua_path("native_module_path", mod_path)
    if sock_path != "-":
        validate_lua_path("socket_path", sock_path)

    trusted_matches = list(_TRUSTED_BLOCK_RE.finditer(content))
    cfg_matches = list(_CFG_TABLE_RE.finditer(content))
    all_matches = trusted_matches + cfg_matches
    if len(all_matches) != 1:
        raise RuntimeError(
            f"expected exactly 1 TRUSTED CONFIG or local cfg block, found {len(all_matches)}"
        )
    match = all_matches[0]

    block = match.group(2)
    # Validate both values in the config block even when one is left unchanged ("-").
    _validate_plain_string_key(block, "native_module_path")
    _validate_plain_string_key(block, "socket_path")
    if mod_path != "-":
        block = _replace_key(block, "native_module_path", mod_path)
    if sock_path != "-":
        block = _replace_key(block, "socket_path", sock_path)
    return content[: match.start(2)] + block + content[match.end(2) :]


def _verify_lua_syntax(path: Path) -> None:
    luac_bin = shutil.which("luac")
    if luac_bin is not None:
        res = subprocess.run([luac_bin, "-p", "--", str(path)], capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f"patched Lua file failed syntax check: {res.stderr.strip()}")
        return
    lua_bin = shutil.which("lua")
    if lua_bin is None:
        return
    with path.open("rb") as fh:
        res = subprocess.run(
            [lua_bin, "-e", 'local s = io.read("*a"); local f, e = load(s); assert(f, e)'],
            stdin=fh,
            capture_output=True,
            text=True,
        )
    if res.returncode != 0:
        raise RuntimeError(f"patched Lua file failed syntax check: {res.stderr.strip()}")


def patch_sender_config_file(lua_file: str | Path, mod_path: str, sock_path: str) -> None:
    """Patch a postrequest.lua file in place and verify syntax if lua is available."""
    path = Path(lua_file)
    content = path.read_text(encoding="utf-8")
    updated = patch_sender_config_text(content, mod_path, sock_path)
    path.write_text(updated, encoding="utf-8")
    _verify_lua_syntax(path)


def main(argv: list[str] | None = None) -> int:
    args = sys.argv[1:] if argv is None else argv
    if len(args) < 3:
        sys.stderr.write("Usage: sender_config <lua_file> <module_path|-> <socket_path|->\n")
        return 2
    lua_file, mod_path, sock_path = args[0], args[1], args[2]
    try:
        patch_sender_config_file(lua_file, mod_path, sock_path)
    except ValueError as exc:
        sys.stderr.write(f"Error: {exc}\n")
        return 2
    except (OSError, RuntimeError) as exc:
        sys.stderr.write(f"Error: {exc}\n")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
