#include "mesh/reachability/PcpWire.h"

#include <gtest/gtest.h>

namespace pcp = pp::mesh::pcp;

TEST(PcpWireTest, AddressesRoundTrip) {
  for (const char* ip : {"192.168.1.10", "11.0.0.2", "2001:db8::10", "::", "::1", "fe80::1:2", "2001:db8:0:1:1:1:1:1",
                         "1::", "2001:db8::1:0:0:1"}) {
    const auto address = pcp::AddressFromString(ip);
    ASSERT_TRUE(address) << ip;
    EXPECT_EQ(pcp::AddressToString(*address), ip);
  }
  EXPECT_TRUE(pcp::IsIpv4Mapped(*pcp::AddressFromString("10.0.0.1")));
  EXPECT_FALSE(pcp::IsIpv4Mapped(*pcp::AddressFromString("2001:db8::1")));
  EXPECT_EQ(pcp::AddressToString(*pcp::AddressFromString("::ffff:1.2.3.4")), "1.2.3.4");
  EXPECT_EQ(pcp::AddressToString(*pcp::AddressFromString("2001:DB8:0:0:0:0:0:A")), "2001:db8::a");
  for (const char* bad : {"", "1.2.3", "1.2.3.256", "1.2.3.4.5", ":1", "1:", "1:::2", "1::2::3", "12345::", "g::",
                          "1:2:3:4:5:6:7:8:9", "1:2:3:4:5:6:7"}) {
    EXPECT_FALSE(pcp::AddressFromString(bad)) << bad;
  }
}

TEST(PcpWireTest, MapRequestLayout) {
  pcp::MapRequest request;
  request.nonce = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  request.client = *pcp::AddressFromString("192.168.1.10");
  request.internal_port = 4001;
  request.suggested_external_port = 4001;
  request.lifetime_s = 7200;
  const auto bytes = pcp::EncodeMap(request);
  ASSERT_EQ(bytes.size(), 60u);
  EXPECT_EQ(bytes[0], 2);    // version
  EXPECT_EQ(bytes[1], 1);    // request, MAP
  EXPECT_EQ(bytes[4], 0);    // lifetime 7200 = 0x00001c20
  EXPECT_EQ(bytes[6], 0x1c); //
  EXPECT_EQ(bytes[7], 0x20); //
  EXPECT_EQ(bytes[18], 0xff);
  EXPECT_EQ(bytes[19], 0xff);
  EXPECT_EQ(bytes[20], 192);
  EXPECT_EQ(bytes[23], 10);
  EXPECT_EQ(bytes[24], 1);  // nonce
  EXPECT_EQ(bytes[35], 12); //
  EXPECT_EQ(bytes[36], 17); // UDP
  EXPECT_EQ(bytes[40], 0x0f);
  EXPECT_EQ(bytes[41], 0xa1); // 4001
  EXPECT_EQ(bytes[42], 0x0f);
  EXPECT_EQ(bytes[43], 0xa1);
}

TEST(PcpWireTest, MapResponseDecodes) {
  std::vector<uint8_t> bytes(60, 0);
  bytes[0] = 2;
  bytes[1] = 0x81;
  bytes[3] = 0;                                   // success
  bytes[6] = 0x0e;                                // lifetime 3600
  bytes[7] = 0x10;                                //
  bytes[11] = 9;                                  // epoch
  bytes[24] = 7;                                  // nonce
  bytes[36] = 17;                                 //
  bytes[40] = 0x0f, bytes[41] = 0xa1;             // internal 4001
  bytes[42] = 0xc3, bytes[43] = 0x50;             // external 50000
  bytes[54] = 0xff, bytes[55] = 0xff;             // ::ffff:
  bytes[56] = 11, bytes[57] = 0, bytes[59] = 2;   // 11.0.0.2
  const auto r = pcp::DecodeMapResponse(bytes);
  ASSERT_TRUE(r);
  EXPECT_EQ(r->result, 0);
  EXPECT_EQ(r->lifetime_s, 3600u);
  EXPECT_EQ(r->epoch, 9u);
  EXPECT_EQ(r->nonce[0], 7);
  EXPECT_EQ(r->internal_port, 4001);
  EXPECT_EQ(r->external_port, 50000);
  EXPECT_EQ(pcp::AddressToString(r->external), "11.0.0.2");

  bytes[1] = 0x01; // a request, not a response
  EXPECT_FALSE(pcp::DecodeMapResponse(bytes));
  EXPECT_FALSE(pcp::DecodeMapResponse(std::vector<uint8_t>(59, 0)));
}

TEST(PcpWireTest, NatPmpAnswersAPcpRequestWithItsVersion) {
  // RFC 6887 § 9: version 0, opcode 128 + 1, result UNSUPP_VERSION.
  EXPECT_TRUE(pcp::IsNatPmpVersionAnswer({0, 129, 0, 1, 0, 0, 0, 5}));
  EXPECT_FALSE(pcp::IsNatPmpVersionAnswer({0, 129, 0, 0, 0, 0, 0, 5}));
  EXPECT_FALSE(pcp::IsNatPmpVersionAnswer({2, 0x81, 0, 1}));
}

TEST(PcpWireTest, NatPmpMessages) {
  EXPECT_EQ(pcp::natpmp::EncodeExternalAddress(), (std::vector<uint8_t>{0, 0}));
  EXPECT_EQ(pcp::natpmp::EncodeMapUdp(4001, 4001, 7200),
            (std::vector<uint8_t>{0, 1, 0, 0, 0x0f, 0xa1, 0x0f, 0xa1, 0, 0, 0x1c, 0x20}));

  const auto external = pcp::natpmp::DecodeExternalAddress({0, 128, 0, 0, 0, 0, 0, 3, 100, 64, 0, 9});
  ASSERT_TRUE(external);
  EXPECT_EQ(external->result, 0);
  EXPECT_EQ(external->ip, "100.64.0.9");

  const auto mapped =
      pcp::natpmp::DecodeMapUdp({0, 129, 0, 2, 0, 0, 0, 3, 0x0f, 0xa1, 0x0f, 0xa2, 0, 0, 0x0e, 0x10});
  ASSERT_TRUE(mapped);
  EXPECT_EQ(mapped->result, 2); // refused
  EXPECT_EQ(mapped->internal_port, 4001);
  EXPECT_EQ(mapped->external_port, 4002);
  EXPECT_EQ(mapped->lifetime_s, 3600u);
  EXPECT_FALSE(pcp::natpmp::DecodeMapUdp({0, 128, 0, 0}));
}
