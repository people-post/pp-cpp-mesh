#pragma once

// Deprecated (v13.10; goes at the next major): InboundReply moved to pp-cpp-amp (amp/link/InboundReply.h, v9.8), beside
// RequestServer, the whole request/reply server built on it. Include that header instead.

#include "amp/link/InboundReply.h"

namespace pp::mesh {

using pp::amp::InboundReply;
using pp::amp::InboundReplyPolicy;
using pp::amp::MakeInboundReply;

} // namespace pp::mesh
