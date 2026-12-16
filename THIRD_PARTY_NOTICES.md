# Third-party notices: pp-cpp-mesh

pp-cpp-mesh vendors one third-party library that can reach a consumer's binary: miniupnpc, the UPnP-IGD client,
built and linked when `PP_MESH_WITH_UPNP` is on (the default except on Android and iOS). What it fetches beyond that
is used only to build its tests.

A product that pins this repository joins this file to its own notices, as for every repository it pins (pp-specs
cpp-source-layout CS023). `third_party/UPSTREAM.json` lists the components below, and `scripts/check_third_party_notices.py`
(pp-cpp-common's, copied unchanged) keeps this file in step with it and with what is vendored and fetched. pp's own
repositories, pinned in `cmake/PpPins.cmake`, carry their own file.

## Shipped

### miniupnpc

- **Version:** 2.3.3+42965d7e (a development snapshot after 2.3.3: upstream commit `42965d7e763b4f894986dd8feb19db7920ea0766` of 2026-06-10; its `VERSION` file says 2.3.3)
- **Source:** https://github.com/miniupnp/miniupnp (directory `miniupnpc`; project page https://miniupnp.tuxfamily.org/), by Thomas Bernard
- **Licence:** `BSD-3-Clause`
- **In this repository:** `third_party/miniupnpc`: linked into `pp_mesh_reachability` when `PP_MESH_WITH_UPNP` is on
- **Changed by pp:** yes, slightly; the code remains its authors' work. `src/addr_is_reserved.c`: the `IP()` macro casts its result to `uint32_t`. `LICENSE`: upstream's is a link to its repository's root `LICENSE`; this copy holds that file's text, unchanged. Upstream's `Makefile` is not carried; the build uses upstream's `CMakeLists.txt`.

#### `third_party/miniupnpc/LICENSE`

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

## Build and test only

### GoogleTest

- **Version:** 1.14.0 (tag `v1.14.0`)
- **Source:** https://github.com/google/googletest
- **Licence:** `BSD-3-Clause`
- **In this repository:** `cmake/consumers/basic/CMakeLists.txt`: the CI consumer check's own googletest (this repository's tests take it through the pp-cpp-third-party pin, which lists it)
- **Changed by pp:** no
