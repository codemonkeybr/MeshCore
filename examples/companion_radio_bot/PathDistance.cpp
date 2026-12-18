#include "PathDistance.h"
#include "GeoUtil.h"
#include "BotConfig.h"
#include <string.h>
#include <math.h>

struct GeoPoint { bool known = false; double lat = 0, lon = 0; };

static GeoPoint pointOf(const NodeRec* r) {
  GeoPoint p;
  if (r && r->hasLoc()) { p.known = true; p.lat = e6_to_deg(r->lat_e6); p.lon = e6_to_deg(r->lon_e6); }
  return p;
}

// Candidates for a hop hash. A route hop is always a repeater (or room)
// retransmitting for someone else - a companion/chat node never relays others'
// traffic, so it can never legitimately BE a hop. Drop those before scoring, rather
// than let a companion outscore the real repeater on recency/geo alone.
static int findRepeaters(const BotStore& store, const uint8_t* hash, uint8_t hash_len,
                         const NodeRec** cands, int max) {
  int n = store.findByHash(hash, hash_len, cands, max);
  int kept = 0;
  for (int c = 0; c < n; c++) {
    if (cands[c]->isRepeaterish()) cands[kept++] = cands[c];
  }
  return kept;
}

// How well a candidate fits between its known neighbours: the mean over both legs
// of 1 (same spot) .. 0 (BOT_PATH_MAX_HOP_KM away), or -1 if a leg is implausible.
static float geoScore(const NodeRec* c, const GeoPoint& prev, const GeoPoint& next) {
  GeoPoint at = pointOf(c);
  if (!at.known || (!prev.known && !next.known)) return 0.3f;   // neutral when we can't check
  const GeoPoint* ends[2] = { &prev, &next };
  float sum = 0.0f;
  int legs = 0;
  for (int i = 0; i < 2; i++) {
    if (!ends[i]->known) continue;
    float d = haversine_km(ends[i]->lat, ends[i]->lon, at.lat, at.lon);
    if (d > BOT_PATH_MAX_HOP_KM) return -1.0f;
    sum += 1.0f - (d / (float)BOT_PATH_MAX_HOP_KM);
    legs++;
  }
  return sum / legs;
}

// `heard` (last hop only, else null) is what we receive directly.
static void pickCandidate(PathHop& h, const NodeRec* const* cands, int n, uint32_t now_epoch,
                          const GeoPoint& prev, const GeoPoint& next,
                          const LastHopLog* heard, uint32_t now_ms) {
  float scores[8];
  int best = 0;
  for (int i = 0; i < n; i++) {
    const NodeRec* c = cands[i];
    // recency: 1.0 now -> 0.0 at ~14 days old
    float age_days = now_epoch > c->last_advert ? (now_epoch - c->last_advert) / 86400.0f : 0.0f;
    float recency = 1.0f - (age_days / 14.0f);
    if (recency < 0.0f) recency = 0.0f;
    scores[i] = 0.45f * recency + 0.55f * geoScore(c, prev, next);
    if (scores[i] > scores[best]) best = i;
  }

  // Hearing one candidate directly, and (almost) never the others, beats any estimate.
  bool by_ear = false;
  if (heard && n > 1) {
    uint32_t total = 0, most = 0;
    int who = 0;
    for (int i = 0; i < n; i++) {
      uint32_t k = heard->countFor(cands[i]->pubkey, now_ms);
      total += k;
      if (k > most) { most = k; who = i; }
    }
    if (total >= BOT_PATH_MIN_HEARD && most * 10 >= total * 9) { best = who; by_ear = true; }
  }

  float runner_up = -1e9f;
  for (int i = 0; i < n; i++) {
    if (i != best && scores[i] > runner_up) runner_up = scores[i];
  }
  h.rep = cands[best];
  h.guessed = n > 1;
  h.clear = by_ear || scores[best] - runner_up >= BOT_PATH_CLEAR_MARGIN;
  h.score = by_ear ? 1.0f : scores[best] < 0.0f ? 0.0f : scores[best];
}

void resolvePath(const uint8_t* path, uint8_t hash_len, uint8_t hops,
                 uint32_t now_epoch,
                 double sender_lat, double sender_lon, bool have_sender,
                 double self_lat, double self_lon, bool have_self,
                 const BotStore& store, uint32_t now_ms, PathInfo& out) {
  if (hash_len < 1) hash_len = 1;
  if (hash_len > 6) hash_len = 6;
  out.hops = hops;
  if (hops > BOT_PATH_MAX_HOPS) { out.hops = BOT_PATH_MAX_HOPS; out.truncated = true; }

  GeoPoint prev, self;
  prev.known = have_sender; prev.lat = sender_lat; prev.lon = sender_lon;
  self.known = have_self;   self.lat = self_lat;   self.lon = self_lon;

  // waypoints for the distance sum
  double wp_lat[BOT_PATH_MAX_HOPS + 2], wp_lon[BOT_PATH_MAX_HOPS + 2];
  int wp = 0;
  if (have_sender) { wp_lat[wp] = sender_lat; wp_lon[wp] = sender_lon; wp++; }

  int guesses = 0;
  for (int i = 0; i < out.hops; i++) {
    PathHop& h = out.hop[i];
    h.hash_len = hash_len;
    memcpy(h.hash, &path[i * hash_len], hash_len);

    const NodeRec* cands[8];
    int n = findRepeaters(store, h.hash, hash_len, cands, 8);
    h.candidates = n;

    if (n == 0) {
      h.rep = nullptr;
      out.missing_locs++;
      continue;
    }

    // What comes after this hop: us, or the next hop if its hash is unambiguous.
    bool last = (i == hops - 1);
    GeoPoint next;
    if (last) {
      next = self;
    } else if (n > 1) {
      const NodeRec* after[8];
      if (findRepeaters(store, &path[(i + 1) * hash_len], hash_len, after, 8) == 1) next = pointOf(after[0]);
    }
    pickCandidate(h, cands, n, now_epoch, prev, next, last ? &store.lastHops() : nullptr, now_ms);
    if (h.guessed) guesses++;

    if (h.rep && h.rep->hasLoc()) {
      double la = e6_to_deg(h.rep->lat_e6), lo = e6_to_deg(h.rep->lon_e6);
      wp_lat[wp] = la; wp_lon[wp] = lo; wp++;
      prev = pointOf(h.rep);
    } else {
      out.missing_locs++;
    }
  }

  if (have_self) { wp_lat[wp] = self_lat; wp_lon[wp] = self_lon; wp++; }

  if (BOT_PATH_SHOW_DISTANCE && wp >= 2 && out.missing_locs == 0) {
    float total = 0.0f;
    for (int i = 0; i + 1 < wp; i++)
      total += haversine_km(wp_lat[i], wp_lon[i], wp_lat[i + 1], wp_lon[i + 1]);
    out.total_km = total;
    out.have_distance = true;
  }

  if (out.missing_locs == 0 && guesses == 0) out.confidence = 'H';
  else if (out.missing_locs <= 1 && guesses <= 1) out.confidence = 'M';
  else out.confidence = 'L';
}
