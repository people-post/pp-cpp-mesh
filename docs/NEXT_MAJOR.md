# Next major

Breaking changes this repo means to make at its next major version, and why each waits. A minor keeps every
consumer's build; these would not. Each entry: what changes, what it replaces, since when it waits.

| Change | Replaces | Waiting since |
|--------|----------|---------------|
| `INameDirectory::Resolve`, `DirectoryClientNameDirectory::Resolve`, `NameRecordFromDirectoryHit`, and `AmpDirectoryClient::SearchPeople` / `LookupByAccount` go (pp-specs DG008, step 6) | a person's lookup is the people directory's; the mesh keeps the node list (`ListService`, `ListMeshNodes`). `INameDirectory` goes whole if no consumer still lists nodes through it | v15.2.0 (deprecated by doc comment) |
| The pin moves to pp-cpp-mesh-types 3.0.0: `IDirectoryClient` keeps the node list only, and `MeshLimits` loses the six live-path timers (`PresetFor` stops setting them) | the people words in mesh-types; the timers in `MeshLimits` (a live session's owner holds them) | v15.2.0 (DG008: mesh-types 3.0.0 and this major go together) |
| `AmpDhtProtocolConfig::query_peer_keys` and `AmpDirectoryProtocolConfig::query_peer_keys` become `std::optional<std::vector<std::string>>`: unset = the mesh derives them, set (even empty) = exactly that list | the list plus `derive_query_peers_when_empty` (a flag that only says what an empty list means) | v14.6.0; not in v15.0.0 (a removal a consumer takes as a pin move); taken at v16.0.0 with the two rows above (DG008, step 6) |
| `MeshIdentityConfig::device_ml_dsa_private_key` and `AmpDhtProtocolConfig::device_signing_secret` go | `MeshIdentityConfig::device_signer` (`FromSecretKey`), which the host gives amp and the DHT both | v16.1.0 (deprecated by doc comment; after v16.0.0, whose consumers were already built) |
