#pragma once

#include <Arduino.h>
#include <stdint.h>
#include "BotConfig.h"
#include "LastHopLog.h"

// One cached node observation, kept for the `path` command's hop resolution and
// for `prefix`. Populated from every advert (via BotMesh::onDiscoveredContact),
// independent of the 350-entry companion contact table and its eviction.
struct NodeRec {
  uint8_t  pubkey[6];       // first 6 bytes of the public key (hop hash = pubkey[0])
  char     name[32];        // full advert name (MAX_ADVERT_DATA_SIZE)
  int32_t  lat_e6, lon_e6;  // 0,0 = unknown
  uint32_t last_advert;     // sender's clock (can be wrong; not used for ageing)
  uint32_t last_heard;      // OUR clock (NTP epoch) when we last received a live advert; 0 = unknown
  uint8_t  type;            // ADV_TYPE_*
  uint8_t  used;

  bool hasLoc() const { return lat_e6 != 0 || lon_e6 != 0; }
  bool isRepeaterish() const { return type == 2 /*REPEATER*/ || type == 3 /*ROOM*/; }
};

// The record table lives in a file-static array in BotStore.cpp (too big to sit
// inside the already-large `the_mesh` global), so BotStore itself is tiny.
class BotStore {
public:
  void begin();
  void loop(uint32_t now_epoch);   // periodic flush
  void flush();                    // persist the cache to SPIFFS now

  // heard_epoch: our clock at reception of a live advert; pass 0 when this isn't
  // a live hearing (boot seeding from the contact table) or the clock isn't synced -
  // an existing last_heard is then left untouched.
  void noteNode(const uint8_t pubkey[], const char* name, uint8_t type,
                int32_t lat_e6, int32_t lon_e6, bool has_loc, uint32_t advert_ts,
                uint32_t heard_epoch = 0);

  int findByHash(const uint8_t* hash, uint8_t hash_len,
                 const NodeRec** out, int max_out) const;
  const NodeRec* findByName(const char* name) const;
  int count() const;

  // All used records, for the web UI's /api/nodes dump. Order is whatever the
  // internal table happens to hold them in (insertion/LRU-reuse order).
  int listAll(const NodeRec** out, int max_out) const;

  // Repeaters heard directly, per multi-byte flood paths (RAM only).
  LastHopLog& lastHops() { return _last_hops; }
  const LastHopLog& lastHops() const { return _last_hops; }

  // --- leaderboard (NVS-backed) ---
  void recordDistance(const char* who, float km, uint32_t now_epoch);
  float weekBest(char* who_out, size_t who_sz) const;
  float allTimeBest(char* who_out, size_t who_sz) const;

private:
  LastHopLog _last_hops;
  bool _dirty = false;
  unsigned long _next_flush_ms = 0;
};
