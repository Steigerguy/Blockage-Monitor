// Seed blockage monitor - cab unit
// Olimex ESP32-POE (Ethernet) + SN65HVD230 CAN module + 12 V buzzer.
//
// - Listens to AgOpenGPS on the module network (UDP 8888) for section 1 on/off
// - Collects per-run counts from the tower nodes over CAN
// - Decides which runs are blocked, drives the buzzer
// - Serves the monitor page:  http://192.168.5.140
//
// Arduino IDE setup:
//   Board package: "esp32" by Espressif, version 3.x
//   Board: "OLIMEX ESP32-PoE"
//   No extra libraries needed.
//
// Second screen (optional): the unit also makes its own Wi-Fi network.
//   Join "SeedMonitor" (password seeder123) and open http://192.168.4.1
//   Name/password/on-off are in Settings on the page.

#include <ETH.h>
#include <WiFi.h>
#include <AsyncUDP.h>
#include <WebServer.h>
#include <Preferences.h>
#include "driver/twai.h"
#include "protocol.h"
#include "page.h"

// ---------------- network ----------------
IPAddress MY_IP(192, 168, 5, 140);
IPAddress GATEWAY(192, 168, 5, 1);
IPAddress SUBNET(255, 255, 255, 0);
const uint16_t AOG_MODULE_PORT = 8888;   // AgIO broadcasts to modules here

// ---------------- board version ----------------
// Read the label on the metal module itself (not the board printing under it):
// 0 = "ESP32-WROOM-32E" module  -> Tools > PSRAM: Disabled   (this unit)
// 1 = "ESP32-WROVER-E" module   -> Tools > PSRAM: Enabled
#define OLIMEX_WROVER 0

// ---------------- pins (Olimex ESP32-POE) ----------------
const gpio_num_t CAN_TX_PIN = GPIO_NUM_4;   // UEXT pin 3 -> SN65HVD230 CTX
const gpio_num_t CAN_RX_PIN = GPIO_NUM_36;  // UEXT pin 4 -> SN65HVD230 CRX
const int BUZZER_PIN = 32;                  // -> 1k -> transistor -> buzzer

// Buzzer type (wiring in WIRING.md):
// 0 = ACTIVE buzzer (beeps by itself on DC, e.g. 12 V "alarm" buzzer)   <- this unit
// 1 = PASSIVE buzzer (needs a tone, e.g. Soberton WT-1205 5 V, 2400 Hz)
#define BUZZER_PASSIVE 0
const uint32_t BUZZER_TONE_HZ = 2400;

// ---------------- settings (saved in flash) ----------------
// Working copy of the active machine profile + active crop preset + global
// settings. Machine and crop values are saved back to their own profile.
struct Settings {
  // --- from the active MACHINE profile ---
  uint8_t towers = 8;       // towers expected on the bus
  uint16_t ignore[SBM_MAX_TOWERS + 1] = {0};  // bit per run, per tower
  // Map on the page: tower numbers left to right, rows split by '/',
  // first row = front. 0 = empty spot.
  String layout = "1,2,3,4/5,6,7,8";
  uint8_t rowOff = 0;       // bit per layout row (bit 0 = front rank) switched off
  // --- from the active CROP preset ---
  uint8_t blockPct = 25;    // run below this % of its normal = blocked
  uint8_t warnPct = 60;     // below this % = low (yellow, no alarm)
  uint8_t blockSecs = 3;    // ...for this many seconds in a row
  uint8_t startDelay = 5;   // seconds after section on before checking
  uint16_t minAvg = 5;      // tower avg hits/s below this = tower not flowing
  // --- global ---
  bool always = false;      // monitor without AgOpenGPS section signal
  bool imperial = false;    // page shows mph instead of km/h
  bool wifiOn = true;       // Wi-Fi access point for a second screen
  String ssid = "SeedMonitor";
  String wifiPass = "seeder123";   // 8+ characters
} cfg;
uint32_t wifiRestartAtMs = 0;    // apply Wi-Fi changes shortly after saving

// ---------------- machine profiles & crop presets ----------------
const int MAX_MACHINES = 4;
const int MAX_CROPS = 4;
const uint8_t PROFILE_VERSION = 1;

struct MachineSaved {          // one flash blob per machine ("m0".."m3")
  uint8_t version;
  char name[16];
  uint8_t towers;
  char layout[61];
  uint8_t rowOff;
  uint16_t ignore[SBM_MAX_TOWERS + 1];
  uint8_t learned;                                  // 1 = norm[][] is valid
  uint8_t norm[SBM_MAX_TOWERS + 1][SBM_MAX_RUNS];   // run's normal share of its tower, % (100 = average)
};
struct CropSaved {             // one flash blob per crop ("c0".."c3")
  uint8_t version;
  char name[16];
  uint8_t blockPct, warnPct, blockSecs, startDelay;
  uint16_t minAvg;
};

uint8_t curMachine = 0, curCrop = 1;
char machineNames[MAX_MACHINES][16];
char cropNames[MAX_CROPS][16];
uint8_t learned = 0;                                // active machine has a learned normal
uint8_t norm[SBM_MAX_TOWERS + 1][SBM_MAX_RUNS];     // working copy for the active machine

// "Learn normal": collect LEARN_SECONDS of real flow, then store each run's
// share of its tower average. Runs are then judged against their own normal.
const uint8_t LEARN_SECONDS = 30;
bool learning = false;
uint8_t learnLeft = 0;
uint32_t learnSumRate[SBM_MAX_TOWERS + 1][SBM_MAX_RUNS];
uint32_t learnSumAvg[SBM_MAX_TOWERS + 1];
uint16_t learnSamples[SBM_MAX_TOWERS + 1];
String learnNote = "";        // shown on the page after learning
int8_t towerRowOf[SBM_MAX_TOWERS + 1];  // layout row of each tower, -1 = not on map
Preferences prefs;

// ---------------- tower data ----------------
enum RunState : uint8_t { RS_OK = 0, RS_LOW = 1, RS_BLOCKED = 2, RS_IGNORED = 3, RS_IDLE = 4 };

struct Tower {
  uint16_t rate[SBM_MAX_RUNS];
  uint8_t numRuns;
  uint8_t flags;
  uint32_t lastSeenMs;
  bool seen;
  uint16_t avg;
  uint8_t lowSecs[SBM_MAX_RUNS];
  uint8_t state[SBM_MAX_RUNS];
  uint16_t pct[SBM_MAX_RUNS];   // % of its normal (or of tower average if not learned)
};
Tower towers[SBM_MAX_TOWERS + 1];  // index 1..15

// ---------------- AgOpenGPS state (written from UDP task) ----------------
volatile uint32_t aogLastMs = 0;
volatile bool aogSection = false;
volatile uint16_t aogSpeed10 = 0;   // km/h x10

// ---------------- monitor state ----------------
bool monitoring = false;     // section on (or always)
bool active = false;         // monitoring and start delay passed
uint32_t onSinceMs = 0;
bool alarmOn = false;
uint32_t muteUntilMs = 0;
uint32_t lastEvalMs = 0;
bool ethUp = false;            // has its IP address
bool ethStarted = false;       // Ethernet chip found and started
volatile bool ethLink = false; // cable link up

AsyncUDP udp;
WebServer server(80);

// Live updates: each screen keeps ONE connection open on port 81 and the
// unit pushes the data once a second (Server-Sent Events). Polling made a
// new connection twice a second, which ran Windows out of connections
// after a few days.
const uint16_t EVENTS_PORT = 81;
const int MAX_SCREENS = 4;
WiFiServer eventServer(EVENTS_PORT);
WiFiClient screens[MAX_SCREENS];
uint8_t nextScreenSlot = 0;

// ======================================================================
//  Settings, machine profiles, crop presets
// ======================================================================
void copyStr(char *dst, size_t n, const String &src) {
  strncpy(dst, src.c_str(), n - 1);
  dst[n - 1] = 0;
}

void defaultMachine(int i, MachineSaved &m) {
  memset(&m, 0, sizeof(m));
  m.version = PROFILE_VERSION;
  const char *names[MAX_MACHINES] = {"Air seeder", "Toolbar 1", "Toolbar 2", "Machine 4"};
  copyStr(m.name, sizeof(m.name), names[i]);
  m.towers = (i == 0) ? 8 : 6;
  copyStr(m.layout, sizeof(m.layout), (i == 0) ? "1,2,3,4/5,6,7,8" : "1,2,3,4,5,6");
  for (int t = 0; t <= SBM_MAX_TOWERS; t++)
    for (int r = 0; r < SBM_MAX_RUNS; r++) m.norm[t][r] = 100;
}

void defaultCrop(int i, CropSaved &c) {
  memset(&c, 0, sizeof(c));
  c.version = PROFILE_VERSION;
  //                        name      block warn secs delay minAvg
  struct D { const char *n; uint8_t b, w, s, d; uint16_t m; };
  const D d[MAX_CROPS] = {{"Peas", 25, 60, 3, 5, 5}, {"Cereal", 25, 60, 4, 5, 5},
                          {"Canola", 25, 60, 5, 5, 3}, {"Grass", 20, 50, 9, 6, 1}};
  copyStr(c.name, sizeof(c.name), d[i].n);
  c.blockPct = d[i].b; c.warnPct = d[i].w; c.blockSecs = d[i].s; c.startDelay = d[i].d; c.minAvg = d[i].m;
}

String machineKey(int i) { return String("m") + i; }
String cropKey(int i) { return String("c") + i; }

// Read a machine blob; falls back to defaults (machine 0 also takes over the
// settings saved by older firmware).
void readMachine(int i, MachineSaved &m) {
  prefs.begin("sbm", true);
  size_t got = prefs.getBytes(machineKey(i).c_str(), &m, sizeof(m));
  bool ok = got == sizeof(m) && m.version == PROFILE_VERSION;
  if (!ok) {
    defaultMachine(i, m);
    if (i == 0 && prefs.isKey("towers")) {           // migrate older single-profile settings
      m.towers = prefs.getUChar("towers", m.towers);
      copyStr(m.layout, sizeof(m.layout), prefs.getString("layout", m.layout));
      m.rowOff = prefs.getUChar("rowoff", 0);
      prefs.getBytes("ignore", m.ignore, sizeof(m.ignore));
    }
  }
  prefs.end();
  m.name[sizeof(m.name) - 1] = 0;
  m.layout[sizeof(m.layout) - 1] = 0;
  if (m.towers < 1 || m.towers > SBM_MAX_TOWERS) m.towers = 8;
}

void readCrop(int i, CropSaved &c) {
  prefs.begin("sbm", true);
  size_t got = prefs.getBytes(cropKey(i).c_str(), &c, sizeof(c));
  bool ok = got == sizeof(c) && c.version == PROFILE_VERSION;
  if (!ok) {
    defaultCrop(i, c);
    if (i == 1 && prefs.isKey("block")) {            // migrate older settings into "Cereal"
      c.blockPct = prefs.getUChar("block", c.blockPct);
      c.warnPct = prefs.getUChar("warn", c.warnPct);
      c.blockSecs = prefs.getUChar("secs", c.blockSecs);
      c.startDelay = prefs.getUChar("delay", c.startDelay);
      c.minAvg = prefs.getUShort("min", c.minAvg);
    }
  }
  prefs.end();
  c.name[sizeof(c.name) - 1] = 0;
}

void loadMachine(int i) {
  MachineSaved m;
  readMachine(i, m);
  curMachine = i;
  memcpy(machineNames[i], m.name, sizeof(m.name));
  cfg.towers = m.towers;
  cfg.layout = m.layout;
  cfg.rowOff = m.rowOff;
  memcpy(cfg.ignore, m.ignore, sizeof(cfg.ignore));
  learned = m.learned;
  memcpy(norm, m.norm, sizeof(norm));
}

void saveMachine() {
  MachineSaved m;
  memset(&m, 0, sizeof(m));
  m.version = PROFILE_VERSION;
  memcpy(m.name, machineNames[curMachine], sizeof(m.name));
  m.towers = cfg.towers;
  copyStr(m.layout, sizeof(m.layout), cfg.layout);
  m.rowOff = cfg.rowOff;
  memcpy(m.ignore, cfg.ignore, sizeof(m.ignore));
  m.learned = learned;
  memcpy(m.norm, norm, sizeof(norm));
  prefs.begin("sbm", false);
  prefs.putBytes(machineKey(curMachine).c_str(), &m, sizeof(m));
  prefs.end();
}

void loadCrop(int i) {
  CropSaved c;
  readCrop(i, c);
  curCrop = i;
  memcpy(cropNames[i], c.name, sizeof(c.name));
  cfg.blockPct = c.blockPct; cfg.warnPct = c.warnPct; cfg.blockSecs = c.blockSecs;
  cfg.startDelay = c.startDelay; cfg.minAvg = c.minAvg;
}

void saveCrop() {
  CropSaved c;
  memset(&c, 0, sizeof(c));
  c.version = PROFILE_VERSION;
  memcpy(c.name, cropNames[curCrop], sizeof(c.name));
  c.blockPct = cfg.blockPct; c.warnPct = cfg.warnPct; c.blockSecs = cfg.blockSecs;
  c.startDelay = cfg.startDelay; c.minAvg = cfg.minAvg;
  prefs.begin("sbm", false);
  prefs.putBytes(cropKey(curCrop).c_str(), &c, sizeof(c));
  prefs.end();
}

void loadSettings() {
  prefs.begin("sbm", true);
  cfg.always = prefs.getBool("always", cfg.always);
  cfg.imperial = prefs.getBool("imp", cfg.imperial);
  cfg.wifiOn = prefs.getBool("wifi", cfg.wifiOn);
  cfg.ssid = prefs.getString("ssid", cfg.ssid);
  cfg.wifiPass = prefs.getString("wpass", cfg.wifiPass);
  uint8_t mi = prefs.getUChar("mach", 0);
  uint8_t ci = prefs.getUChar("crop", 1);
  prefs.end();
  // names for the dropdowns
  for (int i = 0; i < MAX_MACHINES; i++) { MachineSaved m; readMachine(i, m); memcpy(machineNames[i], m.name, 16); }
  for (int i = 0; i < MAX_CROPS; i++) { CropSaved c; readCrop(i, c); memcpy(cropNames[i], c.name, 16); }
  loadMachine(mi < MAX_MACHINES ? mi : 0);
  loadCrop(ci < MAX_CROPS ? ci : 1);
}

// Global settings + the active machine and crop.
void saveSettings() {
  prefs.begin("sbm", false);
  prefs.putBool("always", cfg.always);
  prefs.putBool("imp", cfg.imperial);
  prefs.putBool("wifi", cfg.wifiOn);
  prefs.putString("ssid", cfg.ssid);
  prefs.putString("wpass", cfg.wifiPass);
  prefs.putUChar("mach", curMachine);
  prefs.putUChar("crop", curCrop);
  prefs.end();
  saveMachine();
  saveCrop();
}

// ======================================================================
//  Wi-Fi access point (second screen)
// ======================================================================
void startWifi() {
  if (cfg.wifiOn) {
    WiFi.mode(WIFI_AP);
    bool ok = WiFi.softAP(cfg.ssid.c_str(), cfg.wifiPass.c_str());
    Serial.printf("Wi-Fi \"%s\" %s at http://%s\n", cfg.ssid.c_str(), ok ? "up" : "FAILED",
                  WiFi.softAPIP().toString().c_str());
  } else {
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_OFF);
    Serial.println("Wi-Fi off");
  }
}

// Printable characters only, no quotes or backslashes (it goes out in JSON).
String cleanText(const String &in, size_t maxLen) {
  String out;
  for (size_t i = 0; i < in.length() && out.length() < maxLen; i++) {
    char c = in[i];
    if (c >= 0x20 && c <= 0x7E && c != '"' && c != '\\') out += c;
  }
  return out;
}

// Work out which layout row (rank) each tower is in, e.g. "1,2,3,4/5,6,7,8".
void parseLayout() {
  for (int t = 0; t <= SBM_MAX_TOWERS; t++) towerRowOf[t] = -1;
  int row = 0, num = 0;
  for (size_t i = 0; i <= cfg.layout.length(); i++) {
    char c = i < cfg.layout.length() ? cfg.layout[i] : '/';
    if (c >= '0' && c <= '9') { num = num * 10 + (c - '0'); continue; }
    if (num >= 1 && num <= SBM_MAX_TOWERS && row < 8) towerRowOf[num] = row;
    num = 0;
    if (c == '/') row++;
  }
}

// A tower is checked unless its rank has been switched off.
bool towerEnabled(uint8_t t) {
  int8_t r = towerRowOf[t];
  return r < 0 || !(cfg.rowOff & (1 << r));
}

// ======================================================================
//  AgOpenGPS (UDP)
// ======================================================================
// PGN 239 (0xEF) machine data: 0x80 0x81 0x7F 0xEF len uturn speed hydLift
//   tram geoStop x sc1to8 sc9to16 crc
// PGN 229 (0xE5) 64 sections: 0x80 0x81 0x7F 0xE5 len sc1to8 ...
void onAogPacket(AsyncUDPPacket &p) {
  const uint8_t *d = p.data();
  size_t n = p.length();
  if (n < 6 || d[0] != 0x80 || d[1] != 0x81) return;
  if (d[3] == 0xEF && n >= 13) {
    aogSpeed10 = d[6];
    aogSection = d[11] & 0x01;
    aogLastMs = millis();
  } else if (d[3] == 0xE5 && n >= 6) {
    aogSection = d[5] & 0x01;
    aogLastMs = millis();
  }
}

bool aogConnected() { return millis() - aogLastMs < 3000; }

// ======================================================================
//  CAN
// ======================================================================
void canBegin() {
  twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT(CAN_TX_PIN, CAN_RX_PIN, TWAI_MODE_NORMAL);
  g.rx_queue_len = 64;
  twai_timing_config_t t = TWAI_TIMING_CONFIG_250KBITS();
  twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();
  if (twai_driver_install(&g, &t, &f) == ESP_OK && twai_start() == ESP_OK) {
    Serial.println("CAN started (250 kbit/s)");
  } else {
    Serial.println("CAN start FAILED");
  }
}

void canPoll() {
  twai_message_t m;
  while (twai_receive(&m, 0) == ESP_OK) {
    if (m.extd || m.rtr || m.data_length_code < 8) continue;
    uint8_t tw, part;
    if (!sbm_parse_id(m.identifier, &tw, &part)) continue;
    Tower &T = towers[tw];
    if (part < 2) {
      for (uint8_t k = 0; k < 4; k++)
        T.rate[part * 4 + k] = m.data[k * 2] | (m.data[k * 2 + 1] << 8);
    } else {
      T.rate[8] = m.data[0] | (m.data[1] << 8);
      T.numRuns = (m.data[2] == 8 || m.data[2] == 9) ? m.data[2] : 9;
      T.flags = m.data[4];
      T.lastSeenMs = millis();
      T.seen = true;
    }
  }

  // Recover if the bus went off (e.g. cable unplugged with no other nodes).
  twai_status_info_t st;
  if (twai_get_status_info(&st) == ESP_OK) {
    if (st.state == TWAI_STATE_BUS_OFF) twai_initiate_recovery();
    else if (st.state == TWAI_STATE_STOPPED) twai_start();
  }
}

bool towerOnline(uint8_t t) {
  return towers[t].seen && millis() - towers[t].lastSeenMs < 3000;
}

// ======================================================================
//  Learn normal
// ======================================================================
void startLearning() {
  memset(learnSumRate, 0, sizeof(learnSumRate));
  memset(learnSumAvg, 0, sizeof(learnSumAvg));
  memset(learnSamples, 0, sizeof(learnSamples));
  learnLeft = LEARN_SECONDS;
  learning = true;
  learnNote = "";
}

// Each run's normal = its share of the tower average while flowing.
// A run that read under 30 % of average during learning is probably
// blocked or has a bad sensor, so it is NOT learned (keeps 100 %).
void finishLearning() {
  learning = false;
  String skipped = "";
  int towersLearned = 0;
  for (uint8_t t = 1; t <= cfg.towers; t++) {
    if (learnSamples[t] < LEARN_SECONDS / 2 || learnSumAvg[t] == 0) continue;
    towersLearned++;
    uint8_t n = towers[t].numRuns ? towers[t].numRuns : 9;
    for (uint8_t r = 0; r < n; r++) {
      uint32_t share = (learnSumRate[t][r] * 100 + learnSumAvg[t] / 2) / learnSumAvg[t];
      if (share < 30) {
        norm[t][r] = 100;
        if (!(cfg.ignore[t] & (1 << r))) skipped += " T" + String(t) + "R" + String(r + 1);
      } else {
        norm[t][r] = share > 250 ? 250 : share;
      }
      towers[t].lowSecs[r] = 0;
    }
  }
  learned = towersLearned > 0 ? 1 : learned;
  learnNote = towersLearned ? ("Learned " + String(towersLearned) + " tower(s).") : "Nothing learned: no flow seen.";
  if (skipped.length()) learnNote += " Not learned (too low, check):" + skipped;
  saveMachine();
}

void clearLearned() {
  for (int t = 0; t <= SBM_MAX_TOWERS; t++)
    for (int r = 0; r < SBM_MAX_RUNS; r++) norm[t][r] = 100;
  learned = 0;
  learning = false;
  learnNote = "Learned normal cleared.";
  saveMachine();
}

// ======================================================================
//  Blockage logic (runs once a second)
// ======================================================================
void evaluate() {
  uint32_t now = millis();
  bool mon = cfg.always || (aogConnected() && aogSection);
  if (mon && !monitoring) onSinceMs = now;
  monitoring = mon;
  active = monitoring && (now - onSinceMs >= (uint32_t)cfg.startDelay * 1000UL);

  bool anyBlocked = false;
  bool anyOffline = false;
  bool learnedThisSecond = false;

  for (uint8_t t = 1; t <= cfg.towers; t++) {
    Tower &T = towers[t];
    bool online = towerOnline(t);
    bool tuning = T.flags & SBM_FLAG_TUNE;
    bool enabled = towerEnabled(t);
    uint8_t n = T.numRuns ? T.numRuns : 9;
    if (!online && enabled) anyOffline = true;

    // Tower average over runs that are not ignored (raw, for display and
    // the "is it flowing" check) and over each run's rate scaled to its
    // learned normal (for judging runs).
    uint32_t sum = 0, nsum = 0, cnt = 0;
    uint32_t nrate[SBM_MAX_RUNS];
    for (uint8_t r = 0; r < n; r++) {
      uint8_t k = (learned && norm[t][r]) ? norm[t][r] : 100;
      nrate[r] = (uint32_t)T.rate[r] * 100 / k;
      if (cfg.ignore[t] & (1 << r)) continue;
      sum += T.rate[r];
      nsum += nrate[r];
      cnt++;
    }
    T.avg = cnt ? sum / cnt : 0;
    uint32_t navg = cnt ? nsum / cnt : 0;
    bool towerDead = T.avg < cfg.minAvg;   // whole tower not flowing (primary hose plugged?)

    // Learning: collect this second if the tower is really flowing.
    if (learning && active && online && enabled && !tuning && !towerDead) {
      for (uint8_t r = 0; r < n; r++) learnSumRate[t][r] += T.rate[r];
      learnSumAvg[t] += T.avg;
      learnSamples[t]++;
      learnedThisSecond = true;
    }

    for (uint8_t r = 0; r < SBM_MAX_RUNS; r++) {
      uint32_t pp = (r < n && navg) ? nrate[r] * 100 / navg : 0;
      T.pct[r] = pp > 999 ? 999 : pp;
      if (r >= n) { T.state[r] = RS_IDLE; T.lowSecs[r] = 0; continue; }
      if (cfg.ignore[t] & (1 << r)) { T.state[r] = RS_IGNORED; T.lowSecs[r] = 0; continue; }
      if (!active || !online || tuning || !enabled) { T.state[r] = RS_IDLE; T.lowSecs[r] = 0; continue; }

      uint32_t pct = T.pct[r];
      bool low = towerDead || pct < cfg.blockPct;
      if (low) { if (T.lowSecs[r] < 255) T.lowSecs[r]++; }
      else T.lowSecs[r] = 0;

      if (T.lowSecs[r] >= cfg.blockSecs) { T.state[r] = RS_BLOCKED; anyBlocked = true; }
      else if (pct < cfg.warnPct) T.state[r] = RS_LOW;
      else T.state[r] = RS_OK;
    }
  }

  alarmOn = active && (anyBlocked || anyOffline);

  if (learning && learnedThisSecond && learnLeft > 0 && --learnLeft == 0) finishLearning();
}

bool buzzerIsOn = false;

void buzzer(bool on) {
  if (on == buzzerIsOn) return;
  buzzerIsOn = on;
#if BUZZER_PASSIVE
  ledcWrite(BUZZER_PIN, on ? 128 : 0);    // 50% square wave at the tone, or silent
#else
  digitalWrite(BUZZER_PIN, on ? HIGH : LOW);
#endif
}

void driveBuzzer() {
  uint32_t now = millis();
  bool muted = (int32_t)(muteUntilMs - now) > 0;
  bool on = alarmOn && !muted && ((now / 300) % 2 == 0);   // beep-beep
  buzzer(on);
}

// ======================================================================
//  Web page + JSON
// ======================================================================
void handleRoot() { server.send(200, "text/html", PAGE_HTML); }

String buildJson() {
  uint32_t now = millis();
  String j;
  j.reserve(4000);
  j += "{\"aog\":"; j += aogConnected() ? 1 : 0;
  j += ",\"sec\":"; j += aogSection ? 1 : 0;
  j += ",\"mon\":"; j += monitoring ? 1 : 0;
  j += ",\"act\":"; j += active ? 1 : 0;
  int wait = 0;
  if (monitoring && !active) wait = cfg.startDelay - (now - onSinceMs) / 1000;
  j += ",\"wait\":"; j += wait;
  j += ",\"spd\":"; j += String(aogSpeed10 / 10.0, 1);
  j += ",\"alarm\":"; j += alarmOn ? 1 : 0;
  int muteLeft = (int32_t)(muteUntilMs - now) > 0 ? (muteUntilMs - now) / 1000 : 0;
  j += ",\"mute\":"; j += muteLeft;
  j += ",\"eth\":"; j += !ethStarted ? 0 : (!ethLink ? 1 : ((ethUp || ETH.localIP() == MY_IP) ? 3 : 2));
  j += ",\"t\":[";
  for (uint8_t t = 1; t <= cfg.towers; t++) {
    Tower &T = towers[t];
    uint8_t n = T.numRuns ? T.numRuns : 9;
    if (t > 1) j += ',';
    j += "{\"id\":"; j += t;
    j += ",\"on\":"; j += towerOnline(t) ? 1 : 0;
    j += ",\"tune\":"; j += (T.flags & SBM_FLAG_TUNE) ? 1 : 0;
    j += ",\"en\":"; j += towerEnabled(t) ? 1 : 0;
    j += ",\"avg\":"; j += T.avg;
    j += ",\"r\":[";
    for (uint8_t r = 0; r < n; r++) { if (r) j += ','; j += T.rate[r]; }
    j += "],\"p\":[";
    for (uint8_t r = 0; r < n; r++) { if (r) j += ','; j += T.pct[r]; }
    j += "],\"s\":[";
    for (uint8_t r = 0; r < n; r++) { if (r) j += ','; j += T.state[r]; }
    j += "]}";
  }
  j += "],\"cfg\":{\"towers\":"; j += cfg.towers;
  j += ",\"block\":"; j += cfg.blockPct;
  j += ",\"warn\":"; j += cfg.warnPct;
  j += ",\"secs\":"; j += cfg.blockSecs;
  j += ",\"delay\":"; j += cfg.startDelay;
  j += ",\"min\":"; j += cfg.minAvg;
  j += ",\"always\":"; j += cfg.always ? 1 : 0;
  j += ",\"layout\":\""; j += cfg.layout; j += '"';
  j += ",\"rowoff\":"; j += cfg.rowOff;
  j += ",\"imp\":"; j += cfg.imperial ? 1 : 0;
  j += ",\"wifi\":"; j += cfg.wifiOn ? 1 : 0;
  j += ",\"ssid\":\""; j += cfg.ssid; j += '"';
  j += ",\"mach\":"; j += curMachine;
  j += ",\"machs\":[";
  for (int i = 0; i < MAX_MACHINES; i++) { if (i) j += ','; j += '"'; j += machineNames[i]; j += '"'; }
  j += "],\"crop\":"; j += curCrop;
  j += ",\"crops\":[";
  for (int i = 0; i < MAX_CROPS; i++) { if (i) j += ','; j += '"'; j += cropNames[i]; j += '"'; }
  j += "],\"learned\":"; j += learned;
  j += ",\"learning\":"; j += learning ? 1 : 0;
  j += ",\"learnLeft\":"; j += learnLeft;
  j += ",\"learnNote\":\""; j += learnNote; j += '"';
  j += "}}";
  return j;
}

void handleData() { server.send(200, "application/json", buildJson()); }

// Take any new screen connection on port 81 and start an event stream to it.
void acceptScreens() {
  WiFiClient c = eventServer.accept();
  if (!c) return;
  // Read and ignore the browser's request headers (short wait).
  uint32_t t0 = millis();
  while (c.connected() && millis() - t0 < 100) {
    while (c.available()) c.read();
    delay(1);
  }
  c.setNoDelay(true);
  c.print("HTTP/1.1 200 OK\r\n"
          "Content-Type: text/event-stream\r\n"
          "Cache-Control: no-cache\r\n"
          "Connection: keep-alive\r\n"
          "Access-Control-Allow-Origin: *\r\n\r\n"
          "retry: 2000\n\n");
  // Use a free slot, or replace the oldest if all are busy.
  int slot = -1;
  for (int i = 0; i < MAX_SCREENS; i++) if (!screens[i].connected()) { slot = i; break; }
  if (slot < 0) { slot = nextScreenSlot; nextScreenSlot = (nextScreenSlot + 1) % MAX_SCREENS; }
  screens[slot].stop();
  screens[slot] = c;
}

// Send the current data to every connected screen.
void pushScreens() {
  bool any = false;
  for (int i = 0; i < MAX_SCREENS; i++) if (screens[i].connected()) any = true;
  if (!any) return;
  String msg = "data: " + buildJson() + "\n\n";
  for (int i = 0; i < MAX_SCREENS; i++) {
    if (!screens[i].connected()) continue;
    if (screens[i].print(msg) == 0) screens[i].stop();
  }
}

long argOr(const char *name, long dflt, long lo, long hi) {
  if (!server.hasArg(name)) return dflt;
  long v = server.arg(name).toInt();
  return v < lo ? lo : (v > hi ? hi : v);
}

void handleSet() {
  cfg.towers = argOr("towers", cfg.towers, 1, SBM_MAX_TOWERS);
  cfg.blockPct = argOr("block", cfg.blockPct, 1, 95);
  cfg.warnPct = argOr("warn", cfg.warnPct, 1, 99);
  cfg.blockSecs = argOr("secs", cfg.blockSecs, 1, 60);
  cfg.startDelay = argOr("delay", cfg.startDelay, 0, 60);
  cfg.minAvg = argOr("min", cfg.minAvg, 0, 10000);
  cfg.always = argOr("always", cfg.always, 0, 1);
  cfg.imperial = argOr("imp", cfg.imperial, 0, 1);
  if (server.hasArg("layout")) {
    // keep only digits, commas and slashes (it goes back out in JSON)
    String in = server.arg("layout"), out;
    for (size_t i = 0; i < in.length() && out.length() < 60; i++) {
      char c = in[i];
      if ((c >= '0' && c <= '9') || c == ',' || c == '/') out += c;
    }
    if (out.length()) cfg.layout = out;
  }
  if (server.hasArg("mname")) {
    String v = cleanText(server.arg("mname"), 15);
    if (v.length()) copyStr(machineNames[curMachine], 16, v);
  }
  if (server.hasArg("cname")) {
    String v = cleanText(server.arg("cname"), 15);
    if (v.length()) copyStr(cropNames[curCrop], 16, v);
  }
  bool wifiWas = cfg.wifiOn;
  String ssidWas = cfg.ssid, passWas = cfg.wifiPass;
  cfg.wifiOn = argOr("wifi", cfg.wifiOn, 0, 1);
  if (server.hasArg("ssid")) {
    String v = cleanText(server.arg("ssid"), 31);
    if (v.length()) cfg.ssid = v;
  }
  if (server.hasArg("pass")) {
    String v = cleanText(server.arg("pass"), 63);
    if (v.length() >= 8) cfg.wifiPass = v;   // shorter = keep the old one
  }
  saveSettings();
  parseLayout();
  if (cfg.wifiOn != wifiWas || cfg.ssid != ssidWas || cfg.wifiPass != passWas)
    wifiRestartAtMs = millis() + 1000;   // after this reply has gone out
  server.send(200, "text/plain", "ok");
}

void handleIgnore() {
  long t = argOr("t", 0, 0, SBM_MAX_TOWERS);
  long r = argOr("r", 0, 0, SBM_MAX_RUNS);
  if (t >= 1 && r >= 1) {
    cfg.ignore[t] ^= (1 << (r - 1));
    towers[t].lowSecs[r - 1] = 0;
    saveSettings();
  }
  server.send(200, "text/plain", "ok");
}

// /rank?r=0 toggles the front rank (layout row 0), r=1 the back rank, etc.
void handleRank() {
  long r = argOr("r", -1, -1, 7);
  if (r >= 0) {
    cfg.rowOff ^= (1 << r);
    saveSettings();
  }
  server.send(200, "text/plain", "ok");
}

// /machine?i=N switches machine profile (towers, layout, ranks, ignores, learned normal).
void handleMachine() {
  long i = argOr("i", -1, -1, MAX_MACHINES - 1);
  if (i >= 0 && i != curMachine) {
    saveMachine();
    learning = false;
    learnNote = "";
    loadMachine(i);
    parseLayout();
    for (int t = 0; t <= SBM_MAX_TOWERS; t++) memset(towers[t].lowSecs, 0, sizeof(towers[t].lowSecs));
    saveSettings();
  }
  server.send(200, "text/plain", "ok");
}

// /crop?i=N switches crop preset (alarm thresholds and timing).
void handleCrop() {
  long i = argOr("i", -1, -1, MAX_CROPS - 1);
  if (i >= 0 && i != curCrop) {
    saveCrop();
    loadCrop(i);
    saveSettings();
  }
  server.send(200, "text/plain", "ok");
}

// /learn?start=1 | cancel=1 | clear=1
void handleLearn() {
  if (server.hasArg("start")) startLearning();
  else if (server.hasArg("cancel")) { learning = false; learnNote = "Learning cancelled."; }
  else if (server.hasArg("clear")) clearLearned();
  server.send(200, "text/plain", "ok");
}

void handleMute() {
  long secs = argOr("s", 120, 0, 3600);
  muteUntilMs = millis() + secs * 1000UL;
  server.send(200, "text/plain", "ok");
}

// ======================================================================
void onNetEvent(arduino_event_id_t event) {
  switch (event) {
    case ARDUINO_EVENT_ETH_START:
      ethStarted = true;
      Serial.println("ETH: started (Ethernet chip found)");
      break;
    case ARDUINO_EVENT_ETH_CONNECTED:
      ethLink = true;
      Serial.printf("ETH: cable link UP, %d Mbps %s duplex\n", ETH.linkSpeed(),
                    ETH.fullDuplex() ? "full" : "half");
      break;
    case ARDUINO_EVENT_ETH_GOT_IP:
      ethUp = true;
      Serial.print("ETH: address ");
      Serial.println(ETH.localIP());
      break;
    case ARDUINO_EVENT_ETH_DISCONNECTED:
      ethLink = false; ethUp = false;
      Serial.println("ETH: cable link DOWN");
      break;
    case ARDUINO_EVENT_ETH_STOP:
      ethStarted = false; ethLink = false; ethUp = false;
      Serial.println("ETH: stopped");
      break;
    default:
      break;
  }
}

void setup() {
  Serial.begin(115200);
#if BUZZER_PASSIVE
  ledcAttach(BUZZER_PIN, BUZZER_TONE_HZ, 8);   // 8-bit duty, 2400 Hz
  ledcWrite(BUZZER_PIN, 0);
#else
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
#endif
  loadSettings();
  parseLayout();

  Network.onEvent(onNetEvent);
  // Olimex ESP32-POE: LAN8720, PHY addr 0, MDC 23, MDIO 18, power 12.
  // Ethernet clock is GPIO0 on WROVER boards (GPIO16/17 are used by PSRAM),
  // GPIO17 on the older WROOM boards.
#if OLIMEX_WROVER
  ETH.begin(ETH_PHY_LAN8720, 0, 23, 18, 12, ETH_CLOCK_GPIO0_OUT);
#else
  ETH.begin(ETH_PHY_LAN8720, 0, 23, 18, 12, ETH_CLOCK_GPIO17_OUT);
#endif
  if (!ethStarted) delay(200);   // let the start event arrive
  bool cfgOk = ETH.config(MY_IP, GATEWAY, SUBNET);
  Serial.printf("ETH: begin %s, static IP %s %s\n", ethStarted ? "OK" : "FAILED (no Ethernet chip found)",
                MY_IP.toString().c_str(), cfgOk ? "set" : "NOT set");

  if (udp.listen(AOG_MODULE_PORT)) {
    udp.onPacket([](AsyncUDPPacket &packet) { onAogPacket(packet); });
  }

  canBegin();
  startWifi();

  server.on("/", handleRoot);
  server.on("/data", handleData);
  server.on("/set", handleSet);
  server.on("/ignore", handleIgnore);
  server.on("/mute", handleMute);
  server.on("/rank", handleRank);
  server.on("/machine", handleMachine);
  server.on("/crop", handleCrop);
  server.on("/learn", handleLearn);
  server.begin();
  eventServer.begin();
  eventServer.setNoDelay(true);

  // short beep so you know it booted
  buzzer(true); delay(150); buzzer(false);
  Serial.print("Seed blockage monitor cab unit at http://");
  Serial.println(MY_IP);
}

void loop() {
  canPoll();
  server.handleClient();
  acceptScreens();

  uint32_t now = millis();
  if (now - lastEvalMs >= 1000) {
    lastEvalMs = now;
    evaluate();
    pushScreens();
  }
  driveBuzzer();

  if (wifiRestartAtMs && (int32_t)(millis() - wifiRestartAtMs) >= 0) {
    wifiRestartAtMs = 0;
    startWifi();
  }
}
