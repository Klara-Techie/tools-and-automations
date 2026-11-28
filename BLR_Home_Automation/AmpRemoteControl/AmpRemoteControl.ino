#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_system.h>

#include "config.h"
#include "AudioControl.h"
#include "DecoderControl.h"
#include "HomeNetwork.h"
#include "KnobLights.h"
#include "PresetManager.h"
#include "StateJson.h"
#include "WebPageGz.h"

AudioControl audio;
DecoderControl decoder;
static_assert(!kDecoderEnabled ||
              (KNOB_LED_PIN != kDecoderAPin && KNOB_LED_PIN != kDecoderBPin &&
               KNOB_LED_PIN != kDecoderDolbyPin && KNOB_LED_PIN != kDecoderDtsPin &&
               KNOB_LED_PIN != kDecoderPcmPin), "Decoder GPIO conflicts with knob lighting");
HomeNetwork homeNetwork;
PresetManager presets;
KnobLights knobLights;
Preferences storage;
WebServer server(80);
String token;
String warning;
uint32_t revision = 0;
uint32_t changedAt = 0;
bool dirty = false;
bool audioFault = false;
String audioWarning;
String presetWarning;
String lastNetworkStatus;

void saveIfDue();

String randomHex(size_t bytes) {
  static const char digits[] = "0123456789abcdef";
  String result;
  for (size_t i = 0; i < bytes; ++i) {
    uint8_t value;
    esp_fill_random(&value, 1);
    result += digits[value >> 4];
    result += digits[value & 15];
  }
  return result;
}

void reply(int code, const char *type, const String &body) {
  const String path = server.uri();
  if (code >= 400 && server.method() == HTTP_POST &&
      (path == "/api/state" || path == "/api/presets" || path == "/api/knob-lights" ||
       path == "/api/decoder")) {
    Serial.printf("[WARN] Action %s: HTTP %d\n", path.c_str(), code);
  }
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("X-Content-Type-Options", "nosniff");
  server.sendHeader("X-Frame-Options", "DENY");
  server.send(code, type, body);
}

bool validHost() {
  const String host = server.header("Host");
  const String ap = WiFi.softAPIP().toString();
  if (host == ap || host == ap + ":80") return true;
  if (WiFi.status() == WL_CONNECTED) {
    const String home = WiFi.localIP().toString();
    if (host == home || host == home + ":80") return true;
  }
  Serial.println("[WARN] Rejected request with invalid Host header");
  return false;
}

bool authorized() {
  return validHost() && server.header("X-Receiver-Token") == token;
}

bool buildState(String &body) {
  DynamicJsonDocument doc(8192);
  doc["revision"] = revision;
  doc["token"] = token;
  String combinedWarning = audioWarning;
  if (presetWarning.length()) {
    if (combinedWarning.length()) combinedWarning += " ";
    combinedWarning += presetWarning;
  }
  if (warning.length()) {
    if (combinedWarning.length()) combinedWarning += " ";
    combinedWarning += warning;
  }
  doc["warning"] = combinedWarning;
  doc["pendingSave"] = dirty;
  doc["ramping"] = audio.isRamping();
  doc["homeStatus"] = homeNetwork.status();
  doc["homeConfigured"] = homeNetwork.configured();
  doc["homeAddress"] = WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : "";
  doc["masterUrl"] = String("http://") + MASTER_IP.toString() + "/";
  JsonObject decoderState = doc.createNestedObject("decoder");
  decoderState["available"] = decoder.ready();
  decoderState["source"] = DecoderControl::sourceName(decoder.source());
  decoderState["format"] = decoder.format();
  decoderState["settling"] = decoder.settling();
  JsonObject lights = doc.createNestedObject("knobLights");
  lights["available"] = knobLights.ready();
  lights["on"] = knobLights.settings().on;
  lights["color"] = "#" + knobColorHex(knobLights.settings().color);
  lights["brightness"] = knobLights.settings().brightness;
  lights["pattern"] = KNOB_PATTERNS[knobLights.settings().pattern];
  JsonArray presetNames = doc.createNestedArray("presets");
  for (unsigned i = 0; i < presets.count(); ++i) presetNames.add(presets.at(i).name);
  writeState(doc.createNestedObject("state"), audio.state());
  JsonArray channels = doc.createNestedArray("transmitted");
  for (const fr6311::Channel &channel : audio.transmitted().channels) {
    JsonObject item = channels.createNestedObject();
    item["attenuation"] = channel.attenuation;
    item["muted"] = channel.muted;
  }
  if (doc.overflowed()) return false;
  body.reserve(measureJson(doc) + 1);
  serializeJson(doc, body);
  return true;
}

// Mutating requests reply with the new state so the page needs no follow-up GET.
void sendState() {
  String body;
  if (!buildState(body)) {
    reply(500, "text/plain", "State response exceeds available memory");
    return;
  }
  reply(200, "application/json", body);
}

void handleState() {
  if (!validHost()) {
    reply(403, "text/plain", "Invalid host");
    return;
  }
  sendState();
}

void handleKnobLights() {
  if (!authorized()) { reply(403, "text/plain", "Not authorized"); return; }
  if (!knobLights.ready()) { reply(409, "text/plain", "Knob LEDs not configured"); return; }
  KnobLightSettings settings;
  if (!parseKnobLights(server.arg("on"), server.arg("color"),
                       server.arg("brightness"), server.arg("pattern"), settings)) {
    reply(400, "text/plain", "Invalid knob lighting settings");
    return;
  }
  knobLights.apply(settings);
  Serial.printf("[INFO] Requested knob lights: %s, color #%06lx, brightness %u%%, pattern %s\n",
                settings.on ? "on" : "off", static_cast<unsigned long>(settings.color),
                static_cast<unsigned>(settings.brightness), KNOB_PATTERNS[settings.pattern]);
  reply(200, "text/plain", "Knob lights updated");
}

// Must match volumeLevel() in WebPage.h: levels 20-60 use 1 dB steps
// (-40..0 dB), levels 0-20 use 3 dB steps down to -99 dB.
unsigned volumeLevel(unsigned attenuation) {
  if (attenuation <= 40) return 60 - attenuation;
  const unsigned below = (attenuation - 39) / 3;
  return below >= 20 ? 0 : 20 - below;
}

void logToneChange(const char *name, int previous, int next) {
  if (previous == next) return;
  Serial.printf("[INFO] Requested %s %s: %d -> %d / 14 (%+d -> %+d dB)\n",
                name, next > previous ? "increased" : "decreased",
                (previous + 14) / 2, (next + 14) / 2, previous, next);
}

void logAudioChanges(const AudioState &previous, const AudioState &next) {
  if (previous.masterAttenuation != next.masterAttenuation) {
    Serial.printf("[INFO] Requested master volume %s: %u -> %u / 60 (attenuation -%u -> -%u dB)\n",
                  next.masterAttenuation < previous.masterAttenuation ? "increased" : "decreased",
                  volumeLevel(previous.masterAttenuation), volumeLevel(next.masterAttenuation),
                  static_cast<unsigned>(previous.masterAttenuation),
                  static_cast<unsigned>(next.masterAttenuation));
  }
  if (previous.masterMuted != next.masterMuted)
    Serial.printf("[INFO] Requested master mute %s\n", next.masterMuted ? "on" : "off");
  logToneChange("bass", previous.hardware.bass, next.hardware.bass);
  logToneChange("treble", previous.hardware.treble, next.hardware.treble);
  if (previous.hardware.toneBypass != next.hardware.toneBypass)
    Serial.printf("[INFO] Requested tone bypass %s\n", next.hardware.toneBypass ? "on" : "off");
  if (previous.hardware.inputGain != next.hardware.inputGain)
    Serial.printf("[INFO] Requested input gain: %u -> %u dB\n",
                  static_cast<unsigned>(previous.hardware.inputGain),
                  static_cast<unsigned>(next.hardware.inputGain));
  if (previous.minimumAttenuation != next.minimumAttenuation)
    Serial.printf("[INFO] Requested volume limit: %u -> %u / 60\n",
                  volumeLevel(previous.minimumAttenuation), volumeLevel(next.minimumAttenuation));
  if (previous.startupAttenuation != next.startupAttenuation)
    Serial.printf("[INFO] Requested startup volume: %u -> %u / 60\n",
                  volumeLevel(previous.startupAttenuation), volumeLevel(next.startupAttenuation));
  if (previous.volumeStep != next.volumeStep)
    Serial.printf("[INFO] Requested volume step: %u -> %u\n",
                  static_cast<unsigned>(previous.volumeStep), static_cast<unsigned>(next.volumeStep));
  if (previous.rampIntervalMs != next.rampIntervalMs)
    Serial.printf("[INFO] Requested ramp interval: %u -> %u ms\n",
                  static_cast<unsigned>(previous.rampIntervalMs),
                  static_cast<unsigned>(next.rampIntervalMs));
  if (previous.restoreLastVolume != next.restoreLastVolume)
    Serial.printf("[INFO] Requested restore last volume %s\n",
                  next.restoreLastVolume ? "on" : "off");
  const char *names[] = {"FL", "FR", "C", "SW", "SL", "SR"};
  const fr6311::Settings oldTarget = AudioControl::effective(previous);
  const fr6311::Settings newTarget = AudioControl::effective(next);
  for (unsigned i = 0; i < 6; ++i) {
    if (previous.trims[i] != next.trims[i]) {
      const unsigned oldAttenuation = oldTarget.channels[i].attenuation;
      const unsigned newAttenuation = newTarget.channels[i].attenuation;
      const char *change = newAttenuation < oldAttenuation ? "increased" :
                           newAttenuation > oldAttenuation ? "decreased" : "unchanged";
      Serial.printf("[INFO] Requested %s volume %s: %u -> %u / 60 (attenuation -%u -> -%u dB)\n",
                    names[i], change, volumeLevel(oldAttenuation),
                    volumeLevel(newAttenuation), oldAttenuation, newAttenuation);
    }
    if (previous.hardware.channels[i].gain != next.hardware.channels[i].gain)
      Serial.printf("[INFO] Requested %s gain: %u -> %u dB\n", names[i],
                    static_cast<unsigned>(previous.hardware.channels[i].gain),
                    static_cast<unsigned>(next.hardware.channels[i].gain));
    if (previous.hardware.channels[i].muted != next.hardware.channels[i].muted)
      Serial.printf("[INFO] Requested %s mute %s\n", names[i],
                    next.hardware.channels[i].muted ? "on" : "off");
  }
}

// Saving is debounced: saveIfDue() writes NVS once changes stop for 2 s,
// so dragging a control does not block on a flash write per step.
void markAudioChanged() {
  ++revision;
  dirty = true;
  changedAt = millis();
}

void handleDecoder() {
  if (!authorized()) { reply(403, "text/plain", "Not authorized"); return; }
  if (!decoder.ready()) { reply(503, "text/plain", "Decoder control disabled"); return; }
  if (audioFault) { reply(503, "text/plain", "Audio control fault; restart required"); return; }
  const String body = server.arg("plain");
  if (body.length() > 256) { reply(413, "text/plain", "Request too large"); return; }
  StaticJsonDocument<384> doc;
  if (deserializeJson(doc, body)) { reply(400, "text/plain", "Invalid decoder request"); return; }
  if (!doc["revision"].is<uint32_t>() || doc["revision"].as<uint32_t>() != revision) {
    reply(409, "text/plain", "Invalid or stale request; reload the state");
    return;
  }
  DecoderControl::Source source;
  if (!doc["source"].is<const char *>() ||
      !DecoderControl::parseSource(doc["source"].as<const char *>(), source)) {
    reply(400, "text/plain", "Unsupported decoder source");
    return;
  }
  if (source != decoder.source()) {
    AudioState safe = audio.state();
    safe.masterMuted = true;
    if (!audio.apply(safe)) { reply(500, "text/plain", "Could not mute before source change"); return; }
    decoder.select(source);
    markAudioChanged();
    Serial.printf("[INFO] Requested decoder source: %s; master left muted\n",
                  DecoderControl::sourceName(source));
  }
  sendState();
}

void handleUpdate() {
  if (!authorized()) {
    reply(403, "text/plain", "Not authorized");
    return;
  }
  if (audioFault) {
    reply(503, "text/plain", "Audio control fault; restart required");
    return;
  }
  String body = server.arg("plain");
  if (body.length() > 4096) {
    reply(413, "text/plain", "Request too large");
    return;
  }
  DynamicJsonDocument doc(8192);
  if (deserializeJson(doc, body) || !doc["revision"].is<uint32_t>() ||
      doc["revision"].as<uint32_t>() != revision) {
    reply(409, "text/plain", "Invalid or stale request; reload the state");
    return;
  }
  AudioState next;
  if (!readState(doc["state"].as<JsonObjectConst>(), next)) {
    reply(400, "text/plain", "Invalid or unsupported settings");
    return;
  }
  if (decoder.settling() && !next.masterMuted) {
    reply(400, "text/plain", "Decoder source is settling; wait before unmuting");
    return;
  }
  if (!next.hardware.leftRightMulti || !next.hardware.surroundMulti ||
      next.hardware.recEnabled) {
    reply(400, "text/plain", "Only the 5.1 multichannel input is supported");
    return;
  }
  const AudioState previous = audio.state();
  if (!audio.apply(next)) {
    reply(500, "text/plain", "Audio command rejected");
    return;
  }
  logAudioChanges(previous, next);
  markAudioChanged();
  sendState();
}

void handlePreset() {
  if (!authorized()) { reply(403, "text/plain", "Not authorized"); return; }
  if (audioFault) { reply(503, "text/plain", "Audio control fault; restart required"); return; }
  String body = server.arg("plain");
  if (body.length() > 1024) { reply(413, "text/plain", "Request too large"); return; }
  DynamicJsonDocument doc(2048);
  if (deserializeJson(doc, body) || !doc["revision"].is<uint32_t>() ||
      doc["revision"].as<uint32_t>() != revision || !doc["action"].is<const char *>()) {
    reply(409, "text/plain", "Invalid or stale request; reload the state");
    return;
  }
  String action = doc["action"].as<String>();
  if (!doc["name"].is<const char *>() ||
      (action == "rename" && !doc["newName"].is<const char *>())) {
    reply(400, "text/plain", "Invalid preset name");
    return;
  }
  String name = doc["name"].as<String>();
  String error;
  if (action == "apply") {
    const AudioState previous = audio.state();
    AudioState next = previous;
    if (!presets.apply(name, next, error)) { reply(400, "text/plain", error); return; }
    if (!audio.apply(next)) { reply(500, "text/plain", "Audio command rejected"); return; }
    Serial.println("[INFO] Preset action: apply");
    logAudioChanges(previous, next);
    markAudioChanged();
    sendState();
    return;
  }

  PresetManager updated = presets;
  bool ok = false;
  if (action == "create") ok = updated.create(name, audio.state(), error);
  else if (action == "update") ok = updated.update(name, audio.state(), error);
  else if (action == "rename") ok = updated.rename(name, doc["newName"].as<String>(), error);
  else if (action == "delete") ok = updated.remove(name, error);
  else error = "Unknown preset action";
  if (!ok) { reply(400, "text/plain", error); return; }
  if (!updated.save(storage)) {
    reply(500, "text/plain", "Could not save presets");
    return;
  }
  presets = updated;
  presetWarning = "";
  ++revision;
  Serial.printf("[INFO] Preset action: %s\n", action.c_str());
  reply(200, "text/plain", "Presets saved");
}

void saveIfDue() {
  if (!dirty || millis() - changedAt < 2000) return;
  DynamicJsonDocument doc(4096);
  writeState(doc.to<JsonObject>(), audio.state());
  String serialized;
  serializeJson(doc, serialized);
  if (storage.putString("settings", serialized) != serialized.length()) {
    warning = "Settings could not be saved; retrying.";
    Serial.println(warning);
    changedAt = millis();
    return;
  }
  dirty = false;
  warning = "";
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n[INFO] Receiver starting");
  Serial.println("WARNING: Prototype; verify serial timing and audio before connecting an amplifier.");
  knobLights.begin();
  Serial.println("[INFO] Opening receiver storage");
  if (!storage.begin("receiver", false)) {
    Serial.println("ERROR: Cannot open persistent storage; firmware stopped.");
    while (true) delay(1000);
  }
  if (!presets.load(storage)) {
    presets = PresetManager{};
    presetWarning = "Saved presets are invalid; no presets loaded.";
    Serial.println(presetWarning);
  }
  AudioState initial = AudioControl::defaults();
  String saved = storage.getString("settings", "");
  if (saved.length()) {
    DynamicJsonDocument doc(4096);
    if (deserializeJson(doc, saved) || !readState(doc.as<JsonObjectConst>(), initial)) {
      initial = AudioControl::defaults();
      warning = "Saved settings are invalid; muted defaults loaded.";
      Serial.println(warning);
    }
  }
  if (!initial.hardware.leftRightMulti || !initial.hardware.surroundMulti ||
      initial.hardware.recEnabled) {
    AudioControl::selectMultichannelInput(initial);
    Serial.println("Saved routing changed to 5.1 multichannel; REC disabled.");
  }
  if (!initial.restoreLastVolume) initial.masterAttenuation = initial.startupAttenuation;
  AudioState mutedInitial = initial;
  mutedInitial.masterMuted = true;
  if (!audio.begin(mutedInitial)) {
    Serial.println("ERROR: Invalid initial audio state; firmware stopped.");
    while (true) delay(1000);
  }
  decoder.begin();
  Serial.println(decoder.ready() ?
                 "[INFO] FT003 enabled: transistor A/B GPIO25/26; isolated LED GPIO32/33/34; source ARC" :
                 "[INFO] FT003 control disabled");

  Serial.println("[INFO] Starting receiver access point");
  WiFi.mode(WIFI_AP_STA);
  String password = storage.getString("apPassword", "");
  if (password.length() != 16) {
    password = randomHex(8);
    if (storage.putString("apPassword", password) != password.length()) {
      Serial.println("ERROR: Cannot save Wi-Fi password; firmware stopped.");
      while (true) delay(1000);
    }
  }
  token = randomHex(16);
  const IPAddress receiverAp(192, 168, 5, 1);
  if (!WiFi.softAPConfig(receiverAp, receiverAp, IPAddress(255, 255, 255, 0)) ||
      !WiFi.softAP("AV-Receiver", password.c_str())) {
    Serial.println("ERROR: Could not start receiver access point.");
    while (true) delay(1000);
  }
  Serial.println("Connect to Wi-Fi: AV-Receiver");
  Serial.print("Wi-Fi password: ");
  Serial.println(password);
  Serial.print("Open http://");
  Serial.println(WiFi.softAPIP());
  const char *headers[] = {"Host", "X-Receiver-Token"};
  server.collectHeaders(headers, 2);
  server.on("/", HTTP_GET, []() {
    if (!validHost()) {
      reply(403, "text/plain", "Invalid host");
      return;
    }
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("X-Frame-Options", "DENY");
    server.sendHeader("Content-Encoding", "gzip");
    server.send_P(200, "text/html; charset=utf-8",
                  reinterpret_cast<const char *>(kWebPageGz), kWebPageGzLength);
  });
  server.on("/master", HTTP_GET, []() {
    if (!validHost()) {
      reply(403, "text/plain", "Invalid host");
      return;
    }
    server.sendHeader("Location", String("http://") + MASTER_IP.toString() + "/");
    reply(302, "text/plain", "Opening master dashboard");
  });
  server.on("/api/health", HTTP_GET, []() {
    if (!validHost()) {
      reply(403, "text/plain", "Invalid host");
      return;
    }
    reply(200, "text/plain", "AV-Receiver");
  });
  server.on("/api/state", HTTP_GET, handleState);
  server.on("/api/state", HTTP_POST, handleUpdate);
  server.on("/api/presets", HTTP_POST, handlePreset);
  server.on("/api/knob-lights", HTTP_POST, handleKnobLights);
  server.on("/api/decoder", HTTP_POST, handleDecoder);
  server.onNotFound([]() { reply(404, "text/plain", "Not found"); });
  server.begin();
  Serial.println("[INFO] Receiver web server started on port 80");
  homeNetwork.begin();
  // Decoder starts on ARC; do not restore an unmuted state into an unverified source.
  if (!decoder.ready() && !initial.masterMuted && !audio.apply(initial)) {
    audioFault = true;
    audioWarning = "Unable to restore sound; receiver remains muted. Restart required.";
    Serial.println(audioWarning);
  }
}

void loop() {
  server.handleClient();
  homeNetwork.tick();
  if (homeNetwork.status() != lastNetworkStatus) {
    lastNetworkStatus = homeNetwork.status();
    Serial.printf("[INFO] Receiver status: AP %s, clients %u; home: %s; Wi-Fi status %d",
                  WiFi.softAPIP().toString().c_str(),
                  static_cast<unsigned>(WiFi.softAPgetStationNum()),
                  lastNetworkStatus.c_str(), static_cast<int>(WiFi.status()));
    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("; home IP %s", WiFi.localIP().toString().c_str());
    }
    Serial.println();
  }
  knobLights.tick();
  decoder.tick();
  if (!audioFault && !audio.tick()) {
    audioFault = true;
    AudioState safe = audio.state();
    safe.masterMuted = true;
    if (audio.apply(safe)) {
      ++revision;
      dirty = true;
      changedAt = millis();
      audioWarning = "Audio control fault; mute command sent. Restart required.";
    } else {
      audioWarning = "Audio control fault; mute could not be sent. Disconnect the amplifier.";
    }
    Serial.println(audioWarning);
  }
  saveIfDue();
  delay(1);
}
