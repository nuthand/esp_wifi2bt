// portal.h -- setup portal. While the device has no WiFi settings (first start), or when asked to
// (BOOT button held for 10 s, or "cfg setup"), it opens its own WiFi network named like the device
// ("esp-wifi2bt-a1b2c3") and serves one page where WiFi and MQTT are entered. Phones and laptops
// open that page by themselves (captive portal).
//
// It runs before the stream buffers and Bluetooth are set up, so it has the whole heap to itself.
// The network is open; secrets that are already saved are never sent to the page. When it was
// opened on a device that already has settings it closes by itself after 10 minutes.
//
// New WiFi settings are saved as "not verified yet". On the next boot the device must connect within
// 30 s, otherwise it comes back here with a hint (see setup() in main.cpp).
//
// Include from main.cpp only, after config.h (everything is static).
#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include "config.h"

static WebServer* g_web = nullptr;
static String     g_ssidOptions;     // <option> elements for the network name suggestions
static String     g_msg;             // message above the form (HTML built here, values escaped)
static bool       g_done = false;
static uint32_t   g_doneAt = 0;
static void     (*g_portalRoutes)() = nullptr;   // extra pages (the firmware upload of ota.h), set by main.cpp

static String htmlEsc(const char* s) {
  String o;
  for (; *s; s++) {
    switch (*s) {
      case '&':  o += "&amp;";  break;
      case '<':  o += "&lt;";   break;
      case '>':  o += "&gt;";   break;
      case '"':  o += "&quot;"; break;
      case '\'': o += "&#39;";  break;
      default:   o += *s;
    }
  }
  return o;
}

static String portalHead() {
  String h = F("<!doctype html><html><head><meta charset=utf-8>"
               "<meta name=viewport content='width=device-width,initial-scale=1'>"
               "<title>ESP Bluetooth Audio Streamer setup</title><style>"
               "body{font-family:system-ui,sans-serif;max-width:30em;margin:1em auto;padding:0 1em}"
               "label{display:block;margin-top:.8em;font-weight:600}"
               "input{width:100%;box-sizing:border-box;padding:.5em;font-size:1em}"
               "small{color:#666;font-weight:400}button{margin-top:1.2em;padding:.7em 1.2em;font-size:1em}"
               ".pw{display:flex;gap:.5em}.pw button{margin:0;padding:0 .8em;min-width:4.5em}progress{width:100%;height:1.2em}"
               ".msg{background:#fff3cd;padding:.6em;border-radius:4px}h1{font-size:1.3em}h2{font-size:1.1em;margin-top:1.4em}"
               "</style></head><body><h1>ESP Bluetooth Audio Streamer setup</h1><p>Device <b>");
  h += devId;
  h += "</b>, firmware ";
  h += FW_VERSION;
  h += "</p>";
  return h;
}

// A Show/Hide button next to every password field. It only shows what is being typed: a saved password is never sent to
// the page. Added by the script itself, so that the form also works in a browser without JavaScript.
static const char PORTAL_PW_JS[] =
  "<script>[].forEach.call(document.querySelectorAll('input[type=password]'),function(i){"
  "var s=document.createElement('span'),b=document.createElement('button');"
  "s.className='pw';b.type='button';b.textContent='Show';b.setAttribute('aria-label','Show or hide the password');"
  "i.parentNode.insertBefore(s,i);s.appendChild(i);s.appendChild(b);"
  "b.onclick=function(){var h=i.type=='password';i.type=h?'text':'password';b.textContent=h?'Hide':'Show'}})</script>";

// The firmware upload page. With JavaScript the file is sent in the background with a progress bar, without it the
// browser sends the form itself. The answer of the POST is a whole page in both cases.
static String portalUpdateForm() {
  String h = portalHead();
  h += F("<h2>Update the firmware</h2><p>Choose a firmware file (<code>.bin</code>) and send it. The settings are kept. "
         "The upload takes about a minute; the device restarts when it is done.</p>"
         "<form id=f method=post action=/update enctype=multipart/form-data>"
         "<input type=file name=fw accept=.bin required><button id=b type=submit>Upload and restart</button></form>"
         "<div id=p hidden><progress id=g max=100 value=0></progress><p id=t role=status></p></div>"
         "<p><a id=k href=/>Back to the settings</a></p>"
         "<script>(function(){var d=document,e=function(i){return d.getElementById(i)};"
         "if(!window.FormData||!window.XMLHttpRequest)return;"
         "e('f').onsubmit=function(v){v.preventDefault();"
         "var x=new XMLHttpRequest(),w,o=0,data=new FormData(e('f'));"
         "function busy(y){e('b').disabled=y;e('k').hidden=y}"
         "function fail(){if(o)return;o=1;clearTimeout(w);x.abort();busy(false);"
         "e('t').textContent='The connection to the device was lost. If its setup network is gone, it may be restarting with the new firmware. "
         "Otherwise join the setup network again and upload the file once more.'}"
         "function alive(){clearTimeout(w);w=setTimeout(fail,30000)}"         // 30 s without any progress
         "busy(true);e('p').hidden=false;e('g').value=0;e('t').textContent='Uploading\u2026';alive();"
         "x.upload.onprogress=function(q){alive();if(!q.lengthComputable)return;"
         "var n=Math.floor(q.loaded*100/q.total);e('g').value=n;"
         "e('t').textContent=n<100?'Uploading\u2026 '+n+'%':'Checking and installing\u2026'};"
         "x.onload=function(){if(o)return;o=1;clearTimeout(w);d.open();d.write(x.responseText);d.close()};"
         "x.onerror=fail;x.open('POST','/update');x.send(data)}})()</script></body></html>");
  return h;
}

static String portalForm() {
  String h = portalHead();
  if (g_msg.length()) { h += "<p class=msg>"; h += g_msg; h += "</p>"; }
  h += F("<form method=post action=/save><h2>WiFi</h2>"
         "<label>Network name<input name=ssid list=nets required maxlength=32 value=\"");
  h += htmlEsc(cfg.wifiSsid);
  h += F("\"></label><datalist id=nets>");
  h += g_ssidOptions;
  h += F("</datalist><label>Password <small>(leave empty to keep the saved one, or for an open network)</small>"
         "<input name=wpass type=password maxlength=64 autocomplete=off></label>"
         "<h2>MQTT broker</h2><label>Host name or IP address"
         "<input name=mhost required maxlength=63 value=\"");
  h += htmlEsc(cfg.mqttHost);
  h += F("\"></label><label>Port<input name=mport type=number min=1 max=65535 required value=\"");
  h += String((unsigned)cfg.mqttPort);
  h += F("\"></label><label>User name <small>(leave empty if the broker needs none)</small>"
         "<input name=muser maxlength=32 autocomplete=off value=\"");
  h += htmlEsc(cfg.mqttUser);
  h += F("\"></label><label>Password <small>(leave empty to keep the saved one; enter it again if you change the host, port or user name)</small>"
         "<input name=mpass type=password maxlength=64 autocomplete=off></label>"
         "<h2>Home Assistant</h2><label>Device name <small>(optional. Name the place, not the speaker, for example Study or Living room: the speaker can change, this name stays. Letters, digits, space - _ . only. Choose it now: Home Assistant fixes the entity ids when the device is first announced, a later change only renames what is shown)</small>"
         "<input name=name maxlength=32 placeholder=\"Living room\" value=\"");
  h += htmlEsc(cfg.name);
  h += F("\"></label><label style='font-weight:400'><input type=checkbox name=disc value=1 style='width:auto' ");
  if (cfg.discovery) h += "checked";
  h += F("> Announce the entities to Home Assistant automatically (MQTT discovery)</label>"
         "<h2>Advanced</h2><label>MQTT topic prefix <small>(topics are prefix/device/...)</small>"
         "<input name=prefix maxlength=31 value=\"");
  h += htmlEsc(cfg.prefix);
  h += F("\"></label><button type=submit>Save and restart</button></form>");
  if (g_portalRoutes) h += F("<h2>Firmware</h2><p><a href=/update>Update the firmware from a .bin file</a></p>");
  h += PORTAL_PW_JS;
  h += F("</body></html>");
  return h;
}

static void portalSendForm(int code) { g_web->send(code, "text/html", portalForm()); }

static void portalSave() {
  auto txt = [](const char* n) { String v = g_web->arg(n); v.trim(); return v; };
  String ssid = txt("ssid"), mhost = txt("mhost"), mport = txt("mport"), muser = txt("muser"), prefix = txt("prefix"), name = txt("name");
  String wpass = g_web->arg("wpass"), mpass = g_web->arg("mpass");       // passwords are taken as typed

  // an empty password keeps the saved one, as long as what it belongs to did not change
  if (wpass.length() == 0 && ssid == cfg.wifiSsid) wpass = cfg.wifiPass;
  // The MQTT password belongs to the broker as well as to the user: otherwise anyone who joins this open network could
  // enter a host of their own and be sent the saved password.
  const bool sameBroker = mhost == cfg.mqttHost && mport.toInt() == (long)cfg.mqttPort && muser == cfg.mqttUser;
  const bool needPass = mpass.length() == 0 && !sameBroker && muser.length() > 0 && cfg.mqttPass[0];
  if (mpass.length() == 0 && sameBroker) mpass = cfg.mqttPass;
  if (prefix.length() == 0) prefix = "esp_wifi2bt";

  const char* err = nullptr;
  long port = mport.toInt();
  if (ssid.length() == 0 || ssid.length() > 32)                err = "Enter the WiFi network name (up to 32 characters).";
  else if (wpass.length() > 64)                                err = "The WiFi password is too long (up to 64 characters).";
  else if (mhost.length() == 0 || mhost.length() > 63)         err = "Enter the MQTT host name or IP address.";
  else if (port < 1 || port > 65535)                           err = "The MQTT port must be between 1 and 65535.";
  else if (needPass)                                           err = "The MQTT host, port or user name changed: enter the MQTT password again.";
  else if (muser.length() > 32 || mpass.length() > 64)         err = "The MQTT user name or password is too long.";
  else if (!cfgPrefixOk(prefix.c_str()))                       err = "The topic prefix may only contain letters, digits, _ - and /, with no / at the start or end.";
  else if (!cfgNameOk(name.c_str()))                           err = "The device name may only contain letters, digits, spaces, - _ and . (up to 32 characters).";
  if (err) { g_msg = htmlEsc(err); portalSendForm(400); return; }

  cfgSet("wifi_ssid", ssid.c_str());          // marks the WiFi settings as "not verified yet"
  cfgSet("wifi_pass", wpass.c_str());
  cfgSet("mqtt_host", mhost.c_str());
  cfgSet("mqtt_port", mport.c_str());
  cfgSet("mqtt_user", muser.c_str());
  cfgSet("mqtt_pass", mpass.c_str());
  cfgSet("prefix",    prefix.c_str());
  cfgSet("name",      name.c_str());
  cfgSet("discovery", g_web->hasArg("disc") ? "1" : "0");
  cfgSetFlag("portal", 0);
  cfgSetFlag("perr", 0);

  String h = portalHead();
  h += "<p class=msg>Saved. The device restarts now and connects to <b>";
  h += htmlEsc(cfg.wifiSsid);
  h += "</b>. If it cannot connect within about 30 seconds, or cannot reach the MQTT broker within about 2 minutes, it "
       "opens this setup network again.</p>"
       "<p>You can close this page and join your normal WiFi again.</p></body></html>";
  g_web->send(200, "text/html", h);
  g_done = true;
  g_doneAt = millis();
}

static void portalRedirect() {                // every other address: back to the form (captive portal)
  g_web->sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
  g_web->send(302, "text/plain", "Setup page: http://192.168.4.1/");
}

// Never returns: it ends with a restart. idleHook runs about every 2 ms (used for the serial console).
static void portalRun(void (*idleHook)()) {
  g_msg = "";
  const uint8_t perr = cfgFlag("perr", 0);
  if (perr == 1) {
    g_msg = "The last attempt to connect to <b>" + htmlEsc(cfg.wifiSsid) +
            "</b> failed. Check the network name and the password.";
  } else if (perr == 2) {
    g_msg = "The WiFi connection worked, but the MQTT broker <b>" + htmlEsc(cfg.mqttHost) + ":" + String(cfg.mqttPort) +
            "</b> was not reached. Check the host, the port, the user name and the password.";
  }

  // look for networks first (name suggestions), then switch to access point mode
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);
  int found = WiFi.scanNetworks();
  g_ssidOptions = "";
  String seen = "|";
  int added = 0;
  for (int i = 0; i < found && added < 15; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0 || seen.indexOf("|" + s + "|") >= 0) continue;
    seen += s + "|";
    g_ssidOptions += "<option value=\"" + htmlEsc(s.c_str()) + "\">";
    added++;
  }
  WiFi.scanDelete();

  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
  WiFi.softAP(devId);                          // open network, see the note at the top

  DNSServer dns;
  dns.start(53, "*", WiFi.softAPIP());
  WebServer web(80);
  g_web = &web;
  web.on("/", HTTP_GET, []() { portalSendForm(200); });
  web.on("/save", HTTP_POST, portalSave);
  if (g_portalRoutes) g_portalRoutes();
  web.onNotFound(portalRedirect);
  web.begin();

  Serial.printf("Setup portal: join the WiFi network \"%s\" and open http://192.168.4.1/\n", devId);
  const bool autoClose = cfg.wifiSsid[0] != 0;   // opened on purpose on a configured device: do not stay forever
  const uint32_t t0 = millis();
  while (true) {
    dns.processNextRequest();
    web.handleClient();
    if (idleHook) idleHook();
    if (g_done && millis() - g_doneAt > 1500) { delay(100); ESP.restart(); }
    if (autoClose && millis() - t0 > 600000UL) {
      Serial.println("Setup portal: nothing saved for 10 minutes, restarting");
      ESP.restart();
    }
    delay(2);
  }
}
