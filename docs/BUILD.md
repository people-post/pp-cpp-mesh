# Building pp-cpp-mesh

## On its own

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

As the top-level project it builds its tests (`PP_MESH_BUILD_TESTS`) and its lab node (`PP_MESH_BUILD_LAB`), both on
by default there; the tests take googletest from pp-cpp-third-party and read pp-specs' frozen vectors. Every
dependency comes in at its pin in [`cmake/PpPins.cmake`](../cmake/PpPins.cmake): `-DPP_CPP_AMP_SOURCE_DIR=<checkout>`
(and the same for common, crypto, mesh-types, `PP_SPECS_SOURCE_DIR` for pp-specs) builds against a local one instead,
and `-DPP_SIBLINGS_DIR=..` against checkouts beside this one.

## Inside another project

Add the repository's root, at a release tag (pp-specs
[cpp-source-layout § 8](https://github.com/people-post/pp-specs/blob/main/programs/cpp-source-layout/README.md)):

```cmake
include(FetchContent)
FetchContent_Declare(pp_cpp_mesh
  GIT_REPOSITORY https://github.com/people-post/pp-cpp-mesh.git
  GIT_TAG v14.1.1)
FetchContent_MakeAvailable(pp_cpp_mesh)   # or add_subdirectory(<checkout>), or pp_pin + pp_pin_make_available
target_link_libraries(your_target PRIVATE pp_mesh)
```

What it needs and what it reads:

- **CMake** 3.24 or newer.
- **Languages:** C and C++ (`project()` must enable both; pp-cpp-crypto's own needs apply too, see its docs/BUILD.md).
  **C++20**.
- **pp-cpp-common, pp-cpp-crypto, pp-cpp-mesh-types, pp-cpp-amp:** a build that already has `pp_common`, `pp_crypto`,
  `pp_mesh_types`, `pp_amp_link` keeps its own; a build that pinned them first (`pp_pin`) keeps its tags; otherwise
  this repository's pins are fetched.
- **UPnP** (`PP_MESH_WITH_UPNP`, on except on Android / iOS): a `miniupnpc::miniupnpc` the build already has is used
  as it is; otherwise the vendored miniupnpc (a 2.3.3 development snapshot, credited in `THIRD_PARTY_NOTICES.md`)
  comes in under this repository's binary folder.
- **Windows:** its targets carry `NOMINMAX`. It does not choose the MSVC runtime library: the consumer's setting
  applies.
- **Options:** `PP_MESH_BUILD_TESTS` and `PP_MESH_BUILD_LAB` (default: on only as the top-level project; with the tests
  on, a googletest the build already has, `GTest::gtest`, is used as it is), `PP_MESH_WARNINGS_AS_ERRORS` (its own
  targets and the dependencies it adds; default: the shared `PP_WARNINGS_AS_ERRORS` when the build sets it, otherwise
  on only as the top-level project), `PP_MESH_WITH_UPNP`, and the pins' variables (`PP_CPP_<NAME>_GIT_TAG`, `PP_CPP_<NAME>_SOURCE_DIR`,
  `PP_SIBLINGS_DIR`).
- It sets no cache value of anyone else's and no directory-wide definitions.

CI's `consumer` job configures and builds [`cmake/consumers/basic`](../cmake/consumers/basic/CMakeLists.txt), a project
that defines its own googletest first and then adds this repository this way, and configures it again with the tests
on.

## Pins

[`cmake/PpFetchPin.cmake`](../cmake/PpFetchPin.cmake) is a byte-for-byte copy of pp-cpp-common's, the canonical one, at
the pinned tag; `scripts/check_common_cmake_copies.sh` checks it (CI's format job). A change to it goes to pp-cpp-common
first.
