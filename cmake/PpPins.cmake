# pp-cpp-mesh's pin list: the repositories it builds against, at one release tag each (pp-specs cpp-source-layout
# CS016). A build that pinned one of these first keeps its own tag; -D<PREFIX>_GIT_TAG=… overrides one tag,
# -D<PREFIX>_SOURCE_DIR=… one repository's source, -DPP_SIBLINGS_DIR=.. all of them.

include(PpFetchPin)

#      repo                 tag             used by
pp_pin(pp-cpp-common        TAG v1.10.0)    # the runtime, JSON, executors, metrics
pp_pin(pp-cpp-crypto        TAG v2.1.0)     # keys and PeerIds, signatures
pp_pin(pp-cpp-mesh-types    TAG v2.4.0)     # the vocabulary (mesh/types/): rows, hops, limits, executors
pp_pin(pp-cpp-amp           TAG v9.7.0)     # the transport: links, channels, ports
pp_pin(pp-cpp-third-party   TAG v1.0.0)     # tests: googletest
pp_pin(pp-specs             TAG v1.3.0)     # tests: the shared contracts' frozen vectors (cmake/PpSpecs.cmake)
