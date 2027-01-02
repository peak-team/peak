# Module-qualified memory attribution regression

Run on Linux with Bash, a C++ compiler, Python 3 and a PEAK preload library.

```sh
test/memory/qualified_selector/run.sh /path/to/libpeak.so correct
```

The fixture checks raw linkage names, basenames, full C++ signatures, unique
shorthand, ambiguous overload rejection, legacy short names, and mixed
qualified/legacy selectors. It exercises nested allocations in the selected
DSO, a same-named function in an unrelated DSO, a loader constructor, and an
independent legacy C function. It checks CPU resolution and matched
allocation/free counts. CTest runs this regression automatically; a manual
run prints the temporary directory containing the memory and CPU reports.

## Physical detach and reattach

Use a matching library and helper on a system supporting physical transitions:

```sh
PEAK_DETACH_HELPER=/path/to/peak_detach_helper \
  test/memory/qualified_selector/run_detach.sh /path/to/libpeak.so correct
```

Set `PEAK_TEST_LATE_LOAD=1` to exercise a target first loaded from application
code. On a signal-backend system, select `PEAK_DETACH_BACKEND=signal` instead.

The test requires consecutive safe physical detach and reattach successes for
the same selector, a nested allocation/free pair strictly inside the detached
interval (excluding transition boundaries), and a final CPU count greater than
the reattach request count. This checks allocation filtering independently of
whether the CPU hook is currently installed.
