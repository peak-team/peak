# Reproduce module-qualified memory attribution

Run on Linux with Bash, a C++ compiler, Python 3, and a PEAK preload library.

```sh
test/memory/qualified_selector/run.sh /path/to/libpeak.so baseline
test/memory/qualified_selector/run.sh /path/to/libpeak.so correct
```

The first command checks the known reproduction on the original library.
The second checks the intended behavior and exits with an error if it detects
missing attribution or attribution to a rejected target. The driver reports
the temporary output directory and leaves its CSV files and CPU reports there.
The application invokes the selected function through a nested allocation,
invokes the same named function in an unrelated DSO, and loads a third DSO
whose constructor invokes the selected function.

## Observed x86-64 results

The baseline library SHA-256 was
`3d9468c6d55089b404ac25493dd10027da94721196155f73d9bbc97db90ee20e`.
The audit experiment at `89c8564162fd24d82b246b3e361cf9d97ac1b3e1`
used library SHA-256
`4b2f4909a50595127f8b8beeea0c05b55bddc7e3f9a0d5d6198e47244c365f16`.
Counts below denote complete allocation/free pairs in the order
selected DSO, foreign DSO, loader constructor.

| Selector | CPU calls | Baseline | Audit experiment |
| --- | ---: | ---: | ---: |
| Absolute path and mangled symbol | 7 | 0 / 0 / 0 | 6 / 0 / 1 |
| Basename and mangled symbol | 7 | 0 / 0 / 0 | 6 / 0 / 1 |
| Absolute path and complete signature | 7 | 0 / 0 / 0 | 6 / 0 / 1 |
| Absolute path and unique qualified shorthand | 7 | 0 / 0 / 0 | 6 / 0 / 1 |
| Legacy unqualified short name | 0 | 6 / 6 / 1 | 6 / 6 / 1 |
| Absolute path and ambiguous qualified shorthand | 0 | 0 / 0 / 0 | 6 / 0 / 1 |

The CPU resolver rejected the ambiguous shorthand with two candidates.
The audit experiment still recorded seven allocation/free pairs, so it
failed the attribution contract.

## Vista Arm64 observation

In the earlier fixed DSO fixture without the loader constructor, the
absolute path and mangled selector recorded six CPU calls in both arms.
The baseline and raw-symbol audit experiment each wrote only the initial
memory row. Gum's libdwarf backend can return a short debug name where the
selector contains an ELF linkage name. The Vista fixture log did not record
the name and PC of each frame, so the precise failing lookup remains
unconfirmed. This is separate from a full-workload overhead measurement.

The Vista collector diagnostic observed the intended stack frames as `leaf`
and `target`. The raw-selector table contained
`_ZN13selector_test6targetEm`, so the lookup failed even though the stack
included the target.

## Physical detach and reattach

Use the helper alongside the matching test library:

```sh
PEAK_DETACH_HELPER=/path/to/peak_detach_helper \
  test/memory/qualified_selector/run_detach.sh /path/to/libpeak.so correct
```

The test requires consecutive safe physical detach and reattach successes for
the exact same selector. It compares allocation and free timestamps against
that interval on the shared monotonic clock, excluding the reattach stop
window and a boundary margin. It also requires the final CPU count to exceed
the reattach request count. The unique allocation size identifies a nested
call through the selected DSO.

On local x86-64 with the helper backend, the frozen baseline recorded 0
detached allocation/free pairs and its CPU call count increased from 52 to
948. The audit library recorded 64 pairs and its CPU call count increased
from 52 to 932. The latter is a positive control for this fixture only.
It still fails the separate ambiguous-target regression, and physical
detach attribution on Arm64 awaits a corrected library. Local signal-backend
runs did not produce a complete detach/reattach interval.


Set `PEAK_TEST_LATE_LOAD=1` to exercise a module first loaded from application
code. The same test then requires resolver/controller publication before
physical detach can occur.

The range-based candidate passed all six fixed x86-64 selector cases,
including same-name exclusion and ambiguous overload rejection. The helper
backend reported 91 nested allocation/free pairs inside the physical detach
interval, with the CPU count increasing from 50 to 904 after reattach. Late loading reported 92 pairs and 50 to 903
CPU calls.
Candidates without a reported symbol size supply no range. Arm64 validation
requires a candidate built and run on Vista.
