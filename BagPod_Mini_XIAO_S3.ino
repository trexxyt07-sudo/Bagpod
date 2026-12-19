// BagPod Mini - Seeed Studio XIAO ESP32-S3 + 1.8" ST7735S TFT (128x160)
// Compact, local-train-proof bag gadget! Talks to Gadgetbridge as "Bangle.js BagPod" (2 BLE clients).
//
// Features:
//  - HOME: Multi-wallpaper gallery (128x160 JPGs via web uploader) + glass clock pill + playing track pill
//  - MUSIC: Album poster (over BLE chunked base64 OR optional Wi-Fi iTunes!) + spinning vinyl + EQ bars + accent color
//  - SIGN (Billboard Mode): Bold status sign ("HEADPHONES ON", "BUSY", "VIBE CHECK", "DND", or custom via serial)
//  - NOTIF: Strictly hidden (app name + unread count + lock icon only; body NEVER stored or shown)
//  - STEPS: Mirrors phone steps via BLE GB({"t":"steps","n":4320})
//  - CLOCK: Clean vertical clock + date
//  - QR: Instagram / custom link QR
//  - Weather removed. No RGB LED.
//
// Wiring (XIAO ESP32-S3 -> 1.8" ST7735S SPI TFT):
//  VCC -> 3V3   | GND -> GND
//  SCL -> D8  (GPIO 7)
//  SDA -> D10 (GPIO 9)
//  CS  -> D1  (GPIO 2)
//  DC  -> D2  (GPIO 3)
//  RST -> D3  (GPIO 4)
//  BLK -> D4  (GPIO 5)
//  Optional button: D0 (GPIO 1) -> GND  (also uses built-in BOOT button GPIO 0)
//  Short press: next page | Long press (0.7s): next sign (on SIGN) / next wallpaper (on HOME) / play-pause (on MUSIC)

#include <Wire.h>
#include <SPIFFS.h>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include <NimBLEDevice.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <vector>
#include <math.h>
#include <sys/time.h>

#define BTN_EXT 1   // D0 on XIAO ESP32-S3 (to GND, INPUT_PULLUP)
#define BTN_BOOT 0  // Built-in BOOT button

Preferences prefs;
int sleepSec, wpAutoSec;
String qrText, wifiSsid, wifiPass, customSign;

class LGFX_Mini : public lgfx::LGFX_Device {
  lgfx::Bus_SPI bus;
  lgfx::Light_PWM light;
  lgfx::Panel_ST7735S panel;
public:
  void setup() {
    auto b = bus.config();
    b.spi_host = SPI2_HOST;
    b.spi_mode = 0;
    b.freq_write = 27000000;
    b.pin_sclk = 7;   // D8
    b.pin_mosi = 9;   // D10
    b.pin_miso = -1;
    b.pin_dc   = 3;   // D2
    bus.config(b);
    panel.setBus(&bus);

    auto c = panel.config();
    c.pin_cs = 2;       // D1
    c.pin_rst = 4;      // D3
    c.pin_busy = -1;
    c.panel_width = 128;
    c.panel_height = 160;
    c.offset_x = 0;
    c.offset_y = 0;
    c.invert = false;
    c.rgb_order = false;
    c.bus_shared = false;
    panel.config(c);

    auto l = light.config();
    l.pin_bl = 5;       // D4
    l.pwm_channel = 7;
    light.config(l);
    panel.setLight(&light);

    setPanel(&panel);
  }
} lcd;

// ---------- state ----------
enum { HOME, MUSIC, SIGN, CLOCKPG, NOTIF, STEPS, QR, PAGES };
int page = HOME;
int lastDrawPage = -1;
bool pageDirty = true;

String track, artist, nApp, bleLyric;
int notifCount = 0;
bool playing = false, hasTime = false, hasBleSteps = false;
int connCount = 0;
int dur = 0, pos = 0, steps = 0, lastDay = -1;
uint32_t posAt = 0, lastAct = 0;
float tz = 5.5;
bool awake = true;

// Billboard / Status Signs
const char *builtinSigns[] = { "HEADPHONES ON", "BUSY", "VIBE CHECK", "DO NOT DISTURB" };
int signIdx = 0;

// Colors
uint16_t rgb(int r, int g, int b) { return lcd.color565(r, g, b); }
uint16_t colBg, colCard, colText, colSub, colAccent;

// Multi-wallpaper gallery (128x160 JPGs in SPIFFS)
std::vector<String> wpList;
int wpIdx = 0;
uint32_t wpLastSwitch = 0;
bool wpUploadMode = false;
WebServer server(80);
File uploadFile;
String uploadTarget = "/wp1.jpg";

// Album art buffer (received over BLE chunks OR optional Wi-Fi iTunes)
static uint8_t artBuf[20480];
static size_t artLen = 0;
static uint8_t artRxBuf[20480];
static size_t artRxLen = 0;
static int artRxChunks = 0;
bool fetchPending = false;
uint32_t fetchAt = 0;

// ---------- Base64 decoder (binary safe for BLE album art) ----------
size_t b64DecodeBytes(const char *in, size_t inLen, uint8_t *out, size_t maxOut) {
  int val = 0, bits = -8;
  size_t outLen = 0;
  for (size_t i = 0; i < inLen && outLen < maxOut; i++) {
    char c = in[i];
    if (c == '=') break;
    int d = (c >= 'A' && c <= 'Z') ? c - 'A' :
            (c >= 'a' && c <= 'z') ? c - 'a' + 26 :
            (c >= '0' && c <= '9') ? c - '0' + 52 :
            (c == '+') ? 62 : (c == '/') ? 63 : -1;
    if (d < 0) continue;
    val = ((val << 6) | d) & 0xFFFFFF;
    bits += 6;
    if (bits >= 0) {
      out[outLen++] = (uint8_t)((val >> bits) & 0xFF);
      bits -= 8;
    }
  }
  return outLen;
}

// ---------- BLE (2 simultaneous clients) ----------
NimBLECharacteristic *txChr;
String rx;
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

class ServerCB : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *s, NimBLEConnInfo&) override {
    connCount = s->getConnectedCount();
    if (connCount < 2) NimBLEDevice::startAdvertising();
  }
  void onDisconnect(NimBLEServer *s, NimBLEConnInfo&, int) override {
    connCount = s->getConnectedCount();
    NimBLEDevice::startAdvertising();
  }
};
class RxCB : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic *c, NimBLEConnInfo&) override {
    std::string v = c->getValue();
    portENTER_CRITICAL(&mux);
    static char q[4096]; static int n = 0;
    for (char ch : v) if (n < 4095) q[n++] = ch;
    pend = q; pendLen = &n;
    portEXIT_CRITICAL(&mux);
  }
public:
  static char *pend; static int *pendLen;
};
char *RxCB::pend = nullptr; int *RxCB::pendLen = nullptr;

void bleBegin() {
  NimBLEDevice::init("Bangle.js BagPod");
  NimBLEDevice::setMTU(185);
  NimBLEServer *s = NimBLEDevice::createServer();
  s->setCallbacks(new ServerCB());
  NimBLEService *svc = s->createService("6e400001-b5a3-f393-e0a9-e50e24dcca9e");
  txChr = svc->createCharacteristic("6e400003-b5a3-f393-e0a9-e50e24dcca9e", NIMBLE_PROPERTY::NOTIFY);
  svc->createCharacteristic("6e400002-b5a3-f393-e0a9-e50e24dcca9e",
    NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR)->setCallbacks(new RxCB());
  svc->start();
  NimBLEAdvertising *a = NimBLEDevice::getAdvertising();
  a->addServiceUUID(svc->getUUID());
  a->enableScanResponse(true);
  a->setName("Bangle.js BagPod");
  a->start();
}

void sendMusic(const char *cmd) {
  if (connCount <= 0) return;
  String s = String("{\"t\":\"music\",\"n\":\"") + cmd + "\"}\n";
  for (unsigned i = 0; i < s.length(); i += 20) {
    String part = s.substring(i, i + 20);
    txChr->setValue((const uint8_t*)part.c_str(), part.length());
    txChr->notify(); delay(10);
  }
}

// ---------- helpers ----------
void scanWallpapers() {
  wpList.clear();
  for (int i = 1; i <= 5; i++) {
    String p = "/wp" + String(i) + ".jpg";
    if (SPIFFS.exists(p)) wpList.push_back(p);
  }
  if (wpIdx >= (int)wpList.size()) wpIdx = 0;
}
void nextWallpaper() {
  if (wpList.size() > 1) { wpIdx = (wpIdx + 1) % wpList.size(); wpLastSwitch = millis(); pageDirty = true; }
}
void resetAccent() { colAccent = rgb(120, 230, 255); }

void updateAccentFromArt() {
  if (artLen == 0) { resetAccent(); return; }
  LGFX_Sprite samp(&lcd);
  samp.setColorDepth(16);
  if (!samp.createSprite(20, 20)) { resetAccent(); return; }
  samp.fillScreen(0);
  samp.drawJpg(artBuf, artLen, 0, 0, 20, 20, 0, 0, 0.2f, 0.2f);
  long sr = 0, sg = 0, sb = 0, cnt = 0;
  for (int y = 2; y < 18; y++) {
    for (int x = 2; x < 18; x++) {
      uint16_t c = samp.readPixel(x, y);
      int r = ((c >> 11) & 31) << 3, g = ((c >> 5) & 63) << 2, b = (c & 31) << 3;
      int mx = max(r, max(g, b)), mn = min(r, min(g, b));
      if (mx > 70 && (mx - mn > 35 || mx > 160)) { sr += r; sg += g; sb += b; cnt++; }
    }
  }
  samp.deleteSprite();
  if (cnt < 6) { resetAccent(); return; }
  int r = sr / cnt, g = sg / cnt, b = sb / cnt;
  int mx = max(r, max(g, b));
  if (mx > 0 && mx < 220) {
    float boost = 225.0f / mx;
    r = min(255, (int)(r * boost)); g = min(255, (int)(g * boost)); b = min(255, (int)(b * boost));
  }
  colAccent = rgb(r, g, b);
}

String ascii(const char *p) {
  String o; if (!p) return o;
  for (; *p; p++) { uint8_t c = *p; if (c >= 32 && c < 127) o += (char)c; else if (c >= 0xC0) o += '?'; else if (c < 32) o += ' '; }
  return o;
}
String fitText(const String &s, int maxChars) {
  return (int)s.length() <= maxChars ? s : s.substring(0, max(1, maxChars - 1)) + "..";
}
String urlEncode(const String &s) {
  String out; const char *hex = "0123456789ABCDEF";
  for (unsigned i = 0; i < s.length(); i++) {
    uint8_t c = s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
    else if (c == ' ') out += '+';
    else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
  }
  return out;
}
String b64Str(const String &in) {
  String out; int val = 0, bits = -8;
  for (char c : in) {
    int d = isupper(c) ? c - 'A' : islower(c) ? c - 'a' + 26 : isdigit(c) ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
    if (d < 0) break;
    val = ((val << 6) | d) & 0xFFFFFF; bits += 6;
    if (bits >= 0) { char o = (val >> bits) & 0xFF; bits -= 8; if (o == '"' || o == '\\') out += '\\'; out += (o >= 32 && o < 127) ? o : ' '; }
  }
  return out;
}
String clean(String s) {
  int i;
  while ((i = s.indexOf("atob(\"")) >= 0) {
    int e = s.indexOf("\")", i + 6); if (e < 0) break;
    s = s.substring(0, i) + "\"" + b64Str(s.substring(i + 6, e)) + "\"" + s.substring(e + 2);
  }
  s.replace("\\x", "\\u00");
  return s;
}
void wake() { lastAct = millis(); if (!awake) { awake = true; lcd.setBrightness(180); pageDirty = true; } }

void handleLine(String line) {
  int i = line.indexOf("setTime(");
  if (i >= 0) {
    timeval tv = { (time_t)line.substring(i + 8).toInt(), 0 };
    settimeofday(&tv, nullptr); hasTime = true;
    int z = line.indexOf("setTimeZone(");
    if (z >= 0) tz = line.substring(z + 12).toFloat();
  }
  i = line.indexOf("GB(");
  if (i < 0) return;
  int e = line.lastIndexOf(')');
  JsonDocument d;
  if (deserializeJson(d, clean(line.substring(i + 3, e)))) return;
  String t = d["t"] | "";
  if (t == "musicinfo") {
    String n = ascii(d["track"]), ar = ascii(d["artist"]);
    if (n != track || ar != artist) {
      pos = 0; posAt = millis(); artLen = 0; bleLyric = ""; resetAccent(); pageDirty = true;
      if (n.length()) { if (!awake || page == HOME) page = MUSIC; wake(); if (wifiSsid.length()) { fetchPending = true; fetchAt = millis() + 1800; } }
    }
    track = n; artist = ar; dur = d["dur"] | 0;
  } else if (t == "musicstate") {
    bool np = String(d["state"] | "") == "play";
    if (np != playing) { playing = np; pageDirty = true; }
    pos = d["position"] | 0; posAt = millis();
  } else if (t == "lyric") {
    bleLyric = ascii(d["l"]);
  } else if (t == "art") {
    // Chunked base64 JPEG over BLE (no hotspot needed!)
    // Format: GB({"t":"art","c":0,"n":12,"d":"<base64>"})
    int c = d["c"] | -1, total = d["n"] | 0;
    const char *b = d["d"];
    if (c == 0) { artRxLen = 0; artRxChunks = total; }
    if (b && c >= 0 && artRxLen < sizeof(artRxBuf)) {
      artRxLen += b64DecodeBytes(b, strlen(b), artRxBuf + artRxLen, sizeof(artRxBuf) - artRxLen);
      if (artRxChunks > 0 && c >= artRxChunks - 1 && artRxLen > 300) {
        memcpy(artBuf, artRxBuf, artRxLen);
        artLen = artRxLen;
        updateAccentFromArt();
        pageDirty = true;
      }
    }
  } else if (t == "notify") {
    nApp = ascii(d["src"]); if (!nApp.length()) nApp = "Notification";
    notifCount++; page = NOTIF; pageDirty = true; wake();
  } else if (t == "call") {
    if (String(d["cmd"] | "") == "incoming") { nApp = "Incoming call"; notifCount++; page = NOTIF; pageDirty = true; wake(); }
  } else if (t == "steps") {
    int s = d["n"] | (d["steps"] | (d["value"] | -1));
    if (s >= 0) { steps = s; hasBleSteps = true; if (page == STEPS) pageDirty = true; }
  } else if (t == "sign") {
    customSign = ascii(d["msg"]);
    prefs.putString("sign", customSign);
    page = SIGN; pageDirty = true; wake();
  }
}

void pollBle() {
  portENTER_CRITICAL(&mux);
  static char copy[4096]; int n = 0;
  if (RxCB::pendLen) { n = *RxCB::pendLen; memcpy(copy, RxCB::pend, n); *RxCB::pendLen = 0; }
  portEXIT_CRITICAL(&mux);
  for (int i = 0; i < n; i++) {
    if (copy[i] == '\n') { handleLine(rx); rx = ""; }
    else if (copy[i] != 0x10 && rx.length() < 3000) rx += copy[i];
  }
}

// ---------- Wallpaper web uploader (128x160 JPGs, Slots 1-5) ----------
void startWallpaperAP() {
  if (wpUploadMode) return;
  wpUploadMode = true;
  WiFi.mode(WIFI_AP);
  WiFi.softAP("BagPod-Mini", "bagpod123");
  server.on("/", HTTP_GET, []() {
    String h = "<!DOCTYPE html><html><head><meta name=viewport content='width=device-width,initial-scale=1'>"
               "<style>body{background:#0b0a18;color:#fff;font-family:sans-serif;text-align:center;padding:24px}"
               "select,input,button{margin:8px;padding:10px;border-radius:8px;border:0;font-size:15px}"
               "button{background:#78e6ff;color:#0b0a18;font-weight:bold}</style></head><body>"
               "<h2>BagPod Mini Wallpapers</h2><p>Upload a <b>128x160 JPG</b> to slot 1-5:</p>"
               "<form method=POST action=/upload enctype=multipart/form-data><select name=slot>";
    for (int i = 1; i <= 5; i++) {
      h += "<option value='" + String(i) + "'>Slot " + String(i) +
           (SPIFFS.exists("/wp" + String(i) + ".jpg") ? " (saved)" : " (empty)") + "</option>";
    }
    h += "</select><br><input type=file name=wp accept='.jpg,.jpeg' required><br>"
         "<button type=submit>Upload</button></form><p><a style='color:#78e6ff' href='/done'>Done & Reboot</a></p></body></html>";
    server.send(200, "text/html", h);
  });
  server.on("/done", HTTP_GET, []() { server.send(200, "text/plain", "Restarting..."); delay(400); ESP.restart(); });
  server.on("/upload", HTTP_POST,
    []() { server.send(200, "text/html", "<html><body style='background:#0b0a18;color:#78e6ff;text-align:center;padding:40px'><h2>Saved!</h2><a style='color:#fff' href='/'>Another</a> | <a style='color:#78e6ff' href='/done'>Reboot</a></body></html>"); },
    []() {
      HTTPUpload &up = server.upload();
      if (up.status == UPLOAD_FILE_START) {
        int s = server.arg("slot").toInt(); if (s < 1 || s > 5) s = 1;
        uploadTarget = "/wp" + String(s) + ".jpg";
        if (SPIFFS.exists(uploadTarget)) SPIFFS.remove(uploadTarget);
        uploadFile = SPIFFS.open(uploadTarget, FILE_WRITE);
      } else if (up.status == UPLOAD_FILE_WRITE && uploadFile) uploadFile.write(up.buf, up.currentSize);
      else if (up.status == UPLOAD_FILE_END && uploadFile) uploadFile.close();
    }
  );
  server.begin();
  wake();
}

// ---------- Optional Wi-Fi iTunes album art fetch ----------
void fetchArtWifi() {
  if (!wifiSsid.length() || !track.length() || wpUploadMode) return;
  String tTrack = track, tArtist = artist;
  WiFi.mode(WIFI_STA); WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 8000) delay(150);
  if (WiFi.status() == WL_CONNECTED) {
    WiFiClientSecure client; client.setInsecure();
    HTTPClient http;
    String url = "https://itunes.apple.com/search?entity=song&limit=1&term=" + urlEncode(tArtist + " " + tTrack);
    http.setTimeout(6000);
    if (http.begin(client, url) && http.GET() == 200) {
      JsonDocument filter; filter["results"][0]["artworkUrl100"] = true;
      JsonDocument doc;
      if (!deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter))) {
        const char *artUrl = doc["results"][0]["artworkUrl100"];
        if (artUrl && strlen(artUrl) > 10) {
          http.end();
          if (http.begin(client, String(artUrl)) && http.GET() == 200) {
            int len = http.getSize();
            WiFiClient *st = http.getStreamPtr();
            size_t got = 0; uint32_t dl0 = millis();
            while ((len < 0 || (int)got < len) && got < sizeof(artBuf) && millis() - dl0 < 5000) {
              size_t av = st->available();
              if (av) got += st->readBytes(artBuf + got, min(av, sizeof(artBuf) - got));
              else if (!st->connected()) break;
              else delay(5);
            }
            if (got > 500 && track == tTrack) { artLen = got; updateAccentFromArt(); pageDirty = true; }
          }
        }
      }
    }
    http.end();
  }
  WiFi.disconnect(true); WiFi.mode(WIFI_OFF);
}

// ---------- Serial CLI (115200) ----------
void pollSerial() {
  static String s;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && c != '\r') { s += c; continue; }
    s.trim();
    if (s.startsWith("qr ")) { qrText = s.substring(3); prefs.putString("qr", qrText); page = QR; pageDirty = true; wake(); }
    else if (s.startsWith("sign ")) { customSign = s.substring(5); prefs.putString("sign", customSign); page = SIGN; pageDirty = true; wake(); }
    else if (s.startsWith("sleep ")) { sleepSec = s.substring(6).toInt(); prefs.putInt("sleep", sleepSec); }
    else if (s == "wp") startWallpaperAP();
    else if (s == "wp next") nextWallpaper();
    else if (s.startsWith("wp auto ")) { wpAutoSec = s.substring(8).toInt(); prefs.putInt("wpa", wpAutoSec); }
    else if (s.startsWith("steps ")) { steps = s.substring(6).toInt(); hasBleSteps = true; page = STEPS; pageDirty = true; wake(); }
    else if (s == "wifi off") { wifiSsid = ""; wifiPass = ""; prefs.remove("wss"); prefs.remove("wpw"); }
    else if (s.startsWith("wifi ")) {
      String rest = s.substring(5); int sp = rest.indexOf(' ');
      if (sp > 0) { wifiSsid = rest.substring(0, sp); wifiPass = rest.substring(sp + 1); prefs.putString("wss", wifiSsid); prefs.putString("wpw", wifiPass); }
    } else if (s.length()) {
      Serial.println("cmds: qr <link> | sign <text> | sleep <sec> | wp | wp next | wp auto <sec> | steps <n> | wifi <ssid> <pass> | wifi off");
    }
    if (s.length()) Serial.println("ok");
    s = "";
  }
}

// ---------- time ----------
bool nowTm(tm &o) { if (!hasTime) return false; time_t n = time(nullptr) + (long)(tz * 3600); gmtime_r(&n, &o); return true; }
String hhmm() { tm t; if (!nowTm(t)) return "--:--"; char b[8]; snprintf(b, sizeof b, "%02d:%02d", t.tm_hour, t.tm_min); return b; }

// ---------- drawing (128x160 vertical mini layout) ----------
void drawBleDot(int x, int y) { lcd.fillCircle(x, y, 3, connCount > 0 ? rgb(80, 255, 140) : rgb(255, 90, 100)); }

void drawSplash() {
  lcd.fillScreen(colBg);
  lcd.setTextDatum(textdatum_t::middle_center);
  lcd.setFont(&fonts::FreeSansBold12pt7b);
  lcd.setTextColor(colText); lcd.drawString("BAGPOD", 64, 68);
  lcd.fillRoundRect(34, 88, 60, 20, 10, colCard);
  lcd.drawRoundRect(34, 88, 60, 20, 10, colAccent);
  lcd.setFont(&fonts::Font0); lcd.setTextColor(colAccent); lcd.drawString("MINI S3", 64, 98);
  delay(1000);
}

void drawHome() {
  static String lastClk = "", lastTp = "";
  if (pageDirty) {
    pageDirty = false; lastClk = ""; lastTp = "";
    if (!wpList.empty()) lcd.drawJpgFile(SPIFFS, wpList[wpIdx].c_str(), 0, 0);
    else { for (int y = 0; y < 160; y += 4) lcd.fillRect(0, y, 128, 4, rgb(10 + y / 14, 8 + y / 22, 26 + y / 6)); }
  }
  String clk = hhmm();
  if (clk != lastClk) {
    lastClk = clk;
    lcd.fillRoundRect(16, 6, 96, 26, 13, rgb(14, 12, 28));
    lcd.drawRoundRect(16, 6, 96, 26, 13, colAccent);
    lcd.setFont(&fonts::FreeSansBold9pt7b); lcd.setTextDatum(textdatum_t::middle_center);
    lcd.setTextColor(colText); lcd.drawString(clk, 58, 19);
    drawBleDot(100, 19);
  }
  String tp = playing && track.length() ? fitText(track, 14) : "";
  if (tp != lastTp) {
    lastTp = tp;
    if (tp.length()) {
      lcd.fillRoundRect(8, 132, 112, 22, 11, rgb(14, 12, 28));
      lcd.drawRoundRect(8, 132, 112, 22, 11, colAccent);
      lcd.setFont(&fonts::Font0); lcd.setTextColor(colText); lcd.setTextDatum(textdatum_t::middle_center);
      lcd.drawString(tp, 64, 143);
    }
  }
}

void drawMusic() {
  static size_t lastArt = 0; static String lastTr; static uint16_t lastAc = 0;
  bool full = pageDirty || artLen != lastArt || track != lastTr || colAccent != lastAc;
  pageDirty = false;
  if (full) {
    lastArt = artLen; lastTr = track; lastAc = colAccent;
    lcd.fillScreen(colBg);
    lcd.drawRoundRect(13, 14, 102, 102, 6, colAccent);
    if (artLen > 0) lcd.drawJpg(artBuf, artLen, 14, 15, 100, 100);
    lcd.setTextDatum(textdatum_t::top_center);
    lcd.setFont(&fonts::FreeSansBold9pt7b); lcd.setTextColor(colText);
    lcd.drawString(fitText(track.length() ? track : "No song", 13), 64, 120);
    lcd.setFont(&fonts::Font0); lcd.setTextColor(colAccent);
    lcd.drawString(fitText(artist, 20), 64, 139);
  }
  drawBleDot(120, 7);
  if (artLen == 0) {
    static float ang = 0; if (playing) ang += 0.25f;
    int cx = 64, cy = 65;
    lcd.fillCircle(cx, cy, 42, rgb(22, 20, 32));
    lcd.drawCircle(cx, cy, 42, colSub);
    lcd.drawCircle(cx, cy, 34, rgb(42, 38, 56));
    lcd.drawCircle(cx, cy, 26, rgb(32, 28, 46));
    for (int k = 0; k < 2; k++) {
      float a = ang + k * 3.14159f;
      lcd.drawLine(cx + cosf(a) * 16, cy + sinf(a) * 16, cx + cosf(a) * 38, cy + sinf(a) * 38, rgb(120, 120, 150));
    }
    lcd.fillCircle(cx, cy, 14, colAccent);
    lcd.fillCircle(cx, cy, 4, colBg);
  }
  int p = pos + (playing ? (millis() - posAt) / 1000 : 0);
  if (dur > 0) p = min(p, dur);
  lcd.fillRoundRect(10, 151, 108, 5, 2, colCard);
  if (dur > 0) lcd.fillRoundRect(10, 151, max(3, (int)(108L * p / dur)), 5, 2, colAccent);
}

void drawSign() {
  if (!pageDirty) return;
  pageDirty = false;
  lcd.fillScreen(colAccent);
  lcd.fillRoundRect(6, 6, 116, 148, 12, colBg);
  lcd.setTextDatum(textdatum_t::middle_center);
  lcd.setFont(&fonts::FreeSansBold12pt7b);
  lcd.setTextColor(colText);
  String msg = (signIdx == 4 && customSign.length()) ? customSign : String(builtinSigns[signIdx % 4]);
  // Split into 2 lines cleanly if long
  int sp = msg.indexOf(' ');
  if (sp > 0 && msg.length() > 9) {
    lcd.drawString(msg.substring(0, sp), 64, 68);
    lcd.drawString(msg.substring(sp + 1), 64, 96);
  } else {
    lcd.drawString(fitText(msg, 10), 64, 82);
  }
  lcd.setFont(&fonts::Font0); lcd.setTextColor(colSub);
  lcd.drawString("hold: next sign", 64, 142);
}

void drawClock() {
  static String lastClk = ""; String clk = hhmm();
  if (!pageDirty && clk == lastClk) return;
  pageDirty = false; lastClk = clk;
  lcd.fillScreen(colBg); drawBleDot(120, 8);
  lcd.setTextDatum(textdatum_t::middle_center);
  lcd.setFont(&fonts::FreeSansBold12pt7b); lcd.setTextColor(colText);
  lcd.drawString(clk, 64, 70);
  lcd.fillRoundRect(28, 92, 72, 3, 1, colAccent);
  tm t; lcd.setFont(&fonts::Font0);
  if (nowTm(t)) { char b[20]; strftime(b, sizeof b, "%a %d %b", &t); lcd.setTextColor(colAccent); lcd.drawString(b, 64, 108); }
}

void drawNotif() {
  if (!pageDirty) return; pageDirty = false;
  lcd.fillScreen(colBg); drawBleDot(120, 8);
  lcd.setTextDatum(textdatum_t::top_center);
  lcd.setFont(&fonts::FreeSansBold9pt7b); lcd.setTextColor(colAccent);
  lcd.drawString(notifCount > 0 ? fitText(nApp, 12) : "Inbox", 64, 18);
  lcd.fillRoundRect(14, 48, 100, 88, 12, colCard);
  if (notifCount > 0) {
    lcd.drawRoundRect(52, 66, 24, 18, 3, colSub);
    lcd.drawCircle(64, 63, 7, colSub);
    lcd.fillCircle(64, 75, 2, colAccent);
    lcd.setFont(&fonts::Font0); lcd.setTextColor(colText); lcd.drawString("Message hidden", 64, 98);
    lcd.setTextColor(colAccent); lcd.drawString(String(notifCount) + " unread", 64, 114);
  } else {
    lcd.setFont(&fonts::Font0); lcd.setTextColor(colSub); lcd.drawString("All caught up", 64, 90);
  }
}

void drawSteps() {
  if (!pageDirty) return; pageDirty = false;
  lcd.fillScreen(colBg); drawBleDot(120, 8);
  lcd.setTextDatum(textdatum_t::top_center);
  lcd.setFont(&fonts::Font0); lcd.setTextColor(colSub); lcd.drawString("STEPS", 64, 22);
  lcd.setFont(&fonts::FreeSansBold12pt7b); lcd.setTextColor(colText);
  lcd.drawString(hasBleSteps ? String(steps) : "--", 64, 62);
  lcd.fillRoundRect(14, 102, 100, 12, 6, colCard);
  if (hasBleSteps) lcd.fillRoundRect(14, 102, max(4, (int)min(100L, 100L * steps / 5000)), 12, 6, colAccent);
  lcd.setFont(&fonts::Font0); lcd.setTextColor(colAccent);
  lcd.drawString(hasBleSteps ? "goal 5000" : "waiting BLE", 64, 126);
}

void drawQr() {
  if (!pageDirty) return; pageDirty = false;
  lcd.fillScreen(colBg);
  if (qrText.length()) {
    lcd.fillRoundRect(10, 18, 108, 108, 6, colText);
    lcd.qrcode(qrText.c_str(), 14, 22, 100, 4);
    lcd.setTextDatum(textdatum_t::top_center); lcd.setFont(&fonts::Font0);
    lcd.setTextColor(colAccent); lcd.drawString("SCAN ME", 64, 136);
  } else {
    lcd.setTextDatum(textdatum_t::middle_center); lcd.setFont(&fonts::Font0);
    lcd.setTextColor(colSub); lcd.drawString("serial: qr <link>", 64, 80);
  }
}

void draw() {
  if (wpUploadMode) {
    lcd.fillScreen(colBg); lcd.setTextDatum(textdatum_t::middle_center);
    lcd.setFont(&fonts::Font0); lcd.setTextColor(colAccent);
    lcd.drawString("WP UPLOAD AP", 64, 52); lcd.setTextColor(colText);
    lcd.drawString("BagPod-Mini", 64, 74); lcd.drawString("pass: bagpod123", 64, 90);
    lcd.drawString("192.168.4.1", 64, 112); return;
  }
  if (page != lastDrawPage) { lastDrawPage = page; pageDirty = true; }
  if (page == HOME) drawHome();
  else if (page == MUSIC) drawMusic();
  else if (page == SIGN) drawSign();
  else if (page == CLOCKPG) drawClock();
  else if (page == NOTIF) drawNotif();
  else if (page == STEPS) drawSteps();
  else if (page == QR) drawQr();
}

void pollButton() {
  static bool down = false; static uint32_t t0 = 0; static bool longDone = false;
  bool pressed = (digitalRead(BTN_EXT) == LOW) || (digitalRead(BTN_BOOT) == LOW);
  if (pressed && !down) { down = true; t0 = millis(); longDone = false; wake(); }
  else if (pressed && down && !longDone && millis() - t0 > 700) {
    longDone = true;
    if (page == SIGN) { int maxS = customSign.length() ? 5 : 4; signIdx = (signIdx + 1) % maxS; pageDirty = true; }
    else if (page == HOME) nextWallpaper();
    else if (page == MUSIC) sendMusic(playing ? "pause" : "play");
    else if (page == NOTIF) { notifCount = 0; nApp = ""; pageDirty = true; }
  } else if (!pressed && down) {
    down = false;
    if (!longDone) { page = (page + 1) % PAGES; pageDirty = true; }
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(BTN_EXT, INPUT_PULLUP);
  pinMode(BTN_BOOT, INPUT_PULLUP);

  prefs.begin("bagpodm");
  sleepSec = prefs.getInt("sleep", 30);
  wpAutoSec = prefs.getInt("wpa", 0);
  qrText = prefs.getString("qr", "");
  customSign = prefs.getString("sign", "");
  wifiSsid = prefs.getString("wss", "");
  wifiPass = prefs.getString("wpw", "");

  if (SPIFFS.begin(true)) scanWallpapers();
  lcd.setup(); lcd.init(); lcd.setRotation(0); lcd.setBrightness(180);

  colBg = rgb(11, 10, 24); colCard = rgb(24, 21, 45);
  colText = rgb(255, 255, 255); colSub = rgb(148, 140, 178);
  resetAccent();

  drawSplash();
  bleBegin();
  lastAct = millis(); wpLastSwitch = millis();
}

void loop() {
  pollBle(); pollSerial(); pollButton();
  if (wpUploadMode) { server.handleClient(); delay(5); return; }

  if (awake && page == HOME && wpAutoSec > 0 && wpList.size() > 1 && millis() - wpLastSwitch > wpAutoSec * 1000UL) nextWallpaper();
  if (fetchPending && millis() > fetchAt) { fetchPending = false; fetchArtWifi(); }
  tm t; if (nowTm(t)) { if (lastDay >= 0 && t.tm_yday != lastDay) steps = 0; lastDay = t.tm_yday; }
  if (awake && sleepSec > 0 && millis() - lastAct > sleepSec * 1000UL) { awake = false; lcd.setBrightness(0); page = HOME; pageDirty = true; }
  static uint32_t frame = 0;
  uint32_t interval = (page == MUSIC) ? 90 : 300;
  if (awake && millis() - frame > interval) { frame = millis(); draw(); }
  delay(5);
}
