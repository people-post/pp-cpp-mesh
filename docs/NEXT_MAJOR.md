# Next major

Breaking changes this repo means to make at its next major version, and why each waits. A minor keeps every
consumer's build; these would not. Each entry: what changes, what it replaces, since when it waits.

None waits now. v16.0.0 took the three that waited for it: the person calls (`INameDirectory::Resolve`,
`DirectoryClientNameDirectory::Resolve`, `NameRecordFromDirectoryHit`, `AmpDirectoryClient::SearchPeople` /
`LookupByAccount`), the pin to pp-cpp-mesh-types 3.0.0 (`IDirectoryClient` keeps the node list; `MeshLimits` loses
the live paths' six timers, so `PresetFor` sets none), and `query_peer_keys` as an optional list (pp-specs DG008,
step 6).

| Change | Replaces | Waiting since |
|--------|----------|---------------|
