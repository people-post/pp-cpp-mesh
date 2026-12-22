// What a node serves to anyone who opens the channel, one function per protocol: a fresh pair (MakeFuzzPair), the
// server on B as a node runs it, and the input's records spoken to it by A (SpeakRecords). The targets call these;
// the seed maker calls them too and reads what the server answered (`heard`), so a seed grows by replay: what a
// target runs is what made its seed.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace pp::mesh::fuzz {

using Heard = std::vector<std::string>;

/** /pp-mesh/dht/1.0.0; the node takes part (a stored record is kept and found). */
size_t ServeDht(std::span<const uint8_t> input, Heard* heard = nullptr);
/** /pp-mesh/directory/1.0.0; the node lists one row. */
size_t ServeDirectory(std::span<const uint8_t> input, Heard* heard = nullptr);
/** /pp-mesh/circuit/1.0.0 on two lanes (a reservation beside a bridge); the only other node is the stranger. */
size_t ServeCircuitRelay(std::span<const uint8_t> input, Heard* heard = nullptr);
/** The media relay's control protocol (first lane) and its data lane (second lane: kSpeakSecondLane). */
size_t ServeMediaRelay(std::span<const uint8_t> input, Heard* heard = nullptr);
/** /pp-mesh/reach/punch/1.0.0; the node's candidate is its own address. */
size_t ServePunch(std::span<const uint8_t> input, Heard* heard = nullptr);
/** /pp-mesh/reach/1.0.0 (dial-back); the seed's probe nodes dial from ports of their own. */
size_t ServeDialBack(std::span<const uint8_t> input, Heard* heard = nullptr);

} // namespace pp::mesh::fuzz
