#!/usr/bin/env python3
"""Generate idf.py clang-check arguments from the repository root .clang-tidy."""

import argparse
import configparser
from pathlib import Path
import re
import shlex
import sys

import yaml


def load_exclude_regex(config_file: Path) -> str:
    with config_file.open(encoding='utf-8') as f:
        config = yaml.safe_load(f)
    if not isinstance(config, dict):
        raise ValueError(f'Expected mapping in {config_file}')
    exclude_regex = config.get('ExcludeHeaderFilterRegex')
    if not isinstance(exclude_regex, str) or not exclude_regex:
        raise ValueError(f'Missing non-empty ExcludeHeaderFilterRegex in {config_file}')
    re.compile(exclude_regex)
    return exclude_regex


def validate_submodules(root_dir: Path, exclude_regex: str) -> None:
    """Fail if any .gitmodules path is not covered by ExcludeHeaderFilterRegex.

    Keeps the hand-maintained exclusion list from drifting when new submodules
    are added, without introducing a second source of truth.
    """
    gitmodules = root_dir / '.gitmodules'
    if not gitmodules.is_file():
        return  # e.g. source tarball without submodule metadata
    parser = configparser.ConfigParser(interpolation=None)
    parser.read(gitmodules, encoding='utf-8')
    rx = re.compile(exclude_regex)
    missing = []
    for section in parser.sections():
        path = parser.get(section, 'path', fallback=None)
        if path is None:
            continue
        # Probe with a neutral prefix so matches cannot come from the
        # checkout path itself.
        if not rx.search(f'/repo/{path}/file.c'):
            missing.append(path)
    if missing:
        raise ValueError(
            'Submodules missing from ExcludeHeaderFilterRegex in '
            f'{root_dir / ".clang-tidy"}: {", ".join(sorted(missing))}. '
            'Add them to the regex so their sources and headers are excluded '
            'from clang-tidy.'
        )


def build_clang_check_args(root_dir: Path, config_file: Path) -> str:
    exclude_regex = load_exclude_regex(config_file)
    validate_submodules(root_dir, exclude_regex)
    header_filter = f'^{re.escape(str(root_dir))}/'
    source_filter = f'^(?!.*(?:{exclude_regex}))'

    run_opts = ' '.join([
        f'-config-file={shlex.quote(str(config_file))}',
        f'-header-filter={shlex.quote(header_filter)}',
        f'-source-filter={shlex.quote(source_filter)}',
    ])
    # Escape for the outer double-quoted --run-clang-tidy-options argument
    # parsed by idf.py before pyclang runs shlex.split() on its value.
    run_opts_escaped = run_opts.replace('\\', '\\\\').replace('"', '\\"')

    # All file-level exclusions (including .github) live in .clang-tidy and are
    # applied via -source-filter (translation units) and ExcludeHeaderFilterRegex
    # (headers); only the structural --include-paths remains here.
    return (
        f'--include-paths {shlex.quote(str(root_dir))} '
        f'--run-clang-tidy-options "{run_opts_escaped}"\n'
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, required=True, help='Repository root directory')
    parser.add_argument('--output', type=Path, required=True, help='Output clang_check_args file path')
    args = parser.parse_args()

    root_dir = args.root.resolve()
    config_file = root_dir / '.clang-tidy'
    try:
        clang_check_args = build_clang_check_args(root_dir, config_file)
    except ValueError as e:
        sys.exit(f'error: {e}')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(clang_check_args, encoding='utf-8')


if __name__ == '__main__':
    main()
