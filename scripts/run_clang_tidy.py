#!/usr/bin/env python3
"""Run clang-tidy across OZ_OS project translation units or audit candidate checks."""

from __future__ import annotations

import argparse
from collections import Counter
import concurrent.futures
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

PROJECT_SUBDIRS = ("bootloader", "common", "kernel", "user")
SOURCE_EXTENSIONS = {".c", ".cc", ".cpp", ".cxx"}
DEFAULT_AUDIT_CHECKS = "-*,bugprone-*,clang-analyzer-*,misc-*,performance-*"
CANDIDATE_BINARIES = ("clang-tidy", "clang-tidy-18", "clang-tidy-19", "clang-tidy-20")

DIAG_RE = re.compile(
    r"^(?P<path>.+?):(?P<line>\d+):(?P<col>\d+):\s+"
    r"(?P<severity>warning|error):\s+(?P<message>.+?)\s+\[(?P<check>[^\]]+)\]\s*$"
)


def repo_root() -> Path:
    return Path(__file__).resolve().parent.parent


def find_clang_tidy(explicit: str | None) -> str | None:
    if explicit:
        found = shutil.which(explicit)
        return found if found else (explicit if Path(explicit).is_file() else None)
    for candidate in CANDIDATE_BINARIES:
        found = shutil.which(candidate)
        if found:
            return found
    return None


def print_missing_clang_tidy() -> None:
    print(
        "Error: clang-tidy executable not found in PATH "
        f"(checked: {', '.join(CANDIDATE_BINARIES)}).\n"
        "Install it with:\n"
        "  sudo apt update && sudo apt install -y clang-tidy",
        file=sys.stderr,
    )


def load_project_tus(root: Path, build_dir: Path, filters: list[str]) -> list[Path]:
    compdb_path = build_dir / "compile_commands.json"
    if not compdb_path.is_file():
        raise FileNotFoundError(
            f"compile_commands.json not found at {compdb_path}. "
            f"Run: cmake -S {root} -B {build_dir}"
        )

    with compdb_path.open("r", encoding="utf-8") as f:
        entries = json.load(f)

    allowed_roots = tuple((root / sub).resolve() for sub in PROJECT_SUBDIRS)
    deps_root = (build_dir / "_deps").resolve()

    norm_filters: list[str] = []
    for raw in filters:
        p = Path(raw)
        if p.is_absolute():
            try:
                rel = p.resolve().relative_to(root.resolve()).as_posix()
            except ValueError:
                rel = raw.replace("\\", "/")
        else:
            rel = raw.replace("\\", "/").lstrip("./")
        norm_filters.append(rel.rstrip("/"))

    seen: set[Path] = set()
    result: list[Path] = []
    for entry in entries:
        raw_file = entry.get("file")
        if not raw_file:
            continue
        file_path = Path(raw_file)
        if not file_path.is_absolute():
            directory = Path(entry.get("directory", build_dir))
            file_path = directory / file_path
        resolved = file_path.resolve()

        if resolved.suffix.lower() not in SOURCE_EXTENSIONS:
            continue
        if resolved.is_relative_to(deps_root):
            continue
        if not any(resolved.is_relative_to(ar) for ar in allowed_roots):
            continue
        if resolved in seen:
            continue

        rel_posix = resolved.relative_to(root.resolve()).as_posix()
        if norm_filters and not any(
            rel_posix == flt or rel_posix.startswith(flt + "/")
            for flt in norm_filters
        ):
            continue

        seen.add(resolved)
        result.append(resolved)

    return result


def list_enabled_checks(clang_tidy_bin: str, checks: str, cwd: Path) -> list[str]:
    proc = subprocess.run(
        [clang_tidy_bin, f"--checks={checks}", "--list-checks"],
        cwd=cwd,
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0 or "Error parsing " in proc.stderr or "Error parsing " in proc.stdout:
        raise RuntimeError(
            f"Failed to list clang-tidy checks (or invalid .clang-tidy):\n{proc.stderr or proc.stdout}"
        )

    enabled: list[str] = []
    in_list = False
    for line in proc.stdout.splitlines():
        stripped = line.strip()
        if stripped.startswith("Enabled checks:"):
            in_list = True
            continue
        if in_list and stripped:
            enabled.append(stripped)
    return enabled


def run_single_tu(
    clang_tidy_bin: str,
    build_dir: Path,
    tu: Path,
    checks: str | None,
    fix: bool,
    cwd: Path,
) -> tuple[Path, int, str, str]:
    cmd = [clang_tidy_bin, "-p", str(build_dir)]
    if checks is not None:
        cmd.append(f"--checks={checks}")
    if fix:
        cmd.append("--fix")
    cmd.append(str(tu))

    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, check=False)
    return tu, proc.returncode, proc.stdout, proc.stderr


def rel_display(path: Path, root: Path) -> str:
    try:
        return path.resolve().relative_to(root.resolve()).as_posix()
    except ValueError:
        return str(path)


def tier_label(count: int) -> str:
    if count <= 5:
        return "1-5"
    if count <= 19:
        return "6-19"
    return "20+"


def run_audit(
    clang_tidy_bin: str,
    root: Path,
    build_dir: Path,
    tus: list[Path],
    checks: str,
    jobs: int,
) -> int:
    enabled_checks = list_enabled_checks(clang_tidy_bin, checks, root)

    unique_tidy_findings: set[tuple[Path, int, int, str]] = set()
    unique_compiler_diags: set[tuple[Path, int, int, str, str]] = set()
    check_counts: Counter[str] = Counter()
    check_samples: dict[str, str] = {}
    tu_failures: list[tuple[str, int, str]] = []
    config_errors: list[tuple[str, str]] = []

    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = [
            pool.submit(run_single_tu, clang_tidy_bin, build_dir, tu, checks, False, root)
            for tu in tus
        ]
        for fut in concurrent.futures.as_completed(futures):
            tu, rc, stdout, stderr = fut.result()
            combined = "\n".join(part for part in (stdout, stderr) if part)
            if "Error parsing " in combined:
                config_errors.append((rel_display(tu, root), stderr.strip() or stdout.strip()))
            has_error_diag = False
            tu_tidy_count = 0
            for line in combined.splitlines():
                m = DIAG_RE.match(line)
                if not m:
                    continue
                diag_path = Path(m.group("path"))
                if not diag_path.is_absolute():
                    diag_path = (root / diag_path).resolve()
                else:
                    diag_path = diag_path.resolve()
                line_no = int(m.group("line"))
                col_no = int(m.group("col"))
                severity = m.group("severity")
                check_raw = m.group("check")
                # clang-tidy may attach ", -warnings-as-errors"
                check_name = check_raw.split(",")[0].strip()

                if severity == "error":
                    has_error_diag = True

                if check_name.startswith("clang-diagnostic-"):
                    key = (diag_path, line_no, col_no, severity, check_name)
                    unique_compiler_diags.add(key)
                else:
                    tu_tidy_count += 1
                    key = (diag_path, line_no, col_no, check_name)
                    if key not in unique_tidy_findings:
                        unique_tidy_findings.add(key)
                        check_counts[check_name] += 1
                        check_samples.setdefault(
                            check_name, f"{rel_display(diag_path, root)}:{line_no}"
                        )

            if rc != 0 and (has_error_diag or tu_tidy_count == 0):
                tu_failures.append((rel_display(tu, root), rc, stderr.strip() or stdout.strip()))

    compiler_errors = [d for d in unique_compiler_diags if d[3] == "error"]
    compiler_warnings = [d for d in unique_compiler_diags if d[3] == "warning"]
    zero_hit_checks = [c for c in enabled_checks if check_counts[c] == 0]

    print("=== clang-tidy Audit Summary ===")
    print(f"Checks queried       : {checks}")
    print(f"Enabled checks total : {len(enabled_checks)}")
    print(f"TUs analyzed         : {len(tus)}")
    print(f"Unique tidy findings : {len(unique_tidy_findings)}")
    print(f"Triggered checks     : {len(check_counts)}")
    print(f"Zero-hit checks      : {len(zero_hit_checks)}")
    print(
        f"Compiler diagnostics : {len(compiler_errors)} error(s), "
        f"{len(compiler_warnings)} warning(s)"
    )

    if config_errors:
        print("\n--- Config parse errors ---", file=sys.stderr)
        for rel, msg in config_errors[:3]:
            print(f"  {rel}:\n    {msg}", file=sys.stderr)

    if tu_failures:
        print("\n--- TUs with compiler/runner errors ---")
        for rel, rc, err_tail in tu_failures:
            print(f"  {rel} (exit {rc})")
            if err_tail:
                for line in err_tail.splitlines()[:5]:
                    print(f"    {line}")

    if check_counts:
        print("\n--- Triggered Checks (sorted by unique hit count) ---")
        print(f"{'Count':>6}  {'Tier':<5}  {'Check':<48}  Sample")
        print(f"{'-' * 6}  {'-' * 5}  {'-' * 48}  {'-' * 30}")
        for check_name, count in sorted(
            check_counts.items(), key=lambda item: (-item[1], item[0])
        ):
            print(
                f"{count:>6}  {tier_label(count):<5}  {check_name:<48}  "
                f"{check_samples[check_name]}"
            )

    print(f"\n--- Zero-Hit Checks ({len(zero_hit_checks)} ready to lock in) ---")
    for chk in zero_hit_checks:
        print(f"  {chk}")

    return 1 if (tu_failures or config_errors) else 0


def run_normal(
    clang_tidy_bin: str,
    root: Path,
    build_dir: Path,
    tus: list[Path],
    checks: str | None,
    fix: bool,
    jobs: int,
) -> int:
    # --fix edits shared headers across TUs, so serialize when fixing
    effective_jobs = 1 if fix else jobs
    overall_rc = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=effective_jobs) as pool:
        futures = [
            pool.submit(run_single_tu, clang_tidy_bin, build_dir, tu, checks, fix, root)
            for tu in tus
        ]
        for fut in concurrent.futures.as_completed(futures):
            tu, rc, stdout, stderr = fut.result()
            rel = rel_display(tu, root)
            if stdout.strip():
                print(stdout.rstrip())
            if stderr.strip():
                # Filter out clang-tidy's noisy "N warnings generated." summary lines
                filtered = [
                    ln
                    for ln in stderr.splitlines()
                    if not re.match(r"^\d+ warnings?( and \d+ errors?)? generated\.$", ln)
                    and not ln.startswith("Suppressed ")
                    and not ln.startswith("Use -header-filter=")
                ]
                if filtered:
                    print("\n".join(filtered), file=sys.stderr)
            if "Error parsing " in stdout or "Error parsing " in stderr:
                overall_rc = overall_rc or 1
                print(f"[clang-tidy] config parse error on {rel}", file=sys.stderr)
            if rc != 0:
                overall_rc = rc
                print(f"[clang-tidy] failed on {rel} (exit {rc})", file=sys.stderr)

    return overall_rc


def main() -> int:
    root = repo_root()
    parser = argparse.ArgumentParser(
        description="Run clang-tidy on OZ_OS project translation units."
    )
    parser.add_argument(
        "paths",
        nargs="*",
        help="Optional repo-relative path prefixes to filter TUs (e.g. kernel/ user/src/vfs).",
    )
    parser.add_argument(
        "--build-dir",
        default=str(root / "build"),
        help="CMake build directory containing compile_commands.json (default: build).",
    )
    parser.add_argument(
        "--clang-tidy",
        default=None,
        help="Explicit clang-tidy binary name or path.",
    )
    parser.add_argument(
        "--checks",
        default=None,
        help="Override clang-tidy --checks=... filter.",
    )
    parser.add_argument(
        "--fix",
        action="store_true",
        help="Apply suggested clang-tidy fixes (runs sequentially).",
    )
    parser.add_argument(
        "--audit",
        action="store_true",
        help="Dry-run candidate checks and print deduplicated hit-count ranking.",
    )
    parser.add_argument(
        "--list-files",
        action="store_true",
        help="List filtered translation units from compile_commands.json and exit.",
    )
    parser.add_argument(
        "-j",
        "--jobs",
        type=int,
        default=os.cpu_count() or 4,
        help="Parallel worker count (default: CPU count).",
    )
    args = parser.parse_args()

    build_dir = Path(args.build_dir)
    if not build_dir.is_absolute():
        build_dir = (root / build_dir).resolve()

    try:
        tus = load_project_tus(root, build_dir, args.paths)
    except FileNotFoundError as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 2

    if args.list_files:
        for tu in tus:
            print(rel_display(tu, root))
        print(f"Total: {len(tus)} translation unit(s)")
        return 0

    if not tus:
        print("No matching project translation units found.", file=sys.stderr)
        return 1

    clang_tidy_bin = find_clang_tidy(args.clang_tidy)
    if not clang_tidy_bin:
        print_missing_clang_tidy()
        return 127

    if args.audit:
        audit_checks = args.checks if args.checks is not None else DEFAULT_AUDIT_CHECKS
        return run_audit(
            clang_tidy_bin, root, build_dir, tus, audit_checks, max(1, args.jobs)
        )

    return run_normal(
        clang_tidy_bin, root, build_dir, tus, args.checks, args.fix, max(1, args.jobs)
    )


if __name__ == "__main__":
    sys.exit(main())
