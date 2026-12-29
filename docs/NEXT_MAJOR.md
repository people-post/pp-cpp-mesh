# Next major

Breaking changes this repo means to make at its next major version, and why each waits. A minor keeps every
consumer's build; these would not. Each entry: what changes, what it replaces, since when it waits.

v16.0.0 took the three that waited for it (pp-specs DG008, step 6):

- the person calls (`INameDirectory::Resolve`, `DirectoryClientNameDirectory::Resolve`, `NameRecordFromDirectoryHit`,
  `AmpDirectoryClient::SearchPeople` / `LookupByAccount`), and with them the whole name directory, as no consumer
  lists nodes through it any more;
- the pin to pp-cpp-mesh-types 3.0.0 (`IDirectoryClient` keeps the node list; `MeshLimits` loses the live paths' six
  timers, so `PresetFor` sets none);
- `query_peer_keys` as an optional list.

Waiting now:

| Change | Replaces | Waiting since |
|--------|----------|---------------|
| `MeshIdentityConfig::device_ml_dsa_private_key` and `AmpDhtProtocolConfig::device_signing_secret` go | `MeshIdentityConfig::device_signer` (`FromSecretKey`), which the host gives amp and the DHT both | v16.1.0 (deprecated by doc comment; after v16.0.0, whose consumers were already built) |
| `MeshHopPolicy::dht_peer_lookup` goes | `MeshHopPolicy::dht_lookup` (`Off`, `AfterMiss`, `Early`; DHT.md § 8.4); until then `false` is `Off` whatever `dht_lookup` says (`DhtLookupInForce`) | v16.9.0 (a consumer that sets `dht_peer_lookup = false` would build and look up again if it went in a minor) |
