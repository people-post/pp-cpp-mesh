// What a UPnP gateway on the LAN serves (the vendored miniupnpc, PP_MESH_WITH_UPNP): the first byte picks the parser —
// 0 the root description (parserootdesc), 1 a SOAP reply (ParseNameValue), 2 a port listing (ParsePortListing) — and
// the rest is the body.

#include "igd_desc_parse.h"
#include "miniupnpc.h"
#include "portlistingparse.h"
#include "upnpreplyparse.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size < 1) {
    return 0;
  }
  const char* body = reinterpret_cast<const char*>(data + 1);
  const int length = static_cast<int>(size - 1);
  switch (data[0] % 3) {
    case 0: {
      IGDdatas igd;
      std::memset(&igd, 0, sizeof(igd));
      parserootdesc(body, length, &igd);
      break;
    }
    case 1: {
      NameValueParserData reply;
      ParseNameValue(body, length, &reply);
      (void)GetValueFromNameValueList(&reply, "NewExternalIPAddress");
      ClearNameValueList(&reply);
      break;
    }
    default: {
      PortMappingParserData listing;
      std::memset(&listing, 0, sizeof(listing));
      ParsePortListing(body, length, &listing);
      FreePortListing(&listing);
      break;
    }
  }
  return 0;
}
