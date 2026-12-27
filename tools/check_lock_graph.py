#!/usr/bin/env python3
"""Verify OZ OS lock ordering DAG (inter-class and intra-class subgraphs) from a lock graph DSL."""

from __future__ import annotations

import argparse
import re
import sys
from collections import defaultdict, deque
from dataclasses import dataclass, field
from pathlib import Path

CLASS_RE = re.compile(r"^class\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[(.*)\])?\s*$")
BLOCK_START_RE = re.compile(r"^(tx|begin|helper)\s+([A-Za-z_][A-Za-z0-9_]*)\s*$")
LOCK_REF_RE = re.compile(r"^([A-Za-z_][A-Za-z0-9_]*)(?:\(([A-Za-z_][A-Za-z0-9_]*)\))?$")
ATTR_RE = re.compile(r'([A-Za-z_][A-Za-z0-9_]*)\s*(?::\s*(?:"([^"]*)"|([A-Za-z_][A-Za-z0-9_]*)))?')


@dataclass(frozen=True)
class LockClassSpec:
    name: str
    order: str | None  # None | "partial" | "total"
    is_leaf: bool
    is_universal_leaf: bool
    proof: str | None
    line_no: int


@dataclass(frozen=True)
class LockRef:
    cls: str
    role: str | None = None

    def format(self) -> str:
        return f"{self.cls}({self.role})" if self.role else self.cls


@dataclass(frozen=True)
class Stmt:
    kind: str  # "lock" | "unlock" | "call"
    target: str
    role: str | None
    line_no: int


@dataclass
class Block:
    kind: str  # "tx" | "helper"
    name: str
    line_no: int
    stmts: list[Stmt] = field(default_factory=list)


@dataclass(frozen=True)
class EdgeOrigin:
    tx_name: str
    line_no: int
    call_stack: tuple[str, ...] = ()

    def format(self) -> str:
        if self.call_stack:
            chain = " -> ".join(self.call_stack)
            return f"{self.tx_name}:{self.line_no} (via {chain})"
        return f"{self.tx_name}:{self.line_no}"


@dataclass
class VerificationResult:
    classes: dict[str, LockClassSpec]
    txs: list[Block]
    class_edges: dict[tuple[str, str], list[EdgeOrigin]]
    sub_edges: dict[str, dict[tuple[str, str], list[EdgeOrigin]]]
    class_ranks: dict[str, int]
    sub_ranks: dict[str, dict[str, int]]
    errors: list[str]


def strip_comment(line: str) -> str:
    in_quotes = False
    for idx, ch in enumerate(line):
        if ch == '"':
            in_quotes = not in_quotes
        elif ch == "#" and not in_quotes:
            return line[:idx]
    return line


def parse_class_attrs(raw: str, line_no: int, errors: list[str]) -> tuple[str | None, bool, bool, str | None]:
    order: str | None = None
    is_leaf = False
    is_universal_leaf = False
    proof: str | None = None

    # Split top-level commas outside quotes
    parts: list[str] = []
    buf: list[str] = []
    in_quotes = False
    for ch in raw:
        if ch == '"':
            in_quotes = not in_quotes
            buf.append(ch)
        elif ch == "," and not in_quotes:
            parts.append("".join(buf).strip())
            buf = []
        else:
            buf.append(ch)
    if buf:
        parts.append("".join(buf).strip())

    for part in parts:
        if not part:
            continue
        m = ATTR_RE.fullmatch(part)
        if not m:
            errors.append(f"line {line_no}: invalid class attribute '{part}'")
            continue
        key, qval, bare = m.group(1), m.group(2), m.group(3)
        val = qval if qval is not None else bare
        if key == "leaf":
            if val is not None:
                errors.append(f"line {line_no}: 'leaf' takes no value")
            is_leaf = True
        elif key == "any_parent":
            if val is not None:
                errors.append(f"line {line_no}: 'any_parent' takes no value")
            is_universal_leaf = True
        elif key == "order":
            if val not in ("partial", "total"):
                errors.append(f"line {line_no}: 'order' must be 'partial' or 'total', got '{val}'")
            else:
                order = val
        elif key == "proof":
            if not val:
                errors.append(f"line {line_no}: 'proof' requires a non-empty quoted string")
            else:
                proof = val
        else:
            errors.append(f"line {line_no}: unknown class attribute '{key}'")

    if is_universal_leaf and not is_leaf:
        errors.append(f"line {line_no}: 'any_parent' requires 'leaf'")
    if is_leaf and order is not None:
        errors.append(f"line {line_no}: leaf lock class cannot also declare 'order'")
    if order is not None and not proof:
        errors.append(f"line {line_no}: class with 'order: {order}' must include 'proof: \"...\"'")

    return order, is_leaf, is_universal_leaf, proof


def parse_dsl(text: str) -> tuple[dict[str, LockClassSpec], dict[str, Block], list[Block], list[str]]:
    classes: dict[str, LockClassSpec] = {}
    helpers: dict[str, Block] = {}
    txs: list[Block] = []
    errors: list[str] = []

    current: Block | None = None

    for line_no, raw_line in enumerate(text.splitlines(), start=1):
        line = strip_comment(raw_line).strip()
        if not line:
            continue

        if current is None:
            m_cls = CLASS_RE.match(line)
            if m_cls:
                name, raw_attrs = m_cls.group(1), m_cls.group(2)
                if name in classes:
                    errors.append(f"line {line_no}: duplicate class '{name}'")
                    continue
                order, is_leaf, is_universal_leaf, proof = (None, False, False, None)
                if raw_attrs is not None:
                    order, is_leaf, is_universal_leaf, proof = parse_class_attrs(raw_attrs, line_no, errors)
                classes[name] = LockClassSpec(
                    name=name,
                    order=order,
                    is_leaf=is_leaf,
                    is_universal_leaf=is_universal_leaf,
                    proof=proof,
                    line_no=line_no,
                )
                continue

            m_blk = BLOCK_START_RE.match(line)
            if m_blk:
                kw, name = m_blk.group(1), m_blk.group(2)
                kind = "helper" if kw == "helper" else "tx"
                if kind == "helper" and name in helpers:
                    errors.append(f"line {line_no}: duplicate helper '{name}'")
                if kind == "tx" and any(t.name == name for t in txs):
                    errors.append(f"line {line_no}: duplicate tx '{name}'")
                current = Block(kind=kind, name=name, line_no=line_no)
                continue

            errors.append(f"line {line_no}: unexpected top-level statement '{line}'")
        else:
            if line == "end":
                if current.kind == "helper":
                    helpers[current.name] = current
                else:
                    txs.append(current)
                current = None
                continue

            tokens = line.split()
            if len(tokens) == 1:
                m_ref = LOCK_REF_RE.fullmatch(tokens[0])
                if not m_ref:
                    errors.append(f"line {line_no}: invalid lock reference '{tokens[0]}'")
                    continue
                current.stmts.append(Stmt("lock", m_ref.group(1), m_ref.group(2), line_no))
            elif len(tokens) == 2 and tokens[0] in ("lock", "unlock"):
                m_ref = LOCK_REF_RE.fullmatch(tokens[1])
                if not m_ref:
                    errors.append(f"line {line_no}: invalid lock reference '{tokens[1]}'")
                    continue
                current.stmts.append(Stmt(tokens[0], m_ref.group(1), m_ref.group(2), line_no))
            elif len(tokens) == 2 and tokens[0] == "call":
                current.stmts.append(Stmt("call", tokens[1], None, line_no))
            else:
                errors.append(f"line {line_no}: invalid statement inside {current.kind} '{current.name}': '{line}'")

    if current is not None:
        errors.append(f"line {current.line_no}: unclosed {current.kind} '{current.name}' (missing 'end')")

    return classes, helpers, txs, errors


def find_cycles(
    nodes: list[str], edges: dict[tuple[str, str], list[EdgeOrigin]]
) -> list[list[tuple[str, str]]]:
    adj: dict[str, list[str]] = defaultdict(list)
    for u, v in sorted(edges.keys()):
        adj[u].append(v)

    state: dict[str, int] = {n: 0 for n in nodes}  # 0=unvisited, 1=visiting, 2=done
    stack: list[str] = []
    cycles: list[list[tuple[str, str]]] = []
    seen_canonical: set[tuple[str, ...]] = set()

    def dfs(u: str) -> None:
        state[u] = 1
        stack.append(u)
        for v in adj.get(u, []):
            if state.get(v, 0) == 1:
                idx = stack.index(v)
                cyc_nodes = stack[idx:]
                # Canonicalize rotation to avoid duplicate cycle reports
                min_i = min(range(len(cyc_nodes)), key=lambda i: cyc_nodes[i])
                canon = tuple(cyc_nodes[min_i:] + cyc_nodes[:min_i])
                if canon not in seen_canonical:
                    seen_canonical.add(canon)
                    cyc_edges = [(cyc_nodes[i], cyc_nodes[(i + 1) % len(cyc_nodes)]) for i in range(len(cyc_nodes))]
                    cycles.append(cyc_edges)
            elif state.get(v, 0) == 0:
                dfs(v)
        stack.pop()
        state[u] = 2

    for n in nodes:
        if state[n] == 0:
            dfs(n)

    return cycles


def compute_topological_ranks(
    nodes: list[str], edges: dict[tuple[str, str], list[EdgeOrigin]]
) -> dict[str, int]:
    indeg: dict[str, int] = {n: 0 for n in nodes}
    adj: dict[str, list[str]] = defaultdict(list)
    for u, v in edges:
        adj[u].append(v)
        indeg[v] = indeg.get(v, 0) + 1

    rank: dict[str, int] = {n: 0 for n in nodes}
    q = deque(sorted(n for n in nodes if indeg[n] == 0))
    while q:
        u = q.popleft()
        for v in adj.get(u, []):
            if rank[v] < rank[u] + 1:
                rank[v] = rank[u] + 1
            indeg[v] -= 1
            if indeg[v] == 0:
                q.append(v)
    return rank


def verify_dsl(text: str) -> VerificationResult:
    classes, helpers, txs, errors = parse_dsl(text)
    class_edges: dict[tuple[str, str], list[EdgeOrigin]] = defaultdict(list)
    sub_edges: dict[str, dict[tuple[str, str], list[EdgeOrigin]]] = defaultdict(lambda: defaultdict(list))

    def exec_block(
        blk: Block,
        tx_name: str,
        held: list[LockRef],
        call_stack: tuple[str, ...],
    ) -> None:
        base_len = len(held)
        for stmt in blk.stmts:
            if stmt.kind == "call":
                if stmt.target not in helpers:
                    errors.append(f"{tx_name}:{stmt.line_no}: undefined helper '{stmt.target}'")
                    continue
                if stmt.target in call_stack:
                    chain = " -> ".join((*call_stack, stmt.target))
                    errors.append(f"{tx_name}:{stmt.line_no}: recursive helper call detected ({chain})")
                    continue
                exec_block(helpers[stmt.target], tx_name, held, (*call_stack, stmt.target))
                continue

            if stmt.target not in classes:
                errors.append(f"{tx_name}:{stmt.line_no}: undeclared lock class '{stmt.target}'")
                continue

            ref = LockRef(stmt.target, stmt.role)
            origin = EdgeOrigin(tx_name=tx_name, line_no=stmt.line_no, call_stack=call_stack)

            if stmt.kind == "unlock":
                # Release the most recent matching held lock
                found_idx = None
                for i in range(len(held) - 1, -1, -1):
                    if held[i] == ref:
                        found_idx = i
                        break
                if found_idx is None:
                    errors.append(
                        f"{origin.format()}: unlock '{ref.format()}' which is not currently held"
                    )
                else:
                    held.pop(found_idx)
                continue

            # stmt.kind == "lock"
            cls_spec = classes[ref.cls]
            if ref.role is not None and cls_spec.order is None:
                errors.append(
                    f"{origin.format()}: role '{ref.role}' used on non-ordered class '{ref.cls}'"
                )

            for h in held:
                h_spec = classes[h.cls]
                if h_spec.is_leaf:
                    errors.append(
                        f"{origin.format()}: cannot acquire '{ref.format()}' while holding leaf lock '{h.format()}'"
                    )
                if h.cls == ref.cls:
                    if cls_spec.order is None:
                        errors.append(
                            f"{origin.format()}: nested acquisition of non-ordered class '{ref.cls}' "
                            f"(already holding '{h.format()}')"
                        )
                    elif h.role is None or ref.role is None:
                        errors.append(
                            f"{origin.format()}: nested acquisition of '{ref.cls}' requires explicit roles "
                            f"(holding '{h.format()}', acquiring '{ref.format()}')"
                        )
                    elif h.role == ref.role:
                        errors.append(
                            f"{origin.format()}: duplicate role acquisition '{ref.format()}' "
                            f"(potential self-deadlock)"
                        )
                    else:
                        sub_edges[ref.cls][(h.role, ref.role)].append(origin)
                else:
                    class_edges[(h.cls, ref.cls)].append(origin)

            held.append(ref)

        # Auto-release locks acquired within this block (RAII scope)
        del held[base_len:]

    for tx in txs:
        exec_block(tx, tx.name, [], ())

    # Inter-class cycle detection
    class_nodes = list(classes.keys())
    class_cycles = find_cycles(class_nodes, class_edges)
    for cyc in class_cycles:
        lines = ["cycle detected in inter-class lock graph:"]
        for u, v in cyc:
            orig = class_edges[(u, v)][0].format()
            lines.append(f"  {u} -> {v}  (at {orig})")
        errors.append("\n".join(lines))

    # Intra-class subgraph cycle detection
    sub_ranks: dict[str, dict[str, int]] = {}
    for cls_name, edges in sorted(sub_edges.items()):
        roles = sorted({r for pair in edges for r in pair})
        sub_cycles = find_cycles(roles, edges)
        for cyc in sub_cycles:
            lines = [f"cycle detected in intra-class subgraph '{cls_name}':"]
            for u, v in cyc:
                orig = edges[(u, v)][0].format()
                lines.append(f"  {cls_name}({u}) -> {cls_name}({v})  (at {orig})")
            errors.append("\n".join(lines))
        if not sub_cycles:
            sub_ranks[cls_name] = compute_topological_ranks(roles, edges)

    class_ranks: dict[str, int] = {}
    if not class_cycles:
        class_ranks = compute_topological_ranks(class_nodes, class_edges)
        # Place leaf classes at max_rank + 1 for readability
        max_non_leaf = max(
            (r for n, r in class_ranks.items() if not classes[n].is_leaf), default=0
        )
        for n, spec in classes.items():
            if spec.is_leaf:
                class_ranks[n] = max(class_ranks[n], max_non_leaf + 1)

    return VerificationResult(
        classes=classes,
        txs=txs,
        class_edges=dict(class_edges),
        sub_edges={k: dict(v) for k, v in sub_edges.items()},
        class_ranks=class_ranks,
        sub_ranks=sub_ranks,
        errors=errors,
    )


def emit_cpp_header(res: VerificationResult, dsl_path: str) -> str:
    if len(res.classes) > 64:
        raise ValueError("Cannot emit 64-bit bitmask table for > 64 lock classes")

    ordered_names = sorted(res.classes.keys(), key=lambda n: (res.class_ranks[n], n))
    idx_map = {n: i for i, n in enumerate(ordered_names)}

    lines = [
        "#pragma once",
        f"// AUTO-GENERATED by tools/check_lock_graph.py from {dsl_path}.",
        "// Do not edit manually.",
        "",
        "#include <cstdint>",
        "",
        "namespace oz::lockdep {",
        "",
        "enum class LockClass : std::uint8_t {",
    ]
    for i, name in enumerate(ordered_names):
        lines.append(f"    {name} = {i},")
    lines.append(f"    Count = {len(ordered_names)},")
    lines.append("};")
    lines.append("")

    lines.append("inline constexpr std::uint8_t kLockRank[] = {")
    for name in ordered_names:
        lines.append(f"    {res.class_ranks[name]}, // {name}")
    lines.append("};")
    lines.append("")

    lines.append("inline constexpr bool kIsLeafLock[] = {")
    for name in ordered_names:
        val = "true" if res.classes[name].is_leaf else "false"
        lines.append(f"    {val}, // {name}")
    lines.append("};")
    lines.append("")

    lines.append("inline constexpr bool kIsUniversalLeaf[] = {")
    for name in ordered_names:
        val = "true" if res.classes[name].is_universal_leaf else "false"
        lines.append(f"    {val}, // {name}")
    lines.append("};")
    lines.append("")

    lines.append("inline constexpr bool kAllowsSameClassNesting[] = {")
    for name in ordered_names:
        val = "true" if res.classes[name].order is not None else "false"
        lines.append(f"    {val}, // {name}")
    lines.append("};")
    lines.append("")

    lines.append("// Bit j in kAllowedClassEdges[i] is 1 iff LockClass(i) -> LockClass(j) is verified in DSL.")
    lines.append("inline constexpr std::uint64_t kAllowedClassEdges[] = {")
    for name in ordered_names:
        mask = 0
        targets: list[str] = []
        for (u, v) in res.class_edges:
            if u == name:
                mask |= 1 << idx_map[v]
                targets.append(v)
        comment = ", ".join(sorted(targets)) if targets else "(none)"
        lines.append(f"    0x{mask:016x}ULL, // {name} -> {comment}")
    lines.append("};")
    lines.append("")
    lines.append("[[nodiscard]] constexpr bool is_allowed_class_edge(LockClass from, LockClass to) noexcept {")
    lines.append("    const auto f = static_cast<std::uint8_t>(from);")
    lines.append("    const auto t = static_cast<std::uint8_t>(to);")
    lines.append("    if (f >= static_cast<std::uint8_t>(LockClass::Count) ||")
    lines.append("        t >= static_cast<std::uint8_t>(LockClass::Count)) {")
    lines.append("        return false;")
    lines.append("    }")
    lines.append("    return (kAllowedClassEdges[f] & (1ULL << t)) != 0;")
    lines.append("}")
    lines.append("")
    lines.append("} // namespace oz::lockdep")
    lines.append("")
    return "\n".join(lines)


def emit_dot(res: VerificationResult) -> str:
    lines = ["digraph LockOrder {", "  rankdir=TB;", '  node [shape=box, fontname="monospace"];']
    for name, spec in sorted(res.classes.items(), key=lambda kv: (res.class_ranks[kv[0]], kv[0])):
        rank = res.class_ranks[name]
        extra = ""
        if spec.is_leaf:
            extra = ", style=filled, fillcolor=lightyellow"
        elif spec.order == "partial":
            extra = ", style=filled, fillcolor=lightblue"
        elif spec.order == "total":
            extra = ", style=filled, fillcolor=mistyrose"
        lines.append(f'  "{name}" [label="{name}\\n(topo rank {rank})"{extra}];')

    for (u, v), origins in sorted(res.class_edges.items()):
        lines.append(f'  "{u}" -> "{v}" [tooltip="{origins[0].format()}"];')

    for cls_name, edges in sorted(res.sub_edges.items()):
        lines.append(f'  subgraph "cluster_{cls_name}" {{')
        lines.append(f'    label="{cls_name} internal order";')
        lines.append("    style=dashed;")
        for (u, v) in sorted(edges.keys()):
            lines.append(f'    "{cls_name}::{u}" -> "{cls_name}::{v}";')
        lines.append("  }")

    lines.append("}")
    return "\n".join(lines) + "\n"


def run_self_test() -> int:
    # 1. Valid DAG + intra-class partial order + unlock
    ok_dsl = """
    class A [order: partial, proof: "tree parent -> child"]
    class B
    class C [leaf]
    helper H
      B
    end
    tx T1
      A(parent)
      A(child)
      unlock A(child)
      call H
      C
    end
    """
    r = verify_dsl(ok_dsl)
    assert not r.errors, f"expected valid DAG, got {r.errors}"
    assert ("A", "B") in r.class_edges and ("A", "C") in r.class_edges and ("B", "C") not in r.class_edges
    assert ("parent", "child") in r.sub_edges["A"]

    # 2. Inter-class cycle
    cyc_dsl = """
    class A
    class B
    tx T1
      A
      B
    end
    tx T2
      B
      A
    end
    """
    r = verify_dsl(cyc_dsl)
    assert any("inter-class" in e for e in r.errors), f"expected inter-class cycle, got {r.errors}"

    # 3. Intra-class partial-order cycle
    sub_cyc_dsl = """
    class A [order: partial, proof: "test"]
    tx T1
      A(parent)
      A(child)
    end
    tx T2
      A(child)
      A(parent)
    end
    """
    r = verify_dsl(sub_cyc_dsl)
    assert any("intra-class" in e for e in r.errors), f"expected intra-class cycle, got {r.errors}"

    # 4. Leaf violation
    leaf_dsl = """
    class L [leaf]
    class B
    tx T1
      L
      B
    end
    """
    r = verify_dsl(leaf_dsl)
    assert any("leaf lock" in e for e in r.errors), f"expected leaf error, got {r.errors}"

    # 5. Non-ordered self-lock violation
    self_dsl = """
    class A
    tx T1
      A
      A
    end
    """
    r = verify_dsl(self_dsl)
    assert any("non-ordered" in e for e in r.errors), f"expected non-ordered error, got {r.errors}"

    # 6. Unlock separates sequential locks (no B -> C edge)
    seq_dsl = """
    class A
    class B
    class C
    tx T1
      A
      B
      unlock B
      C
    end
    tx T2
      C
      B
    end
    """
    r = verify_dsl(seq_dsl)
    assert not r.errors, f"expected no cycle when B is unlocked before C, got {r.errors}"
    assert ("B", "C") not in r.class_edges

    # 7. Helper recursion detection
    rec_dsl = """
    class A
    helper H1
      call H2
    end
    helper H2
      call H1
    end
    tx T1
      call H1
    end
    """
    r = verify_dsl(rec_dsl)
    assert any("recursive helper" in e for e in r.errors), f"expected recursion error, got {r.errors}"

    # 8. [leaf, any_parent] parsing & emitted C++ header tables
    univ_dsl = """
    class A [order: total, proof: "addr"]
    class B
    class S [leaf, any_parent]
    tx T1
      A(first)
      A(second)
      B
    end
    tx T2
      S
    end
    """
    r = verify_dsl(univ_dsl)
    assert not r.errors, f"expected valid universal leaf DSL, got {r.errors}"
    assert r.classes["S"].is_leaf and r.classes["S"].is_universal_leaf
    hdr = emit_cpp_header(r, "test.dsl")
    assert "kIsUniversalLeaf[]" in hdr and "kAllowsSameClassNesting[]" in hdr
    assert "true, // S" in hdr
    assert "true, // A" in hdr
    assert "false, // B" in hdr

    # 9. Non-leaf with [any_parent] must fail
    bad_any_parent_dsl = """
    class A [any_parent]
    tx T1
      A
    end
    """
    r = verify_dsl(bad_any_parent_dsl)
    assert any("requires 'leaf'" in e for e in r.errors), f"expected any_parent requires leaf error, got {r.errors}"

    # 10. Value-bearing [leaf, any_parent: foo] must fail
    bad_any_val_dsl = """
    class A [leaf, any_parent: foo]
    tx T1
      A
    end
    """
    r = verify_dsl(bad_any_val_dsl)
    assert any("'any_parent' takes no value" in e for e in r.errors), f"expected any_parent takes no value error, got {r.errors}"

    print("check_lock_graph.py self-test: PASS (10/10)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify OZ OS lock ordering DAG from DSL.")
    parser.add_argument("dsl_file", nargs="?", help="Path to lock_graph.dsl")
    parser.add_argument("--emit-header", help="Write generated C++20 lock graph header to path")
    parser.add_argument("--emit-dot", help="Write Graphviz DOT graph to path")
    parser.add_argument("--self-test", action="store_true", help="Run built-in unit tests")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    if not args.dsl_file:
        parser.error("dsl_file is required unless --self-test is given")

    dsl_path = Path(args.dsl_file)
    if not dsl_path.is_file():
        print(f"ERROR: DSL file not found: {dsl_path}", file=sys.stderr)
        return 1

    res = verify_dsl(dsl_path.read_text(encoding="utf-8"))

    if res.errors:
        for err in res.errors:
            print(f"ERROR: {err}", file=sys.stderr)
        print(
            f"\nLock graph verification FAILED ({len(res.errors)} error(s)).",
            file=sys.stderr,
        )
        return 1

    print(
        f"Lock graph verification PASSED: "
        f"{len(res.classes)} classes, {len(res.txs)} txs, "
        f"{len(res.class_edges)} inter-class edges, "
        f"{sum(len(v) for v in res.sub_edges.values())} intra-class edges."
    )
    print("\nComputed topological layers (minimum valid ranks):")
    by_rank: dict[int, list[str]] = defaultdict(list)
    for name, r in res.class_ranks.items():
        by_rank[r].append(name)
    for r in sorted(by_rank.keys()):
        print(f"  Rank {r}: {', '.join(sorted(by_rank[r]))}")

    if res.sub_ranks:
        print("\nIntra-class partial orders:")
        for cls_name, ranks in sorted(res.sub_ranks.items()):
            ordered = sorted(ranks.keys(), key=lambda x: (ranks[x], x))
            proof = res.classes[cls_name].proof or ""
            print(f"  {cls_name} [{res.classes[cls_name].order}]: {' -> '.join(ordered)}  ({proof})")

    if args.emit_header:
        out_path = Path(args.emit_header)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(emit_cpp_header(res, dsl_path.as_posix()), encoding="utf-8")
        print(f"\nGenerated C++ header: {out_path}")

    if args.emit_dot:
        dot_path = Path(args.emit_dot)
        dot_path.parent.mkdir(parents=True, exist_ok=True)
        dot_path.write_text(emit_dot(res), encoding="utf-8")
        print(f"Generated DOT graph: {dot_path}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
