# Agent guide for pp-cpp-mesh

Read the [common agent guide](https://github.com/people-post/pp-specs/blob/main/agents/COMMON.md) first. This file adds
what is specific to this repository.

## What this repository is

The mesh over Amp (`pp::mesh`, headers under `include/mesh/`): one `MeshHost` per process, with peer reach (direct,
punched, through a circuit), the directory, the DHT, the circuit and media relays, dial-back and the hole punch, relay
admission, and the services a node serves by role. It owns no product logic and no UI. The transport is Amp's, and the
shared types are pp-cpp-mesh-types'.

## What it builds on

All pinned in `cmake/PpPins.cmake`:

- pp-cpp-amp: links, channels, the link events the mesh reads;
- pp-cpp-mesh-types: the shared records (rows, hops, limits, executors);
- pp-cpp-crypto: keys, PeerIds, signatures;
- pp-cpp-common: the runtime, JSON, executors, metrics;
- pp-specs: the shared contracts' frozen vectors, for tests;
- pp-cpp-third-party: googletest.

miniupnpc is vendored under `third_party/`, built only with `PP_MESH_WITH_UPNP`. `THIRD_PARTY_NOTICES.md` credits it
(what it is, its licence, what pp changed); `third_party/UPSTREAM.json` records each component, and
`scripts/check_third_party_notices.py` (pp-cpp-common's) keeps both in step with `third_party/` and the build's fetches (pp-specs cpp-source-layout CS023).

## Docs

- [README.md](README.md): the parts, the host surface, the projects, the contracts.
- [docs/THREADING.md](docs/THREADING.md): lanes and executors; read before touching anything that posts or waits.
- [docs/PEER_REACH.md](docs/PEER_REACH.md): how a peer is reached, and where each candidate list comes from.
- [docs/ERRORS.md](docs/ERRORS.md), [docs/DHT.md](docs/DHT.md), [docs/DIRECTORY.md](docs/DIRECTORY.md),
  [docs/BUILD.md](docs/BUILD.md), and `docs/contracts/`.
- `projects/`: media-hop-reachability (H001–H013), home-reach (HR001–HR007).

## Build, test and checks

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build && ctest --test-dir build -j8
./scripts/check_format.sh                 # clang-format 23.1.5; --fix to format
./scripts/check_common_cmake_copies.sh    # cmake/PpFetchPin.cmake is pp-cpp-common's, at the pin
./scripts/check_layers.sh                 # include edges follow each folder library's DEPS
python3 scripts/check_log_text.py         # ids and addresses in log lines go through LogId / LogAddress (pp-cpp-common's)
```

Warnings are errors (`PP_MESH_WARNINGS_AS_ERRORS`). CI builds and tests on Linux, Windows and macOS, and runs an
address and undefined-behaviour sanitizer build (Debug), the fuzz targets under libFuzzer (`tests/fuzz/`), a build
with UPnP on, and `cmake/consumers/basic`. `required` gathers them; docs-only changes skip the builds. `tools/lab` is
the mesh's own lab node (`PP_MESH_BUILD_LAB`), run nightly by `lab-nightly`.

## Rules here

- **Layers.** Each folder under `src/` is a library with its `DEPS`; `check_layers.sh` refuses an include outside them.
  Add the edge in CMake, or don't include.
- **`include/` is installed and public; `internal/` is never installed.** A consumer's build breaking (a removed or
  renamed function, type or field, a changed meaning) is a major. Deprecate in the doc comment, not with
  `[[deprecated]]`: consumers build with warnings as errors.
- **The wire holds against released versions:** relay, punch, directory and DHT messages. A new field is optional, and
  an older reader ignores it. A mixed-version run goes with any change to them.
- **Tests drive Amp by hand** on a virtual clock (`src/testing/`). A sync call runs on its own thread while the test
  pumps (`test::WhilePumping`); never let a test spin the clock ahead of real time.
- **Servers by role** (pp-specs mesh-node-boundary MB006): a host builds only the servers it serves. Keep it so.
- **A peer's words are one safe line.** Free text off the wire (an `error`, a `message`, a refusal's text) is read
  through `LogOutsideText` where it is decoded, and a peer's token in a log line (an epoch id) where it is written:
  it reaches log lines and the failures consumers get.

## Common tasks

| Task | Where to look |
|------|---------------|
| Reach and dialling | `src/reach/`, [docs/PEER_REACH.md](docs/PEER_REACH.md) |
| Punch, dial-back, reachability probe, UPnP | `src/reachability/`, `projects/home-reach/` |
| Circuit and media relays | `src/l4/circuit/`, `src/l4/media_relay/` |
| Directory, DHT | `src/discovery/`, `src/dht/`, `docs/DIRECTORY.md`, `docs/DHT.md` |
| The host surface | `include/mesh/host/`, `src/host/` |
| A decoder of outside bytes (its fuzz target) | [tests/fuzz/README.md](tests/fuzz/README.md) |
| A lab scenario | `tools/lab/README.md` |
| Release | README, "Versions": version bump last, tag the green merge commit |
