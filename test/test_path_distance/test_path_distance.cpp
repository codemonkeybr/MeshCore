#include <gtest/gtest.h>
#include <vector>
#include "../../examples/companion_radio_bot/PathDistance.cpp"

static std::vector<NodeRec> g_nodes;

int BotStore::findByHash(const uint8_t* hash, uint8_t len, const NodeRec** out, int max) const {
  int n = 0;
  for (auto& r : g_nodes)
    if (n < max && memcmp(r.pubkey, hash, len) == 0) out[n++] = &r;
  return n;
}

static const uint32_t NOW = 1797602000;
static const double BOT_LAT_ = 50.90301, BOT_LON_ = -113.94914;

static void add(std::initializer_list<uint8_t> key, const char* name, double lat, double lon,
                float age_days, uint8_t type = 2) {
  NodeRec r;
  memset(&r, 0, sizeof(r));
  int i = 0;
  for (uint8_t b : key) r.pubkey[i++] = b;
  strncpy(r.name, name, sizeof(r.name) - 1);
  r.lat_e6 = (int32_t)(lat * 1e6); r.lon_e6 = (int32_t)(lon * 1e6);
  r.last_advert = NOW - (int32_t)(age_days * 86400);
  r.type = type; r.used = 1;
  g_nodes.push_back(r);
}

// The real packet 5011c556f5aa9263 (2026-12-18): reported via QT ThinkNode, ~43 km.
class PathDistance : public ::testing::Test {
protected:
  BotStore store;
  PathInfo pi;
  void SetUp() override {
    g_nodes.clear();
    add({0xd5, 0xd2, 0x7b}, "WYK T114", 51.131179, -114.236274, 49.3f);
    add({0xdc, 0x1a, 0x23}, "WYK HV4 Solar", 51.13613, -114.23748, 0.16f);
    add({0xdc, 0x9d, 0x45}, "Hillhurst", 51.052527, -114.094703, 0.10f);
    add({0x39, 0x82, 0x04}, "Hawkwood", 51.12766, -114.17294, 0.02f);
    add({0x39, 0xaa, 0x12}, "ASG3", 0, 0, 23.9f, 1);
    add({0x8c, 0xeb, 0x0d}, "QT ThinkNode", 51.14904, -114.04569, 0.71f);
    add({0x8c, 0x67, 0x17}, "Rangeview", 50.884463, -113.924879, 0.12f);
  }
  void resolve(std::vector<uint8_t> p, uint32_t now_ms = 1000, bool have_self = true) {
    pi = PathInfo();
    resolvePath(p.data(), 1, p.size(), NOW, 51.1311, -114.2360, true,
                BOT_LAT_, BOT_LON_, have_self, store, now_ms, pi);
  }
  void hear(std::initializer_list<uint8_t> h, int times, uint32_t ms = 500) {
    std::vector<uint8_t> v(h);
    for (int i = 0; i < times; i++) store.lastHops().note(v.data(), v.size(), ms);
  }
};

TEST_F(PathDistance, OwnLocationFixesLastHopButItIsNotAClearWin) {
  resolve({0xd5, 0xdc, 0x39, 0x8c});
  EXPECT_STREQ("WYK T114", pi.hop[0].rep->name);
  EXPECT_STREQ("WYK HV4 Solar", pi.hop[1].rep->name);
  EXPECT_STREQ("Hawkwood", pi.hop[2].rep->name);
  EXPECT_FALSE(pi.hop[2].guessed);
  EXPECT_STREQ("Rangeview", pi.hop[3].rep->name);
  EXPECT_TRUE(pi.hop[3].guessed);
  EXPECT_FALSE(pi.hop[3].clear);
  EXPECT_NEAR(40.0f, pi.total_km, 0.3f);
}

TEST_F(PathDistance, DirectReceptionsSettleTheLastHop) {
  hear({0x8c, 0x67, 0x17}, 2); hear({0x8c, 0x67}, 1);   // 2- and 3-byte hashes add up
  resolve({0xd5, 0xdc, 0x39, 0x8c});
  EXPECT_STREQ("Rangeview", pi.hop[3].rep->name);
  EXPECT_TRUE(pi.hop[3].clear);
}

TEST_F(PathDistance, DirectReceptionsBeatTheEstimate) {
  hear({0x8c, 0xeb, 0x0d}, 5);
  resolve({0x39, 0x8c});
  EXPECT_STREQ("QT ThinkNode", pi.hop[1].rep->name);
  EXPECT_TRUE(pi.hop[1].clear);
}

TEST_F(PathDistance, WeakMixedOrOldReceptionsDoNotDecide) {
  hear({0x8c, 0xeb, 0x0d}, 2);
  resolve({0x39, 0x8c});
  EXPECT_STREQ("Rangeview", pi.hop[1].rep->name);
  hear({0x8c, 0xeb, 0x0d}, 4); hear({0x8c, 0x67, 0x17}, 4);
  resolve({0x39, 0x8c});
  EXPECT_FALSE(pi.hop[1].clear);
  store = BotStore();
  hear({0x8c, 0xeb, 0x0d}, 50);
  resolve({0x39, 0x8c}, 500 + LastHopLog::MAX_AGE_MS + 1);
  EXPECT_STREQ("Rangeview", pi.hop[1].rep->name);
}

TEST_F(PathDistance, ReceptionsOnlyApplyToTheLastHop) {
  hear({0x8c, 0xeb, 0x0d}, 50);
  resolve({0x8c, 0x39});
  EXPECT_FALSE(pi.hop[0].score == 1.0f);
}

TEST_F(PathDistance, FarCandidateIsAClearLoss) {
  add({0xaa, 1}, "Near", 51.0, -114.0, 0.1f);
  add({0xaa, 2}, "Edmonton", 53.5, -113.5, 0.1f);
  resolve({0xaa});
  EXPECT_STREQ("Near", pi.hop[0].rep->name);
  EXPECT_TRUE(pi.hop[0].clear);
}

TEST_F(PathDistance, WorksWithoutOwnLocationAndUnknownHop) {
  resolve({0x39, 0x8c, 0xee}, 1000, false);
  EXPECT_EQ(nullptr, pi.hop[2].rep);
  EXPECT_FALSE(pi.have_distance);
}

TEST(LastHopLog, IgnoresOneByteAndReplacesOldest) {
  LastHopLog log;
  uint8_t one[] = {0x8c}; log.note(one, 1, 1);
  uint8_t k[6] = {0x8c, 0, 0};
  EXPECT_EQ(0u, log.countFor(k, 1));
  for (int i = 0; i <= LastHopLog::SLOTS; i++) { uint8_t h[] = {(uint8_t)i, 7}; log.note(h, 2, 10 + i); }
  uint8_t first[6] = {0, 7}, second[6] = {1, 7}, newest[6] = {LastHopLog::SLOTS, 7};
  EXPECT_EQ(0u, log.countFor(first, 100));
  EXPECT_EQ(1u, log.countFor(second, 100));
  EXPECT_EQ(1u, log.countFor(newest, 100));
  for (int i = 0; i < 5000; i++) log.note(newest, 2, 100);
  EXPECT_GE(log.countFor(newest, 100), 500u);
}

int main(int argc, char** argv) { ::testing::InitGoogleTest(&argc, argv); return RUN_ALL_TESTS(); }
