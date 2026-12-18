#include "BotMesh.h"
#include "BotConfig.h"
#include "BotDebug.h"
#include "GeoUtil.h"
#include "HttpWorker.h"
#include "BotWebUI.h"
#include "BotWifi.h"
#include "BotSettings.h"
#include "BotHeapLog.h"
#include "commands/Command.h"
#include <WiFi.h>
#include <string.h>
#include <time.h>
#include <esp_system.h>

#ifndef BOT_ENABLED
#define BOT_ENABLED 1
#endif
#ifndef BOT_OUTQ_SIZE
#define BOT_OUTQ_SIZE 4
#endif

// Deferred reply queue — file-static so it does not sit inside the_mesh, and so
// sends never happen from within the mesh RX callback.
struct PendingReply {
  bool        used = false;
  ReplyTarget target;
  char        text[BOT_MAX_REPLY_LEN + 1] = {0};
};
static PendingReply s_outq[BOT_OUTQ_SIZE];
static unsigned long s_last_tx_ms = 0;

#if BOT_GREETER_ENABLED
// Pending one-time welcome DMs, armed from onDiscoveredContact and fired from
// loop() after BOT_GREETER_DELAY_MS. File-static for the same reason as
// s_outq: kept out of the_mesh, drained outside the RX callback.
struct PendingGreeting {
  uint8_t       pubkey[6] = {0};
  unsigned long fire_ms = 0;
  bool          used = false;
};
static PendingGreeting s_greetings[BOT_GREETER_SLOTS];
static unsigned long s_last_self_advert_ms = 0;
#endif

static const char* reset_reason_str(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_PANIC:    return "PANIC";
    case ESP_RST_INT_WDT:  return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT:      return "WDT";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    default:               return nullptr;
  }
}

static esp_reset_reason_t s_reset = ESP_RST_UNKNOWN;
static bool s_crash_announced = false;

// NTP: the bot keeps its own clock over WiFi and never depends on a connected
// companion app for the time. configTime() starts the ESP-IDF SNTP client
// (which auto-resyncs hourly); we copy the synced epoch into the RTCClock so it
// also reaches a hardware RTC if one is ever fitted.
static bool s_ntp_started = false;
static bool s_clock_synced = false;
static unsigned long s_clock_push_ms = 0;
static const time_t CLOCK_SANE_EPOCH = 1735689600;   // 2025-01-01 UTC

static void syncClockFromNTP(mesh::RTCClock* rtc) {
  if (WiFi.status() != WL_CONNECTED || BotWifi::setupActive()) return;
  if (!s_ntp_started) {
    configTime(0, 0, "pool.ntp.org", "time.nist.gov", "time.google.com");
    s_ntp_started = true;
  }
  unsigned long now_ms = millis();
  unsigned long interval = s_clock_synced ? 3600000UL : 5000UL;
  if (s_clock_push_ms != 0 && (now_ms - s_clock_push_ms) < interval) return;
  s_clock_push_ms = now_ms;

  time_t t = time(nullptr);
  if (t < CLOCK_SANE_EPOCH) return;          // SNTP hasn't answered yet
  rtc->setCurrentTime((uint32_t)t);
  if (!s_clock_synced) {
    s_clock_synced = true;
    BOT_DEBUG_PRINTLN("ntp: clock synced -> %lu", (unsigned long)t);
  }
}

void BotMesh::begin(bool has_display) {
  MyMesh::begin(has_display);
  _boot_ms = millis();
#if BOT_ENABLED
  s_reset = esp_reset_reason();
  s_crash_announced = (reset_reason_str(s_reset) == nullptr);
  _router.begin();
  _rl.begin();
  _store.begin();

  // Seed the node cache from the companion contact table (persisted to /contacts3,
  // reloaded in MyMesh::begin above). onDiscoveredContact only fires on live adverts,
  // so without this the cache starts empty every boot until adverts trickle back in —
  // and a NodeRec/cache-format change would silently lose the lot.
  int seeded = 0;
  ContactsIterator it = startContactsIterator();
  ContactInfo ci;
  while (it.hasNext(this, ci)) {
    if (!ci.name[0]) continue;   // empty / anon slot (memset to 0)
    bool has_loc = (ci.gps_lat != 0 || ci.gps_lon != 0);
    _store.noteNode(ci.id.pub_key, ci.name, ci.type,
                    ci.gps_lat, ci.gps_lon, has_loc, ci.last_advert_timestamp);
    seeded++;
  }

  HttpWorker::instance().begin();
#if BOT_DEV_FEATURES
  BotHeapLog::begin();
#endif
  {
    NodePrefs* np = getNodePrefs();
    _mqtt.begin(np ? np->node_name : getNodeName(), np ? np->freq : 0, np ? np->sf : 0,
               np ? np->cr : 0, np ? np->bw : 0, !(np && np->isRepeatEn()),
               _mgr, getRTCClock(), &self_id, this, _radio, _ms);
  }
  for (auto& e : s_outq) e.used = false;
  BOT_DEBUG_PRINTLN("BotMesh ready as '%s' (%d cmds, %d cached nodes [+%d seeded], reset=%d)",
                    getNodeName(), _router.count(), _store.count(), seeded, (int)s_reset);
#else
  BOT_DEBUG_PRINTLN("BotMesh compiled but BOT_ENABLED=0");
#endif
}

const char* BotMesh::lastResetReason() { return reset_reason_str(s_reset); }
bool BotMesh::clockSynced() { return s_clock_synced; }

static volatile uint8_t s_advert_req = 0;       // 0 none, 1 zero-hop, 2 flood
static unsigned long s_advert_req_ms = 0;

bool BotMesh::requestAdvert(bool flood) {
  unsigned long now = millis();
  if (s_advert_req_ms != 0 && now - s_advert_req_ms < 60000UL) return false;
  s_advert_req_ms = now;
  s_advert_req = flood ? 2 : 1;
  return true;
}

void BotMesh::loop() {
  BotWifi::loop();
  if (s_advert_req) {
    uint8_t mode = s_advert_req;
    s_advert_req = 0;
    if (mode == 1) {
      advert();
    } else {
      NodePrefs* np = getNodePrefs();
      mesh::Packet* pkt = (np->advert_loc_policy == ADVERT_LOC_NONE)
        ? createSelfAdvert(np->node_name)
        : createSelfAdvert(np->node_name, np->node_lat, np->node_lon);
      if (pkt) {
        TransportKey scope;
        memcpy(&scope.key, np->default_scope_key, sizeof(scope.key));
        sendFloodScoped(scope, pkt, 0);
      }
    }
    s_last_self_advert_ms = millis();
  }
  if (BotWifi::setupActive()) {
    // Setup AP owns the radio: stop the MQTT uplink once (it would otherwise keep
    // calling WiFi.begin() with the old credentials and fight the setup join).
    static bool s_mqtt_stopped = false;
    if (!s_mqtt_stopped) { s_mqtt_stopped = true; _mqtt.end(); }
  }
  MyMesh::loop();
#if BOT_ENABLED
  if (!s_crash_announced && uptimeSecs() >= 15) {
    s_crash_announced = true;
    for (int i = 0; i < 40; i++) {
      ChannelDetails ch;
      if (getChannel(i, ch) && ch.name[0]) {
        ReplyTarget t; t.is_channel = true; t.channel_idx = (uint8_t)i;
        char m[BOT_MAX_REPLY_LEN + 1];
        snprintf(m, sizeof(m), "%s recovered (%s)", getNodeName(), reset_reason_str(s_reset));
        enqueueReply(t, m);
        break;
      }
    }
  }

  if (WiFi.status() == WL_CONNECTED && !BotWifi::setupActive()) {
    static bool s_wifi_sleep_disabled = false;
    if (!s_wifi_sleep_disabled) {
      // Power-save naps between beacon intervals add multi-second latency to the
      // first packet of a burst (ARP/TCP SYN), making the web UI/OTA feel flaky
      // on a fresh connection. The bot stays mains-powered, so trade the idle
      // current for responsiveness.
      WiFi.setSleep(false);
      s_wifi_sleep_disabled = true;
    }
    if (!BotWebUI::started()) BotWebUI::begin();
  }

  syncClockFromNTP(getRTCClock());

#if BOT_GREETER_ENABLED
  sendDueGreetings();
#endif

  HttpResult hr;
  while (HttpWorker::instance().pollResult(hr)) enqueueReply(hr.target, hr.text);

  drainOutQueue();
  _store.loop(nowEpoch());
  _mqtt.loop();
#if BOT_DEV_FEATURES
  {
    BotHeapLog::Counters hc;
    for (int i = 0; i < BotHeapLog::MQTT_SLOTS; i++) {
      hc.mqtt_dc[i] = _mqtt.slotDisconnects(i);
      hc.mqtt_renew[i] = _mqtt.slotRenewalReconnects(i);
    }
    hc.replies = stats.replies;
    BotHeapLog::loop(hc, uptimeSecs(), getRTCClock()->getCurrentTime());
  }
#endif
#endif
}

// ---- location helpers ---------------------------------------------------

bool BotMesh::selfLocation(double& lat, double& lon) {
  NodePrefs* p = getNodePrefs();
  if (p && (p->node_lat != 0.0 || p->node_lon != 0.0)) {
    lat = p->node_lat; lon = p->node_lon; return true;
  }
  const BotSettings::Data& cfg = BotSettings::live();
  if (cfg.lat != 0.0f || cfg.lon != 0.0f) { lat = cfg.lat; lon = cfg.lon; return true; }
  return false;
}

bool BotMesh::senderLocation(const BotMsg& msg, double& lat, double& lon) {
  if (!msg.is_channel && msg.contact && (msg.contact->gps_lat || msg.contact->gps_lon)) {
    lat = e6_to_deg(msg.contact->gps_lat); lon = e6_to_deg(msg.contact->gps_lon);
    return true;
  }
  const NodeRec* r = _store.findByName(msg.sender_name);
  if (r && r->hasLoc()) { lat = e6_to_deg(r->lat_e6); lon = e6_to_deg(r->lon_e6); return true; }
  return false;
}

// A ROUTE_TYPE_DIRECT packet's path is consumed hop-by-hop as it's forwarded,
// so by the time it's delivered `path_hops` is always 0 - even after crossing
// several repeaters. That's not the same as a genuine 0-hop reception. Fall
// back to the route their last advert took to reach us (MyMesh's existing
// recently-heard cache, refreshed on every advert) as the best available
// estimate; `age_secs` tells the caller how stale it might be.
bool BotMesh::lastKnownPath(const BotMsg& msg, uint8_t* out_path, uint8_t max_path_bytes,
                            uint8_t& hops, uint8_t& hash_len, uint32_t& age_secs) {
  if (msg.is_channel || !msg.contact) return false;

  AdvertPath recent[ADVERT_PATH_TABLE_SIZE];
  int n = getRecentlyHeard(recent, ADVERT_PATH_TABLE_SIZE);
  for (int i = 0; i < n; i++) {
    if (memcmp(recent[i].pubkey_prefix, msg.contact->id.pub_key,
              sizeof(recent[i].pubkey_prefix)) != 0) continue;
    if (!mesh::Packet::isValidPathLen(recent[i].path_len)) return false;

    hash_len = (recent[i].path_len >> 6) + 1;
    hops = recent[i].path_len & 63;
    uint8_t bytes = hops * hash_len;
    if (bytes > max_path_bytes) return false;   // shouldn't happen (MAX_PATH_SIZE-bound), but be safe

    memcpy(out_path, recent[i].path, bytes);
    uint32_t now = nowEpoch();
    age_secs = now > recent[i].recv_timestamp ? now - recent[i].recv_timestamp : 0;
    return true;
  }
  return false;
}

// ---- raw RX (for RSSI, and the MQTT observer's raw-packet stream) -----

void BotMesh::logRxRaw(float snr, float rssi, const uint8_t raw[], int len) {
  MyMesh::logRxRaw(snr, rssi, raw, len);
#if BOT_ENABLED
  _last_rssi = rssi;
  _last_snr = snr;
  _mqtt.storeRawRadioData(raw, len, snr, rssi);
#endif
}

// Fires for every packet the radio hears, fully parsed, before any
// destination filtering/dedup/forwarding - the observer hook point. Does not
// affect allowPacketForward() (stays false; the bot never relays).
void BotMesh::logRx(mesh::Packet* packet, int len, float score) {
  MyMesh::logRx(packet, len, score);
#if BOT_ENABLED
  // A flood path grows as it travels, so its last hop is who we just heard.
  // (A direct path lists the hops still to come, which says nothing about that.)
  if (packet->isRouteFlood() && packet->getPathHashCount() > 0) {
    uint8_t sz = packet->getPathHashSize();
    _store.lastHops().note(&packet->path[(packet->getPathHashCount() - 1) * sz], sz, millis());
  }
  _mqtt.onPacketReceived(packet);
#endif
}

// Fires for every packet WE transmit (replies, adverts, ACKs, ...) - the TX
// counterpart to logRx, so the observer's "packets" stream sees both sides.
void BotMesh::logTx(mesh::Packet* packet, int len) {
  MyMesh::logTx(packet, len);
#if BOT_ENABLED
  _mqtt.sendPacket(packet);
#endif
}

// ---- advert capture ---------------------------------------------------

void BotMesh::onDiscoveredContact(ContactInfo& contact, bool is_new,
                                  uint8_t path_len, const uint8_t* path) {
  MyMesh::onDiscoveredContact(contact, is_new, path_len, path);
#if BOT_ENABLED
  bool has_loc = (contact.gps_lat != 0 || contact.gps_lon != 0);
  _store.noteNode(contact.id.pub_key, contact.name, contact.type,
                  contact.gps_lat, contact.gps_lon, has_loc,
                  contact.last_advert_timestamp,
                  clockSynced() ? nowEpoch() : 0);   // live hearing, stamped on our NTP clock

#if BOT_GREETER_ENABLED
  // Only a person's phone/app, never a repeater/room/sensor discovered via
  // the same advert traffic.
  if (is_new && contact.type == ADV_TYPE_CHAT && BotSettings::live().greeter) {
    unsigned long now = millis();
    if (s_last_self_advert_ms == 0 ||
        now - s_last_self_advert_ms >= BOT_GREETER_ADVERT_DEBOUNCE_MS) {
      advert();   // zero-hop, so the new neighbour learns us right away
      s_last_self_advert_ms = now;
    }
    armGreeting(contact.id.pub_key);
  }
#endif
#endif
}

#if BOT_GREETER_ENABLED
void BotMesh::armGreeting(const uint8_t pubkey[6]) {
  int free_slot = -1;
  for (int i = 0; i < BOT_GREETER_SLOTS; i++) {
    if (s_greetings[i].used) {
      if (memcmp(s_greetings[i].pubkey, pubkey, 6) == 0) return;   // already pending
    } else if (free_slot < 0) {
      free_slot = i;
    }
  }
  if (free_slot < 0) return;   // all slots busy; skip rather than evict - rare, self-heals

  memcpy(s_greetings[free_slot].pubkey, pubkey, 6);
  s_greetings[free_slot].fire_ms = millis() + BOT_GREETER_DELAY_MS;
  s_greetings[free_slot].used = true;
}

void BotMesh::sendDueGreetings() {
  unsigned long now = millis();
  for (int i = 0; i < BOT_GREETER_SLOTS; i++) {
    PendingGreeting& g = s_greetings[i];
    if (!g.used || now < g.fire_ms) continue;
    g.used = false;

    char out[BOT_MAX_REPLY_LEN + 1];
    size_t k = snprintf(out, sizeof(out),
                        "\xF0\x9F\x91\x8B Welcome to the mesh! Chat on: ");   // 👋

    int shown = 0;
    for (int c = 0; c < 40 && shown < BOT_GREETER_MAX_CHANNELS; c++) {
      ChannelDetails ch;
      if (!getChannel(c, ch) || !ch.name[0] || !channelAllowed((uint8_t)c)) continue;
      k += snprintf(out + k, sizeof(out) - k, "%s#%s", shown ? ", " : "", ch.name);
      shown++;
    }
    if (shown == 0) k += snprintf(out + k, sizeof(out) - k, "(DM only)");

    snprintf(out + k, sizeof(out) - k,
            ". Or DM me anytime \xE2\x80\x94 send 'cmd' for the command list.");

    ReplyTarget t; t.is_channel = false;
    memcpy(t.to_pubkey, g.pubkey, 6);
    enqueueReply(t, out);
  }
}
#endif

// ---- gating ---------------------------------------------------------

bool BotMesh::channelAllowed(uint8_t channel_idx) {
  const char* allow = BotSettings::live().allowlist;
  if (!allow || !*allow) return true;

  ChannelDetails ch;
  if (!getChannel(channel_idx, ch)) return false;

  const char* p = allow;
  size_t nlen = strlen(ch.name);
  while (*p) {
    const char* comma = strchr(p, ',');
    size_t seglen = comma ? (size_t)(comma - p) : strlen(p);
    if (seglen == nlen && strncmp(p, ch.name, seglen) == 0) return true;
    if (!comma) break;
    p = comma + 1;
  }
  return false;
}

bool BotMesh::gate(const BotMsg& msg, const uint8_t rl_key[4]) {
  if (msg.is_channel) {
    if (!channelAllowed(msg.channel_idx)) { BOT_DEBUG_PRINTLN("gate: ch %u blocked", msg.channel_idx); return false; }
  } else if (!BotSettings::live().answer_dm) {
    return false;
  }
  if (!_rl.allow(rl_key, msg.is_channel ? msg.channel_idx : 0xFF, millis())) {
    stats.dropped_rate++;
    BOT_DEBUG_PRINTLN("gate: rate limited");
    return false;
  }
  return true;
}

// ---- dispatch ---------------------------------------------------

void BotMesh::handle(const BotMsg& msg, const uint8_t rl_key[4]) {
  stats.msgs++;
  Command* cmd = _router.match(msg);
  if (!cmd) return;
  stats.matched++;
  if (!gate(msg, rl_key)) return;
  BOT_DEBUG_PRINTLN("run '%s' <- %s (%s)", cmd->keyword(),
                    msg.sender_name ? msg.sender_name : "?",
                    msg.is_channel ? "ch" : "dm");
  cmd->run(*this, msg);
}

void BotMesh::onChannelMessageRecv(const mesh::GroupChannel& channel, mesh::Packet* pkt,
                                   uint32_t timestamp, const char* text) {
  MyMesh::onChannelMessageRecv(channel, pkt, timestamp, text);
#if BOT_ENABLED
  strncpy(_scratch, text ? text : "", sizeof(_scratch) - 1);
  _scratch[sizeof(_scratch) - 1] = '\0';
  const char* sender = "?";
  const char* body = _scratch;
  char* sep = strstr(_scratch, ": ");
  if (sep) { *sep = '\0'; sender = _scratch; body = sep + 2; }

  if (strcmp(sender, getNodeName()) == 0) return;   // loop guard

  BotMsg m;
  m.is_channel = true;
  m.text = body;
  m.sender_name = sender;
  m.sender_timestamp = timestamp;
  m.channel = &channel;
  m.channel_idx = (uint8_t)findChannelIdx(channel);
  m.snr = pkt->getSNR();
  m.rssi = _last_rssi;
  if (pkt->isRouteFlood()) {
    m.is_flood = true;
    m.path_hash_len = pkt->getPathHashSize();
    m.path_hops = pkt->getPathHashCount();
    m.path = pkt->path;
  }

  uint8_t key[4];
  RateLimiter::keyFromName(sender, key);
  handle(m, key);
#endif
}

void BotMesh::onMessageRecv(const ContactInfo& from, mesh::Packet* pkt,
                            uint32_t sender_timestamp, const char* text) {
  MyMesh::onMessageRecv(from, pkt, sender_timestamp, text);
#if BOT_ENABLED
  BotMsg m;
  m.is_channel = false;
  m.text = text;
  m.sender_name = from.name;
  m.sender_timestamp = sender_timestamp;
  m.contact = &from;
  m.snr = pkt->getSNR();
  m.rssi = _last_rssi;
  if (pkt->isRouteFlood()) {
    m.is_flood = true;
    m.path_hash_len = pkt->getPathHashSize();
    m.path_hops = pkt->getPathHashCount();
    m.path = pkt->path;
  }

  uint8_t key[4];
  memcpy(key, from.id.pub_key, 4);
  handle(m, key);
#endif
}

// ---- reply: queue now, send from loop() -------------------------------

ReplyTarget BotMesh::targetFor(const BotMsg& msg) const {
  ReplyTarget t;
  t.is_channel = msg.is_channel;
  t.channel_idx = msg.channel_idx;
  if (!msg.is_channel && msg.contact) memcpy(t.to_pubkey, msg.contact->id.pub_key, 6);
  return t;
}

void BotMesh::enqueueReply(const ReplyTarget& t, const char* text) {
  if (!text || !*text) return;
  for (auto& e : s_outq) {
    if (e.used) continue;
    e.target = t;
    // A reply whose first word is a command keyword would make another bot
    // answer it, and then us answering that: a loop. Mark it so it can't match.
    if (CommandRouter::wouldTrigger(text)) snprintf(e.text, BOT_MAX_REPLY_LEN + 1, "\xC2\xBB %s", text);
    else                                   snprintf(e.text, BOT_MAX_REPLY_LEN + 1, "%s", text);
    e.used = true;
    return;
  }
  stats.dropped_full++;
  BOT_DEBUG_PRINTLN("reply dropped (outq full): '%s'", text);
}

void BotMesh::botReply(const BotMsg& msg, const char* text) {
  enqueueReply(targetFor(msg), text);
}

void BotMesh::drainOutQueue() {
  unsigned long now = millis();
  if (s_last_tx_ms != 0 && (now - s_last_tx_ms) < BOT_MIN_TX_GAP_MS) return;

  for (auto& e : s_outq) {
    if (!e.used) continue;

    bool sent = false;
    if (e.target.is_channel) {
      ChannelDetails ch;
      if (getChannel(e.target.channel_idx, ch)) {
        sent = sendGroupMessage(getRTCClock()->getCurrentTimeUnique(), ch.channel,
                                getNodeName(), e.text, (int)strlen(e.text));
      }
    } else {
      ContactInfo* c = lookupContactByPubKey(e.target.to_pubkey, 6);
      if (c) {
        uint32_t ack = 0, tmo = 0;
        int r = sendMessage(*c, getRTCClock()->getCurrentTimeUnique(), 0, e.text, ack, tmo);
        sent = (r != MSG_SEND_FAILED);
      }
    }

    if (sent) { stats.replies++; s_last_tx_ms = now;
                BOT_DEBUG_PRINTLN("tx (%s): '%s'", e.target.is_channel ? "ch" : "dm", e.text); }
    else      { stats.send_fail++;
                BOT_DEBUG_PRINTLN("tx FAILED (%s): '%s'", e.target.is_channel ? "ch" : "dm", e.text); }

    e.used = false;
    return;
  }
}
