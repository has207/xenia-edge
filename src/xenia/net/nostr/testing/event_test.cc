/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/net/nostr/event.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::nostr::test {
namespace {

template <size_t N>
std::array<uint8_t, N> Bytes(std::string_view hex) {
  std::array<uint8_t, N> bytes{};
  REQUIRE(FromHex(hex, bytes));
  return bytes;
}

// Signed by @noble/curves with the fields below, every escape included.
constexpr std::string_view kSecret =
    "6b911fd37cdf5c81d4c0adb1ab7fa822ed253ab0ad9aa18d77257c88b29b718e";
constexpr std::string_view kAux =
    "0101010101010101010101010101010101010101010101010101010101010101";
constexpr std::string_view kPublicKey =
    "385c3a6ec0b9d57a4330dbd6284989be5bd00e41c535f9ca39b6ae7c521b81cd";
constexpr std::string_view kId =
    "98481220f432cc78ea91345d35dc62d53fd0bd44365fc68fe8d45c8fa22ee548";
constexpr std::string_view kSignature =
    "d3e4d2423baac0488e05f15637d6b4428b5cd3c544ee77b3a4ffbbc58cf691fc"
    "664dda30ded337619911ae9f2f6df3d1c7db2804921da5ea5c2fbec839cdd668";
constexpr std::string_view kSerialized =
    "5b302c223338356333613665633062396435376134333330646264363238343938"
    "3962653562643030653431633533356639636133396236616537633532316238"
    "316364222c313736343630303030302c33353336302c5b5b2264222c22736573"
    "73696f6e225d2c5b2278222c22715c22625c5c732f225d2c5b22657870697261"
    "74696f6e222c2231373634363030303930225d2c5b2265222c22c3a9f09f9880"
    "e280a8225d5d2c226c696e655c6e7265745c727461625c7462735c6266665c66"
    "63746c5c75303030315c753030316664656c7f5c225c5c656e64225d";
constexpr std::string_view kEventJson =
    R"json({"id":"98481220f432cc78ea91345d35dc62d53fd0bd44365fc68fe8d45c8fa22ee548","pubkey":"385c3a6ec0b9d57a4330dbd6284989be5bd00e41c535f9ca39b6ae7c521b81cd","created_at":1764600000,"kind":35360,"tags":[["d","session"],["x","q\"b\\s/"],["expiration","1764600090"],["e","\u00e9\ud83d\ude00\u2028"]],"content":"line\nret\rtab\tbs\bff\fctl\u0001\u001fdel\u007f\"\\end","sig":"d3e4d2423baac0488e05f15637d6b4428b5cd3c544ee77b3a4ffbbc58cf691fc664dda30ded337619911ae9f2f6df3d1c7db2804921da5ea5c2fbec839cdd668"})json";

Event VectorEvent() {
  Event event;
  event.pubkey = Bytes<32>(kPublicKey);
  event.created_at = 1764600000;
  event.kind = 35360;
  event.tags = {{"d", "session"},
                {"x", "q\"b\\s/"},
                {"expiration", "1764600090"},
                {"e", "\xc3\xa9\xf0\x9f\x98\x80\xe2\x80\xa8"}};
  event.content =
      "line\nret\rtab\tbs\bff\fctl\x01\x1f"
      "del\x7f\"\\end";
  return event;
}

std::string HexOf(std::string_view text) {
  return ToHex({reinterpret_cast<const uint8_t*>(text.data()), text.size()});
}

TEST_CASE("BIP-340 signing vectors", "[nostr]") {
  struct Vector {
    std::string_view secret, public_key, aux, message, signature;
  };
  const Vector vectors[] = {
      {"0000000000000000000000000000000000000000000000000000000000000003",
       "F9308A019258C31049344F85F89D5229B531C845836F99B08601F113BCE036F9",
       "0000000000000000000000000000000000000000000000000000000000000000",
       "0000000000000000000000000000000000000000000000000000000000000000",
       "E907831F80848D1069A5371B402410364BDF1C5F8307B0084C55F1CE2DCA8215"
       "25F66A4A85EA8B71E482A74F382D2CE5EBEEE8FDB2172F477DF4900D310536C0"},
      {"B7E151628AED2A6ABF7158809CF4F3C762E7160F38B4DA56A784D9045190CFEF",
       "DFF1D77F2A671C5F36183726DB2341BE58FEAE1DA2DECED843240F7B502BA659",
       "0000000000000000000000000000000000000000000000000000000000000001",
       "243F6A8885A308D313198A2E03707344A4093822299F31D0082EFA98EC4E6C89",
       "6896BD60EEAE296DB48A229FF71DFE071BDE413E6D43F917DC8DCF8C78DE3341"
       "8906D11AC976ABCCB20B091292BFF4EA897EFCB639EA871CFA95F6DE339E4B0A"},
      {"C90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B14E5C9",
       "DD308AFEC5777E13121FA72B9CC1B7CC0139715309B086C960E18FD969774EB8",
       "C87AA53824B4D7AE2EB035A2B5BBBCCC080E76CDC6D1692C4B0B62D798E6D906",
       "7E2D58D8B3BCDF1ABADEC7829054F90DDA9805AAB56C77333024B9D0A508B75C",
       "5831AAEED7B44BB74E5EAB94BA9D4294C49BCF2A60728D8B4C200F50DD313C1B"
       "AB745879A5AD954A72C45A91C3A51D3C7ADEA98D82F8481E0E1E03674A6F3FB7"},
      {"0B432B2677937381AEF05BB02A66ECD012773062CF3FA2549E44F58ED2401710",
       "25D1DFF95105F5253C4022F628A996AD3A0D95FBF21D468A1B33F8C160D8F517",
       "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF",
       "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF",
       "7EB0509757E246F19449885651611CB965ECC1A187DD51B64FDA1EDC9637D5EC"
       "97582B9CB13DB3933705B32BA982AF5AF25FD78881EBB32771FC5922EFC66EA3"},
  };
  for (const auto& vector : vectors) {
    const auto keys = Keys::FromSecret(Bytes<32>(vector.secret));
    REQUIRE(keys);
    CHECK(keys->public_key() == Bytes<32>(vector.public_key));
    const auto signature =
        keys->Sign(Bytes<32>(vector.message), Bytes<32>(vector.aux));
    CHECK(signature == Bytes<64>(vector.signature));
    CHECK(VerifySignature(keys->public_key(), Bytes<32>(vector.message),
                          signature));
  }
}

TEST_CASE("BIP-340 verification vectors", "[nostr]") {
  struct Vector {
    std::string_view public_key, message, signature;
    bool valid;
  };
  const Vector vectors[] = {
      {"D69C3509BB99E412E68B0FE8544E72837DFA30746D8BE2AA65975F29D22DC7B9",
       "4DF3C3F68FCC83B27E9D42C90431A72499F17875C81A599B566C9889B9696703",
       "00000000000000000000003B78CE563F89A0ED9414F5AA28AD0D96D6795F9C63"
       "76AFB1548AF603B3EB45C9F8207DEE1060CB71C04E80F593060B07D28308D7F4",
       true},
      // The public key is not on the curve.
      {"EEFDEA4CDB677750A420FEE807EACF21EB9898AE79B9768766E4FAA04A2D4A34",
       "243F6A8885A308D313198A2E03707344A4093822299F31D0082EFA98EC4E6C89",
       "6CFF5C3BA86C69EA4B7376F31A9BCB4F74C1976089B2D9963DA2E5543E177769"
       "69E89B4C5564D00349106B8497785DD7D1D713A8AE82B32FA79D5F7FC407D39B",
       false},
      // R has an odd y.
      {"DFF1D77F2A671C5F36183726DB2341BE58FEAE1DA2DECED843240F7B502BA659",
       "243F6A8885A308D313198A2E03707344A4093822299F31D0082EFA98EC4E6C89",
       "FFF97BD5755EEEA420453A14355235D382F6472F8568A18B2F057A1460297556"
       "3CC27944640AC607CD107AE10923D9EF7A73C643E166BE5EBEAFA34B1AC553E2",
       false},
      // The message is negated.
      {"DFF1D77F2A671C5F36183726DB2341BE58FEAE1DA2DECED843240F7B502BA659",
       "243F6A8885A308D313198A2E03707344A4093822299F31D0082EFA98EC4E6C89",
       "1FA62E331EDBC21C394792D2AB1100A7B432B013DF3F6FF4F99FCB33E0E1515F"
       "28890B3EDB6E7189B630448B515CE4F8622A954CFE545735AAEA5134FCCDB2BD",
       false},
      // s is negated.
      {"DFF1D77F2A671C5F36183726DB2341BE58FEAE1DA2DECED843240F7B502BA659",
       "243F6A8885A308D313198A2E03707344A4093822299F31D0082EFA98EC4E6C89",
       "6CFF5C3BA86C69EA4B7376F31A9BCB4F74C1976089B2D9963DA2E5543E177769"
       "961764B3AA9B2FFCB6EF947B6887A226E8D7C93E00C5ED0C1834FF0D0C2E6DA6",
       false},
      // The public key exceeds the field size.
      {"FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEFFFFFC30",
       "243F6A8885A308D313198A2E03707344A4093822299F31D0082EFA98EC4E6C89",
       "6CFF5C3BA86C69EA4B7376F31A9BCB4F74C1976089B2D9963DA2E5543E177769"
       "69E89B4C5564D00349106B8497785DD7D1D713A8AE82B32FA79D5F7FC407D39B",
       false},
  };
  for (const auto& vector : vectors) {
    CHECK(VerifySignature(Bytes<32>(vector.public_key),
                          Bytes<32>(vector.message),
                          Bytes<64>(vector.signature)) == vector.valid);
  }
}

TEST_CASE("Keys reject secrets outside the curve order", "[nostr]") {
  CHECK_FALSE(Keys::FromSecret({}));
  CHECK_FALSE(Keys::FromSecret(Bytes<32>(
      "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141")));
  CHECK(Keys::FromSecret(Bytes<32>(
      "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364140")));
  CHECK(Keys::Generate().public_key() != Keys::Generate().public_key());
}

TEST_CASE("Event id and signature match another implementation", "[nostr]") {
  const auto keys = Keys::FromSecret(Bytes<32>(kSecret));
  REQUIRE(keys);
  CHECK(ToHex(keys->public_key()) == kPublicKey);
  Event event = VectorEvent();
  CHECK(HexOf(Serialize(event)) == kSerialized);
  event.id = ComputeId(event);
  CHECK(ToHex(event.id) == kId);
  event.sig = keys->Sign(event.id, Bytes<32>(kAux));
  CHECK(ToHex(event.sig) == kSignature);
  CHECK(Verify(event));
}

TEST_CASE("Tampered events don't verify", "[nostr]") {
  const auto keys = Keys::Generate();
  Event event;
  event.created_at = 1764600000;
  event.kind = 25000;
  event.tags = {{"x", "room"}};
  event.content = "offer";
  Sign(event, keys);
  CHECK(event.pubkey == keys.public_key());
  CHECK(Verify(event));

  Event changed = event;
  changed.content = "offes";
  CHECK_FALSE(Verify(changed));
  changed = event;
  changed.tags[0][1] = "rooms";
  CHECK_FALSE(Verify(changed));
  changed = event;
  changed.sig[10] ^= 1;
  CHECK_FALSE(Verify(changed));
  changed = event;
  changed.pubkey = Keys::Generate().public_key();
  CHECK_FALSE(Verify(changed));
}

TEST_CASE("Parses relay messages", "[nostr]") {
  const auto event =
      ParseRelayMessage("[\"EVENT\",\"sub\"," + std::string(kEventJson) + "]");
  REQUIRE(event);
  CHECK(event->type == RelayMessage::Type::kEvent);
  CHECK(event->subscription == "sub");
  Event expected = VectorEvent();
  expected.id = Bytes<32>(kId);
  expected.sig = Bytes<64>(kSignature);
  CHECK(event->event == expected);
  CHECK(Verify(event->event));

  const auto accepted =
      ParseRelayMessage("[\"OK\",\"" + std::string(kId) + "\",true,\"\"]");
  REQUIRE(accepted);
  CHECK(accepted->type == RelayMessage::Type::kOk);
  CHECK(accepted->event_id == Bytes<32>(kId));
  CHECK(accepted->accepted);
  const auto rejected = ParseRelayMessage("[\"OK\",\"" + std::string(kId) +
                                          "\",false,\"blocked: kind\"]");
  REQUIRE(rejected);
  CHECK_FALSE(rejected->accepted);
  CHECK(rejected->message == "blocked: kind");

  const auto stored = ParseRelayMessage(R"(["EOSE","sub"])");
  REQUIRE(stored);
  CHECK(stored->type == RelayMessage::Type::kEndOfStored);
  CHECK(stored->subscription == "sub");
  const auto closed = ParseRelayMessage(R"(["CLOSED","sub","error: no"])");
  REQUIRE(closed);
  CHECK(closed->type == RelayMessage::Type::kClosed);
  CHECK(closed->message == "error: no");
  const auto notice = ParseRelayMessage(R"(["NOTICE","slow down"])");
  REQUIRE(notice);
  CHECK(notice->type == RelayMessage::Type::kNotice);
  CHECK(notice->message == "slow down");
  const auto auth = ParseRelayMessage(R"(["AUTH","challenge"])");
  REQUIRE(auth);
  CHECK(auth->type == RelayMessage::Type::kAuth);
  CHECK(auth->message == "challenge");
}

TEST_CASE("Rejects malformed relay messages", "[nostr]") {
  const std::string id(kId);
  for (const std::string& text : {
           std::string("not json"),
           std::string(R"({"EVENT":1})"),
           std::string(R"([])"),
           std::string(R"(["PING","x"])"),
           std::string(R"(["EOSE"])"),
           std::string(R"(["EOSE",1])"),
           "[\"OK\",\"" + id + "\"]",
           "[\"OK\",\"" + id + "\",\"true\",\"\"]",
           "[\"OK\",\"" + id.substr(2) + "\",true,\"\"]",
           std::string(R"(["EVENT","sub",{"id":"00"}])"),
           std::string(R"(["EVENT","sub"])"),
           // Deep enough to overflow the stack of a recursive parser.
           std::string(1000000, '['),
       }) {
    INFO(text.substr(0, 100));
    CHECK_FALSE(ParseRelayMessage(text));
  }
  // A tag that isn't all strings.
  std::string json(kEventJson);
  json.replace(json.find(R"(["d","session"])"), 15, R"(["d",1])");
  CHECK_FALSE(ParseRelayMessage("[\"EVENT\",\"sub\"," + json + "]"));
}

TEST_CASE("Builds client messages", "[nostr]") {
  Event event;
  event.id = Bytes<32>(kId);
  event.pubkey = Bytes<32>(kPublicKey);
  event.created_at = 5;
  event.kind = 20001;
  event.tags = {{"x", "r"}};
  event.content = "a\"b";
  event.sig = Bytes<64>(kSignature);
  CHECK(EventMessage(event) ==
        "[\"EVENT\",{\"id\":\"" + std::string(kId) + "\",\"pubkey\":\"" +
            std::string(kPublicKey) +
            "\",\"created_at\":5,\"kind\":20001,\"tags\":[[\"x\",\"r\"]],"
            "\"content\":\"a\\\"b\",\"sig\":\"" +
            std::string(kSignature) + "\"}]");

  // What a relay forwards is the same event.
  Event vector = VectorEvent();
  vector.id = Bytes<32>(kId);
  vector.sig = Bytes<64>(kSignature);
  const std::string sent = EventMessage(vector);
  const auto forwarded =
      ParseRelayMessage("[\"EVENT\",\"s\"," + sent.substr(9));
  REQUIRE(forwarded);
  CHECK(forwarded->event == vector);

  Filter room;
  room.kinds = {20001, 20002};
  room.tags = {{'x', {"r1", "r2"}}};
  room.since = 1764600000;
  room.until = 1764600090;
  Filter mine;
  mine.authors = {PublicKey{}};
  mine.limit = 50;
  Filter any;
  const Filter filters[] = {room, mine, any};
  CHECK(RequestMessage("s1", filters) ==
        R"(["REQ","s1",{"kinds":[20001,20002],"#x":["r1","r2"],)"
        R"("since":1764600000,"until":1764600090},{"authors":[")" +
            std::string(64, '0') + R"("],"limit":50},{}])");
  CHECK(CloseMessage("s1") == R"(["CLOSE","s1"])");
}

}  // namespace
}  // namespace xe::net::nostr::test
