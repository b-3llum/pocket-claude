// Pocket Claude: a Claude chat client for the M5Stack Cardputer / Cardputer ADV.
#include <ArduinoJson.h>
#include <M5Cardputer.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <NimBLEDevice.h>
#include <algorithm>
#include <soc/rtc_cntl_reg.h>
#include <soc/usb_serial_jtag_struct.h>
#include <vector>
#include "core.h"
#include "roots.h"

SET_LOOP_TASK_STACK_SIZE(16 * 1024);  // the TLS handshake runs on the loop task

static const char *kHost = "api.anthropic.com";
static const char *kSystem =
    "You are Claude, chatting on a pocket computer with a 240x135 pixel screen that shows about 30 characters "
    "by 6 lines. Answer in short plain text: no Markdown, tables or emoji. Start with the answer, and go into "
    "detail only when asked.";
static const size_t kMaxInput = 1000, kMaxReply = 12000, kMaxHistory = 24000, kMaxView = 24000;
static const int kMaxNets = 4;

struct Model { const char *name, *id; bool fallback; };
static const Model kModels[] = {
    {"opus", "claude-opus-5-6", true},
    {"sonnet", "claude-sonnet-5-6", true},
    {"haiku", "claude-haiku-5-5", false},  // has no server-side fallback
};

struct Msg { bool user; std::string text; };        // as sent to the API
struct Item { uint16_t color; std::string text; };  // as shown
struct Net { String ssid, pass; };

static M5Canvas canvas(&M5Cardputer.Display);
static Preferences prefs;
static std::vector<Msg> history;
static std::vector<Item> view;
static std::vector<Net> nets;
static String apiKey;
static int model = 0;
static bool smallText = false;
static std::string input, status;
static int scroll = 0;  // screen lines up from the newest
static bool dirty = true;
static uint32_t tokensIn = 0, tokensOut = 0;

enum Mode { CHAT, PICK_NET, NET_PASS };
static Mode mode = CHAT;
static std::vector<String> found;
static String pickedSsid;

static const uint16_t kUser = 0xFD20, kClaude = TFT_WHITE, kInfo = 0x8410, kError = 0xFB2C;

// ---------------------------------------------------------------- screen

static void say(uint16_t color, const std::string &text) {
  view.push_back({color, toAscii(text)});
  size_t total = 0;
  for (auto &i : view) total += i.text.size();
  while (total > kMaxView && view.size() > 1) {
    total -= view.front().text.size();
    view.erase(view.begin());
  }
  scroll = 0;
  dirty = true;
}

static void draw() {
  dirty = false;
  const int cw = smallText ? 6 : 8, ch = smallText ? 9 : 16;
  const int top = 11, bottom = 135 - 19, rows = (bottom - top) / ch, cols = 238 / cw;
  canvas.fillSprite(TFT_BLACK);

  canvas.setFont(&fonts::Font0);
  canvas.setTextColor(TFT_BLACK);
  canvas.fillRect(0, 0, 240, 10, kUser);
  canvas.setCursor(2, 1);
  canvas.printf("Claude %s", kModels[model].name);
  std::string right = status.empty() ? (WiFi.status() == WL_CONNECTED ? "wifi" : "offline") : status;
  int bat = M5Cardputer.Power.getBatteryLevel();
  if (status.empty() && bat >= 0) right += " " + std::to_string(bat) + "%";
  canvas.setCursor(238 - 6 * (int)right.size(), 1);
  canvas.print(right.c_str());

  canvas.setFont(smallText ? (const lgfx::IFont *)&fonts::Font0 : &fonts::AsciiFont8x16);
  int total = 0;
  for (auto &i : view) wrapText(i.text, cols, [&](size_t, size_t) { total++; });
  scroll = std::max(0, std::min(scroll, total - rows));
  int first = std::max(0, total - rows - scroll), n = 0;
  for (auto &i : view) {
    canvas.setTextColor(i.color);
    wrapText(i.text, cols, [&](size_t a, size_t len) {
      if (n >= first && n < first + rows) {
        canvas.setCursor(1, top + (n - first) * ch);
        canvas.print(i.text.substr(a, len).c_str());
      }
      n++;
    });
  }
  if (scroll) canvas.fillTriangle(232, bottom - 6, 238, bottom - 6, 235, bottom - 1, kUser);

  canvas.setFont(&fonts::AsciiFont8x16);
  canvas.drawFastHLine(0, bottom, 240, kInfo);
  canvas.setTextColor(TFT_WHITE);
  canvas.setCursor(1, bottom + 2);
  std::string shown = mode == NET_PASS ? "pass:" + input : ">" + input;
  if (shown.size() > 28) shown = "<" + shown.substr(shown.size() - 27);
  canvas.print((shown + "_").c_str());
  canvas.pushSprite(0, 0);
}

static void setStatus(const char *s) {
  status = s;
  draw();
}

// ---------------------------------------------------------------- keyboard

struct Keys { std::vector<char> chars; bool enter = false, del = false, up = false, down = false, esc = false; };

static Keys readKeys() {
  static std::vector<char> prev;
  static bool prevEnter = false, prevDel = false;
  static uint32_t repeatAt = 0;
  Keys k;
  M5Cardputer.update();
  auto &s = M5Cardputer.Keyboard.keysState();
  const uint32_t now = millis();
  for (char c : s.word) {
    bool fresh = std::find(prev.begin(), prev.end(), c) == prev.end();
    if (s.fn) {
      bool again = (int32_t)(now - repeatAt) >= 0;
      if ((c == ';' || c == '.') && (fresh || again)) {  // the arrow keys, repeating
        (c == ';' ? k.up : k.down) = true;
        repeatAt = now + (fresh ? 350 : 60);
      }
      if (c == '`' && fresh) k.esc = true;
    } else if (fresh) {
      k.chars.push_back(c);
    }
  }
  if (s.del && (!prevDel || (int32_t)(now - repeatAt) >= 0)) {
    k.del = true;
    repeatAt = now + (prevDel ? 60 : 400);
  }
  k.enter = s.enter && !prevEnter;
  prev = s.word;
  prevEnter = s.enter;
  prevDel = s.del;
  return k;
}

static void scrollKeys(const Keys &k) {
  if (k.up) scroll += 2, dirty = true;
  if (k.down && scroll) scroll = std::max(0, scroll - 2), dirty = true;
}

// ---------------------------------------------------------------- settings

static bool saveNets() {
  bool ok = true;
  for (int i = 0; i < kMaxNets; i++) {
    String s = "s" + String(i), p = "p" + String(i);
    if (i < (int)nets.size()) {
      ok &= prefs.putString(s.c_str(), nets[i].ssid) == nets[i].ssid.length();
      ok &= prefs.putString(p.c_str(), nets[i].pass) == nets[i].pass.length();
    } else {
      if (prefs.isKey(s.c_str())) prefs.remove(s.c_str());
      if (prefs.isKey(p.c_str())) prefs.remove(p.c_str());
    }
  }
  return ok;
}

static bool addNet(const String &ssid, const String &pass) {
  for (size_t i = 0; i < nets.size(); i++)
    if (nets[i].ssid == ssid) { nets.erase(nets.begin() + i); break; }
  nets.insert(nets.begin(), {ssid, pass});
  if (nets.size() > kMaxNets) nets.pop_back();
  return saveNets();
}

static bool validKey(const char *k) {
  size_t n = strlen(k);
  if (n < 20 || n > 300 || strncmp(k, "sk-ant-", 7)) return false;
  for (; *k; k++)
    if (!isalnum((uint8_t)*k) && *k != '-' && *k != '_') return false;  // it goes into an HTTP header
  return true;
}

static void loadSettings() {
  if (!prefs.begin("pocketclaude", false)) say(kError, "Cannot open the settings store: nothing will be saved.");
  if (prefs.isKey("key")) apiKey = prefs.getString("key");
  model = prefs.getUChar("model", 0);
  if (model >= (int)(sizeof kModels / sizeof *kModels)) model = 0;
  smallText = prefs.getBool("small", false);
  for (int i = 0; i < kMaxNets; i++) {
    String s = "s" + String(i), p = "p" + String(i);
    if (prefs.isKey(s.c_str())) nets.push_back({prefs.getString(s.c_str()), prefs.getString(p.c_str(), "")});
  }
}

// ---------------------------------------------------------------- Wi-Fi

static bool tryNet(const Net &n) {
  setStatus("joining");
  WiFi.disconnect();
  WiFi.begin(n.ssid.c_str(), n.pass.length() ? n.pass.c_str() : nullptr);
  for (uint32_t t = millis(); millis() - t < 12000;) {
    if (WiFi.status() == WL_CONNECTED) { status.clear(); dirty = true; return true; }
    if (readKeys().esc) break;
    delay(20);
  }
  status.clear();
  dirty = true;
  return false;
}

static bool ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (nets.empty()) { say(kError, "No Wi-Fi saved. Type /wifi"); return false; }
  setStatus("scanning");
  int n = WiFi.scanNetworks();  // strongest first
  std::vector<Net> order;
  for (int i = 0; i < n; i++)
    for (auto &k : nets)
      if (k.ssid == WiFi.SSID(i) &&
          std::none_of(order.begin(), order.end(), [&](const Net &o) { return o.ssid == k.ssid; }))
        order.push_back(k);
  WiFi.scanDelete();
  if (order.empty()) order = nets;  // maybe hidden
  for (auto &k : order)
    if (tryNet(k)) return true;
  say(kError, "Could not join a saved Wi-Fi. Type /wifi to pick another.");
  return false;
}

static void startWifiPick() {
  setStatus("scanning");
  WiFi.disconnect();
  int n = WiFi.scanNetworks();
  status.clear();
  found.clear();
  for (int i = 0; i < n && found.size() < 9; i++) {
    String s = WiFi.SSID(i);
    if (s.length() && std::find(found.begin(), found.end(), s) == found.end()) found.push_back(s);
  }
  WiFi.scanDelete();
  if (found.empty()) { say(kError, "No 2.4 GHz Wi-Fi found."); return; }
  std::string t = "Pick a number (empty: cancel)";
  for (size_t i = 0; i < found.size(); i++) t += "\n" + std::to_string(i + 1) + " " + found[i].c_str();
  say(kInfo, t);
  mode = PICK_NET;
}

// ---------------------------------------------------------------- the API

static std::string buildRequest() {
  JsonDocument d;
  d["model"] = kModels[model].id;
  d["max_tokens"] = 8000;  // thinking counts too; the prompt keeps the answers short
  d["stream"] = true;
  d["system"] = kSystem;
  d["output_config"]["effort"] = "low";
  if (kModels[model].fallback) d["fallbacks"] = "default";
  JsonArray m = d["messages"].to<JsonArray>();
  for (auto &h : history) {
    JsonObject o = m.add<JsonObject>();
    o["role"] = h.user ? "user" : "assistant";
    o["content"] = h.text.c_str();
  }
  std::string body;
  if (d.overflowed()) return body;
  serializeJson(d, body);
  return body;
}

static bool sendAll(WiFiClientSecure &c, const std::string &s) {
  uint32_t t = millis();
  for (size_t i = 0; i < s.size();) {
    size_t n = c.write((const uint8_t *)s.data() + i, std::min<size_t>(1024, s.size() - i));
    if (n) { i += n; t = millis(); }
    else if (!c.connected() || millis() - t > 15000) return false;
    else delay(10);
  }
  return true;
}

// Sends the history. On success the reply is added to it; otherwise returns what went wrong.
static std::string ask() {
  std::string body = buildRequest();
  if (body.empty()) return "Out of memory. Type /new";
  std::string head = "POST /v1/messages HTTP/1.1\r\nHost: " + std::string(kHost) +
                     "\r\nContent-Type: application/json\r\nanthropic-version: 2026-10-21\r\n"
                     "User-Agent: pocket-claude/1\r\nConnection: close\r\nx-api-key: " + apiKey.c_str();
  if (kModels[model].fallback) head += "\r\nanthropic-beta: server-side-fallback-2026-07-01";
  head += "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n";

  setStatus("connecting");
  WiFiClientSecure c;
  c.setCACert(kRoots);
  c.setHandshakeTimeout(20);
  if (!c.connect(kHost, 443, 15000)) {
    char e[80] = "";
    c.lastError(e, sizeof e);
    return std::string("Could not connect. ") + e;
  }
  if (!sendAll(c, head) || !sendAll(c, body)) return "The connection broke while sending.";
  body.clear();
  body.shrink_to_fit();

  std::string reply;
  bool full = false, stopped = false;
  ResponseParser p;
  p.onText = [&](const char *t) {
    if (full) return;
    if (reply.empty()) view.push_back({kClaude, ""});
    reply += t;
    view.back().text += toAscii(t);
    full = reply.size() >= kMaxReply;
    dirty = true;
  };
  setStatus("thinking");
  uint8_t buf[512];
  uint32_t last = millis(), drawn = 0;
  while (!p.done && !p.bad && !full && !stopped) {
    int n = c.available() > 0 ? c.read(buf, sizeof buf) : 0;
    if (n > 0) {
      p.feed(buf, n);
      last = millis();
    } else if (!c.connected()) {
      p.finish();
      if (!p.done) p.bad = true;
    } else if (millis() - last > 90000) {  // the API sends pings, so silence means a dead link
      p.bad = true;
    } else {
      delay(5);
    }
    Keys k = readKeys();
    scrollKeys(k);
    stopped = k.esc;
    if (dirty && millis() - drawn > 100) {
      status = reply.empty() ? "thinking" : "fn+` stops";
      draw();
      drawn = millis();
    }
  }
  c.stop();
  tokensIn += p.inputTokens;
  tokensOut += p.outputTokens;

  if (p.stopReason == "refusal")
    return "Claude declined this one" + (p.refusalCategory.empty() ? "" : " (" + p.refusalCategory + ")") +
           ". Try rephrasing it.";
  if (p.status == 401) return "The API key was not accepted. Set it again with tools/setup.py";
  if (p.status == 429)
    return "Rate limited" + (p.retryAfter ? ": wait " + std::to_string(p.retryAfter) + " s." : ". Wait a bit.") +
           " " + p.error;
  if (!p.error.empty()) return p.error;
  if (reply.empty()) return stopped ? "Stopped." : p.bad ? "The connection dropped." : "Empty reply. Try again.";
  history.push_back({false, reply});
  if (stopped) say(kInfo, "[stopped]");
  else if (p.bad) say(kInfo, "[the connection dropped here]");
  else if (full || p.stopReason == "max_tokens") say(kInfo, "[cut: too long]");
  return "";
}

static void sendMessage(const std::string &text) {
  if (apiKey.isEmpty()) { say(kError, "No API key yet. Run tools/setup.py on your computer, over USB."); input = text; return; }
  if (!ensureWifi()) { input = text; return; }
  history.push_back({true, text});
  size_t total = 0;
  for (auto &h : history) total += h.text.size();
  while (total > kMaxHistory && history.size() > 2) {  // forget the oldest question and its answer
    total -= history[0].text.size() + history[1].text.size();
    history.erase(history.begin(), history.begin() + 2);
  }
  say(kUser, "> " + text);
  std::string err = ask();
  status.clear();
  if (!err.empty()) {
    history.pop_back();  // not answered: back to the input line, to edit or resend
    say(kError, err);
    input = text;
  }
  dirty = true;
}

// ---------------------------------------------------------------- wireless scans (passive)

static std::string lastScan;  // kept so /askscan can send the latest to Claude

// Lists the Wi-Fi access points the board hears. Receive only: it transmits nothing.
static std::string wifiScan() {
  setStatus("wifi scan");
  int n = WiFi.scanNetworks(false, true);  // not async; include hidden SSIDs
  std::vector<int> idx;
  for (int i = 0; i < n; i++) idx.push_back(i);
  std::sort(idx.begin(), idx.end(), [](int a, int b) { return WiFi.RSSI(a) > WiFi.RSSI(b); });
  std::string out = "Wi-Fi: " + std::to_string(n < 0 ? 0 : n) + " seen";
  for (size_t k = 0; k < idx.size() && k < 15; k++) {
    int i = idx[k];
    String ssid = WiFi.SSID(i);
    out += "\n" + std::to_string(WiFi.RSSI(i)) + "dB ch" + std::to_string(WiFi.channel(i)) + " " +
           (WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "open " : "") +
           (ssid.length() ? std::string(ssid.c_str()) : "(hidden)");
  }
  WiFi.scanDelete();
  status.clear();
  dirty = true;
  return out;
}

// Lists the Bluetooth Low Energy devices advertising nearby. Active scan asks for names; it sends only
// standard scan requests, nothing targeted. The BLE stack is started for the scan and freed again after.
static std::string bleScan() {
  setStatus("ble scan");
  draw();
  NimBLEDevice::init("");
  NimBLEScan *ps = NimBLEDevice::getScan();
  ps->setActiveScan(true);
  ps->setInterval(45);
  ps->setWindow(45);
  NimBLEScanResults res = ps->getResults(5000, false);
  int n = res.getCount();
  std::string out = "BLE: " + std::to_string(n) + " devices";
  for (int i = 0; i < n && i < 15; i++) {
    const NimBLEAdvertisedDevice *d = res.getDevice(i);
    std::string name = d->getName();
    out += "\n" + std::to_string(d->getRSSI()) + "dB " + (name.empty() ? "(no name)" : name);
  }
  ps->clearResults();
  NimBLEDevice::deinit(true);
  status.clear();
  dirty = true;
  return out;
}

// ---------------------------------------------------------------- commands

static void command(const std::string &c) {
  if (c == "/new") {
    history.clear();
    view.clear();
    say(kInfo, "New chat.");
  } else if (c == "/wifi") {
    startWifiPick();
  } else if (c.compare(0, 6, "/model") == 0) {
    int pick = -1;
    for (size_t i = 0; i < sizeof kModels / sizeof *kModels; i++)
      if (c == std::string("/model ") + kModels[i].name) pick = i;
    if (pick < 0) { say(kInfo, "/model opus, sonnet or haiku"); return; }
    model = pick;
    prefs.putUChar("model", model);
    say(kInfo, std::string("Now using ") + kModels[model].id);
  } else if (c == "/wifiscan") {
    lastScan = wifiScan();
    say(kInfo, lastScan);
  } else if (c == "/ble") {
    lastScan = bleScan();
    say(kInfo, lastScan);
  } else if (c.compare(0, 9, "/askscan ") == 0) {
    if (lastScan.empty()) { say(kInfo, "Run /wifiscan or /ble first."); return; }
    sendMessage(lastScan + "\n\nQuestion: " + c.substr(9));
  } else if (c == "/font") {
    smallText = !smallText;
    prefs.putBool("small", smallText);
    dirty = true;
  } else if (c == "/info") {
    say(kInfo, std::string(kModels[model].id) + "\nWi-Fi: " +
                   (WiFi.status() == WL_CONNECTED ? WiFi.SSID().c_str() : "not connected") +
                   "\nAPI key: " + (apiKey.isEmpty() ? "missing" : "set") + "\nTokens since start: " +
                   std::to_string(tokensIn) + " in, " + std::to_string(tokensOut) + " out\nFree RAM: " +
                   std::to_string(ESP.getFreeHeap() / 1024) + " kB");
  } else if (c == "/forget") {
    prefs.clear();
    apiKey = "";
    nets.clear();
    WiFi.disconnect();
    say(kInfo, "API key and Wi-Fi erased from this device.");
  } else {
    say(kInfo, "/new  start a new chat\n/model opus|sonnet|haiku\n/wifi  pick a network\n/font  text size\n"
               "/info  status and tokens\n/wifiscan  list Wi-Fi nearby\n/ble  list Bluetooth nearby\n"
               "/askscan <q>  ask Claude about the last scan\n/forget  erase key and Wi-Fi\n"
               "fn+; fn+. scroll, fn+` stop");
  }
}

static void enter() {
  std::string text = input;
  input.clear();
  dirty = true;
  if (mode == PICK_NET) {
    mode = CHAT;
    int i = atoi(text.c_str());
    if (i < 1 || i > (int)found.size()) { say(kInfo, "Cancelled."); return; }
    pickedSsid = found[i - 1];
    say(kInfo, std::string("Password for ") + pickedSsid.c_str() + " (empty if open)");
    mode = NET_PASS;
  } else if (mode == NET_PASS) {
    mode = CHAT;
    Net n{pickedSsid, text.c_str()};
    if (!tryNet(n)) say(kError, "Could not join. Check the password, then /wifi again.");
    else if (!addNet(n.ssid, n.pass)) say(kError, "Connected, but could not save it.");
    else say(kInfo, "Connected and saved.");
  } else {
    size_t a = text.find_first_not_of(' ');
    if (a == std::string::npos) return;
    text = text.substr(a, text.find_last_not_of(' ') - a + 1);
    if (text[0] == '/') command(text);
    else sendMessage(text);
  }
}

// ---------------------------------------------------------------- setup over USB (tools/setup.py)

// One JSON object per line. It can set the key and passwords, never read them back.
static void usbLine(const std::string &line) {
  JsonDocument d, r;
  if (deserializeJson(d, line)) return;
  std::string cmd = d["cmd"] | "";
  bool ok = true;
  if (cmd == "key") {
    const char *k = d["key"] | "";
    ok = validKey(k) && prefs.putString("key", k) == strlen(k);
    if (ok) { apiKey = k; say(kInfo, "API key saved."); }
  } else if (cmd == "wifi") {
    const char *s = d["ssid"] | "", *p = d["pass"] | "";
    ok = *s && strlen(s) <= 32 && strlen(p) <= 64 && addNet(s, p);
    if (ok) say(kInfo, std::string("Wi-Fi saved: ") + s);
  } else if (cmd == "join") {
    ok = ensureWifi();
  } else if (cmd == "wifiscan") {
    lastScan = wifiScan();
    say(kInfo, lastScan);
    r["out"] = lastScan;
    ok = true;
  } else if (cmd == "blescan") {
    lastScan = bleScan();
    say(kInfo, lastScan);
    r["out"] = lastScan;
    ok = true;
  } else if (cmd != "status") {
    ok = false;
  }
  r["app"] = "pocket-claude";
  r["ok"] = ok;
  r["key"] = !apiKey.isEmpty();
  r["nets"] = nets.size();
  r["online"] = WiFi.status() == WL_CONNECTED;
  r["model"] = kModels[model].id;
  r["heap"] = ESP.getFreeHeap();
  serializeJson(r, Serial);
  Serial.println();
}

static void pollUsb() {
  static std::string line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n') { std::string l; l.swap(line); usbLine(l); }
    else if (line.size() < 600) line += c;
  }
}

// ---------------------------------------------------------------- start

// M5Launcher's "SD over USB" gives the USB pins to the chip's other USB controller, and a restart keeps that choice.
// Give them back to the serial port, and unplug for a moment so the computer looks again.
static void reclaimUsb() {
  const uint32_t mask = RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL | RTC_CNTL_USB_PAD_ENABLE;
  if (!(REG_READ(RTC_CNTL_USB_CONF_REG) & mask)) return;
  USB_SERIAL_JTAG.conf0.usb_pad_enable = 0;
  CLEAR_PERI_REG_MASK(RTC_CNTL_USB_CONF_REG, mask);
  delay(50);  // Serial.begin() turns the pads on again
}

void setup() {
  reclaimUsb();
  Serial.setRxBufferSize(1024);
  Serial.begin(115200);
  Serial.setTxTimeoutMs(50);  // do not hang when no computer listens
  auto cfg = M5.config();
  M5Cardputer.begin(cfg, true);
  // Landscape is rotation 0 in M5GFX 0.3.2 and 1 in older ones (and in M5's examples)
  auto &lcd = M5Cardputer.Display;
  lcd.setRotation(0);
  if (lcd.width() < lcd.height()) lcd.setRotation(1);
  canvas.setColorDepth(8);
  if (!canvas.createSprite(240, 135)) M5Cardputer.Display.print("Out of memory");
  canvas.setTextWrap(false);
  WiFi.persistent(false);  // its own copy of the password is not needed
  WiFi.mode(WIFI_STA);
  loadSettings();
  say(kInfo, "Pocket Claude 1.2. /help lists the commands.");
  if (apiKey.isEmpty()) say(kInfo, "To set the API key, plug into your computer and run tools/setup.py");
  if (nets.empty()) say(kInfo, "Type /wifi to pick a network.");
  draw();
  if (!nets.empty()) ensureWifi();
}

void loop() {
  static uint32_t refreshed = 0;
  pollUsb();
  Keys k = readKeys();
  scrollKeys(k);
  for (char c : k.chars)
    if (c >= 32 && c < 127 && input.size() < kMaxInput) { input += c; dirty = true; }
  if (k.del && !input.empty()) { input.pop_back(); dirty = true; }
  if (k.esc) { input.clear(); mode = CHAT; dirty = true; }
  if (k.enter) enter();
  if (dirty || millis() - refreshed > 10000) { draw(); refreshed = millis(); }
  delay(8);
}
