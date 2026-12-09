#!/usr/bin/env bash
# Run the mesh's lab: tools/lab/run.sh <path to pp-mesh-lab-node> [scenario ...] (all scenarios when none named).
# Needs Docker. The node runs inside the container, so the image uses this machine's distribution (LAB_BASE_IMAGE to
# choose another). Logs: LAB_OUT (default ./lab-out), one file per scenario and node.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
node="$(realpath "$1")"
shift
base="${LAB_BASE_IMAGE:-$(. /etc/os-release && echo "${ID}:${VERSION_ID}")}"
docker build -q -t pp-mesh-lab --build-arg "BASE=${base}" "${here}" >/dev/null
out="${LAB_OUT:-${PWD}/lab-out}"
mkdir -p "${out}"
exec docker run --rm --privileged \
  -v "${node}:/lab/bin/pp-mesh-lab-node:ro" -v "${here}:/lab/tools:ro" -v "${out}:/lab/out" \
  pp-mesh-lab --node /lab/bin/pp-mesh-lab-node --out /lab/out "$@"
