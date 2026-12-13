#!/usr/bin/env python3
import argparse
from bisect import bisect_right
import json
import os
from pathlib import Path
import re
import subprocess


METRICS = ("file_length", "function_length", "max_nesting", "single_letter_vars")
MAX_FILE_LINES = 500
MAX_FUNCTION_LINES = 60
MAX_NESTING_DEPTH = 3
SKIP_DIRECTORIES = {".git", ".cache", ".idea", ".vscode", "__pycache__", "build", "out"}
SOURCE_SUFFIXES = {".c", ".h"}

COMMENT_OR_STRING = re.compile(
    r"//[^\n]*"
    r"|/\*[\s\S]*?(?:\*/|\Z)"
    r'|"(?:\\[^\n]|[^"\\\n])*"'
    r"|'(?:\\[^\n]|[^'\\\n])*'"
)
PREPROCESSOR_LINE = re.compile(r"^[^\S\n]*#(?:[^\n]|\\\n)*", re.M)
IDENTIFIER = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")

TYPE_PREFIX_KEYWORDS = (
    "void", "char", "short", "int", "long", "float", "double", "signed", "unsigned",
    "bool", "_Bool", "const", "volatile", "static", "extern", "register", "auto",
    "struct", "union", "enum", "size_t", "ssize_t", "ptrdiff_t", "intptr_t", "uintptr_t",
    "uint8_t", "uint16_t", "uint32_t", "uint64_t",
    "int8_t", "int16_t", "int32_t", "int64_t",
    "RuntimeStatus", "NTSTATUS", "HANDLE", "DWORD", "ULONG", "LONG",
    "BOOL", "BOOLEAN", "BYTE", "WORD", "WCHAR", "CHAR", "HWND", "HDC",
)
TYPE_TOKEN = (
    r"(?:const|volatile|static|extern|register|unsigned|signed|long|short)\s+"
)
BASE_TYPE = (
    r"(?:struct\s+[A-Za-z_][A-Za-z0-9_]*|union\s+[A-Za-z_][A-Za-z0-9_]*|enum\s+[A-Za-z_][A-Za-z0-9_]*"
    r"|(?:" + "|".join(TYPE_PREFIX_KEYWORDS) + r")\b"
    r"|[A-Z][A-Za-z0-9_]*(?:_[A-Za-z0-9_]+)*"
    r"|[a-z][a-z0-9_]*_t\b)"
)
LOCAL_DECL_STMT = re.compile(
    r"(?:^|[;{}(])\s*"
    r"(?:" + TYPE_TOKEN + r")*"
    + BASE_TYPE
    + r"(\s+(?:[^;{}()]|\([^;{}()]*\))*)(?=[;)])",
    re.M,
)
DECLARATOR_NAME = re.compile(r"(?:^|,)\s*(?:\*\s*|\bconst\b\s*|\brestrict\b\s*)*([A-Za-z_][A-Za-z0-9_]*)\s*(?=[=,\[\s]|$)")


def list_source_files(root):
    try:
        result = subprocess.run(
            ["git", "-C", root, "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--", "src"],
            check=True,
            capture_output=True,
        )
    except (OSError, subprocess.CalledProcessError):
        src_root = root / "src"
        for directory, children, names in os.walk(src_root):
            children[:] = sorted(set(children) - SKIP_DIRECTORIES)
            for name in sorted(names):
                path = Path(directory) / name
                if path.suffix.lower() in SOURCE_SUFFIXES and path.is_file() and not path.is_symlink():
                    yield path
        return
    for raw_name in sorted(set(result.stdout.split(b"\0")) - {b""}):
        path = root / os.fsdecode(raw_name)
        if path.suffix.lower() in SOURCE_SUFFIXES and path.is_file() and not path.is_symlink():
            yield path


def read_normalized_text(file_path):
    raw_bytes = file_path.read_bytes()
    if b"\0" in raw_bytes:
        return None
    text = raw_bytes.decode("utf-8-sig", errors="surrogateescape")
    return text.replace("\r\n", "\n").replace("\r", "\n")


def mask_non_code(source):
    def blank_keep_newlines(match):
        return re.sub(r"[^\n]", " ", match[0])

    masked = COMMENT_OR_STRING.sub(blank_keep_newlines, source)
    return PREPROCESSOR_LINE.sub(blank_keep_newlines, masked)


def build_line_lookup(text):
    newlines = [match.end() for match in re.finditer("\n", text)]

    def line_at(offset):
        return 1 + bisect_right(newlines, offset)

    return line_at


def find_matching_paren(text, close_index):
    depth = 0
    index = close_index
    while index >= 0:
        character = text[index]
        if character == ")":
            depth += 1
        elif character == "(":
            depth -= 1
            if depth == 0:
                return index
        index -= 1
    return -1


def extract_function_name(masked, open_paren_index):
    prefix = masked[:open_paren_index].rstrip()
    matches = list(IDENTIFIER.finditer(prefix))
    if not matches:
        return "<anonymous>"
    return matches[-1][0]


def is_initializer_brace(masked, brace_index):
    index = brace_index - 1
    while index >= 0 and masked[index].isspace():
        index -= 1
    if index < 0:
        return False
    if masked[index] in "=(,[{:":
        return True
    if masked[index] != ")":
        return False
    open_paren = find_matching_paren(masked, index)
    if open_paren < 0:
        return False
    before = open_paren - 1
    while before >= 0 and masked[before].isspace():
        before -= 1
    if before < 0:
        return True
    if masked[before].isalnum() or masked[before] == "_":
        word_start = before
        while word_start >= 0 and (masked[word_start].isalnum() or masked[word_start] == "_"):
            word_start -= 1
        keyword = masked[word_start + 1:before + 1]
        return keyword in {"return", "case"}
    return masked[before] in "=(,[{:;?+-*/%&|^~!<>="


def parse_functions(masked, line_at):
    functions = []
    brace_depth = 0
    current_function = None
    initializer_depths = set()
    control_depth = 0

    for index, character in enumerate(masked):
        if character == "{":
            if brace_depth == 0:
                previous = index - 1
                while previous >= 0 and masked[previous].isspace():
                    previous -= 1
                if previous >= 0 and masked[previous] == ")":
                    open_paren = find_matching_paren(masked, previous)
                    if open_paren >= 0:
                        func_name = extract_function_name(masked, open_paren)
                        current_function = {
                            "name": func_name,
                            "params_span": (open_paren + 1, previous),
                            "body_start": index + 1,
                            "body_end": index + 1,
                            "start_line": line_at(index),
                            "end_line": line_at(index),
                            "max_nesting": 0,
                            "deepest_line": line_at(index),
                        }
                        control_depth = 0
            elif current_function is not None:
                if is_initializer_brace(masked, index) or brace_depth in initializer_depths:
                    initializer_depths.add(brace_depth + 1)
                else:
                    control_depth += 1
                    if control_depth > current_function["max_nesting"]:
                        current_function["max_nesting"] = control_depth
                        current_function["deepest_line"] = line_at(index)
            brace_depth += 1
        elif character == "}":
            if brace_depth == 0:
                continue
            if current_function is not None:
                if brace_depth in initializer_depths:
                    initializer_depths.discard(brace_depth)
                elif brace_depth > 1:
                    control_depth = max(0, control_depth - 1)
                elif brace_depth == 1:
                    current_function["body_end"] = index
                    current_function["end_line"] = line_at(index)
                    functions.append(current_function)
                    current_function = None
                    control_depth = 0
                    initializer_depths.clear()
            brace_depth -= 1

    return functions


def find_single_letter_params(masked, functions, line_at):
    violations = []
    for function in functions:
        start_offset, end_offset = function["params_span"]
        params_text = masked[start_offset:end_offset]
        if not params_text.strip() or params_text.strip() == "void":
            continue
        cursor = 0
        for part in params_text.split(","):
            part_offset = start_offset + cursor
            cursor += len(part) + 1
            cleaned = re.sub(r"\[[^\]]*\]", "", part).strip()
            if not cleaned or cleaned == "...":
                continue
            matches = list(IDENTIFIER.finditer(cleaned))
            if not matches:
                continue
            param_match = matches[-1]
            param_name = param_match[0]
            if len(param_name) == 1 and param_name.isalpha():
                line = line_at(part_offset + part.find(param_name))
                violations.append((line, f"single-letter parameter '{param_name}' in '{function['name']}'"))
    return violations


def split_top_level_declarators(text):
    parts = []
    paren_depth = 0
    bracket_depth = 0
    brace_depth = 0
    start = 0
    for index, character in enumerate(text):
        if character == "(":
            paren_depth += 1
        elif character == ")" and paren_depth > 0:
            paren_depth -= 1
        elif character == "[":
            bracket_depth += 1
        elif character == "]" and bracket_depth > 0:
            bracket_depth -= 1
        elif character == "{":
            brace_depth += 1
        elif character == "}" and brace_depth > 0:
            brace_depth -= 1
        elif character == "," and paren_depth == 0 and bracket_depth == 0 and brace_depth == 0:
            parts.append((start, text[start:index]))
            start = index + 1
    parts.append((start, text[start:]))
    return parts


def find_single_letter_locals(masked, functions, line_at):
    violations = []
    for function in functions:
        body = masked[function["body_start"]:function["body_end"]]
        body_offset = function["body_start"]
        for match in LOCAL_DECL_STMT.finditer(body):
            decl_list = match.group(1)
            decl_offset = body_offset + match.start(1)
            prefix_text = body[match.start():match.start(1)]
            if "return" in prefix_text or "typedef" in prefix_text:
                continue
            for part_start, part in split_top_level_declarators(decl_list):
                head = part.split("=", 1)[0]
                name_match = DECLARATOR_NAME.match(head)
                if not name_match:
                    continue
                variable_name = name_match.group(1)
                if len(variable_name) == 1 and variable_name.isalpha():
                    line = line_at(decl_offset + part_start + name_match.start(1))
                    violations.append((line, f"single-letter variable '{variable_name}'"))
    return violations


def analyze_file(file_path, relative_path):
    source = read_normalized_text(file_path)
    results = {metric: [] for metric in METRICS}
    if source is None:
        return results

    is_c_file = relative_path.suffix.lower() == ".c"
    line_count = source.count("\n") + (0 if not source or source.endswith("\n") else 1)
    file_excess = max(0, line_count - MAX_FILE_LINES) if is_c_file else 0
    if file_excess > 0:
        results["file_length"].append(
            (MAX_FILE_LINES + 1, f"file has {line_count} lines (limit {MAX_FILE_LINES})")
        )

    masked = mask_non_code(source)
    line_at = build_line_lookup(masked)
    functions = parse_functions(masked, line_at)

    for function in functions:
        length = function["end_line"] - function["start_line"] + 1
        if length > MAX_FUNCTION_LINES:
            results["function_length"].append(
                (function["start_line"], f"function '{function['name']}' has {length} lines (limit {MAX_FUNCTION_LINES})")
            )
        if function["max_nesting"] > MAX_NESTING_DEPTH:
            results["max_nesting"].append(
                (function["deepest_line"], f"nesting depth {function['max_nesting']} in '{function['name']}' (limit {MAX_NESTING_DEPTH})")
            )

    if is_c_file:
        param_violations = find_single_letter_params(masked, functions, line_at)
        param_keys = {(line, msg.split("'")[1]) for line, msg in param_violations}
        local_violations = [
            (line, msg)
            for line, msg in find_single_letter_locals(masked, functions, line_at)
            if (line, msg.split("'")[1]) not in param_keys
        ]
        var_violations = sorted(set(param_violations + local_violations))
        results["single_letter_vars"].extend(var_violations)

    return results, file_excess


def metric_count(analysis, file_excess, metric):
    if metric == "file_length":
        return file_excess
    return len(analysis[metric])


def build_baseline(root):
    baseline = {}
    for file_path in list_source_files(root):
        relative = file_path.relative_to(root).as_posix()
        analysis, file_excess = analyze_file(file_path, file_path.relative_to(root))
        counts = {
            metric: metric_count(analysis, file_excess, metric)
            for metric in METRICS
            if metric_count(analysis, file_excess, metric) > 0
        }
        if counts:
            baseline[relative] = counts
    return baseline


def check_against_baseline(root, baseline):
    failed = False
    for file_path in list_source_files(root):
        relative = file_path.relative_to(root)
        relative_key = relative.as_posix()
        analysis, file_excess = analyze_file(file_path, relative)
        allowed_counts = baseline.get(relative_key, {})

        for metric in METRICS:
            violations = analysis[metric]
            actual = metric_count(analysis, file_excess, metric)
            allowed = allowed_counts.get(metric, 0)
            if actual > allowed:
                failed = True
                for line, message in violations:
                    print(f"{relative_key}:{line}: [{metric}] {message} (count={actual}, baseline={allowed})")
    return failed


def main():
    parser = argparse.ArgumentParser(description="Enforce Clean Code ratchet quality checks on src/")
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument(
        "--baseline",
        type=Path,
        default=Path(__file__).resolve().with_name("quality-baseline.json"),
    )
    parser.add_argument("--update-baseline", action="store_true", help="Regenerate quality-baseline.json")
    arguments = parser.parse_args()

    root = arguments.root.resolve()
    baseline_path = arguments.baseline.resolve()

    if arguments.update_baseline:
        baseline = build_baseline(root)
        serialized = json.dumps(baseline, indent=2, sort_keys=True) + "\n"
        baseline_path.write_bytes(serialized.encode("utf-8"))
        return 0

    if not baseline_path.is_file():
        print(f"Missing baseline file: {baseline_path}")
        return 1

    baseline = json.loads(baseline_path.read_text(encoding="utf-8"))
    return int(check_against_baseline(root, baseline))


if __name__ == "__main__":
    raise SystemExit(main())
