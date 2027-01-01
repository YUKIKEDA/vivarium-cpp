# vivarium-cpp Repository Guide for Agents

Keep each invariant in one source of truth and enforce it with C++23 concepts, CMake `-Werror`/`/WX`, Doxygen/Sphinx quality checks, and CI.

## Single Sources of Truth

| Concern | Authoritative Source | Consumed By |
| --- | --- | --- |
| Public C++23 API & schema concepts | `include/vivarium/*.hpp` | Library, tests, examples, Doxygen (`Doxyfile`) → Breathe/Sphinx |
| Python guest SDK runtime (zero PyPI deps) | `src/python_runtime/vivarium_guest_runtime/` | `cmake/embed_python_runtime.py` → `embedded_python_runtime.hpp` |
| CPython bundle manifest (16 pinned entries) | `src/python_bundler.cpp` | `resolve_python`, `ensure_python_bundle` |
| Documentation & snippet verification | `tools/check_quality.py` | `docs/reference/cpp-*.md`, `cpp compile` blocks, Sphinx build |

## Enforced Invariants

| Rule | Enforcer |
| --- | --- |
| C++23 whitelist (`Serializable<T>`) rejects `char`, `void*`, `std::set`, and unregistered structs at compile time | `tests/cpp/test_schema_and_wire.cpp` `static_assert` |
| Zero warnings on MSVC `/W4 /WX`, GCC/Clang `-Wall -Wextra -Wpedantic -Werror`, and ASan/UBSan | `.github/workflows/ci.yml` (`cpp-cross-platform`) |
| 1 lease = 1 OS mapping, 3-phase atomic SHM creation, and host-authoritative descriptor normalization | `tests/cpp/test_shared_memory_stress.cpp` |
| Interactive transactions stay Experimental / Opt-in (`allow_interactive_transactions = false`, `interactive_transaction_timeout = 30s`) | `include/vivarium/host_options.hpp`, `tests/cpp/test_python_e2e.cpp` |
| Python guest runtime and emitted SDKs pass `ruff` and 3-OS `ty check --error-on-warning` | `tests/cpp/test_sdk_emitter_fuzz.cpp`, CI Python QA step |
| Every public header declaration has complete Doxygen comments (`WARN_AS_ERROR = YES`) and every public symbol appears in `docs/reference/cpp-*.md` | `tools/check_quality.py` |
| Out-of-tree `find_package(Vivarium CONFIG REQUIRED)` builds and runs cleanly | CI consumer smoke step |

## Pre-Push Checks

1. Configure and build with `-DVIVARIUM_WARNINGS_AS_ERRORS=ON` and run `ctest --test-dir build --output-on-failure`
2. Run both `vivarium_console_studio` and `vivarium_gui_pump_studio`
3. Run `ruff check`, `ruff format --check`, and `ty check --error-on-warning` on Python runtime, tests, examples, and exported SDKs
4. Run `clang-format --dry-run --Werror` on `include/`, `src/`, `examples/`, and `tests/cpp/`
5. Run `python tools/check_quality.py` (Doxygen XML, bidirectional Reference coverage, `cpp compile` blocks, Sphinx `-W`)
6. Check that no local workspace paths or user home directories are committed in tracked files
