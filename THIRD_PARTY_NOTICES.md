# Third-party notices

What third-party code this repository carries, so that a product that pins it can credit the authors (pp-specs
cpp-source-layout CS023, README § 11). `third_party/UPSTREAM.json` records each component; pp-cpp-common's
`scripts/check_third_party_notices.py`, copied here, keeps both in step with what is vendored and fetched. pp's own repositories, pinned in `cmake/PpPins.cmake`, carry their own file.

## Can reach a binary

### miniupnpc

- **Path:** `third_party/miniupnpc`
- **Version:** 2.3.3 development snapshot (its `VERSION` file says 2.3.3): upstream commit
  `42965d7e763b4f894986dd8feb19db7920ea0766` of 2026-06-10, "minixml.c: fix 1-byte out-of-bounds read"
- **Origin:** <https://github.com/miniupnp/miniupnp>, directory `miniupnpc` (project page
  <https://miniupnp.tuxfamily.org/>), by Thomas Bernard
- **Licence:** BSD-3-Clause
- **In a binary:** when `PP_MESH_WITH_UPNP` is on (the default except on Android and iOS), linked into
  `pp_mesh_reachability`.
- **Changed by pp:** yes, in small ways; the code remains its authors' work.
  - `src/addr_is_reserved.c`: the `IP()` macro casts its result to `uint32_t`.
  - `LICENSE`: upstream's is a link to its repository's root `LICENSE`; this copy holds that file's text, unchanged.
  - Upstream's `Makefile` is not carried; the build uses upstream's `CMakeLists.txt`.

```text
BSD 3-Clause License

Copyright (c) 2005-2026, Thomas BERNARD
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

3. Neither the name of the copyright holder nor the names of its
   contributors may be used to endorse or promote products derived from
   this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## Build and test only (not shipped)

- **googletest**, BSD-3-Clause, <https://github.com/google/googletest>. This repository's tests take it through the
  pp-cpp-third-party pin, which lists it.
  - **Fetched:** `https://github.com/google/googletest.git` at `v1.14.0` by `cmake/consumers/basic` (the
    consumer build check).
