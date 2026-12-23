# Fuzz targets of the mesh's decoders of outside bytes (pp-specs cpp-source-layout CS027), built by pp-cpp-common's
# pp_fuzz_target() (its docs/FUZZ.md): with -DPP_FUZZ=ON (clang) libFuzzer runs each from a fixed seed on every pull
# request; in every other build each replays its seeds as a test. README.md lists the decoders and their targets.

if(NOT COMMAND pp_fuzz_target)
  message(FATAL_ERROR "pp-cpp-mesh's fuzz targets need pp_fuzz_target() from pp-cpp-common >= v1.14.0")
endif()

# What the targets stand on: the mesh with its internal headers, two Amp nodes on in-memory I/O.
add_library(pp_mesh_fuzz_support STATIC support/mesh_fuzz_host.cpp support/served.cpp support/answered.cpp)
target_include_directories(pp_mesh_fuzz_support PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
pp_mesh_use_internal_headers(pp_mesh_fuzz_support)
target_link_libraries(pp_mesh_fuzz_support PUBLIC pp_mesh pp_mesh_testing sodium)

# MAX_LEN is the longest input libFuzzer tries, 4096 by default. A target whose seeds are longer sets 16384: a signed
# DHT record or directory row (ML-DSA keys and signatures) runs to 7–9 KB, a UPnP description to 4.6 KB.

# What a node serves to anyone who opens the channel (README.md, group A). Each input runs a fresh pair of nodes and a
# handshake (about 10 ms with the sanitizers): 2000 inputs each.
pp_fuzz_target(pp_mesh_fuzz_dht_server
  SOURCES dht_server_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS dht_server
  RUNS 2000
  MAX_LEN 16384)
pp_fuzz_target(pp_mesh_fuzz_directory_server
  SOURCES directory_server_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS directory_server
  RUNS 2000)
pp_fuzz_target(pp_mesh_fuzz_circuit_relay_server
  SOURCES circuit_relay_server_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS circuit_relay_server
  RUNS 2000)
pp_fuzz_target(pp_mesh_fuzz_media_relay_server
  SOURCES media_relay_server_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS media_relay_server
  RUNS 2000)
pp_fuzz_target(pp_mesh_fuzz_punch_server
  SOURCES punch_server_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS punch_server
  RUNS 2000)
pp_fuzz_target(pp_mesh_fuzz_dial_back_server
  SOURCES dial_back_server_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS dial_back_server
  RUNS 2000)

# What the peers a node asks answer it (README.md, group B; group C, the directory's rows, rides directory_client).
# A fresh pair each input, as above: 2000 inputs each.
pp_fuzz_target(pp_mesh_fuzz_dht_client
  SOURCES dht_client_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS dht_client
  RUNS 2000
  MAX_LEN 16384)
pp_fuzz_target(pp_mesh_fuzz_directory_client
  SOURCES directory_client_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS directory_client
  RUNS 2000
  MAX_LEN 16384)
pp_fuzz_target(pp_mesh_fuzz_circuit_client
  SOURCES circuit_client_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS circuit_client
  RUNS 2000)
pp_fuzz_target(pp_mesh_fuzz_media_relay_client
  SOURCES media_relay_client_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS media_relay_client
  RUNS 2000)
pp_fuzz_target(pp_mesh_fuzz_punch_client
  SOURCES punch_client_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS punch_client
  RUNS 2000)
pp_fuzz_target(pp_mesh_fuzz_punch_target
  SOURCES punch_target_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS punch_target
  RUNS 2000)
pp_fuzz_target(pp_mesh_fuzz_dial_back_client
  SOURCES dial_back_client_fuzz.cpp
  LINK pp_mesh_fuzz_support
  SEEDS dial_back_client
  RUNS 2000)

# Decoders on their own (README.md, groups D–G): a call's peer, the LAN, the router, multiaddr text. 20000 inputs each.
pp_fuzz_target(pp_mesh_fuzz_live_path_messages
  SOURCES live_path_messages_fuzz.cpp
  LINK pp_mesh
  SEEDS live_path_messages)
pp_fuzz_target(pp_mesh_fuzz_media_frames
  SOURCES media_frames_fuzz.cpp
  LINK pp_mesh
  SEEDS media_frames)
pp_fuzz_target(pp_mesh_fuzz_lan_mdns
  SOURCES lan_mdns_fuzz.cpp
  LINK pp_mesh
  SEEDS lan_mdns)
pp_fuzz_target(pp_mesh_fuzz_router_replies
  SOURCES router_replies_fuzz.cpp
  LINK pp_mesh
  SEEDS router_replies)
pp_mesh_use_internal_headers(pp_mesh_fuzz_router_replies)
pp_fuzz_target(pp_mesh_fuzz_multiaddr_text
  SOURCES multiaddr_text_fuzz.cpp
  LINK pp_mesh
  SEEDS multiaddr_text)
if(PP_MESH_WITH_UPNP AND TARGET miniupnpc::miniupnpc)
  pp_fuzz_target(pp_mesh_fuzz_upnp_replies
    SOURCES upnp_replies_fuzz.cpp
    LINK miniupnpc::miniupnpc
    SEEDS upnp_replies
    MAX_LEN 16384)
endif()

# Writes the seeds above from what clients say and what the servers answer: `cmake --build <dir> --target
# pp_mesh_fuzz_seeds && <dir>/tests/fuzz/pp_mesh_fuzz_seeds <this directory>`. Not part of a build.
add_executable(pp_mesh_fuzz_seeds EXCLUDE_FROM_ALL make_seeds.cpp)
target_link_libraries(pp_mesh_fuzz_seeds PRIVATE pp_mesh_fuzz_support)
pp_mesh_use_internal_headers(pp_mesh_fuzz_seeds)
# pp-specs' frozen vectors (cmake/PpSpecs.cmake): DHT records and KEM bindings become answers' seeds.
target_compile_definitions(pp_mesh_fuzz_seeds PRIVATE PP_SPECS_VECTORS_DIR="${PP_SPECS_VECTORS_DIR}")
