"""Enforce repository C++ source policies that are not covered by clang-format."""
import argparse
from pathlib import Path
import re

DISALLOWED_CPP_EXTENSIONS = frozenset({
    ".h",
    ".hh",
    ".hxx",
    ".h++",
    ".cc",
    ".cxx",
    ".c++",
    ".ipp",
    ".tpp",
    ".inl",
    ".ixx",
    ".cppm",
})

SCAN_DIRS = ("src", "tests", "tools", "benchmarks", "verification")

MATCHING_PATH_FILES = (
    "src/book.hpp",
    "src/book.cpp",
    "src/engine.hpp",
    "src/engine.cpp",
    "src/order_check.hpp",
    "src/protocol.hpp",
    "src/spsc_queue.hpp",
    "src/types.hpp",
)

# Match raw strings, comments, string literals, numeric literals (including
# C++14 digit separators like 1'000), char literals, or identifiers.
CPP_TOKEN_RE = re.compile(
    r'R"(?P<raw_delim>[^\s()\\]{0,16})\(.*?\)(?P=raw_delim)"'
    r"|//[^\n]*"
    r"|/\*.*?\*/"
    r'|"(?:\\.|[^"\\])*"'
    r"|(?P<number>0[xXbB][0-9A-Fa-f']+|[0-9][0-9A-Za-z_']*)"
    r"|'(?:\\.|[^'\\])*'"
    r"|(?P<ident>[A-Za-z_][A-Za-z0-9_]*)",
    re.DOTALL,
)

CASSERT_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"](cassert|assert\.h)[>"]')


def strip_comments_and_literals(source: str) -> str:
    """Replace comments and string/char literals with spaces while preserving lines."""
    def replace(match: re.Match[str]) -> str:
        if match.group("ident") is not None or match.group("number") is not None:
            return match.group(0)
        text = match.group(0)
        if "\n" in text:
            return "\n" * text.count("\n")
        return " "

    return CPP_TOKEN_RE.sub(replace, source)


def iter_identifiers(source: str):
    """Yield (line_number, identifier, prefix, suffix) outside comments and literals."""
    cleaned = strip_comments_and_literals(source)
    for line_no, line in enumerate(cleaned.splitlines(), 1):
        for match in re.finditer(r"\b([A-Za-z_][A-Za-z0-9_]*)\b", line):
            yield line_no, match.group(1), line[:match.start()], line[match.end():]


def check_extensions(repo_root: Path) -> list[str]:
    errors: list[str] = []
    for dirname in SCAN_DIRS:
        base = repo_root / dirname
        if not base.exists():
            continue
        for path in sorted(base.rglob("*")):
            if not path.is_file():
                continue
            rel = path.relative_to(repo_root)
            if any(part.startswith(".") for part in rel.parts):
                continue
            if path.suffix.lower() in DISALLOWED_CPP_EXTENSIONS:
                errors.append(
                    f"{rel}: disallowed C++ file extension '{path.suffix}'; "
                    "use '.hpp' for headers or '.cpp' for implementation files"
                )
    return errors


def check_src_policies(repo_root: Path) -> list[str]:
    errors: list[str] = []
    src_dir = repo_root / "src"
    matching_set = {Path(p) for p in MATCHING_PATH_FILES}

    for path in sorted(src_dir.rglob("*")):
        if not path.is_file() or path.suffix not in {".hpp", ".cpp"}:
            continue
        rel = path.relative_to(repo_root)
        text = path.read_text(encoding="utf-8")

        for line_no, line in enumerate(text.splitlines(), 1):
            if CASSERT_INCLUDE_RE.match(line):
                errors.append(
                    f"{rel}:{line_no}: do not include <cassert> or <assert.h> in src/; "
                    "use C++26 contracts ('pre', 'post', 'contract_assert') instead"
                )

        is_matching = rel in matching_set
        for line_no, ident, prefix, suffix in iter_identifiers(text):
            if ident == "throw":
                errors.append(
                    f"{rel}:{line_no}: project code must not use 'throw'; "
                    "return errors as values (std::expected, std::optional, or status enum)"
                )
            elif (
                ident == "assert"
                and suffix.lstrip().startswith("(")
                and not prefix.rstrip().endswith((".", "->"))
            ):
                errors.append(
                    f"{rel}:{line_no}: do not use C 'assert(...)' in src/ "
                    "(stripped by -DNDEBUG in release targets); "
                    "use C++26 contracts ('pre', 'post', 'contract_assert') instead"
                )
            elif is_matching and ident == "virtual":
                errors.append(
                    f"{rel}:{line_no}: matching path must not use 'virtual'; "
                    "use direct calls, templates, or std::variant"
                )
            elif is_matching and ident in {"dynamic_cast", "typeid"}:
                errors.append(
                    f"{rel}:{line_no}: matching path must not use RTTI ('{ident}'); "
                    "use static types or std::variant"
                )
    return errors


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=Path(__file__).resolve().parent.parent,
        help="Repository root directory",
    )
    args = parser.parse_args()
    errors = check_extensions(args.repo_root) + check_src_policies(args.repo_root)
    if errors:
        raise SystemExit("\n".join(errors))


if __name__ == "__main__":
    main()
