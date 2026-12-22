# The mesh's fuzz targets

Every decoder of bytes someone else wrote has a fuzz target (pp-specs cpp-source-layout CS027, § 15). They are
built by pp-cpp-common's `pp_fuzz_target()` (its `docs/FUZZ.md`): in the fuzz build (`-DPP_FUZZ=ON`, clang, the
sanitizers) each runs its seeds and a fixed number of inputs from a fixed seed; in every other build each replays
its seeds as a test.

```sh
CC=clang CXX=clang++ cmake -S . -B build-fuzz -DCMAKE_BUILD_TYPE=Release -DPP_FUZZ=ON \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined,fuzzer-no-link -fno-sanitize-recover=undefined -fno-omit-frame-pointer" \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined,fuzzer-no-link -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
cmake --build build-fuzz --target pp_fuzz_targets
ctest --test-dir build-fuzz -L fuzz --output-on-failure
```

A target calls a decoder as its caller does, so one target covers the helpers below it. The protocols a node serves
and the answers it reads are fuzzed through the real thing: two Amp nodes on in-memory I/O and a virtual clock
(`support/mesh_fuzz_host.h`), one serving or answering with the input's bytes. Those inputs are records
(`support/fuzz_records.h`): a flags byte, a little-endian length, the bytes, one frame each. Every random byte comes
from a stream reset for each input, so a run repeats. The one exception is the DHT, which reads the wall clock
(`std::time`) for a record's lifetime and the real one for a lookup's budget: `dht_server` and `dht_client` need not
repeat, so CI's fuzz job leaves them out until the DHT is handed its time (pp-specs cpp-source-layout CS028); their
seeds replay as tests in every other build. A fresh pair of nodes for each input costs a few milliseconds, so
those targets run 2000 inputs and the plain decoders 20000.

## The decoders and their targets

By who can send the bytes, strangers first.

| Who sends it | Decoder (its caller) | Target |
|---|---|---|
| Anyone who opens the channel | `DhtServer::HandleInboundOnLink`: ping, find_peer, store (`PeerRoutingRecordFromObject`, `VerifyPeerRoutingRecord`, the record's extensions) | `dht_server` |
| Anyone who opens the channel | `DirectoryServer::HandleInboundOnLink`: ping, list_mesh_nodes | `directory_server` |
| Anyone who opens the channel | `CircuitRelayServer`: reserve, bridge (`ParseCircuitStandbyPriority`) and the frames after them | `circuit_relay_server` |
| Anyone who opens the channels | `MediaRelayServer`: quote, accept, attach, subscribe, unsubscribe, detach, repair (`RepairSeqsFromJson`, `VideoLevelsFromJson`); the data lane (`DecodeMediaDataFrameHeader`) | `media_relay_server` |
| Anyone who opens the channel | `PunchServer::HandleInboundOnLink`: `DecodePunchOffer`, `DecodePunchConnect` (the node as introducer), `DecodePunchSync` | `punch_server` |
| Anyone who opens the channel | `DialBackServer::HandleInboundOnLink`: a probe and its target multiaddrs | `dial_back_server` |
| Anyone on the LAN | `LanMdnsDiscovery::ParseAnnouncement` (`DecodeDnsName`) | `lan_mdns` |
| Anyone on the LAN (the router's address) | `RouterPortMapper`: `pcp::DecodeMapResponse`, `pcp::IsNatPmpVersionAnswer`, `natpmp::DecodeExternalAddress`, `natpmp::DecodeMapUdp` | `router_replies` |
| Anyone on the LAN (a UPnP gateway) | the vendored miniupnpc (`PP_MESH_WITH_UPNP`): `parserootdesc`, `ParseNameValue`, `ParsePortListing` | `upnp_replies` |
| A DHT peer asked | `DhtClient::Rpc` as `FindPeer` runs it: find_peer_result, its records and closer peers, errors | `dht_client` |
| A directory peer asked | `DirectoryClient::Rpc` as `ListMeshNodesAsync` runs it: `MeshNodeHitsFromJsonArray`, `MeshNodeHitFromObject` (keys, the KEM binding, endpoints) | `directory_client` |
| A circuit relay asked | `CircuitClientCoordinator::HandleAck` and the tunnel after it (reservation and bridge) | `circuit_client` |
| A media relay asked | `MediaRelayClientCoordinator`: quote, accept, attach, the session's control frames (`MediaRelayPublishersFromJson`, `RepairSeqsFromJson`), media on the data lane | `media_relay_client` |
| An introducer asked | `PunchClientCoordinator`: `DecodePunchResult`, `DecodePunchSync`, candidates | `punch_client` |
| A punch target asked (the node introducing) | `PunchServer::RunIntroducerConnect`: `DecodePunchCandidates`, a result | `punch_target` |
| A seed asked | `DialBackClient::ProbeAsync`: the verdict, the dialed and observed addresses | `dial_back_client` |
| A call's peer | `LivePaths`' control lane: `DecodeLivePathMessage` (heartbeats, migrate and its ack, release, bye) | `live_path_messages` |
| A call's peer or a hop | `DecodeMediaDataFrameHeader`, `DecodeMediaDataFrame` and its extensions, then `OpenMediaFrame` under a fixed key (a frame that decodes encodes back to the same frame) | `media_frames` |
| Rows, records, offers, candidates | `UdpPortFromMultiaddr`, `IpHostFromMultiaddrPrefix`, `IsUsableAdpListen`, `RankAmpDialMultiaddrs` | `multiaddr_text` |

Amp's own decoders (datagrams, the handshake, channels) are fuzzed in pp-cpp-amp, and the mesh's shared message
types in pp-cpp-mesh-types; the targets here reach them only as the way in. Not fuzzed here: miniupnpc's SSDP
reply and HTTP response readers (`upnpDiscover`, `miniwget`), which need a socket; the parsers they hand the body to
are in `upnp_replies`.

## Seeds

`tests/fuzz/<target>/`, one input per file, written by `make_seeds.cpp` from real exchanges (it runs the same
`support/` code as the targets and builds each next request from the answer it heard), pp-specs' vectors (DHT
records, KEM bindings) and the mesh's own encoders:

```sh
cmake --build <build> --target pp_mesh_fuzz_seeds && <build>/tests/fuzz/pp_mesh_fuzz_seeds tests/fuzz
```

It writes the same bytes every time, except the DHT records' `issued_at`, which the DHT reads from the wall clock
(`std::time`); written again, those seeds change, and a seed older than its record's lifetime reaches the expired
path rather than the store. An input kept after a fault is named for what it found and stays for good.
