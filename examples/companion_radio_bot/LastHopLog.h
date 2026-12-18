#pragma once

#include <stdint.h>
#include <string.h>

// Which repeaters we actually hear directly, learned from flood packets whose
// path uses 2- or 3-byte hop hashes: the last hop of a received flood path is the
// node that transmitted it to us. Used to settle 1-byte hash collisions on the
// last hop of a path. RAM only; it refills from normal traffic after a reboot.
class LastHopLog {
public:
  static const int      SLOTS      = 32;
  static const uint32_t MAX_AGE_MS = 7UL * 24 * 3600 * 1000;

  // `hash` is the last hop of a flood path as received. 1-byte hashes are ignored:
  // they are the ambiguity this log exists to resolve.
  void note(const uint8_t* hash, uint8_t len, uint32_t now_ms) {
    if (len < 2) return;
    if (len > 3) len = 3;
    int slot = 0;
    for (int i = 0; i < SLOTS; i++) {
      Entry& e = _e[i];
      if (e.count && now_ms - e.last_ms > MAX_AGE_MS) e.count = 0;
      if (e.count && e.len == len && memcmp(e.hash, hash, len) == 0) {
        e.last_ms = now_ms;
        if (++e.count >= 1000) halveAll();   // keeps the ratios, favours recent traffic
        return;
      }
      // Otherwise reuse a free slot, else the one unheard for longest.
      if (_e[slot].count && (!e.count || now_ms - e.last_ms > now_ms - _e[slot].last_ms)) slot = i;
    }
    Entry& e = _e[slot];
    memcpy(e.hash, hash, len);
    e.len = len;
    e.count = 1;
    e.last_ms = now_ms;
  }

  // Recent receptions whose last hop matches this node's public key.
  uint32_t countFor(const uint8_t* pubkey, uint32_t now_ms) const {
    uint32_t n = 0;
    for (int i = 0; i < SLOTS; i++) {
      const Entry& e = _e[i];
      if (e.count && now_ms - e.last_ms <= MAX_AGE_MS && memcmp(e.hash, pubkey, e.len) == 0) n += e.count;
    }
    return n;
  }

private:
  struct Entry { uint32_t last_ms; uint16_t count; uint8_t len; uint8_t hash[3]; };
  Entry _e[SLOTS] = {};

  void halveAll() { for (int i = 0; i < SLOTS; i++) _e[i].count = (_e[i].count + 1) / 2; }
};
