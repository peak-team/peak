#!/usr/bin/env python3

import collections
import pathlib
import re
import sys


MUTATION_RE = re.compile(
    r"\bgum_interceptor_(attach|detach|replace|replace_fast|revert|"
    r"begin_transaction|end_transaction|flush)\b"
)

EXPECTED = {
    ("dlopen-controller", "src/dlopen_interceptor.c"): {
        "attach": 1,
        "begin_transaction": 7,
        "detach": 2,
        "end_transaction": 7,
        "flush": 2,
        "replace_fast": 1,
        "revert": 1,
    },
    ("support-init", "src/malloc_interceptor.c"): {
        "begin_transaction": 1,
        "end_transaction": 2,
        "flush": 1,
        "replace": 1,
        "replace_fast": 2,
        "revert": 6,
    },
    ("support-shutdown-debt", "src/malloc_interceptor.c"): {
        "begin_transaction": 1,
        "end_transaction": 1,
        "flush": 1,
        "revert": 6,
    },
    ("strict-controller", "src/general_listener.c"): {
        "detach": 5,
        "begin_transaction": 11,
        "end_transaction": 11,
        "flush": 2,
    },
    ("strict-target-attach", "src/unsafe_gum_prologue.c"): {
        "attach": 1,
    },
    ("strict-target-attach", "cmake/peak-gum/gum_peak_pc_api.c"): {
        "attach": 1,
    },
    ("linux-staged-prepare", "cmake/peak-gum/gum_peak_pc_api.c"): {
        "begin_transaction": 1, "end_transaction": 1,
        "replace": 1, "detach": 2, "revert": 2,
    },
    ("support-init", "cmake/peak-gum/gum_peak_pc_api.c"): {
        "replace": 1,
    },
    ("support-shutdown-debt", "cmake/peak-gum/gum_peak_pc_api.c"): {
        "revert": 1,
    },
    ("support-init", "src/mpi_interceptor.c"): {
        "begin_transaction": 1,
        "end_transaction": 1,
        "replace_fast": 1,
    },
    ("support-shutdown-debt", "src/mpi_interceptor.c"): {
        "begin_transaction": 2,
        "end_transaction": 2,
        "flush": 2,
        "revert": 2,
    },
    ("attach-support-strict", "src/filesystem_stat_guard.c"): {
        "begin_transaction": 1, "end_transaction": 1,
        "replace": 1, "revert": 1,
    },
    ("attach-support-strict", "src/pthread_listener.c"): {
        "attach": 1, "begin_transaction": 1, "end_transaction": 1,
        "replace_fast": 1,
    },
    ("attach-support-strict", "src/cuda_interceptor.cpp"): {
        "begin_transaction": 1, "end_transaction": 1,
    },
    ("darwin-staged-prepare", "src/gum_peak_darwin_patch_api.c"): {
        "begin_transaction": 1, "end_transaction": 2,
        "attach": 1, "replace": 1, "detach": 2, "revert": 2,
    },
    ("support-init", "src/pthread_listener.c"): {
        "attach": 1,
        "begin_transaction": 1,
        "end_transaction": 1,
        "replace": 1,
        "replace_fast": 2,
    },
    ("support-shutdown-debt", "src/pthread_listener.c"): {
        "begin_transaction": 1,
        "detach": 1,
        "end_transaction": 1,
        "flush": 2,
        "revert": 2,
    },
    ("support-init", "src/cuda_interceptor.cpp"): {
        "begin_transaction": 2,
        "end_transaction": 2,
        "replace": 1,
        "replace_fast": 1,
        "revert": 5,
    },
    ("support-shutdown-debt", "src/cuda_interceptor.cpp"): {
        "begin_transaction": 1,
        "detach": 2,
        "end_transaction": 1,
        "flush": 1,
        "revert": 10,
    },
}

FUNCTION_ANCHORS = {
    "src/general_listener.c": {
        "peak_general_controller_detach_if_requested_unlocked": "strict-controller",
        "peak_general_controller_reattach_if_requested_unlocked": "strict-controller",
        "peak_general_controller_shutdown_hook_unlocked": "strict-controller",
        "peak_general_controller_process_pending_batch_unlocked": "strict-controller",
        "peak_general_controller_flush_teardown": "strict-controller",
        "peak_general_overhead_bootstrapping": "strict-controller",
        "peak_general_listener_dynamic_attach_symbol": "strict-controller",
        "peak_general_listener_initial_attach_one": "strict-controller",
        "peak_general_listener_initial_attach_batch": "strict-controller",
    },
    "src/malloc_interceptor.c": {
        "PEAK_MALLOC_REPLACE_FAST": "support-init",
        "DO_REPLACE_FAST": "support-init",
        "malloc_interceptor_attach": "support-init",
        "malloc_interceptor_revert_all_in_transaction": "support-init",
        "malloc_interceptor_flush_rollback": "support-init",
        "malloc_interceptor_detach": "support-shutdown-debt",
    },
    "src/filesystem_stat_guard.c": {
        "peak_filesystem_stat_guard_attach": "attach-support-strict",
    },
    "src/pthread_listener.c": {
        "pthread_listener_attach_support": "attach-support-strict",
        "pthread_listener_attach": "support-init",
        "pthread_listener_flush_teardown": "support-shutdown-debt",
        "pthread_listener_dettach": "support-shutdown-debt",
    },
    "src/mpi_interceptor.c": {
        "mpi_interceptor_attach": "support-init",
        "mpi_interceptor_restore_finalize_for_direct_call": "support-shutdown-debt",
        "mpi_interceptor_dettach": "support-shutdown-debt",
    },
    "src/cuda_interceptor.cpp": {
        "peak_cuda_attach_capture_entry": "attach-support-strict",
        "peak_cuda_replace_fast": "support-init",
        "cuda_interceptor_attach": "support-init",
        "cuda_interceptor_dettach": "support-shutdown-debt",
    },
    "src/gum_peak_darwin_patch_api.c": {
        "peak_gum_darwin_begin_stage": "darwin-staged-prepare",
        "peak_gum_darwin_end_stage": "darwin-staged-prepare",
        "peak_gum_darwin_prepare_attach": "darwin-staged-prepare",
        "peak_gum_darwin_prepare_replace": "darwin-staged-prepare",
        "peak_gum_darwin_finish_staged_mutation": "darwin-staged-prepare",
    },
    "src/unsafe_gum_prologue.c": {
        "peak_gum_interceptor_attach_target": "strict-target-attach",
    },
    "cmake/peak-gum/gum_peak_pc_api.c": {
        "gum_interceptor_peak_attach_exact": "strict-target-attach",
        "gum_interceptor_peak_prepare_staged_mutation": "linux-staged-prepare",
        "gum_interceptor_peak_finish_staged_mutation": "linux-staged-prepare",
        "peak_gum_fast_unwind_ensure": "support-init",
        "peak_gum_fast_unwind_shutdown": "support-shutdown-debt",
    },
}


def read_source(repo_root, rel, path):
    del repo_root, rel
    return path.read_text(encoding="utf-8")


def classify_function(rel, line_no, function_starts):
    anchors = FUNCTION_ANCHORS.get(rel)
    if anchors is None:
        if rel == "src/dlopen_interceptor.c":
            return "dlopen-controller"
        return None

    active = None
    for start_line, function_name in function_starts.get(rel, []):
        if start_line > line_no:
            break
        active = function_name
    if active is None:
        return None
    return anchors.get(active)


def anchor_definitions(source, anchors):
    # Call sites do not change the enclosing function. Counting them as
    # boundaries incorrectly reclassified preload mutations after an attach
    # helper was called from the same function.
    starts = []
    for name in anchors:
        pattern = (rf"\b{re.escape(name)}\s*\([^)]*\)\s*\{{|"
                   rf"^\s*#define\s+{re.escape(name)}\s*\(")
        for match in re.finditer(pattern, source, re.MULTILINE):
            starts.append((source.count("\n", 0, match.start()) + 1, name))
    return sorted(starts)


def count_mutations(repo_root):
    function_starts = collections.defaultdict(list)
    source_paths = []

    for path in (repo_root / "src").glob("**/*"):
        if path.suffix not in (".c", ".cc", ".cpp", ".h", ".hpp"):
            continue

        rel = path.relative_to(repo_root).as_posix()
        source = read_source(repo_root, rel, path)
        source_paths.append((rel, source))
        anchors = FUNCTION_ANCHORS.get(rel, {})
        function_starts[rel] = anchor_definitions(source, anchors)

    for rel in ("cmake/peak-gum/gum_peak_pc_api.c",):
        path = repo_root / rel
        source = read_source(repo_root, rel, path)
        source_paths.append((rel, source))
        anchors = FUNCTION_ANCHORS[rel]
        function_starts[rel] = anchor_definitions(source, anchors)

    found = collections.defaultdict(collections.Counter)
    unclassified = []
    for rel, source in source_paths:
        for line_number, line in enumerate(source.splitlines(), 1):
            stripped = line.strip()
            if stripped.startswith("//") or stripped.startswith("*"):
                continue
            for match in MUTATION_RE.finditer(line):
                category = classify_function(rel, line_number, function_starts)
                if category is None:
                    unclassified.append(
                        f"{rel}:{line_number}: {match.group(0)}"
                    )
                    continue
                found[(category, rel)][match.group(1)] += 1

    return {key: dict(counter) for key, counter in found.items()}, unclassified


def main():
    if len(sys.argv) != 2:
        print("usage: check_gum_mutation_allowlist.py <repo-root>",
              file=sys.stderr)
        return 2

    repo_root = pathlib.Path(sys.argv[1]).resolve()
    found, unclassified = count_mutations(repo_root)

    if unclassified or found != EXPECTED:
        print("Direct Gum mutation allowlist mismatch.", file=sys.stderr)
        print("Any new gum_interceptor attach/detach/replace/revert/"
              "transaction/flush site needs an explicit strict-detach review.",
              file=sys.stderr)
        if unclassified:
            print(f"unclassified: {unclassified}", file=sys.stderr)
        print(f"expected: {EXPECTED}", file=sys.stderr)
        print(f"found:    {found}", file=sys.stderr)
        return 1

    print("gum_mutation_allowlist_ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
