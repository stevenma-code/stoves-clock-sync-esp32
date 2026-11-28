// SPDX-License-Identifier: MIT
// Copyright (c) 2026 [YOUR NAME]
// Unofficial hobby project. Not affiliated with or endorsed by Stoves or Glen Dimplex.
// Provided as is, without warranty. Use at your own risk. See README.md and LICENSE.

/*
  Stoves cooker clock sync - with a first-time SETUP WEB PAGE
  ESP32 (ESP-WROOM-32) + NimBLE-Arduino 2.3.x + Arduino-ESP32 core 3.x

  FIRST RUN (no Wi-Fi saved yet)  ->  SETUP MODE
    The ESP32 creates a Wi-Fi network called "Stoves-Clock-Setup" (open by default).
    Join it with your phone; a setup page opens (or browse to http://192.168.4.1).
      1. Pick your home Wi-Fi and enter its password.
      2. Put the cooker timer in pairing mode and press "Pair with cooker".
         If the timer shows a 6-digit code, type it into the page.
      3. Press "Finish". The ESP32 restarts into normal mode.
    The on-board LED blinks quickly while in setup mode.

  NORMAL MODE
    Keeps the Bluetooth link to the cooker open (timer symbol solid) and writes the UK
    local time to it. Wi-Fi is OFF except for two short NTP syncs a day at 03:00 and 15:00.

  CHANGING THE WI-FI NETWORK
    Hold the BOOT button for 5 seconds while the ESP32 is running (the LED goes solid, then
    it restarts into setup mode). Your cooker pairing is kept; you only re-enter the Wi-Fi.
    NOTE: holding BOOT while *powering up* does not work on an ESP32 - that starts the
    programming mode instead.

  Packet written to the cooker (characteristic CBB1 of service CBBB):
      AD 58 00 00 00 00 00 00 HH MM SS 00

  Serial monitor (115200, Newline) in normal mode:
    s = write clock now   o = TEST +7 min   n = NTP resync now   p = status
    d = delete cooker pairing (then run setup again)   w = forget Wi-Fi and restart   r = reboot

  Libraries: "NimBLE-Arduino" by h2zero 2.3.x (NOT 3.x). WebServer, DNSServer, Preferences
  come with the ESP32 core. Board: "ESP32 Dev Module".
*/

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <time.h>
#include <esp_sntp.h>
#include <NimBLEDevice.h>

// ---------------- settings ----------------
const char* AP_SSID     = "Stoves-Clock-Setup";
const char* AP_PASSWORD = "";                 // "" = open network. For WPA2 use 8+ characters.

const char* TZ_UK = "GMT0BST,M3.5.0/1,M10.5.0";           // UK time with automatic BST

const int      NTP_HOURS[]     = {3, 15};                  // local hours for the NTP resync
const int      NTP_HOUR_COUNT  = 2;
const uint32_t NTP_RETRY_MS    = 10UL * 60UL * 1000UL;     // retry a failed sync after 10 min
const uint32_t WRITE_EVERY_MS  = 6UL * 60UL * 60UL * 1000UL;
const uint32_t SETTLE_MS       = 1500;
const uint32_t RETRY_MIN_MS    = 15UL * 1000UL;
const uint32_t RETRY_MAX_MS    = 5UL * 60UL * 1000UL;
const uint32_t BOOT_HOLD_MS    = 5000;

const int RESET_BTN_PIN = 0;                        // the BOOT button
const int LED_PIN  = 2;                        // on-board LED on most ESP32 dev boards

#define USE_SECURE_CONNECTIONS 0               // 0 = legacy pairing (worked), 1 = Secure Connections
// ------------------------------------------

static const NimBLEUUID SERVICE_UUID("CBBB");
static const NimBLEUUID CHAR_UUID("CBB1");

Preferences prefs;
WebServer   server(80);
DNSServer   dns;

bool   setupMode = false;
String g_ssid, g_pass;

// ---- BLE state ----
volatile bool linkUp        = false;
volatile bool passkeyWanted = false;
volatile bool authDone      = false;
volatile bool authOk        = false;
volatile bool ntpDone       = false;

NimBLEClient*               client = nullptr;
NimBLERemoteCharacteristic* chr    = nullptr;

// ---- setup-mode pairing state (shared with the web page) ----
enum PairStateId { PAIR_IDLE, PAIR_SCANNING, PAIR_CONNECTING, PAIR_PAIRING, PAIR_NEED_PIN, PAIR_PAIRED, PAIR_FAILED };
volatile int      pairState = PAIR_IDLE;
char              pairMsg[110] = "";
volatile bool     pinReady = false;
volatile uint32_t pinValue = 0;
TaskHandle_t      pairTaskHandle = nullptr;

// ---- setup-mode Wi-Fi test state ----
enum WifiStateId { WFS_IDLE, WFS_CONNECTING, WFS_OK, WFS_FAIL };
volatile int wifiState = WFS_IDLE;
String       pendSsid, pendPass;
uint32_t     wifiStart = 0;
String       scanJson  = "[]";

// ---- normal-mode timers ----
uint32_t lastWrite = 0, nextAttempt = 0, backoffMs = RETRY_MIN_MS, ntpRetryAt = 0;
bool     ntpRetryPending = false;
int      lastNtpKey = -1;
int      testOffsetMin = 0;

void dropLink();                               // defined further down

void setPair(int st, const char* msg) {
  snprintf(pairMsg, sizeof(pairMsg), "%s", msg);
  pairState = st;
}

// ================= BLE callbacks =================
class ClientCallbacks : public NimBLEClientCallbacks {
  void onConnect(NimBLEClient* c) override { Serial.println("BLE connected"); }
  void onDisconnect(NimBLEClient* c, int reason) override {
    linkUp = false;
    Serial.printf("BLE link lost (reason %d)\n", reason);
  }
  void onPassKeyEntry(NimBLEConnInfo& connInfo) override {
    Serial.println("Timer asked for a passkey");
    passkeyWanted = true;
  }
  void onAuthenticationComplete(NimBLEConnInfo& connInfo) override {
    authOk   = connInfo.isEncrypted();
    authDone = true;
    Serial.printf("Pairing %s (encrypted=%d, bonded=%d)\n",
                  authOk ? "OK" : "FAILED", connInfo.isEncrypted(), connInfo.isBonded());
  }
} clientCallbacks;

// ================= LED + BOOT button (own task, so it works during slow BLE/NTP steps) ===
void uiTask(void*) {
  uint32_t downSince = 0;
  uint32_t tick = 0;
  for (;;) {
    bool pressed = (digitalRead(RESET_BTN_PIN) == LOW);
    if (pressed) {
      if (!downSince) downSince = millis();
      digitalWrite(LED_PIN, HIGH);                                 // solid while holding
      if (millis() - downSince >= BOOT_HOLD_MS) {
        Serial.println("BOOT held 5 s - forgetting Wi-Fi settings and restarting into setup");
        prefs.remove("ssid");
        prefs.remove("pass");
        digitalWrite(LED_PIN, LOW);
        delay(300);
        ESP.restart();
      }
    } else {
      downSince = 0;
      if (setupMode)        digitalWrite(LED_PIN, (tick / 3) % 2);          // fast blink (~300 ms)
      else if (!linkUp)     digitalWrite(LED_PIN, (tick / 10) % 2);         // slow blink (~1 s)
      else                  digitalWrite(LED_PIN, LOW);                     // link up: LED off
    }
    tick++;
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// ================= time =================
bool timeValid() { return time(nullptr) > 1700000000; }
void ntpCb(struct timeval* tv) { ntpDone = true; }

bool connectWifiSTA(uint32_t timeoutMs) {
  if (WiFi.status() == WL_CONNECTED) return true;
  Serial.printf("Wi-Fi: connecting to %s ", g_ssid.c_str());
  WiFi.mode(WIFI_STA);
  WiFi.begin(g_ssid.c_str(), g_pass.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeoutMs) { delay(500); Serial.print("."); }
  bool ok = WiFi.status() == WL_CONNECTED;
  Serial.println(ok ? " ok" : " FAILED");
  return ok;
}

// Wi-Fi on, wait for a REAL fresh NTP sync, Wi-Fi off (Wi-Fi and Bluetooth share one radio).
bool resyncTime() {
  bool ok = false;
  if (connectWifiSTA(20000)) {
    ntpDone = false;
    sntp_set_time_sync_notification_cb(ntpCb);
    configTzTime(TZ_UK, "pool.ntp.org", "time.google.com");
    uint32_t t0 = millis();
    while (!ntpDone && millis() - t0 < 20000) delay(100);
    ok = ntpDone;
    Serial.println(ok ? "NTP sync ok" : "NTP sync FAILED");
  }
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(300);
  return ok;
}

// Called in normal mode: returns true if a resync is due now (03:00 / 15:00, or a retry).
bool ntpDue(uint32_t now, int& keyOut) {
  keyOut = -1;
  if (ntpRetryPending && (int32_t)(now - ntpRetryAt) >= 0) return true;
  if (!timeValid()) return false;
  struct tm lt; time_t tn = time(nullptr); localtime_r(&tn, &lt);
  int key = lt.tm_yday * 100 + lt.tm_hour;
  keyOut = key;
  for (int i = 0; i < NTP_HOUR_COUNT; i++)
    if (lt.tm_hour == NTP_HOURS[i] && key != lastNtpKey) return true;
  return false;
}

void runNtp(int key) {
  dropLink();
  bool ok = resyncTime();
  if (key < 0 && timeValid()) { struct tm lt; time_t tn = time(nullptr); localtime_r(&tn, &lt); key = lt.tm_yday * 100 + lt.tm_hour; }
  if (key >= 0) lastNtpKey = key;              // one attempt per scheduled hour
  ntpRetryPending = !ok;
  if (!ok) ntpRetryAt = millis() + NTP_RETRY_MS;
  nextAttempt = 0;
}

// ================= BLE link =================
void dropLink() {
  if (client) {
    if (client->isConnected()) client->disconnect();
    delay(300);
    NimBLEDevice::deleteClient(client);
    client = nullptr;
  }
  chr    = nullptr;
  linkUp = false;
}

// Encrypt the link. Re-uses a stored bond silently. webMode: ask for the passkey on the web page.
bool secureLink(bool webMode) {
  authDone = false; authOk = false; passkeyWanted = false; pinReady = false;
  if (!client->secureConnection(true)) { Serial.println("secureConnection() could not start"); return false; }
  uint32_t start = millis();
  while (!authDone && linkUp && millis() - start < (webMode ? 150000UL : 20000UL)) {
    if (passkeyWanted) {
      passkeyWanted = false;
      if (!webMode) { Serial.println("Timer wants a passkey - hold BOOT 5 s and run setup again"); return false; }
      setPair(PAIR_NEED_PIN, "The timer wants its 6-digit code. Type the number scrolling across the timer display.");
      uint32_t t0 = millis();
      while (!pinReady && linkUp && millis() - t0 < 90000UL) delay(50);
      if (!pinReady) return false;
      setPair(PAIR_PAIRING, "Checking the code...");
      NimBLEDevice::injectPassKey(client->getConnInfo(), pinValue);
    }
    delay(20);
  }
  return authDone && authOk && linkUp;
}

// Scan, connect, encrypt. wantChar: also look up CBB1 (normal mode).
bool connectCore(bool webMode, bool wantChar) {
  if (webMode) setPair(PAIR_SCANNING, "Looking for the cooker...");
  Serial.println("Scanning for cooker (service CBBB)...");
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  NimBLEScanResults results = scan->getResults(8000, false);

  const NimBLEAdvertisedDevice* found = nullptr;
  for (int i = 0; i < results.getCount(); i++) {
    const NimBLEAdvertisedDevice* d = results.getDevice(i);
    if (d->isAdvertisingService(SERVICE_UUID)) { found = d; break; }
  }
  if (!found) {
    Serial.println("Cooker not found");
    if (webMode) setPair(PAIR_FAILED, "Cooker not found. Check its Bluetooth symbol is flashing (hold Menu for 2 seconds) and try again.");
    return false;
  }
  Serial.printf("Found %s [%s]\n", found->getName().c_str(), found->getAddress().toString().c_str());

  if (webMode) setPair(PAIR_CONNECTING, "Found the cooker. Connecting...");
  client = NimBLEDevice::createClient();
  client->setClientCallbacks(&clientCallbacks, false);
  client->setConnectTimeout(15000);
  if (!client->connect(found, true, false, false)) {
    Serial.println("Connect failed");
    NimBLEDevice::deleteClient(client);
    client = nullptr;
    if (webMode) setPair(PAIR_FAILED, "Could not connect to the cooker. Wait a minute and try again.");
    return false;
  }
  linkUp = true;
  delay(SETTLE_MS);

  if (webMode) setPair(PAIR_PAIRING, "Pairing...");
  if (!secureLink(webMode)) {
    Serial.println("Pairing/encryption failed");
    if (webMode) setPair(PAIR_FAILED, "Pairing did not complete. Clear the timer's old pairings (hold Menu and + for 5 seconds), start pairing mode again, and retry.");
    return false;
  }
  if (wantChar) {
    NimBLERemoteService* svc = client->getService(SERVICE_UUID);
    chr = svc ? svc->getCharacteristic(CHAR_UUID) : nullptr;
    if (!chr) { Serial.println("Service/characteristic not found"); return false; }
  }
  return true;
}

bool writeClock() {
  if (!linkUp || !chr) { Serial.println("No link"); return false; }
  if (!timeValid())    { Serial.println("No valid time yet - not writing"); return false; }
  time_t now = time(nullptr) + (time_t)testOffsetMin * 60;
  testOffsetMin = 0;
  struct tm t; localtime_r(&now, &t);
  uint8_t pkt[12] = {0xAD, 0x58, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                     (uint8_t)t.tm_hour, (uint8_t)t.tm_min, (uint8_t)t.tm_sec, 0x00};
  Serial.printf("Writing clock %02d:%02d:%02d ... ", t.tm_hour, t.tm_min, t.tm_sec);
  bool ok = chr->writeValue(pkt, sizeof(pkt), true);
  Serial.println(ok ? "write OK" : "write FAILED");
  return ok;
}

// ================= setup mode: pairing task =================
void pairTask(void*) {
  if (connectCore(true, false)) setPair(PAIR_PAIRED, "Paired. The cooker accepted the pairing.");
  else if (pairState != PAIR_FAILED) setPair(PAIR_FAILED, "Pairing failed. Try again.");
  dropLink();
  pairTaskHandle = nullptr;
  vTaskDelete(NULL);
}

// ================= setup mode: web page =================
const char PAGE[] PROGMEM = R"HTML(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Stoves Clock Setup</title>
<style>
:root{--bg:#f4f1ec;--card:#fff;--ink:#222;--mut:#6b6b6b;--acc:#b5361f;--ok:#1f7a3d;--bad:#b00020;--line:#ddd}
@media(prefers-color-scheme:dark){:root{--bg:#161616;--card:#222;--ink:#eee;--mut:#9a9a9a;--acc:#e0573b;--ok:#59c47f;--bad:#ff6b81;--line:#3a3a3a}}
[hidden]{display:none!important}
body{margin:0;background:var(--bg);color:var(--ink);font:16px/1.45 system-ui,sans-serif}
main{max-width:30rem;margin:0 auto;padding:16px}
h1{font-size:1.3rem;margin:8px 0 16px}
.card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:14px;margin:0 0 14px}
.card h2{font-size:1.05rem;margin:0 0 6px}
p{margin:.3rem 0}
label{display:block;margin:10px 0 4px;color:var(--mut);font-size:.9rem}
input{width:100%;box-sizing:border-box;padding:10px;font-size:1rem;border:1px solid var(--line);border-radius:8px;background:var(--bg);color:var(--ink)}
button{margin:12px 8px 0 0;padding:11px 16px;font-size:1rem;border:0;border-radius:8px;background:var(--acc);color:#fff;cursor:pointer}
button.sec{background:transparent;color:var(--ink);border:1px solid var(--line)}
button:disabled{opacity:.45}
.st{margin-top:10px;font-weight:600}
.ok{color:var(--ok)}.bad{color:var(--bad)}.mut{color:var(--mut);font-weight:400}
ol{padding-left:1.2rem;margin:.4rem 0}
</style></head><body><main>
<h1>Stoves cooker clock sync</h1>

<section class="card"><h2>1. Home Wi-Fi</h2>
<p class="mut">Used twice a day (03:00 and 15:00) to fetch the time. 2.4 GHz networks only.</p>
<label for="ssid">Network name</label>
<input id="ssid" list="nets" autocomplete="off" autocapitalize="none" spellcheck="false">
<datalist id="nets"></datalist>
<label for="pw">Password</label>
<input id="pw" type="password" autocomplete="off">
<button id="wbtn">Save and test</button><button class="sec" id="rbtn">Rescan</button>
<div class="st" id="wst"></div></section>

<section class="card"><h2>2. Cooker pairing</h2>
<ol>
<li>On the timer, clear old pairings: hold <b>Menu</b> and <b>+</b> for 5 seconds.</li>
<li>Start pairing mode: hold <b>Menu</b> for 2 seconds until the Bluetooth symbol flashes.</li>
<li>Press <b>Pair with cooker</b> below.</li></ol>
<button id="pbtn">Pair with cooker</button><button class="sec" id="fbtn">Forget pairing</button>
<div id="pinbox" hidden><label for="pin">6-digit code from the timer display</label>
<input id="pin" inputmode="numeric" maxlength="6" autocomplete="off"><button id="sbtn">Send code</button></div>
<div class="st" id="bst"></div></section>

<section class="card"><h2>3. Finish</h2>
<p class="mut">The ESP32 restarts, keeps the cooker clock right, and turns Wi-Fi off except for the two daily time checks.</p>
<button id="fin" disabled>Finish and restart</button></section>
</main><script>
const $=id=>document.getElementById(id);
async function post(u,d){try{const r=await fetch(u,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:new URLSearchParams(d||{})});return r.ok}catch(e){return false}}
async function loadScan(){try{const a=await (await fetch('/scan')).json();const dl=$('nets');dl.textContent='';a.forEach(s=>{const o=document.createElement('option');o.value=s;dl.appendChild(o)})}catch(e){}}
$('wbtn').onclick=async()=>{const s=$('ssid').value.trim();if(!s){$('wst').textContent='Enter the network name.';return}
 $('wst').className='st mut';$('wst').textContent='Connecting...';await post('/wifi',{ssid:s,pw:$('pw').value})};
$('rbtn').onclick=async()=>{$('wst').className='st mut';$('wst').textContent='Scanning...';await post('/rescan');await loadScan();$('wst').textContent=''};
$('pbtn').onclick=()=>post('/pair');
$('sbtn').onclick=()=>{const p=$('pin').value.trim();if(p.length===6)post('/pin',{pin:p})};
$('fbtn').onclick=()=>{if(confirm('Forget the cooker pairing stored in this device?'))post('/forget')};
$('fin').onclick=async()=>{if(await post('/finish')){document.body.innerHTML='<main><h1>All done</h1><p>The ESP32 is restarting and will now keep the cooker clock right. You can close this page.</p></main>'}};
const WT={idle:'',connecting:'Connecting... if this page stops responding, rejoin the Stoves-Clock-Setup network and reload; the result is kept.',ok:'Connected and saved.',fail:'Could not connect. Check the name and password.'};
async function tick(){try{const s=await (await fetch('/status')).json();
 const w=$('wst');
 if(s.wifi.state==='ok'||(s.wifi.state==='idle'&&s.hasWifi)){w.className='st ok';w.textContent='Saved: '+s.wifi.ssid}
 else{w.className='st '+(s.wifi.state==='fail'?'bad':'mut');w.textContent=WT[s.wifi.state]||''}
 const b=$('bst');const bs=s.ble.state;
 if(bs==='idle'){b.className='st '+(s.bonds>0?'ok':'mut');b.textContent=s.bonds>0?'A cooker pairing is stored.':''}
 else{b.className='st '+(bs==='paired'?'ok':bs==='failed'?'bad':'mut');b.textContent=s.ble.msg}
 const busy=['scanning','connecting','pairing','need_pin'].includes(bs);
 $('pbtn').disabled=busy;$('pinbox').hidden=bs!=='need_pin';
 $('fin').disabled=!(s.hasWifi&&s.bonds>0)||busy;
}catch(e){}}
loadScan();tick();setInterval(tick,1200);
</script></body></html>)HTML";

String jsonEsc(const String& s) {
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if ((uint8_t)c < 0x20) { o += ' '; }
    else o += c;
  }
  return o;
}

String buildScanJson() {
  int n = WiFi.scanNetworks(false, false);
  String out = "[";
  bool first = true;
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;
    bool dup = false;
    for (int j = 0; j < i; j++) if (WiFi.SSID(j) == s) { dup = true; break; }
    if (dup) continue;
    if (!first) out += ',';
    out += '"';
    out += jsonEsc(s);
    out += '"';
    first = false;
  }
  out += ']';
  WiFi.scanDelete();
  return out;
}

void sendRedirect() {
  server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
  server.send(302, "text/plain", "");
}

void handleStatus() {
  static const char* ws[] = {"idle", "connecting", "ok", "fail"};
  static const char* ps[] = {"idle", "scanning", "connecting", "pairing", "need_pin", "paired", "failed"};
  String saved = prefs.getString("ssid", "");
  String shown = saved.length() ? saved : pendSsid;
  String j = "{\"wifi\":{\"state\":\"";
  j += ws[wifiState];
  j += "\",\"ssid\":\"" + jsonEsc(shown) + "\"},\"ble\":{\"state\":\"";
  j += ps[pairState];
  j += "\",\"msg\":\"" + jsonEsc(String(pairMsg)) + "\"},\"bonds\":";
  j += String(NimBLEDevice::getNumBonds());
  j += ",\"hasWifi\":";
  j += saved.length() ? "true" : "false";
  j += "}";
  server.send(200, "application/json", j);
}

void wifiTestLoop() {
  if (wifiState != WFS_CONNECTING) return;
  if (WiFi.status() == WL_CONNECTED) {
    prefs.putString("ssid", pendSsid);
    prefs.putString("pass", pendPass);
    wifiState = WFS_OK;
    WiFi.disconnect(false);
  } else if (millis() - wifiStart > 25000) {
    wifiState = WFS_FAIL;
    WiFi.disconnect(false);
  }
}

void startSetupServer() {
  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html", PAGE); });
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/scan", HTTP_GET, []() { server.send(200, "application/json", scanJson); });
  server.on("/rescan", HTTP_POST, []() { scanJson = buildScanJson(); server.send(200, "text/plain", "ok"); });
  server.on("/wifi", HTTP_POST, []() {
    String s = server.arg("ssid"), p = server.arg("pw");
    if (s.length() == 0) { server.send(400, "text/plain", "ssid"); return; }
    pendSsid = s; pendPass = p;
    WiFi.disconnect(false);
    WiFi.begin(pendSsid.c_str(), pendPass.c_str());
    wifiState = WFS_CONNECTING; wifiStart = millis();
    server.send(200, "text/plain", "ok");
  });
  server.on("/pair", HTTP_POST, []() {
    if (pairTaskHandle == nullptr) {
      setPair(PAIR_SCANNING, "Looking for the cooker...");
      pinReady = false;
      xTaskCreate(pairTask, "pair", 8192, NULL, 1, &pairTaskHandle);
    }
    server.send(200, "text/plain", "ok");
  });
  server.on("/pin", HTTP_POST, []() {
    String p = server.arg("pin");
    if (p.length() == 6) { pinValue = (uint32_t)p.toInt(); pinReady = true; }
    server.send(200, "text/plain", "ok");
  });
  server.on("/forget", HTTP_POST, []() {
    if (pairTaskHandle == nullptr) { NimBLEDevice::deleteAllBonds(); setPair(PAIR_IDLE, ""); }
    server.send(200, "text/plain", "ok");
  });
  server.on("/finish", HTTP_POST, []() {
    if (prefs.getString("ssid", "").length() == 0 || NimBLEDevice::getNumBonds() == 0) {
      server.send(400, "text/plain", "not ready"); return;
    }
    server.send(200, "text/plain", "ok");
    delay(1500);
    ESP.restart();
  });
  server.onNotFound(sendRedirect);           // captive-portal: send everything to the setup page
  server.begin();
}

void startSetupMode() {
  setupMode = true;
  Serial.println("SETUP MODE: join the Wi-Fi network \"" + String(AP_SSID) + "\" and open http://192.168.4.1");
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(200);
  scanJson = buildScanJson();                 // scan first, before the access point is up
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID, strlen(AP_PASSWORD) ? AP_PASSWORD : nullptr);
  delay(300);
  dns.start(53, "*", WiFi.softAPIP());
  startSetupServer();
}

// ================= normal mode =================
void printStatus() {
  struct tm t; time_t now = time(nullptr); localtime_r(&now, &t);
  Serial.printf("Status: link=%s time=%02d:%02d:%02d valid=%d bonds=%d wifi=%s\n",
                linkUp ? "UP" : "down", t.tm_hour, t.tm_min, t.tm_sec, timeValid(),
                NimBLEDevice::getNumBonds(), g_ssid.c_str());
}

void startNormalMode() {
  setupMode = false;
  Serial.println("NORMAL MODE");
  printStatus();
  int key = -1;
  runNtp(key);                                // get the time now (also sets the retry if it fails)
}

void normalLoop() {
  if (Serial.available()) {
    char c = Serial.read();
    if (c == 's') { if (linkUp) { if (writeClock()) lastWrite = millis(); else dropLink(); } else nextAttempt = 0; }
    else if (c == 'o') { testOffsetMin = 7; Serial.println("TEST: sending time +7 min"); if (writeClock()) lastWrite = millis(); }
    else if (c == 'n') { runNtp(-1); }
    else if (c == 'p') { printStatus(); }
    else if (c == 'd') { dropLink(); Serial.println(NimBLEDevice::deleteAllBonds() ? "Pairing deleted" : "Delete failed"); }
    else if (c == 'w') { prefs.remove("ssid"); prefs.remove("pass"); Serial.println("Wi-Fi forgotten, restarting"); delay(300); ESP.restart(); }
    else if (c == 'r') { ESP.restart(); }
  }

  uint32_t now = millis();
  if (client && !linkUp) dropLink();

  int key;
  if (ntpDue(now, key)) { runNtp(key); return; }

  if (!linkUp) {
    if ((int32_t)(now - nextAttempt) >= 0) {
      if (connectCore(false, true) && writeClock()) {
        lastWrite = millis();
        backoffMs = RETRY_MIN_MS;
        Serial.println("Clock set - holding the link open");
      } else {
        dropLink();
        nextAttempt = millis() + backoffMs;
        Serial.printf("Retrying in %lu s\n", (unsigned long)(backoffMs / 1000UL));
        backoffMs *= 2;
        if (backoffMs > RETRY_MAX_MS) backoffMs = RETRY_MAX_MS;
      }
    }
  } else if (now - lastWrite >= WRITE_EVERY_MS) {
    if (writeClock()) lastWrite = millis(); else dropLink();
  }
  delay(50);
}

// ================= Arduino =================
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\nStoves clock sync starting");
  pinMode(RESET_BTN_PIN, INPUT_PULLUP);
  pinMode(LED_PIN, OUTPUT);

  prefs.begin("stovesclk", false);
  g_ssid = prefs.getString("ssid", "");
  g_pass = prefs.getString("pass", "");

  NimBLEDevice::init("clock-sync");
  NimBLEDevice::setSecurityAuth(true, true, USE_SECURE_CONNECTIONS);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_KEYBOARD_ONLY);

  setupMode = (g_ssid.length() == 0);
  xTaskCreate(uiTask, "ui", 3072, NULL, 1, NULL);

  if (setupMode) startSetupMode();
  else           startNormalMode();
}

void loop() {
  if (setupMode) {
    dns.processNextRequest();
    server.handleClient();
    wifiTestLoop();
    delay(2);
  } else {
    normalLoop();
  }
}
