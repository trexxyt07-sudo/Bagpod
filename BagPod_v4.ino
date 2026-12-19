// BagPod v4 - CYD (ESP32-2432S028R) bag gadget
// Talks to Gadgetbridge as "Bangle.js BagPod" (Nordic UART BLE, supports up to 2 simultaneous BLE clients!).
// Upgrades in v4 (no RGB LED):
//  - Smooth anti-aliased LovyanGFX fonts (FreeSansBold24/12/9 + FreeSans9)
//  - Startup splash animation ("BAGPOD v4")
//  - Glass-pill clock + BLE dot + now-playing capsule over custom wallpaper
//  - Multi-wallpaper gallery (/wp1.jpg .. /wp5.jpg, plus legacy /wallpaper.jpg) with web slot uploader & auto-rotate
//  - Music screen: spinning vinyl placeholder (when offline/no art) + animated EQ bars + album-art-matched accent color
//  - Hidden notifications (app name + unread count + lock icon only; body NEVER stored or displayed)
//  - Steps: BLE mirror GB({"t":"steps","n":1234}) OR optional MPU6050 (SDA 27, SCL 22)
//  - Weather removed. RGB LED kept OFF.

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

// CYD 2.8" onboard RGB LED (active LOW) — kept strictly OFF in v4
#define LED_R 4
#define LED_G 16
#define LED_B 17

Preferences prefs;
int panelType;              // 0 ILI9341, 1 ST7789, 2 ST7789 inverted
bool flipTouch;
int sleepSec, wpAutoSec;
String qrText, wifiSsid, wifiPass;

class LGFX : public lgfx::LGFX_Device {
  lgfx::Bus_SPI bus; lgfx::Light_PWM light; lgfx::Touch_XPT2046 touch;
  lgfx::Panel_ILI9341 ili; lgfx::Panel_ST7789 st;
public:
  void setup(int type) {
    auto b = bus.config();
    b.spi_host = HSPI_HOST; b.spi_mode = 0; b.freq_write = 40000000;
    b.pin_sclk = 14; b.pin_mosi = 13; b.pin_miso = 12; b.pin_dc = 2;
    bus.config(b);
    lgfx::Panel_Device *p = type == 0 ? (lgfx::Panel_Device*)&ili : (lgfx::Panel_Device*)&st;
    p->setBus(&bus);
    auto c = p->config();
    c.pin_cs = 15; c.pin_rst = -1; c.pin_busy = -1;
    c.panel_width = 240; c.panel_height = 320;
    c.invert = type == 2; c.rgb_order = false; c.bus_shared = false;
    p->config(c);
    auto l = light.config(); l.pin_bl = 21; l.pwm_channel = 7; light.config(l);
    p->setLight(&light);
    auto t = touch.config();
    t.x_min = 300; t.x_max = 3900; t.y_min = 200; t.y_max = 3800;
    t.pin_int = -1; t.bus_shared = false; t.spi_host = VSPI_HOST; t.freq = 1000000;
    t.pin_sclk = 25; t.pin_mosi = 32; t.pin_miso = 39; t.pin_cs = 33;
    touch.config(t); p->setTouch(&touch);
    setPanel(p);
  }
} lcd;

// ---------- state ----------
enum { HOME, MUSIC, CLOCKPG, NOTIF, STEPS, QR, PAGES };
int page = HOME;
int lastDrawPage = -1;
bool pageDirty = true;

String track, artist, nApp;
int notifCount = 0;
bool playing = false, hasTime = false, hasMpu = false, hasBleSteps = false;
int connCount = 0; // allows up to 2 simultaneous BLE clients (Gadgetbridge + Tasker/MacroDroid)
int dur = 0, pos = 0, steps = 0, lastDay = -1;
uint32_t posAt = 0, lastTouch = 0;
float tz = 5.5;
bool awake = true;

// Colors
uint16_t rgb(int r, int g, int b) { return lcd.color565(r, g, b); }
uint16_t colBg, colCard, colText, colSub, colAccent;

// Multi-wallpaper gallery
std::vector<String> wpList;
int wpIdx = 0;
uint32_t wpLastSwitch = 0;
bool wpUploadMode = false;
WebServer server(80);
File uploadFile;
String uploadTarget = "/wp1.jpg";

// Album art + lyrics state
static uint8_t artBuf[20480];
static size_t artLen = 0;
String artTrack;
bool fetchPending = false;
uint32_t fetchAt = 0;
bool fetching = false;

struct LyricLine { int sec; String text; };
std::vector<LyricLine> lyrics;
String bleLyric;

// ---------- BLE (multi-connection up to 2 clients) ----------
NimBLECharacteristic *txChr;
String rx; portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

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
  if (SPIFFS.exists("/wallpaper.jpg")) wpList.push_back("/wallpaper.jpg");
  for (int i = 1; i <= 5; i++) {
    String p = "/wp" + String(i) + ".jpg";
    if (SPIFFS.exists(p)) wpList.push_back(p);
  }
  if (wpIdx >= (int)wpList.size()) wpIdx = 0;
}

void nextWallpaper() {
  if (wpList.size() > 1) {
    wpIdx = (wpIdx + 1) % wpList.size();
    wpLastSwitch = millis();
    pageDirty = true;
  }
}

void resetAccent() { colAccent = rgb(120, 230, 255); }

void updateAccentFromArt() {
  if (artLen == 0) { resetAccent(); return; }
  LGFX_Sprite samp(&lcd);
  samp.setColorDepth(16);
  if (!samp.createSprite(24, 24)) { resetAccent(); return; }
  samp.fillScreen(0);
  samp.drawJpg(artBuf, artLen, 0, 0, 24, 24, 0, 0, 0.24f, 0.24f);
  long sr = 0, sg = 0, sb = 0, cnt = 0;
  for (int y = 2; y < 22; y++) {
    for (int x = 2; x < 22; x++) {
      uint16_t c = samp.readPixel(x, y);
      int r = ((c >> 11) & 31) << 3;
      int g = ((c >> 5) & 63) << 2;
      int b = (c & 31) << 3;
      int mx = max(r, max(g, b)), mn = min(r, min(g, b));
      int sat = mx - mn;
      // Favor vibrant mid-bright pixels
      if (mx > 70 && (sat > 35 || mx > 160)) {
        sr += r; sg += g; sb += b; cnt++;
      }
    }
  }
  samp.deleteSprite();
  if (cnt < 8) { resetAccent(); return; }
  int r = sr / cnt, g = sg / cnt, b = sb / cnt;
  // Lift brightness so text/bars pop cleanly on dark background
  int mx = max(r, max(g, b));
  if (mx > 0 && mx < 220) {
    float boost = 225.0f / mx;
    r = min(255, (int)(r * boost));
    g = min(255, (int)(g * boost));
    b = min(255, (int)(b * boost));
  }
  colAccent = rgb(r, g, b);
}

String b64(const String &in) {
  String out; int val = 0, bits = -8;
  for (char c : in) {
    int d = isupper(c) ? c - 'A' : islower(c) ? c - 'a' + 26 : isdigit(c) ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
    if (d < 0) break;
    val = ((val << 6) | d) & 0xFFFFFF; bits += 6;
    if (bits >= 0) {
      char o = (val >> bits) & 0xFF; bits -= 8;
      if (o == '"' || o == '\\') out += '\\';
      out += (o >= 32 && o < 127) ? o : ' ';
    }
  }
  return out;
}
String clean(String s) {
  int i;
  while ((i = s.indexOf("atob(\"")) >= 0) {
    int e = s.indexOf("\")", i + 6);
    if (e < 0) break;
    s = s.substring(0, i) + "\"" + b64(s.substring(i + 6, e)) + "\"" + s.substring(e + 2);
  }
  s.replace("\\x", "\\u00");
  return s;
}
String ascii(const char *p) {
  String o; if (!p) return o;
  for (; *p; p++) { uint8_t c = *p; if (c >= 32 && c < 127) o += (char)c; else if (c >= 0xC0) o += '?'; else if (c < 32) o += ' '; }
  return o;
}
String urlEncode(const String &s) {
  String out;
  const char *hex = "0123456789ABCDEF";
  for (unsigned i = 0; i < s.length(); i++) {
    uint8_t c = s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
    else if (c == ' ') out += '+';
    else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
  }
  return out;
}
String fitText(const String &s, int maxChars) {
  if ((int)s.length() <= maxChars) return s;
  return s.substring(0, max(1, maxChars - 1)) + "..";
}
void wake() { lastTouch = millis(); if (!awake) { awake = true; lcd.setBrightness(160); pageDirty = true; } }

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
    String n = ascii(d["track"]);
    String ar = ascii(d["artist"]);
    if (n != track || ar != artist) {
      pos = 0; posAt = millis();
      artLen = 0; lyrics.clear(); bleLyric = "";
      resetAccent();
      pageDirty = true;
      if (n.length()) {
        if (!awake || page == HOME) page = MUSIC;
        wake();
        if (wifiSsid.length()) { fetchPending = true; fetchAt = millis() + 1800; }
      }
    }
    track = n; artist = ar; dur = d["dur"] | 0;
  } else if (t == "musicstate") {
    bool np = String(d["state"] | "") == "play";
    if (np != playing) { playing = np; pageDirty = true; }
    pos = d["position"] | 0; posAt = millis();
  } else if (t == "lyric") {
    bleLyric = ascii(d["l"]);
  } else if (t == "notify") {
    // Strictly hidden notification: body & title never stored or displayed
    nApp = ascii(d["src"]);
    if (!nApp.length()) nApp = "Notification";
    notifCount++;
    page = NOTIF; pageDirty = true; wake();
  } else if (t == "call") {
    if (String(d["cmd"] | "") == "incoming") {
      nApp = "Incoming call";
      notifCount++;
      page = NOTIF; pageDirty = true; wake();
    }
  } else if (t == "steps") {
    int s = d["n"] | (d["steps"] | (d["value"] | -1));
    if (s >= 0) { steps = s; hasBleSteps = true; if (page == STEPS) pageDirty = true; }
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

// ---------- Multi-wallpaper web uploader (AP mode) ----------
void startWallpaperAP() {
  if (wpUploadMode) return;
  wpUploadMode = true;
  WiFi.mode(WIFI_AP);
  WiFi.softAP("BagPod-Setup", "bagpod123");

  server.on("/", HTTP_GET, []() {
    String h = "<!DOCTYPE html><html><head><meta name=viewport content='width=device-width,initial-scale=1'>"
               "<title>BagPod v4 Wallpapers</title>"
               "<style>body{background:#0b0a18;color:#fff;font-family:sans-serif;text-align:center;padding:24px}"
               ".card{background:#18152d;border-radius:14px;padding:18px;max-width:340px;margin:14px auto}"
               "select,input,button{margin:8px;padding:10px 14px;font-size:15px;border-radius:8px;border:0}"
               "button{background:#78e6ff;color:#0b0a18;font-weight:bold;cursor:pointer}"
               "a{color:#ff7aa2;margin:0 8px}</style></head><body>"
               "<h2>BagPod v4 Gallery</h2>"
               "<div class=card><p>Upload a <b>320x240 JPG</b> to any slot (1-5):</p>"
               "<form method=POST action=/upload enctype=multipart/form-data>"
               "<select name=slot>";
    for (int i = 1; i <= 5; i++) {
      bool ex = SPIFFS.exists("/wp" + String(i) + ".jpg");
      h += "<option value='" + String(i) + "'>Slot " + String(i) + (ex ? " (saved)" : " (empty)") + "</option>";
    }
    h += "</select><br><input type=file name=wp accept='.jpg,.jpeg' required><br>"
         "<button type=submit>Upload Wallpaper</button></form></div>"
         "<div class=card><p>Manage slots:</p>";
    for (int i = 1; i <= 5; i++) {
      if (SPIFFS.exists("/wp" + String(i) + ".jpg"))
        h += "<a href='/del?slot=" + String(i) + "'>Delete #" + String(i) + "</a> ";
    }
    if (SPIFFS.exists("/wallpaper.jpg")) h += "<br><a href='/del?slot=0'>Delete legacy wp</a>";
    h += "<br><br><a style='color:#78e6ff' href='/done'>Done & Reboot</a></div></body></html>";
    server.send(200, "text/html", h);
  });

  server.on("/del", HTTP_GET, []() {
    int s = server.arg("slot").toInt();
    String path = s == 0 ? "/wallpaper.jpg" : "/wp" + String(s) + ".jpg";
    SPIFFS.remove(path);
    server.sendHeader("Location", "/");
    server.send(303);
  });

  server.on("/done", HTTP_GET, []() {
    server.send(200, "text/plain", "Restarting BagPod...");
    delay(500);
    ESP.restart();
  });

  server.on("/upload", HTTP_POST,
    []() {
      server.send(200, "text/html",
        "<html><body style='background:#0b0a18;color:#78e6ff;font-family:sans-serif;text-align:center;padding:40px'>"
        "<h2>Saved!</h2><p><a style='color:#fff' href='/'>Upload another</a> | "
        "<a style='color:#78e6ff' href='/done'>Finish & Reboot</a></p></body></html>");
    },
    []() {
      HTTPUpload &up = server.upload();
      if (up.status == UPLOAD_FILE_START) {
        int s = server.arg("slot").toInt();
        if (s < 1 || s > 5) s = 1;
        uploadTarget = "/wp" + String(s) + ".jpg";
        if (SPIFFS.exists(uploadTarget)) SPIFFS.remove(uploadTarget);
        uploadFile = SPIFFS.open(uploadTarget, FILE_WRITE);
      } else if (up.status == UPLOAD_FILE_WRITE) {
        if (uploadFile) uploadFile.write(up.buf, up.currentSize);
      } else if (up.status == UPLOAD_FILE_END) {
        if (uploadFile) uploadFile.close();
      }
    }
  );
  server.begin();
  wake();
  Serial.println("AP started: BagPod-Setup (pass: bagpod123) -> http://192.168.4.1");
}

// ---------- Optional Wi-Fi fetch: Album Art (iTunes) + Lyrics (LRCLIB) ----------
void parseLrc(const String &lrc) {
  lyrics.clear();
  int start = 0;
  while (start < (int)lrc.length() && lyrics.size() < 120) {
    int nl = lrc.indexOf('\n', start);
    if (nl < 0) nl = lrc.length();
    String line = lrc.substring(start, nl);
    start = nl + 1;
    if (line.length() > 9 && line[0] == '[' && isdigit(line[1])) {
      int m = line.substring(1, 3).toInt();
      int s = line.substring(4, 6).toInt();
      int rb = line.indexOf(']');
      if (rb > 0) {
        String txt = ascii(line.substring(rb + 1).c_str());
        txt.trim();
        if (txt.length()) lyrics.push_back({ m * 60 + s, txt });
      }
    }
  }
}

void fetchTrackAssets() {
  if (!wifiSsid.length() || !track.length() || wpUploadMode) return;
  fetching = true;
  String targetTrack = track, targetArtist = artist;

  WiFi.mode(WIFI_STA);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 8000) delay(150);
  if (WiFi.status() == WL_CONNECTED) {
    WiFiClientSecure client; client.setInsecure();

    // 1) Album poster via iTunes Search API
    {
      HTTPClient http;
      String url = "https://itunes.apple.com/search?entity=song&limit=1&term=" +
                   urlEncode(targetArtist + " " + targetTrack);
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
              WiFiClient *stream = http.getStreamPtr();
              size_t got = 0; uint32_t dlStart = millis();
              while ((len < 0 || (int)got < len) && got < sizeof(artBuf) && millis() - dlStart < 5000) {
                size_t avail = stream->available();
                if (avail) got += stream->readBytes(artBuf + got, min(avail, sizeof(artBuf) - got));
                else if (!stream->connected()) break;
                else delay(5);
              }
              if (got > 500 && track == targetTrack) {
                artLen = got; artTrack = targetTrack;
                updateAccentFromArt();
                pageDirty = true;
              }
            }
          }
        }
      }
      http.end();
    }

    // 2) Synced lyrics via LRCLIB
    {
      HTTPClient http;
      String url = "https://lrclib.net/api/get?artist_name=" + urlEncode(targetArtist) +
                   "&track_name=" + urlEncode(targetTrack);
      http.setTimeout(6000);
      if (http.begin(client, url) && http.GET() == 200) {
        JsonDocument filter; filter["syncedLyrics"] = true;
        JsonDocument doc;
        if (!deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter))) {
          const char *sl = doc["syncedLyrics"];
          if (sl && track == targetTrack) parseLrc(String(sl));
        }
      }
      http.end();
    }
  }
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  fetching = false;
  pageDirty = true;
}

String currentLyric(int playSec) {
  if (bleLyric.length()) return bleLyric;
  if (lyrics.empty()) return "";
  String cur = "";
  for (const auto &l : lyrics) {
    if (l.sec <= playSec) cur = l.text;
    else break;
  }
  return cur;
}

// ---------- serial settings (115200) ----------
void pollSerial() {
  static String s;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && c != '\r') { s += c; continue; }
    s.trim();
    if (s.startsWith("qr ")) { qrText = s.substring(3); prefs.putString("qr", qrText); page = QR; pageDirty = true; wake(); }
    else if (s.startsWith("sleep ")) { sleepSec = s.substring(6).toInt(); prefs.putInt("sleep", sleepSec); }
    else if (s.startsWith("panel ")) { prefs.putInt("panel", s.substring(6).toInt()); ESP.restart(); }
    else if (s == "flip") { flipTouch = !flipTouch; prefs.putBool("flip", flipTouch); }
    else if (s == "wp") { startWallpaperAP(); }
    else if (s == "wp next") { nextWallpaper(); }
    else if (s.startsWith("wp auto ")) { wpAutoSec = s.substring(8).toInt(); prefs.putInt("wpa", wpAutoSec); }
    else if (s == "wp clear") {
      SPIFFS.remove("/wallpaper.jpg");
      for (int i = 1; i <= 5; i++) SPIFFS.remove("/wp" + String(i) + ".jpg");
      scanWallpapers(); pageDirty = true;
    }
    else if (s.startsWith("steps ")) { steps = s.substring(6).toInt(); hasBleSteps = true; page = STEPS; pageDirty = true; wake(); }
    else if (s == "wifi off") { wifiSsid = ""; wifiPass = ""; prefs.remove("wss"); prefs.remove("wpw"); }
    else if (s.startsWith("wifi ")) {
      String rest = s.substring(5);
      int sp = rest.indexOf(' ');
      if (sp > 0) {
        wifiSsid = rest.substring(0, sp);
        wifiPass = rest.substring(sp + 1);
        prefs.putString("wss", wifiSsid);
        prefs.putString("wpw", wifiPass);
        Serial.println("Wi-Fi saved for album art & lyrics.");
      } else Serial.println("usage: wifi <ssid> <password>");
    }
    else if (s.length()) {
      Serial.println("commands: qr <link> | sleep <sec> | panel 0/1/2 | flip | wp | wp next | wp auto <sec> | wp clear | steps <n> | wifi <ssid> <pass> | wifi off");
    }
    if (s.length()) Serial.println("ok");
    s = "";
  }
}

// ---------- steps (BLE mirror OR optional MPU6050 SDA=27 SCL=22) ----------
void mpuBegin() {
  Wire.begin(27, 22);
  Wire.beginTransmission(0x68); Wire.write(0x6B); Wire.write(0);
  hasMpu = Wire.endTransmission() == 0;
}
void pollSteps() {
  static uint32_t t = 0, last = 0; static float avg = 1; static bool high = false;
  if (!hasMpu || millis() - t < 20) return;
  t = millis();
  Wire.beginTransmission(0x68); Wire.write(0x3B); Wire.endTransmission(false);
  if (Wire.requestFrom(0x68, 6) != 6) return;
  float m = 0;
  for (int i = 0; i < 3; i++) { int16_t v = Wire.read() << 8; v |= Wire.read(); float g = v / 16384.0; m += g * g; }
  m = sqrt(m); avg = avg * 0.95 + m * 0.05;
  if (!high && m > avg + 0.18 && t - last > 300) { steps++; last = t; high = true; }
  if (m < avg) high = false;
}

// ---------- time helpers ----------
bool nowTm(tm &o) {
  if (!hasTime) return false;
  time_t n = time(nullptr) + (long)(tz * 3600); gmtime_r(&n, &o); return true;
}
String hhmm() {
  tm t; if (!nowTm(t)) return "--:--";
  char b[8]; snprintf(b, sizeof b, "%02d:%02d", t.tm_hour, t.tm_min); return b;
}

// ---------- drawing ----------
void drawBleDot(int x, int y) {
  uint16_t c = connCount > 0 ? rgb(80, 255, 140) : rgb(255, 90, 100);
  lcd.fillCircle(x, y, 4, c);
}

void drawSplash() {
  lcd.fillScreen(colBg);
  for (int i = 0; i <= 16; i++) {
    int w = i * 12;
    lcd.fillRoundRect(160 - w / 2, 134, w, 4, 2, colAccent);
    delay(18);
  }
  lcd.setTextDatum(textdatum_t::middle_center);
  lcd.setFont(&fonts::FreeSansBold24pt7b);
  lcd.setTextColor(colText);
  lcd.drawString("BAGPOD", 160, 104);
  lcd.fillRoundRect(132, 152, 56, 24, 12, colCard);
  lcd.drawRoundRect(132, 152, 56, 24, 12, colAccent);
  lcd.setFont(&fonts::FreeSansBold9pt7b);
  lcd.setTextColor(colAccent);
  lcd.drawString("v4", 160, 164);
  delay(1100);
}

void drawUploadScreen() {
  lcd.fillScreen(colBg);
  lcd.setTextDatum(textdatum_t::top_center);
  lcd.setFont(&fonts::FreeSansBold12pt7b);
  lcd.setTextColor(colAccent);
  lcd.drawString("WALLPAPER GALLERY", 160, 28);
  lcd.fillRoundRect(26, 70, 268, 128, 14, colCard);
  lcd.drawRoundRect(26, 70, 268, 128, 14, colAccent);
  lcd.setFont(&fonts::FreeSans9pt7b);
  lcd.setTextColor(colText);
  lcd.drawString("Wi-Fi: BagPod-Setup", 160, 88);
  lcd.drawString("Pass: bagpod123", 160, 118);
  lcd.setTextColor(colAccent);
  lcd.drawString("http://192.168.4.1", 160, 154);
  lcd.setFont(&fonts::Font0);
  lcd.setTextColor(colSub);
  lcd.drawString("Slots 1-5 supported (320x240 JPG)", 160, 212);
}

void drawHomeWallpaper() {
  static String lastClock = "";
  static String lastTrackPill = "";
  static int lastConn = -1;
  static bool lastPlay = false;

  if (pageDirty) {
    pageDirty = false;
    lastClock = ""; lastTrackPill = ""; lastConn = -1; lastPlay = !playing;
    if (!wpList.empty()) {
      lcd.drawJpgFile(SPIFFS, wpList[wpIdx].c_str(), 0, 0);
    } else {
      // Sleek minimal dark gradient fallback
      for (int y = 0; y < 240; y += 4) lcd.fillRect(0, y, 320, 4, rgb(10 + y / 18, 8 + y / 26, 26 + y / 8));
      lcd.fillCircle(262, 54, 24, rgb(255, 236, 175));
      lcd.fillCircle(250, 46, 22, rgb(14, 12, 34));
    }
  }

  String clk = hhmm();
  if (clk != lastClock || connCount != lastConn) {
    lastClock = clk; lastConn = connCount;
    // Glass-style top clock pill
    lcd.fillRoundRect(92, 10, 136, 40, 20, rgb(14, 12, 28));
    lcd.drawRoundRect(92, 10, 136, 40, 20, colAccent);
    lcd.setFont(&fonts::FreeSansBold12pt7b);
    lcd.setTextDatum(textdatum_t::middle_center);
    lcd.setTextColor(colText);
    lcd.drawString(clk, 154, 30);
    drawBleDot(208, 30);
    // Gallery index badge if >1 wallpaper
    if (wpList.size() > 1) {
      lcd.fillRoundRect(256, 16, 52, 22, 11, rgb(14, 12, 28));
      lcd.setFont(&fonts::Font0);
      lcd.setTextColor(colSub);
      lcd.drawString(String(wpIdx + 1) + "/" + String(wpList.size()), 282, 27);
    }
  }

  String tp = playing && track.length() ? fitText(track, 22) : "";
  if (tp != lastTrackPill || playing != lastPlay) {
    lastTrackPill = tp; lastPlay = playing;
    if (tp.length()) {
      lcd.fillRoundRect(34, 198, 252, 30, 15, rgb(14, 12, 28));
      lcd.drawRoundRect(34, 198, 252, 30, 15, colAccent);
      lcd.fillCircle(52, 213, 5, colAccent);
      lcd.setFont(&fonts::FreeSans9pt7b);
      lcd.setTextDatum(textdatum_t::middle_center);
      lcd.setTextColor(colText);
      lcd.drawString(tp, 166, 213);
    }
  }
}

void drawVinylPlaceholder(int cx, int cy, int r) {
  // Smooth vinyl record with spinning sheen
  lcd.fillCircle(cx, cy, r, rgb(22, 20, 32));
  lcd.drawCircle(cx, cy, r, colSub);
  lcd.drawCircle(cx, cy, r - 6, rgb(42, 38, 56));
  lcd.drawCircle(cx, cy, r - 12, rgb(32, 28, 46));
  lcd.drawCircle(cx, cy, r - 18, rgb(46, 42, 62));

  static float angle = 0;
  if (playing) angle += 0.28f;
  // Rotating specular glint lines
  for (int k = 0; k < 2; k++) {
    float a = angle + k * 3.14159f;
    int x1 = cx + (int)(cosf(a) * 19);
    int y1 = cy + (int)(sinf(a) * 19);
    int x2 = cx + (int)(cosf(a) * (r - 4));
    int y2 = cy + (int)(sinf(a) * (r - 4));
    lcd.drawLine(x1, y1, x2, y2, rgb(120, 120, 150));
  }
  // Center accent label + spindle
  lcd.fillCircle(cx, cy, 17, colAccent);
  lcd.fillCircle(cx, cy, 5, colBg);
}

void drawEqBars(int x, int y, int w, int h) {
  const int n = 10;
  int gap = 3;
  int bw = (w - gap * (n - 1)) / n;
  lcd.fillRect(x, y, w, h, colBg);
  uint32_t ms = millis();
  for (int i = 0; i < n; i++) {
    int bh = playing
      ? 4 + (int)((h - 4) * (0.2f + 0.8f * fabsf(sinf(ms * 0.006f + i * 0.9f) * cosf(ms * 0.003f + i * 0.5f))))
      : 3;
    int bx = x + i * (bw + gap);
    int by = y + h - bh;
    lcd.fillRoundRect(bx, by, bw, bh, 2, colAccent);
    if (playing && bh > 8) lcd.fillRect(bx, by, bw, 2, colText);
  }
}

void drawMusicFull() {
  static size_t lastArtLen = 0;
  static String lastTrackDrawn;
  static uint16_t lastAccent = 0;
  bool fullRedraw = pageDirty || (artLen != lastArtLen) || (track != lastTrackDrawn) || (colAccent != lastAccent);
  pageDirty = false;

  if (fullRedraw) {
    lastArtLen = artLen; lastTrackDrawn = track; lastAccent = colAccent;
    lcd.fillScreen(colBg);

    // Subtle album glow card behind poster area
    lcd.drawRoundRect(10, 32, 104, 104, 8, colAccent);
    if (artLen > 0) {
      lcd.drawJpg(artBuf, artLen, 12, 34, 100, 100);
    }

    // Track & artist with smooth fonts
    lcd.setTextDatum(textdatum_t::top_left);
    lcd.setFont(&fonts::FreeSansBold12pt7b);
    lcd.setTextColor(colText);
    lcd.drawString(fitText(track.length() ? track : "No song yet", 13), 124, 34);

    lcd.setFont(&fonts::FreeSans9pt7b);
    lcd.setTextColor(colAccent);
    lcd.drawString(fitText(artist, 20), 124, 62);
  }

  // Spinning vinyl updates smoothly when no album art is loaded
  if (artLen == 0) drawVinylPlaceholder(62, 84, 48);

  // Header status pill
  lcd.fillRect(80, 4, 160, 22, colBg);
  lcd.setFont(&fonts::FreeSansBold9pt7b);
  lcd.setTextDatum(textdatum_t::top_center);
  lcd.setTextColor(playing ? colAccent : colSub);
  lcd.drawString(playing ? "NOW PLAYING" : "PAUSED", 160, 6);
  drawBleDot(304, 14);

  // Current playback position
  int p = pos + (playing ? (millis() - posAt) / 1000 : 0);
  if (dur > 0) p = min(p, dur);

  // Synced lyric OR animated EQ bars on right side
  String lyr = currentLyric(p);
  if (lyr.length()) {
    lcd.fillRect(124, 88, 190, 48, colBg);
    lcd.setFont(&fonts::FreeSans9pt7b);
    lcd.setTextDatum(textdatum_t::top_left);
    lcd.setTextColor(rgb(255, 232, 150));
    String l1 = lyr.substring(0, min((int)lyr.length(), 22));
    String l2 = lyr.length() > 22 ? lyr.substring(22, min((int)lyr.length(), 44)) : "";
    lcd.drawString(l1, 124, 92);
    if (l2.length()) lcd.drawString(l2, 124, 114);
  } else {
    drawEqBars(126, 94, 180, 38);
  }

  // Progress bar + timestamps
  lcd.fillRect(14, 148, 292, 28, colBg);
  lcd.fillRoundRect(14, 150, 292, 8, 4, colCard);
  if (dur > 0) {
    int pw = max(4, (int)(292L * p / dur));
    lcd.fillRoundRect(14, 150, pw, 8, 4, colAccent);
  }
  char tb[16];
  snprintf(tb, sizeof tb, "%d:%02d", p / 60, p % 60);
  lcd.setFont(&fonts::Font0); lcd.setTextColor(colSub);
  lcd.setTextDatum(textdatum_t::top_left); lcd.drawString(tb, 14, 164);
  if (dur > 0) {
    snprintf(tb, sizeof tb, "%d:%02d", dur / 60, dur % 60);
    lcd.setTextDatum(textdatum_t::top_right); lcd.drawString(tb, 306, 164);
  }

  // Transport buttons (Prev / Play-Pause / Next)
  lcd.fillRect(128, 180, 64, 52, colBg);
  lcd.fillTriangle(44, 206, 66, 191, 66, 221, colText); lcd.fillRect(38, 191, 6, 31, colText);
  lcd.fillCircle(160, 206, 23, colCard);
  lcd.drawCircle(160, 206, 23, colAccent);
  if (playing) {
    lcd.fillRoundRect(150, 194, 7, 24, 2, colAccent);
    lcd.fillRoundRect(163, 194, 7, 24, 2, colAccent);
  } else {
    lcd.fillTriangle(153, 193, 153, 219, 174, 206, colAccent);
  }
  lcd.fillTriangle(276, 206, 254, 191, 254, 221, colText); lcd.fillRect(276, 191, 6, 31, colText);
}

void drawClockPage() {
  static String lastClk = "";
  String clk = hhmm();
  if (!pageDirty && clk == lastClk) return;
  pageDirty = false; lastClk = clk;

  lcd.fillScreen(colBg);
  drawBleDot(304, 14);
  lcd.setTextDatum(textdatum_t::middle_center);
  lcd.setFont(&fonts::FreeSansBold24pt7b);
  lcd.setTextColor(colText);
  lcd.drawString(clk, 160, 102);

  lcd.fillRoundRect(92, 136, 136, 4, 2, colAccent);
  lcd.setFont(&fonts::FreeSans9pt7b);
  tm t;
  if (nowTm(t)) {
    char b[28]; strftime(b, sizeof b, "%a, %d %b %Y", &t);
    lcd.setTextColor(colAccent);
    lcd.drawString(b, 160, 162);
  } else {
    lcd.setTextColor(colSub);
    lcd.drawString("Waiting for phone sync", 160, 162);
  }
}

void drawNotifPage() {
  if (!pageDirty) return;
  pageDirty = false;
  lcd.fillScreen(colBg);
  drawBleDot(304, 14);
  lcd.setTextDatum(textdatum_t::top_center);
  lcd.setFont(&fonts::FreeSansBold12pt7b);
  lcd.setTextColor(colAccent);
  lcd.drawString(notifCount > 0 ? fitText(nApp, 18) : "Notifications", 160, 22);

  lcd.fillRoundRect(36, 62, 248, 132, 16, colCard);
  lcd.drawRoundRect(36, 62, 248, 132, 16, notifCount > 0 ? colAccent : colSub);
  if (notifCount > 0) {
    // Crisp lock icon
    lcd.drawRoundRect(142, 92, 36, 26, 5, colSub);
    lcd.drawCircle(160, 88, 11, colSub);
    lcd.fillRect(148, 84, 24, 9, colCard);
    lcd.fillCircle(160, 105, 3, colAccent);

    lcd.setFont(&fonts::FreeSansBold9pt7b);
    lcd.setTextColor(colText);
    lcd.drawString("Message hidden", 160, 134);
    lcd.setFont(&fonts::FreeSans9pt7b);
    lcd.setTextColor(colAccent);
    lcd.drawString(String(notifCount) + " unread", 160, 160);
    lcd.setFont(&fonts::Font0);
    lcd.setTextColor(colSub);
    lcd.drawString("tap to clear", 160, 212);
  } else {
    lcd.setFont(&fonts::FreeSans9pt7b);
    lcd.setTextColor(colSub);
    lcd.drawString("All caught up", 160, 120);
  }
}

void drawStepsPage() {
  if (!pageDirty) return;
  pageDirty = false;
  lcd.fillScreen(colBg);
  drawBleDot(304, 14);
  lcd.setTextDatum(textdatum_t::top_center);
  lcd.setFont(&fonts::FreeSansBold9pt7b);
  lcd.setTextColor(colSub);
  lcd.drawString("STEPS", 160, 18);

  if (hasMpu || hasBleSteps) {
    lcd.setFont(&fonts::FreeSansBold24pt7b);
    lcd.setTextColor(colText);
    lcd.drawString(String(steps), 160, 74);

    lcd.fillRoundRect(30, 146, 260, 18, 9, colCard);
    int fw = (int)min(260L, 260L * steps / 5000);
    if (fw > 4) lcd.fillRoundRect(30, 146, fw, 18, 9, colAccent);

    lcd.setFont(&fonts::FreeSans9pt7b);
    lcd.setTextColor(colAccent);
    lcd.drawString(hasBleSteps ? "Goal 5,000 (phone)" : "Goal 5,000 (MPU6050)", 160, 182);
  } else {
    lcd.fillRoundRect(36, 68, 248, 110, 16, colCard);
    lcd.setFont(&fonts::FreeSansBold9pt7b);
    lcd.setTextColor(colText);
    lcd.drawString("Waiting for steps", 160, 98);
    lcd.setFont(&fonts::FreeSans9pt7b);
    lcd.setTextColor(colSub);
    lcd.drawString("BLE mirror or MPU6050", 160, 130);
  }
}

void drawQrPage() {
  if (!pageDirty) return;
  pageDirty = false;
  lcd.fillScreen(colBg);
  lcd.setTextDatum(textdatum_t::top_center);
  if (qrText.length()) {
    lcd.fillRoundRect(74, 18, 172, 172, 12, colText);
    lcd.qrcode(qrText.c_str(), 82, 26, 156, 4);
    lcd.setFont(&fonts::FreeSansBold9pt7b);
    lcd.setTextColor(colAccent);
    lcd.drawString("SCAN ME", 160, 204);
  } else {
    lcd.setFont(&fonts::FreeSansBold12pt7b);
    lcd.setTextColor(colText);
    lcd.drawString("No QR link yet", 160, 94);
    lcd.setFont(&fonts::FreeSans9pt7b);
    lcd.setTextColor(colSub);
    lcd.drawString("serial: qr <link>", 160, 130);
  }
}

void draw() {
  if (wpUploadMode) { drawUploadScreen(); return; }
  if (page != lastDrawPage) { lastDrawPage = page; pageDirty = true; }

  if (page == HOME) drawHomeWallpaper();
  else if (page == MUSIC) drawMusicFull();
  else if (page == CLOCKPG) drawClockPage();
  else if (page == NOTIF) drawNotifPage();
  else if (page == STEPS) drawStepsPage();
  else if (page == QR) drawQrPage();
}

// ---------- touch ----------
void pollTouch() {
  static bool down = false; static int sx, sy, lx; static uint32_t t0; static bool wasAsleep;
  int32_t x, y;
  if (lcd.getTouch(&x, &y)) {
    if (flipTouch) x = 319 - x;
    if (!down) { down = true; sx = x; sy = y; t0 = millis(); wasAsleep = !awake; wake(); }
    lx = x; lastTouch = millis();
  } else if (down) {
    down = false;
    if (wasAsleep || wpUploadMode) return;
    int dx = lx - sx;
    if (abs(dx) > 55) {
      page = (page + (dx < 0 ? 1 : PAGES - 1)) % PAGES;
      pageDirty = true;
    } else if (page == MUSIC) {
      if (sx < 107) sendMusic("previous");
      else if (sx > 213) sendMusic("next");
      else sendMusic(playing ? "pause" : "play");
    } else if (page == HOME && sy < 65 && wpList.size() > 1) {
      // Tap top bar on Home to cycle wallpaper gallery
      nextWallpaper();
    } else if (page == NOTIF && millis() - t0 < 600 && notifCount > 0) {
      notifCount = 0; nApp = ""; pageDirty = true;
    } else if (millis() - t0 < 600) {
      page = (page + (sx > 160 ? 1 : PAGES - 1)) % PAGES;
      pageDirty = true;
    }
  }
}

void setup() {
  Serial.begin(115200);
  // Keep onboard RGB LED strictly OFF
  pinMode(LED_R, OUTPUT); pinMode(LED_G, OUTPUT); pinMode(LED_B, OUTPUT);
  digitalWrite(LED_R, HIGH); digitalWrite(LED_G, HIGH); digitalWrite(LED_B, HIGH);

  prefs.begin("bagpod");
  panelType = prefs.getInt("panel", 0);
  flipTouch = prefs.getBool("flip", false);
  sleepSec = prefs.getInt("sleep", 30);
  wpAutoSec = prefs.getInt("wpa", 0);
  qrText = prefs.getString("qr", "");
  wifiSsid = prefs.getString("wss", "");
  wifiPass = prefs.getString("wpw", "");

  if (SPIFFS.begin(true)) scanWallpapers();

  pinMode(0, INPUT_PULLUP);
  lcd.setup(panelType); lcd.init(); lcd.setRotation(1); lcd.setBrightness(160);

  colBg = rgb(11, 10, 24);
  colCard = rgb(24, 21, 45);
  colText = rgb(255, 255, 255);
  colSub = rgb(148, 140, 178);
  resetAccent();

  drawSplash();

  mpuBegin();
  bleBegin();
  lastTouch = millis();
  wpLastSwitch = millis();
}

void loop() {
  pollBle(); pollSerial(); pollTouch(); pollSteps();
  if (wpUploadMode) {
    server.handleClient();
    static uint32_t wf = 0;
    if (millis() - wf > 800) { wf = millis(); drawUploadScreen(); }
    delay(5);
    return;
  }

  // Optional wallpaper auto-rotate
  if (awake && page == HOME && wpAutoSec > 0 && wpList.size() > 1 && millis() - wpLastSwitch > wpAutoSec * 1000UL) {
    nextWallpaper();
  }

  if (fetchPending && millis() > fetchAt) {
    fetchPending = false;
    fetchTrackAssets();
  }

  tm t;
  if (nowTm(t)) { if (lastDay >= 0 && t.tm_yday != lastDay) steps = 0; lastDay = t.tm_yday; }

  // hold BOOT for 1.5 s to try the next display type
  static uint32_t boot = 0;
  if (digitalRead(0) == LOW) {
    if (!boot) boot = millis();
    else if (millis() - boot > 1500) { prefs.putInt("panel", (panelType + 1) % 3); ESP.restart(); }
  } else boot = 0;

  if (awake && sleepSec > 0 && millis() - lastTouch > sleepSec * 1000UL) { awake = false; lcd.setBrightness(0); page = HOME; pageDirty = true; }
  static uint32_t frame = 0;
  uint32_t interval = (page == MUSIC) ? 90 : (page == HOME ? 300 : 250);
  if (awake && millis() - frame > interval) { frame = millis(); draw(); }
  delay(5);
}
