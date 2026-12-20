// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/network.h"

#include <array>
#include <gtest/gtest.h>

namespace {

using namespace WasmEdge::Host::WasiComponent;

using V4 = std::array<uint8_t, 4>;
using V6 = std::array<uint8_t, 16>;

constexpr V6 mapped(uint8_t A, uint8_t B, uint8_t C, uint8_t D) {
  return V6{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, A, B, C, D};
}

TEST(WasiNetworkPolicyTest, AllowOnly) {
  // Test the allowlist of the network policy.
  // 1. A new policy is open.
  // 2. allowOnly switches to closed mode.
  // 3. Names are matched in lower case, without one trailing dot.
  // 4. IP literals are matched as bytes.
  // 5. Addresses are matched as bytes, with IPv4-mapped normalization.
  // 6. A learned address is allowed.
  // 7. Special addresses are not learned.
  // 8. The learned addresses are capped.
  // 9. allowOnly replaces the list and the learned addresses.
  // 10. An empty list allows nothing.
  // 11. A bad entry fails closed.
  // 12. allowAll opens the policy again.
  NetworkPolicy P;
  const V4 Local{127, 0, 0, 1};
  const V4 Public{93, 184, 216, 34};

  // 1. A new policy is open.
  EXPECT_TRUE(P.isOpen());
  EXPECT_TRUE(P.allowsName("example.com"));
  EXPECT_TRUE(P.allowsSockets());
  EXPECT_TRUE(P.allowsListen());
  EXPECT_TRUE(P.allowsAddress(V4{10, 0, 0, 1}));

  // 2. allowOnly switches to closed mode.
  EXPECT_TRUE(P.allowOnly({"Example.COM", "127.0.0.1", "[::1]"}));
  EXPECT_FALSE(P.isOpen());
  EXPECT_FALSE(P.allowsListen());
  EXPECT_TRUE(P.allowsSockets());

  // 3. Names are matched in lower case, without one trailing dot.
  EXPECT_TRUE(P.allowsName("example.com"));
  EXPECT_TRUE(P.allowsName("EXAMPLE.com."));
  EXPECT_FALSE(P.allowsName("other.com"));
  EXPECT_FALSE(P.allowsName("sub.example.com"));
  EXPECT_FALSE(P.allowsName("127.1"));
  EXPECT_FALSE(P.allowsName("2130706433"));

  // 4. IP literals are matched as bytes.
  EXPECT_TRUE(P.allowsName("127.0.0.1"));
  EXPECT_TRUE(P.allowsName("::1"));
  EXPECT_TRUE(P.allowsName("0:0:0:0:0:0:0:1"));
  EXPECT_TRUE(P.allowsName("::ffff:127.0.0.1"));
  EXPECT_FALSE(P.allowsName("127.0.0.2"));

  // 5. Addresses are matched as bytes, with IPv4-mapped normalization.
  EXPECT_TRUE(P.allowsAddress(Local));
  EXPECT_TRUE(P.allowsAddress(mapped(127, 0, 0, 1)));
  EXPECT_FALSE(P.allowsAddress(V4{127, 0, 0, 2}));
  EXPECT_FALSE(P.allowsAddress(mapped(127, 0, 0, 2)));

  // 6. A learned address is allowed.
  P.learn(Public);
  EXPECT_TRUE(P.allowsAddress(Public));
  EXPECT_TRUE(P.allowsName("93.184.216.34"));

  // 7. Special addresses are not learned.
  P.learn(V4{10, 0, 0, 1});
  P.learn(V4{127, 0, 0, 5});
  P.learn(V4{169, 254, 169, 254});
  EXPECT_FALSE(P.allowsAddress(V4{10, 0, 0, 1}));
  EXPECT_FALSE(P.allowsAddress(V4{127, 0, 0, 5}));
  EXPECT_FALSE(P.allowsAddress(V4{169, 254, 169, 254}));
  P.learn(V4{100, 64, 0, 1});
  P.learn(V4{255, 255, 255, 255});
  EXPECT_FALSE(P.allowsAddress(V4{100, 64, 0, 1}));
  EXPECT_FALSE(P.allowsAddress(V4{255, 255, 255, 255}));
  for (const char *Text : {"64:ff9b::a00:1", "2002:7f00:1::"}) {
    const auto Embedded = parseIpLiteral(Text);
    ASSERT_TRUE(Embedded.has_value()) << Text;
    P.learn(*Embedded);
    EXPECT_FALSE(P.allowsAddress(*Embedded)) << Text;
  }

  // 8. The learned addresses are capped.
  P.allowOnly({"example.com"});
  for (unsigned I = 0; I < 257; ++I) {
    P.learn(V4{8, 8, static_cast<uint8_t>(I / 256), static_cast<uint8_t>(I)});
  }
  EXPECT_FALSE(P.allowsAddress(V4{8, 8, 0, 0}));
  EXPECT_TRUE(P.allowsAddress(V4{8, 8, 1, 0}));

  // 9. allowOnly replaces the list and the learned addresses.
  P.learn(Public);
  EXPECT_TRUE(P.allowOnly({"other.com"}));
  EXPECT_FALSE(P.allowsAddress(Public));
  EXPECT_FALSE(P.allowsName("example.com"));

  // 10. An empty list allows nothing.
  EXPECT_TRUE(P.allowOnly({}));
  EXPECT_FALSE(P.allowsSockets());
  EXPECT_FALSE(P.allowsName("localhost"));

  // 11. A bad entry fails closed.
  for (const char *Bad : {"", "a.com:443", "https://a.com", "*.a.com",
                          "fe80::1%eth0", "0.0.0.0", "::", "a b"}) {
    EXPECT_TRUE(P.allowOnly({"good.com"}));
    EXPECT_FALSE(P.allowOnly({"good.com", Bad})) << Bad;
    EXPECT_FALSE(P.isOpen());
    EXPECT_FALSE(P.allowsSockets()) << Bad;
    EXPECT_FALSE(P.allowsName("good.com")) << Bad;
  }

  // 12. allowAll opens the policy again.
  P.allowAll();
  EXPECT_TRUE(P.isOpen());
  EXPECT_TRUE(P.allowsName("example.com"));
  EXPECT_TRUE(P.allowsListen());
}

TEST(WasiNetworkPolicyTest, ParseIpLiteral) {
  // Test the parser of IP literals.
  // 1. Valid IPv4 and IPv6 literals.
  // 2. IPv4-mapped addresses give 4 bytes, the other forms stay 16 bytes.
  // 3. Invalid literals.
  // 1. Valid IPv4 and IPv6 literals.
  auto V = parseIpLiteral("1.2.3.4");
  ASSERT_TRUE(V.has_value());
  EXPECT_EQ(*V, (std::vector<uint8_t>{1, 2, 3, 4}));
  V = parseIpLiteral("::");
  ASSERT_TRUE(V.has_value());
  EXPECT_EQ(*V, std::vector<uint8_t>(16, 0));
  V = parseIpLiteral("[fe80::1]");
  ASSERT_TRUE(V.has_value());
  EXPECT_EQ(V->size(), 16U);
  EXPECT_EQ((*V)[0], 0xfe);
  EXPECT_EQ((*V)[1], 0x80);
  EXPECT_EQ((*V)[15], 1);
  V = parseIpLiteral("[1.2.3.4]");
  ASSERT_TRUE(V.has_value());
  EXPECT_EQ(V->size(), 4U);
  V = parseIpLiteral("FE80::A");
  ASSERT_TRUE(V.has_value());
  EXPECT_EQ((*V)[15], 0x0a);

  // 2. IPv4-mapped addresses give 4 bytes, the other forms stay 16 bytes.
  for (const char *Text : {"::ffff:1.2.3.4", "::ffff:102:304"}) {
    V = parseIpLiteral(Text);
    ASSERT_TRUE(V.has_value()) << Text;
    EXPECT_EQ(*V, (std::vector<uint8_t>{1, 2, 3, 4})) << Text;
  }
  for (const char *Text : {"::127.0.0.1", "64:ff9b::7f00:1"}) {
    V = parseIpLiteral(Text);
    ASSERT_TRUE(V.has_value()) << Text;
    EXPECT_EQ(V->size(), 16U) << Text;
  }

  // 3. Invalid literals.
  for (const char *Text :
       {"1.2.3", "1.2.3.256", "01.2.3.4", "127.1", "::1::", "1:2:3:4:5:6:7:8:9",
        "12345::", "[::1", "fe80::1%eth0", "example.com", ""}) {
    EXPECT_FALSE(parseIpLiteral(Text).has_value()) << Text;
  }
}

} // namespace
