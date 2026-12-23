#include <Arduino.h>
#include <WiFi.h>
#include <WiFiManager.h>          // tzapu/WiFiManager
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include <TJpg_Decoder.h>
#include <Preferences.h>
#include <atomic>
#include "secrets.h"
#include "panel_pins.h"
#include "vinyl.h"

#define LED_PIN 2
#define BOOT_BTN 0                // onboard BOOT button (GPIO0), only reachable with the back off
#define SIDE_BTN 32               // 16 mm button on the side of the case, wired D32 -> GND
#define TAP_MAX_MS  1000          // let go before this = a tap (screen on/off)
#define HOLD_MS     3000          // hold this long = setup portal. in between does nothing
#define AP_NAME  "Vinyl-Setup"    // the hotspot name she'll see on her phone

#define PANEL_SIZE 64
#define BRIGHTNESS 60             // 0-255. capped: looks better + less power draw
#define TIMEZONE "GMT0BST,M3.5.0/1,M10.5.0"   // UK, switches to BST and back by itself
#define PAUSED_CLOCK_MS 60000UL   // paused this long = show the clock instead (1 min)
#define MAX_ART_BYTES 60000       // Spotify's 64px art is ~2-5KB, this is a safety cap

// ---- token state ----
// The refresh token lives in flash, not in code: it's set from the setup portal and
// Spotify may hand back a new one on every refresh (PKCE), which we must save.
Preferences   prefs;
String        refreshToken;
bool          spotifyRejected = false; // Spotify refused the token -> wait for a relink
String        accessToken;
unsigned long tokenExpiresAt = 0;
unsigned long lastPoll       = 0;
const unsigned long POLL_EVERY_MS = 5000;

// ---- display state ----
MatrixPanel_I2S_DMA *panel = nullptr;
bool screenOn = true;             // a tap turns it off. not saved, so a power cut brings it back
String pendingArtUrl;             // art the last poll asked for
String shownArtUrl;               // art currently on the panel
bool idle = false;                // last poll said nothing's playing -> clock
bool clockShown = false;
unsigned long lastPlaying = 0;

void startPanel() {
  HUB75_I2S_CFG::i2s_pins pins = {
    P_R1, P_G1, P_B1, P_R2, P_G2, P_B2,
    P_A, P_B, P_C, P_D, P_E, P_LAT, P_OE, P_CLK
  };
  HUB75_I2S_CFG cfg(PANEL_SIZE, PANEL_SIZE, 1, pins);
  panel = new MatrixPanel_I2S_DMA(cfg);
  if (!panel->begin()) Serial.println("panel: begin() FAILED - out of memory?");
  panel->setBrightness8(BRIGHTNESS);
  panel->clearScreen();
}

// up to 3 short centred lines of text. 64px fits 10 characters per line
void showMessage(const char *l1, const char *l2 = "", const char *l3 = "",
                 uint8_t r = 150, uint8_t g = 150, uint8_t b = 150) {
  vinylStop();
  panel->clearScreen();
  panel->setTextSize(1);
  panel->setTextWrap(false);
  panel->setTextColor(panel->color565(r, g, b));
  const char *lines[] = {l1, l2, l3};
  for (int i = 0; i < 3; i++) {
    panel->setCursor((PANEL_SIZE - (int)strlen(lines[i]) * 6) / 2, 18 + i * 10);
    panel->print(lines[i]);
  }
  shownArtUrl = "";               // art (or the clock) needs redrawing after this
  clockShown = false;
}

// TJpg_Decoder hands us the image in small blocks, the vinyl renderer shrinks them
bool drawJpgBlock(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t *bitmap) {
  vinylCoverBlock(x, y, w, h, bitmap);
  return true;
}

// download a JPEG into a malloc'd buffer. caller frees it
uint8_t *downloadArt(const String &url, size_t &len) {
  WiFiClientSecure client; client.setInsecure();
  HTTPClient https;
  if (!https.begin(client, url)) return nullptr;
  int code = https.GET();
  int size = https.getSize();
  if (code != 200 || size <= 0 || size > MAX_ART_BYTES) {
    Serial.printf("art: HTTP %d, size %d - skipping\n", code, size);
    https.end();
    return nullptr;
  }
  uint8_t *buf = (uint8_t *)malloc(size);
  if (!buf) { Serial.println("art: out of memory"); https.end(); return nullptr; }

  WiFiClient *stream = https.getStreamPtr();
  size_t got = 0;
  unsigned long lastData = millis();
  while (got < (size_t)size && millis() - lastData < 5000) {
    size_t n = stream->available();
    if (n) {
      got += stream->readBytes(buf + got, min(n, (size_t)size - got));
      lastData = millis();
    } else {
      delay(1);
    }
  }
  https.end();
  if (got < (size_t)size) { Serial.println("art: download cut short"); free(buf); return nullptr; }
  len = got;
  return buf;
}

void showArt(const String &url) {
  size_t len = 0;
  uint8_t *jpg = downloadArt(url, len);
  if (!jpg) return;               // shownArtUrl unchanged, so we retry next poll

  uint16_t w = 0, h = 0;
  TJpgDec.getJpgSize(&w, &h, jpg, len);
  uint8_t scale = 1;              // decoder can pre-shrink 1/2/4/8, keeps a 640px cover quick
  while (w / scale > 320 && scale < 8) scale *= 2;
  TJpgDec.setJpgScale(scale);
  if (!vinylCoverStart(w / scale, h / scale)) { Serial.println("art: out of memory"); free(jpg); return; }

  TJpgDec.drawJpg(0, 0, jpg, len);
  free(jpg);
  vinylCoverDone();               // becomes the record's centre label
  shownArtUrl = url;
  clockShown = false;
  Serial.printf("art: loaded %dx%d (1/%d), free heap %u\n", w, h, scale, ESP.getFreeHeap());
}

void saveRefreshToken(const String &token) {
  prefs.putString("refresh", token);
  refreshToken = token;
}

// setup portal: WiFi page + a "Setup" page with the Spotify link code field
WiFiManagerParameter linkHint("<p>Paste the code from the Link Spotify page. "
                              "Leave it blank to keep the current one.</p>");
WiFiManagerParameter linkCode("spotify", "Spotify link code", "", 300);

void onPortalSave() {
  String code = linkCode.getValue();
  code.trim();
  if (code.length() < 20) return;   // blank or junk, keep what we have
  saveRefreshToken(code);
  spotifyRejected = false;
  accessToken = "";                 // use the new one straight away
  Serial.println("portal: new Spotify link code saved.");
}

void configurePortal(WiFiManager &wm) {
  static std::vector<const char *> menu = {"wifi", "param", "exit"};
  wm.setConfigPortalTimeout(180);   // if nobody configures in 3 min, carry on / reboot
  wm.setParamsPage(true);           // link code gets its own page, no WiFi re-entry needed
  wm.addParameter(&linkHint);
  wm.addParameter(&linkCode);
  wm.setSaveParamsCallback(onPortalSave);
  wm.setMenu(menu);
}

// wifi manager
void startWiFi() {
  WiFiManager wm;
  configurePortal(wm);
  wm.setAPCallback([](WiFiManager *) { showMessage("Join WiFi", "Vinyl-", "Setup"); });
  showMessage("Connecting");
  Serial.printf("Connecting to saved WiFi... if it can't, join \"%s\" on your phone.\n", AP_NAME);
  if (!wm.autoConnect(AP_NAME)) {
    Serial.println("WiFi setup timed out — restarting.");
    delay(1000);
    ESP.restart();
  }
  WiFi.setAutoReconnect(true);
  configTzTime(TIMEZONE, "pool.ntp.org", "time.google.com");   // sets the clock, then keeps it right in the background
  Serial.printf("WiFi connected. IP: %s\n", WiFi.localIP().toString().c_str());
}

// either button works: the side one, or BOOT if the back is off. both read LOW when pressed.
// the side one isn't on GPIO0, so holding it while plugging in can't trip download mode
bool setupButtonDown() {
  return digitalRead(SIDE_BTN) == LOW || digitalRead(BOOT_BTN) == LOW;
}

// the buttons get read in their own little task every 10 ms, so a quick tap still counts
// while loop() is stuck waiting on Spotify. it only raises these, loop() acts on them
std::atomic<bool> tapped{false}, held{false};

void buttonTask(void *) {
  bool down = false;              // settled state
  int  flips = 0;                 // reads in a row that disagree with it
  unsigned long downAt = 0;
  bool fired = false;             // the hold already went off for this press
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(10));
    bool raw = setupButtonDown();
    flips = (raw != down) ? flips + 1 : 0;
    if (flips >= 3) {             // steady for 30 ms, so contact bounce doesn't count
      down = raw;
      flips = 0;
      if (down) { downAt = millis(); fired = false; }
      else if (!fired && millis() - downAt < TAP_MAX_MS) tapped = true;
    }
    if (down && !fired && millis() - downAt >= HOLD_MS) { held = true; fired = true; }
  }
}

void setScreen(bool on) {
  screenOn = on;
  vinylSetBrightness(on ? BRIGHTNESS : 0);  // Spotify keeps updating behind it, so the cover's current when it's back
  Serial.printf("screen: %s\n", on ? "on" : "off");
}

void openSetupPortal() {
  Serial.printf("\nButton held 3s → opening setup portal \"%s\".\n", AP_NAME);
  Serial.println("Join that WiFi network on your phone to reconfigure.");
  if (!screenOn) setScreen(true);                   // she needs to see "Join WiFi"
  WiFiManager wm;
  configurePortal(wm);
  showMessage("Join WiFi", "Vinyl-", "Setup");
  wm.startConfigPortal(AP_NAME);                    // blocks until done/timeout
  Serial.println("Portal closed — resuming.");
  panel->clearScreen();                             // art redraws on the next poll
  accessToken = "";                                 // re-auth after any change
  tapped = false;                                   // presses while it was open don't count
  held = false;
}

void handleButtons() {
  if (held.exchange(false)) openSetupPortal();
  if (tapped.exchange(false)) setScreen(!screenOn);
}

bool refreshAccessToken() {
  WiFiClientSecure client; client.setInsecure();
  HTTPClient https;
  if (!https.begin(client, "https://accounts.spotify.com/api/token")) return false;
  https.addHeader("Content-Type", "application/x-www-form-urlencoded");
  // PKCE refresh: client id only, no client secret on the device
  int code = https.POST("grant_type=refresh_token&refresh_token=" + refreshToken +
                        "&client_id=" + String(SPOTIFY_CLIENT_ID));
  String payload = https.getString();
  https.end();
  if (code == 400 && payload.indexOf("invalid_grant") >= 0) {
    // revoked, password changed, or an old token. retrying won't help
    Serial.println("token: Spotify rejected the link code. Relink via the setup portal.");
    spotifyRejected = true;
    showMessage("Spotify", "needs", "relink");
    return false;
  }
  if (code != 200) { Serial.printf("token: HTTP %d — %s\n", code, payload.c_str()); return false; }
  JsonDocument doc;
  if (deserializeJson(doc, payload)) return false;
  accessToken = doc["access_token"].as<String>();
  int expiresIn = doc["expires_in"] | 3600;
  tokenExpiresAt = millis() + (unsigned long)(expiresIn - 60) * 1000UL;
  String rotated = doc["refresh_token"] | "";
  if (rotated.length() && rotated != refreshToken) {
    saveRefreshToken(rotated);      // the old one may stop working, so save right away
    Serial.println("token: Spotify rotated the refresh token, saved.");
  }
  Serial.printf("token: refreshed, valid ~%ds\n", expiresIn);
  return true;
}

void pollNowPlaying() {
  WiFiClientSecure client; client.setInsecure();
  HTTPClient https;
  if (!https.begin(client, "https://api.spotify.com/v1/me/player/currently-playing")) return;
  https.addHeader("Authorization", "Bearer " + accessToken);
  int code = https.GET();

  if (code == 200) {
    String payload = https.getString();
    JsonDocument filter;
    filter["is_playing"] = true;
    filter["item"]["name"] = true;
    filter["item"]["artists"][0]["name"] = true;
    filter["item"]["album"]["name"] = true;
    filter["item"]["album"]["images"][0]["url"] = true;   // [0] = applies to every image
    filter["item"]["album"]["images"][0]["height"] = true;
    JsonDocument doc;
    if (deserializeJson(doc, payload, DeserializationOption::Filter(filter))) { https.end(); return; }

    const char *track  = doc["item"]["name"]  | "(unknown)";
    const char *artist = doc["item"]["artists"][0]["name"] | "(unknown)";
    const char *album  = doc["item"]["album"]["name"] | "(unknown)";
    bool playing       = doc["is_playing"] | false;

    // Spotify gives 640/300/64px versions. the 64px one is too compressed for the text
    // to survive, so take the smallest that's at least 150px (the 300) and shrink it here
    const char *art = "";
    int best = 0;
    for (JsonObject img : doc["item"]["album"]["images"].as<JsonArray>()) {
      int h = img["height"] | 0;
      bool better = best == 0 || (h >= 150 && (best < 150 || h < best)) || (best < 150 && h > best);
      if (better) { best = h; art = img["url"] | ""; }
    }
    pendingArtUrl = art;
    if (playing) lastPlaying = millis();
    // no art = podcast or local file. Spotify can also report "paused" for ages, so that times out
    idle = pendingArtUrl == "" || (!playing && millis() - lastPlaying >= PAUSED_CLOCK_MS);
    digitalWrite(LED_PIN, playing ? HIGH : LOW);
    vinylSetPlaying(playing);
    Serial.println("╭──────── NOW PLAYING ────────");
    Serial.printf ("│ %s\n│ by %s\n│ album: %s  [%s]\n│ art: %s\n",
                   track, artist, album, playing ? "playing" : "paused", art);
    Serial.println("╰─────────────────────────────");
  } else if (code == 204) {
    digitalWrite(LED_PIN, LOW);
    vinylSetPlaying(false);
    Serial.println("Nothing playing — open Spotify and press play.");
    pendingArtUrl = "";
    idle = true;
  } else if (code == 401) {
    accessToken = "";             // force a refresh next loop
  } else {
    Serial.printf("nowplaying: HTTP %d\n", code);
  }
  https.end();
}

void setup() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  pinMode(BOOT_BTN, INPUT_PULLUP);
  pinMode(SIDE_BTN, INPUT_PULLUP);  // reads HIGH with nothing wired, so this is safe before the button's in
  delay(1000);
  Serial.println("\n=== Spotify Vinyl — display build ===");
  startPanel();                   // before WiFi, so its DMA buffers get memory first
  vinylBegin(panel);
  TJpgDec.setCallback(drawJpgBlock);
  prefs.begin("spotify", false);
  refreshToken = prefs.getString("refresh", "");
  Serial.printf("spotify: %s\n", refreshToken.length() ? "link code loaded from flash" : "not linked yet");
  Serial.printf("panel: up, free heap %u\n", ESP.getFreeHeap());
  showMessage("made with", "love,", "- z", 230, 90, 110);   // shown every power-up
  delay(4000);
  startWiFi();
  // started last so presses during the startup message or first WiFi setup don't pile up.
  // core 1 with the main loop, the record animation has core 0 to itself
  xTaskCreatePinnedToCore(buttonTask, "buttons", 2048, nullptr, 2, nullptr, 1);
}

void loop() {
  handleButtons();                                             // tap = screen on/off, hold 3s = setup
  if (WiFi.status() != WL_CONNECTED) { delay(500); return; }   // auto-reconnect handles it
  if (refreshToken == "" || spotifyRejected) {                 // nothing to do until relinked
    static bool told = false;
    if (!told && refreshToken == "") {
      Serial.println("spotify: not linked. Hold the side button 3s, join Vinyl-Setup, paste the code under Setup.");
      showMessage("Spotify", "not", "linked");
      told = true;
    }
    delay(50);
    return;
  }
  if (accessToken == "" || millis() > tokenExpiresAt) {
    if (!refreshAccessToken()) { delay(5000); return; }
  }
  if (millis() - lastPoll >= POLL_EVERY_MS) {
    lastPoll = millis();
    pollNowPlaying();
    // fetch art after the poll's connection is closed, so only one TLS session is open
    if (idle) {
      if (!clockShown) { vinylShowClock(); shownArtUrl = ""; clockShown = true; Serial.println("clock: on"); }
    } else if (pendingArtUrl != shownArtUrl) {
      showArt(pendingArtUrl);
    }
  }
}
