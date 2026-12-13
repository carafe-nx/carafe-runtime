#!/usr/bin/env python3
import argparse
from bisect import bisect_right
import os
from pathlib import Path, PurePosixPath
import re
import subprocess


MODULE_GROUPS = ("modules", "extensions")
C_SUFFIXES = {".c", ".h", ".cc", ".cpp", ".cxx", ".hpp", ".hxx", ".inc", ".s"}
SKIP_DIRECTORIES = {".git", ".cache", ".idea", ".vscode", "__pycache__", "build", "out"}
TRIGRAPHS = dict(zip("=/'()!<>-", "#\\^[]|{}~"))
SPLICE = re.compile(r"\\\n")
TOKEN = re.compile(
    r"(?P<comment>//[^\n]*|/\*[\s\S]*?(?:\*/|\Z))"
    r'''|"(?:(?:\\[^\n])|[^"\\\n])*"|'(?:(?:\\[^\n])|[^'\\\n])*' '''
    .rstrip()
)
INCLUDE = re.compile(r'^[^\S\n]*(?:#|%:)[^\S\n]*include(?:_next)?[^\S\n]*["<]([^"<>\n]+)[">]', re.M)


def project_files(root):
    try:
        result = subprocess.run(
            ["git", "-C", root, "ls-files", "-z", "--cached", "--others", "--exclude-standard"],
            check=True,
            capture_output=True,
        )
    except (OSError, subprocess.CalledProcessError):
        for directory, children, names in os.walk(root):
            children[:] = sorted(set(children) - SKIP_DIRECTORIES)
            for name in sorted(names):
                yield Path(directory) / name
    else:
        for name in sorted(set(result.stdout.split(b"\0")) - {b""}):
            yield root / os.fsdecode(name)


def read_text(file):
    data = file.read_bytes()
    if data.startswith((b"\xff\xfe", b"\xfe\xff")):
        return data.decode("utf-16")
    if b"\0" in data:
        return None
    return data.decode("utf-8-sig", errors="surrogateescape")


def module_owner(root, relative):
    parts = relative.parts
    if len(parts) >= 4 and parts[0] == "src" and parts[1] in MODULE_GROUPS:
        return parts[:3]
    if len(parts) >= 3 and parts[0] == "src" and parts[1] in {"core", "wine_bridge"}:
        return parts[:2]
    if len(parts) == 2 and parts[0] == "src" and parts[1] == "main.c":
        return ("src", "main")
    if len(parts) >= 4 and parts[0] == "tests" and parts[1] == "unit":
        unit_name = parts[2]
        if unit_name in {"core", "wine_bridge"}:
            return ("src", unit_name)
        for group in MODULE_GROUPS:
            if (root / "src" / group / unit_name).is_dir():
                return ("src", group, unit_name)
        return parts[:3]
    if len(parts) >= 2 and parts[0] == "tests":
        return parts[:2]
    return None


def translation_lines(source):
    source = re.sub(r"\?\?([=/'()!<>-])", lambda match: TRIGRAPHS[match[1]], source)
    segments = []
    removed_offsets = []
    previous = 0
    length = 0
    for splice in SPLICE.finditer(source):
        segments.append(source[previous:splice.start()])
        length += splice.start() - previous
        removed_offsets.append(length)
        previous = splice.end()
    segments.append(source[previous:])
    translated = "".join(segments)
    newlines = [match.end() for match in re.finditer("\n", translated)]

    def line_number(index):
        return 1 + bisect_right(newlines, index) + bisect_right(removed_offsets, index)

    return translated, line_number


def private_module(root, file, owner, header):
    header = PurePosixPath(header.replace("\\", "/"))
    if "internal" not in header.parts:
        return None
    bases = (
        file.parent, root.joinpath(*owner), root / "src", root,
        *(root / "src" / group for group in MODULE_GROUPS),
    )
    for base in bases:
        candidate = (base / header).resolve()
        if not candidate.is_relative_to(root):
            continue
        relative = candidate.relative_to(root)
        included_owner = module_owner(root, relative)
        if (
            included_owner
            and len(relative.parts) > len(included_owner)
            and relative.parts[len(included_owner)] == "internal"
            and owner != included_owner
        ):
            return "/".join(included_owner)
        if candidate.is_file():
            return None
    return None


def check_source(root, file, relative, source):
    owner = module_owner(root, relative)
    check_comments = relative.suffix.lower() == ".c" and relative.parts[0] in {"src", "tests"}
    if not check_comments and (not owner or relative.suffix.lower() not in C_SUFFIXES):
        return
    source, line_number = translation_lines(source.replace("\r\n", "\n").replace("\r", "\n"))
    without_comments = []
    previous = 0
    for token in TOKEN.finditer(source):
        if token.lastgroup != "comment":
            continue
        if check_comments:
            yield line_number(token.start()), "comments are not allowed in C implementation files"
        without_comments.append(source[previous:token.start()])
        without_comments.append(re.sub(r"[^\n]", " ", token[0]))
        previous = token.end()
    if owner:
        without_comments.append(source[previous:])
        for include in INCLUDE.finditer("".join(without_comments)):
            foreign = private_module(root, file, owner, include[1])
            if foreign:
                yield line_number(include.start(1)), f"include of {foreign}/internal: {include[1]}"


def main():
    parser = argparse.ArgumentParser(description="Check Carafe source boundaries and line endings")
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    root = parser.parse_args().root.resolve()
    failed = False
    for file in project_files(root):
        if file.suffix.lower() == ".patch" or file.is_symlink() or not file.is_file():
            continue
        relative = file.relative_to(root)
        try:
            source = read_text(file)
        except (OSError, UnicodeError) as error:
            print(f"{relative.as_posix()}:1: {error}")
            failed = True
            continue
        if source is None:
            continue
        diagnostics = [
            (line, "non-LF line ending")
            for line, match in enumerate(re.finditer(r"\r\n?|\n", source), 1)
            if match[0] != "\n"
        ]
        diagnostics.extend(check_source(root, file, relative, source))
        for line, message in sorted(diagnostics):
            print(f"{relative.as_posix()}:{line}: {message}")
            failed = True
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
