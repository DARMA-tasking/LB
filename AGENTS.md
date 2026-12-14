# Working on DARMA/LB

DARMA/LB is a C++ library for distributed load balancing over `comm`, with MPI
and an optional VT backend. TemperedLB balances per-rank work using task load,
communication costs, and memory constraints where configured.

## Where to start

- [Driver and public entry points](src/vt-lb/algo/driver/) contain `runLB` and
  `runLBAllGather`. [Examples](examples/) show how callers configure and run LB.
- [TemperedLB](src/vt-lb/algo/temperedlb/) contains the iteration loop, basic
  task transfer, relaxed and strict cluster transfer, and the work model.
  Start in `temperedlb.h` to trace how configuration selects these paths.
- [Phase input](src/vt-lb/input/) reads JSON traces (including Brotli-compressed
  traces) and YAML configuration. [Model types](src/vt-lb/model/) define tasks,
  communication edges, shared blocks, and per-rank phase data.
- [Unit tests](tests/unit/) cover the algorithm and input helpers. The
  [toy memory fixtures](data/user-defined-memory-toy-problem/) exercise strict
  transfers with real rank traces.

## Working in this repo

- Check `git status --short` and preserve existing changes. Trace the behavior
  from its caller through the relevant strategy and tests before editing.
  Keep routine edits in LB source and tests, outside vendored dependencies in
  `tpl/` and `tests/extern/` and generated build and install files.
- Match surrounding C++ style, including two-space indents, the project license
  header, include guards, and `.impl.h` for template definitions where used.
- Preserve the `<vt-lb/...>` headers and the installed `vtLB` CMake package
  (`vt::lib::vt-lb`). LB consumes `comm::comm` through `find_package(comm CONFIG)`.
  Keep shared algorithm code backend-independent. C++20 is the default and
  C++17 is supported. Preserve both `COMM_COMMUNICATOR` paths when changing
  communicator templates.
- When changing dependency setup, preserve the single compiled `fmt` provider
  for nested builds. [Provider selection](cmake/setup_fmt.cmake) checks that the
  parent provider matches LB's vendored `fmt` version.

## Load-balancing contracts

- Keep collective registration and calls in the same order across participating
  ranks, including ranks with no local tasks. Use the supplied communicator and
  keep polling until outstanding transfer work is complete. When a message
  changes, update its `serialize` method for every field the receiver needs.
- Keep each task assigned to exactly one rank and keep pinned tasks on their
  original rank. Preserve the correspondence between a moved task and its
  communication edges. Keep graph edge resolution and symmetry on the same
  condition as cluster transfer (`Configuration::usesClusterTransfer()`).
- Each trial starts from the original phase data. Preserve its restoration and
  the best trial's returned placement. `runLBAllGather` returns the placement on
  every rank. Keep global gathers scoped to operations that need a global view.
- For strict shared-block transfer, keep clusters atomic and enforce rank memory
  budgets with each resident shared block counted once. Check lock and completion
  paths for both accepted and declined requests. An accepted move must decrease
  the pair's maximum work or, when the maximum ties, decrease its total work.
- In the YAML driver, `configuration.work_model.memory_info.rank_max_memory_bytes`
  sets the budget for each rank. Preserve the unbounded default for older inputs
  that omit this setting.

## Build and verify

Use the [README](README.md) to install a compatible `comm` package. An MPI-only
build also needs the Magistrate package, normally installed alongside `comm`.
From the LB root, point `CMAKE_PREFIX_PATH` at that installation and reuse an
existing build only if its backend and compiler match the check. If compilation
fails at `COMM_LOG` calls, compare CMake's cached `comm_DIR` with the intended
installation.

```sh
comm_prefix=/path/to/comm/install
cmake -S . -B build/agent-mpi -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_PREFIX_PATH="$comm_prefix" -Dvt_backend_enabled=OFF \
  -Dlb_tests_num_nodes=2 -DBUILD_TESTING=ON -DVT_LB_TESTS_ENABLED=ON
cmake --build build/agent-mpi --parallel
ctest --test-dir build/agent-mpi --output-on-failure
```

- For a focused TemperedLB check, build `temperedlb_basic` and `temperedlb_nompi`
  and pass `-R '^temperedlb_(basic_proc_[12]|nompi)$'` to CTest. The quick build
  registers one- and two-rank MPI runs. Use more ranks when the case needs them.
  Reuse `TestParallelHarness` for backend coverage and `.nompi.cc` for tests
  that need no MPI launcher.
- When changing placement or memory accounting, add a focused regression if
  existing coverage misses the behavior. Use fixed seeds for generated inputs
  and check task ownership, pinned tasks, or memory limits as appropriate.
- For shared headers or build changes, check the affected configuration in a
  separate build. Use `-DCMAKE_CXX_STANDARD=17` with compatible dependencies for
  the C++17 check. For VT, use `-Dvt_backend_enabled=ON` and confirm the installed
  `comm` has VT enabled so the typed tests exercise it. For install or export
  changes, build a downstream consumer against the installed package. The CI
  compiler matrix lives in [docker-bake.hcl](docker-bake.hcl).
- Review the diff and run `git diff --check`. Report which checks ran, including
  the backend and rank counts where relevant, and any blockers.

## Git and pull requests

Stage, commit, push, or open a PR when requested. For issue work, use the
`<issue>-<slug>` branch convention, prefix the PR title and non-merge commit
subjects with `#<issue>:`, and include `Fixes #<issue>` in the PR body. CI checks
issue references, commit signatures, and whitespace.
[PR workflows](.github/workflows/)
