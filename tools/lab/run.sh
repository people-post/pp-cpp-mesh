#!/usr/bin/env bash
# Run the mesh's lab: tools/lab/run.sh <path to pp-mesh-lab-node> [--repeat N] [scenario ...] (all when none named).
# Its machinery is pp-cpp-amp's (tools/lab there: the container, netlab.py, labnode.py): LAB_LIB, by default the copy
# this build fetched (build/_deps/pp_cpp_amp-src/tools/lab). Needs Docker. Logs and summary.json: LAB_OUT (./lab-out).
# LAB_RELEASED_NODE: a released pp-mesh-lab-node, for the mixed-version scenario (M9).
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "${here}/../.." && pwd)"
lib="${LAB_LIB:-${repo}/build/_deps/pp_cpp_amp-src/tools/lab}"
if [ ! -f "${lib}/netlab.py" ]; then
  echo "no netlab.py in ${lib}: configure the build first, or set LAB_LIB to pp-cpp-amp's tools/lab" >&2
  exit 2
fi
lib="$(realpath "${lib}")"
node="$(realpath "$1")"
shift
base="${LAB_BASE_IMAGE:-$(. /etc/os-release && echo "${ID}:${VERSION_ID}")}"
docker build -q -t pp-lab --build-arg "BASE=${base}" "${lib}" >/dev/null
out="${LAB_OUT:-${PWD}/lab-out}"
mkdir -p "${out}"
released=()
if [ -n "${LAB_RELEASED_NODE:-}" ]; then
  released=(-v "$(realpath "${LAB_RELEASED_NODE}"):/lab/bin/released:ro" -e LAB_RELEASED=/lab/bin/released)
fi
exec docker run --rm --privileged -e PYTHONPATH=/lab/lib:/lab/tools "${released[@]}" \
  -v "${node}:/lab/bin/node:ro" -v "${lib}:/lab/lib:ro" -v "${here}:/lab/tools:ro" -v "${out}:/lab/out" \
  pp-lab --node /lab/bin/node --out /lab/out "$@"
