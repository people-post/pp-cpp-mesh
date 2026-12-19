# Next major

Breaking changes this repo means to make at its next major version, and why each waits. A minor keeps every
consumer's build; these would not. Each entry: what changes, what it replaces, since when it waits.

| Change | Replaces | Waiting since |
|--------|----------|---------------|
| `AmpDhtProtocolConfig::query_peer_keys` and `AmpDirectoryProtocolConfig::query_peer_keys` become `std::optional<std::vector<std::string>>`: unset = the mesh derives them, set (even empty) = exactly that list | the list plus `derive_query_peers_when_empty` (a flag that only says what an empty list means) | v14.6.0 |
