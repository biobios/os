#!/usr/bin/env python3
"""Check top-level layer dependency rules (DAG) under kernel/src."""

from __future__ import annotations

import argparse
import posixpath
import re
import sys
from pathlib import Path

SOURCE_EXTENSIONS = {".hpp", ".h", ".cpp", ".c", ".S", ".s"}
CORE_BOOT_ALLOWED_FILES = frozenset({
    "core/Kernel.hpp",
    "core/Kernel.cpp",
    "core/main.cpp",
})
KNOWN_TOP_DIRS = (
    "utils",
    "boot",
    "memory",
    "drivers",
    "hardware",
    "arch",
    "core",
    "tests",
)

BLOCK_COMMENT_RE = re.compile(r"/\*.*?\*/", re.DOTALL)
LINE_COMMENT_RE = re.compile(r"//[^\n]*")
INCLUDE_QUOTED_RE = re.compile(r'^\s*#\s*include\s*"([^"]+)"')
INCLUDE_ANGLE_RE = re.compile(r"^\s*#\s*include\s*<([^>]+)>")


def strip_comments(text: str) -> str:
    """Strip C/C++ comments while preserving newlines so line numbers stay exact."""
    def replace_block(match: re.Match[str]) -> str:
        return "\n" * match.group(0).count("\n")

    without_block = BLOCK_COMMENT_RE.sub(replace_block, text)
    return LINE_COMMENT_RE.sub("", without_block)


def resolve_include(
    kernel_src: Path, src_file: Path, raw_target: str, is_angle: bool
) -> str | None:
    """Resolve an include target to a kernel/src-relative POSIX path, or None if external."""
    if is_angle:
        norm_angle = posixpath.normpath(raw_target)
        if not any(norm_angle.startswith(d + "/") for d in KNOWN_TOP_DIRS):
            return None
        candidate = kernel_src / norm_angle
        return norm_angle if candidate.is_file() else norm_angle

    norm_target = posixpath.normpath(raw_target)
    if not norm_target.startswith("../") and (kernel_src / norm_target).is_file():
        return norm_target

    rel_resolved = (src_file.parent / raw_target).resolve()
    kernel_root_resolved = kernel_src.resolve()
    try:
        rel_posix = rel_resolved.relative_to(kernel_root_resolved).as_posix()
    except ValueError:
        return None
    if rel_resolved.is_file():
        return rel_posix
    return None


def classify_layer(src_rel: str) -> str | None:
    """Map a kernel/src-relative path to its architectural layer name."""
    if src_rel.startswith("utils/"):
        return "utils"
    if src_rel == "boot/BootStructures.hpp":
        return "boot/BootStructures.hpp"
    if src_rel.startswith("boot/"):
        return "boot"
    if src_rel.startswith("memory/"):
        return "memory"
    if src_rel.startswith("drivers/pci/"):
        return "drivers/pci"
    if src_rel.startswith("hardware/"):
        return "hardware"
    if src_rel.startswith("arch/x86_64/") or src_rel.startswith("arch/"):
        return "arch/x86_64"
    if src_rel.startswith("core/syscall/"):
        return "core/syscall"
    if src_rel.startswith("core/cap/") and src_rel.endswith((".hpp", ".h")):
        return "core/cap(header)"
    if src_rel.startswith("core/"):
        return "core"
    if src_rel.startswith("tests/"):
        return "tests"
    return None


def check_edge(src_rel: str, inc_rel: str) -> tuple[str, str | None]:
    """Return (layer_name, error_reason_or_None) for a src -> inc dependency."""
    layer = classify_layer(src_rel)
    if layer is None:
        return ("unknown", f"file is in an unrecognized layer: {src_rel}")

    # Global private-header rule: hardware/vtd/* headers are private to hardware/vtd/.
    if inc_rel.startswith("hardware/vtd/") and not src_rel.startswith("hardware/vtd/"):
        return (layer, "hardware/vtd/* private header must not be included outside hardware/vtd/")

    if layer == "utils":
        if inc_rel.startswith("utils/"):
            return (layer, None)
        return (layer, "utils may only include utils/*")

    if layer == "boot/BootStructures.hpp":
        if inc_rel.startswith("utils/"):
            return (layer, None)
        return (layer, "boot/BootStructures.hpp may only include utils/*")

    if layer == "boot":
        if inc_rel.startswith(("utils/", "boot/", "memory/", "hardware/")):
            return (layer, None)
        if inc_rel.startswith("core/") and not inc_rel.startswith("core/syscall/"):
            return (layer, None)
        return (layer, "boot may only include utils/*, boot/*, memory/*, hardware/*, or core/* (excluding core/syscall/*)")

    if layer == "memory":
        if inc_rel.startswith(("memory/", "utils/")):
            return (layer, None)
        if inc_rel in ("boot/BootStructures.hpp", "hardware/x86_64.hpp"):
            return (layer, None)
        return (layer, "memory may only include memory/*, utils/*, boot/BootStructures.hpp, or hardware/x86_64.hpp")

    if layer == "drivers/pci":
        if inc_rel.startswith(("drivers/pci/", "utils/", "memory/", "hardware/")):
            return (layer, None)
        return (layer, "drivers/pci may only include drivers/pci/*, utils/*, memory/*, or hardware/*")

    if layer == "hardware":
        if inc_rel.startswith(("hardware/", "utils/", "memory/", "drivers/pci/")):
            return (layer, None)
        return (layer, "hardware may only include hardware/*, utils/*, memory/*, or drivers/pci/*")

    if layer == "arch/x86_64":
        if inc_rel.startswith(("arch/", "utils/", "memory/", "hardware/")):
            return (layer, None)
        if inc_rel.startswith("core/") and not inc_rel.startswith("core/syscall/"):
            return (layer, None)
        return (layer, "arch/x86_64 may only include arch/*, utils/*, memory/*, hardware/*, or core/* (excluding core/syscall/*)")

    if layer == "core/cap(header)":
        if inc_rel.startswith("core/cap/"):
            return (layer, None)
        return (
            layer,
            "core/cap/*.hpp may only include core/cap/* "
            "(preserves OZ_TESTING_KERNEL_CNODE and prevents concrete-object header leaks)",
        )

    if layer == "core":
        if inc_rel.startswith(("utils/", "memory/", "drivers/pci/", "hardware/", "arch/")):
            return (layer, None)
        if inc_rel.startswith("boot/"):
            if src_rel in CORE_BOOT_ALLOWED_FILES:
                return (layer, None)
            return (layer, "only core/Kernel.{hpp,cpp} and core/main.cpp may include boot/*")
        if inc_rel.startswith("core/") and not inc_rel.startswith("core/syscall/"):
            return (layer, None)
        if inc_rel == "tests/KernelTests.hpp":
            return (layer, None)
        if inc_rel.startswith("core/syscall/"):
            return (layer, "core/* must not depend on core/syscall/*")
        if inc_rel.startswith("tests/"):
            return (layer, "core/* may only include tests/KernelTests.hpp from tests/")
        return (layer, f"disallowed dependency from core/* to {inc_rel}")

    if layer == "core/syscall":
        if inc_rel.startswith(("utils/", "memory/", "hardware/", "arch/", "core/")):
            return (layer, None)
        return (layer, "core/syscall may only include utils/*, memory/*, hardware/*, arch/*, or core/*")

    if layer == "tests":
        if any(inc_rel.startswith(d + "/") for d in KNOWN_TOP_DIRS):
            return (layer, None)
        return (layer, f"disallowed dependency from tests to {inc_rel}")

    return (layer, f"unhandled layer rule for {layer}")


def scan_kernel_deps(
    kernel_src: Path,
) -> tuple[int, int, list[str], dict[str, list[int]]]:
    """Scan kernel_src and return (file_count, include_count, violations, layer_stats)."""
    file_count = 0
    include_count = 0
    violations: list[str] = []
    layer_stats: dict[str, list[int]] = {}

    for path in sorted(kernel_src.rglob("*")):
        if not path.is_file() or path.suffix not in SOURCE_EXTENSIONS:
            continue
        file_count += 1
        src_rel = path.relative_to(kernel_src).as_posix()

        layer = classify_layer(src_rel)
        if layer is None:
            violations.append(
                f"{src_rel}:1: [unknown] file is in an unrecognized layer under kernel/src/"
            )
            continue
        stats = layer_stats.setdefault(layer, [0, 0])
        stats[0] += 1

        raw_text = path.read_text(encoding="utf-8", errors="replace")
        cleaned = strip_comments(raw_text)
        for lineno, line in enumerate(cleaned.splitlines(), 1):
            m = INCLUDE_QUOTED_RE.match(line)
            is_angle = False
            if m is None:
                m = INCLUDE_ANGLE_RE.match(line)
                is_angle = True
            if m is None:
                continue

            raw_target = m.group(1)
            inc_rel = resolve_include(kernel_src, path, raw_target, is_angle)
            if inc_rel is None:
                continue

            include_count += 1
            stats[1] += 1
            layer_name, reason = check_edge(src_rel, inc_rel)
            if reason is not None:
                violations.append(
                    f'{src_rel}:{lineno}: [{layer_name}] forbidden #include "{raw_target}" '
                    f"(resolved: {inc_rel}) — {reason}"
                )

    return file_count, include_count, violations, layer_stats


def main() -> int:
    default_kernel_src = Path(__file__).resolve().parent.parent / "kernel" / "src"
    parser = argparse.ArgumentParser(
        description="Verify kernel/src top-level layer dependency rules."
    )
    parser.add_argument(
        "--kernel-src",
        type=Path,
        default=default_kernel_src,
        help="Path to kernel/src directory (default: <repo_root>/kernel/src)",
    )
    parser.add_argument(
        "-v",
        "--verbose",
        action="store_true",
        help="Print summary of checked files and includes",
    )
    args = parser.parse_args()

    kernel_src = args.kernel_src
    if not kernel_src.is_dir():
        print(f"Error: kernel source directory not found: {kernel_src}", file=sys.stderr)
        return 1

    file_count, include_count, violations, layer_stats = scan_kernel_deps(kernel_src)
    if violations:
        for v in violations:
            print(v, file=sys.stderr)
        print(
            f"FAILED: checked {file_count} files ({include_count} kernel includes), "
            f"{len(violations)} dependency violation(s).",
            file=sys.stderr,
        )
        return 1

    if args.verbose:
        print(
            f"OK: checked {file_count} files ({include_count} kernel includes), "
            "0 dependency violations."
        )
        for layer_name in sorted(layer_stats):
            l_files, l_incs = layer_stats[layer_name]
            print(f"  - {layer_name}: {l_files} files, {l_incs} includes")
    else:
        print(f"OK ({file_count} files)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
