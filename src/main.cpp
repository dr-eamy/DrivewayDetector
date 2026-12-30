#include "esp_camera.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>
#include <ArduinoJson.h>
#include <NimBLEDevice.h>
#include <NimBLEScan.h>
#include <NimBLEAdvertisedDevice.h>
#include <PubSubClient.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdarg.h>
#include <string>
#include "secrets.h"

// ================== USER SETTINGS ==================
const char* ssid     = WIFI_SSID;
const char* password = WIFI_PASSWORD;

// Telegram
const char* botToken = TELEGRAM_BOT_TOKEN;
const char* chatId   = TELEGRAM_CHAT_ID;

// MQTT (Home Assistant)
const char* mqtt_server = MQTT_SERVER;
const int   mqtt_port   = MQTT_PORT;
const char* mqtt_user   = MQTT_USER;
const char* mqtt_pass   = MQTT_PASSWORD;
const char* mqtt_topic  = MQTT_TOPIC;

// Detection settings
const uint32_t scanDurationMs = 5000;  // 5 seconds per BLE scan
const int  minRssi           = -95;    // ignore very weak signals
const int  minAlertRssi      = -85;    // alerts only for stronger BLE signals
const unsigned long cooldown = 45000;  // 45 seconds between alerts for same device
const uint32_t wifiDeviceWindowMs = 60000;
const uint8_t alertCooldownCapacity = 16;
// ===================================================

WiFiClientSecure secured_client;
UniversalTelegramBot bot(botToken, secured_client);
WiFiClient espClient;
PubSubClient mqtt(espClient);
WebServer dashboardServer(80);

NimBLEScan* pBLEScan;

const uint8_t eventLogCapacity = 24;
const uint8_t wifiDeviceDisplayLimit = 20;
const uint8_t bleDisplayLimit = 20;
const uint8_t recentPhotoCapacity = 3;
struct EventLogEntry {
  uint32_t id;
  unsigned long uptimeMs;
  char message[96];
};

struct WifiDeviceEntry {
  uint8_t address[6];
  int8_t rssi;
  uint32_t lastSeenMs;
};

struct BleAdvertiserEntry {
  char address[18];
  char name[33];
  int rssi;
  uint8_t addressType;
};

struct RecentPhoto {
  uint8_t* data;
  size_t size;
  uint32_t id;
  unsigned long uptimeMs;
};

struct PhotoMetadata {
  uint32_t id;
  unsigned long uptimeMs;
};

struct BleDetection {
  char address[18];
  int rssi;
};

struct AlertCooldownEntry {
  char address[18];
  unsigned long alertMs;
  bool used;
};

EventLogEntry eventLog[eventLogCapacity];
AlertCooldownEntry alertCooldowns[alertCooldownCapacity] = {};
uint8_t nextAlertCooldownSlot = 0;
uint8_t eventLogWriteIndex = 0;
uint8_t eventLogCount = 0;
uint32_t nextEventId = 0;
portMUX_TYPE eventLogMux = portMUX_INITIALIZER_UNLOCKED;
int bleDeviceCount = -1;
bool wifiSnifferActive = false;
uint8_t wifiSnifferChannel = 0;
uint8_t connectedApBssid[6] = {};
uint8_t stationMacAddress[6] = {};
unsigned long lastMqttAttempt = 0;
unsigned long lastBleScanMs = 0;
unsigned long lastBleReportMs = 0;
bool cameraReady = false;
WifiDeviceEntry wifiDevices[wifiDeviceDisplayLimit] = {};
portMUX_TYPE wifiDeviceMux = portMUX_INITIALIZER_UNLOCKED;
BleAdvertiserEntry bleAdvertisers[bleDisplayLimit];
uint8_t bleAdvertiserCountDisplayed = 0;
RecentPhoto recentPhotos[recentPhotoCapacity] = {};
uint8_t recentPhotoWriteIndex = 0;
uint8_t recentPhotoCount = 0;
uint32_t nextPhotoId = 1;
SemaphoreHandle_t photoMutex = nullptr;
SemaphoreHandle_t cameraMutex = nullptr;
QueueHandle_t bleAlertQueue = nullptr;
QueueHandle_t mqttEventQueue = nullptr;

const char dashboardHtml[] PROGMEM = R"rawliteral(
<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>Driveway Detector</title>
  <style>
    body { margin: 0; background: #101820; color: #eef4f8; font: 16px system-ui, sans-serif; }
    main { max-width: 760px; margin: 0 auto; padding: 24px; }
    h1 { margin: 0 0 6px; font-size: 1.7rem; }
    .muted { color: #aab8c2; }
    .cards, .scan-boxes { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 14px; }
    .cards { margin: 22px 0; }
    .card, .logbox { background: #1b2a36; border: 1px solid #304351; border-radius: 12px; padding: 18px; }
    .label { color: #b9c8d2; }
    .count { font-size: 3rem; font-weight: 700; line-height: 1.2; }
    .gallery { display: grid; grid-template-columns: repeat(auto-fit, minmax(190px, 1fr)); gap: 12px; }
    .photo { margin: 0; }
    .photo img { display: block; width: 100%; aspect-ratio: 4 / 3; object-fit: cover; border-radius: 8px; background: #101820; }
    .photo figcaption, .network { padding: 8px 0; color: #c7d3dc; overflow-wrap: anywhere; }
    .network { border-bottom: 1px solid #304351; }
    #wifi-list, #ble-list { max-height: 240px; overflow-y: auto; }
    button { border: 0; border-radius: 8px; padding: 10px 14px; background: #4bb3a7; color: #102027; font: inherit; font-weight: 700; cursor: pointer; }
    button:disabled { opacity: 0.6; cursor: wait; }
    pre { white-space: pre-wrap; overflow-wrap: anywhere; max-height: 430px; overflow-y: auto; margin: 0; font: 0.9rem/1.55 ui-monospace, monospace; }
    #connection { margin-top: 8px; }
    @media (max-width: 560px) {
      main { padding: 12px; }
      .cards, .scan-boxes { gap: 8px; }
      .card, .logbox { padding: 10px; }
      .count { font-size: 2.4rem; }
    }
  </style>
</head>
<body>
  <main>
    <h1>Driveway Detector</h1>
    <div id="connection" class="muted">Connecting to device...</div>
    <section class="cards">
      <div class="card">
        <div class="label">Bluetooth advertisers in latest scan</div>
        <div class="count" id="ble-count">--</div>
        <div class="muted" id="ble-last-scan">Waiting for scan...</div>
        <div class="muted">Only active advertisers are visible; private addresses may change.</div>
      </div>
      <div class="card">
        <div class="label">Wi-Fi devices seen in the last minute</div>
        <div class="count" id="wifi-count">--</div>
      </div>
    </section>
    <div class="scan-boxes">
      <div class="logbox">
        <h2>Bluetooth advertisers</h2>
        <p class="muted">Latest five-second scan. Names appear only when broadcast; private addresses may change.</p>
        <div id="ble-list">Waiting for scan...</div>
      </div>
      <div class="logbox">
        <h2>Nearby Wi-Fi devices</h2>
        <p class="muted">Listening on channel <span id="wifi-channel">--</span>. Only devices transmitting recently are visible; private addresses may change.</p>
        <div id="wifi-list">Starting Wi-Fi device detection...</div>
      </div>
    </div>
    <div class="logbox">
      <h2>Recent camera images</h2>
      <button id="capture-button">Capture photo now</button>
      <p class="muted">Keeps the three most recent captures in memory until the ESP32 restarts.</p>
      <div class="gallery" id="photo-gallery"></div>
    </div>
    <div class="logbox">
      <h2>Event log <span class="muted">(timestamps use this device's clock)</span></h2>
      <pre id="event-log">Waiting for events...</pre>
    </div>
    <div class="muted" id="updated"></div>
  </main>
  <script>
    let bootClockOffset = null;
    let lastPhotoSignature = null;

    function updateWifiList(devices, channel, active) {
      const list = document.getElementById('wifi-list');
      list.replaceChildren();
      if (!active) {
        list.textContent = 'Wi-Fi device detection is unavailable.';
        return;
      }
      if (!devices.length) {
        list.textContent = 'No transmitting devices seen on channel ' + channel + ' in the last minute.';
        return;
      }
      devices.forEach(device => {
        const row = document.createElement('div');
        row.className = 'network';
        row.textContent = device.address + ' · ' + device.rssi + ' dBm · seen ' +
          Math.floor(device.ageMs / 1000) + 's ago';
        list.appendChild(row);
      });
    }

    function updateBleList(devices, total) {
      const list = document.getElementById('ble-list');
      list.replaceChildren();
      if (!total) {
        list.textContent = 'No BLE advertisers found in the latest scan.';
        return;
      }
      devices.forEach(device => {
        const row = document.createElement('div');
        row.className = 'network';
        const type = device.addressType === 0 ? 'public' : 'random/private';
        row.textContent = (device.name || 'Unnamed') + ' · ' + device.address +
          ' · ' + device.rssi + ' dBm · ' + type;
        list.appendChild(row);
      });
      if (total > devices.length) {
        const more = document.createElement('div');
        more.className = 'muted';
        more.textContent = 'Showing ' + devices.length + ' of ' + total + ' advertisers.';
        list.appendChild(more);
      }
    }

    function updatePhotoGallery(photos) {
      const signature = photos.map(photo => photo.id).join(',');
      if (signature === lastPhotoSignature) return;
      lastPhotoSignature = signature;
      const gallery = document.getElementById('photo-gallery');
      gallery.replaceChildren();
      photos.forEach(photo => {
        const figure = document.createElement('figure');
        figure.className = 'photo';
        const image = document.createElement('img');
        image.loading = 'lazy';
        image.src = '/image?id=' + encodeURIComponent(photo.id);
        image.alt = 'Driveway camera capture';
        const caption = document.createElement('figcaption');
        caption.textContent = new Date(bootClockOffset + photo.uptimeMs).toLocaleString();
        figure.append(image, caption);
        gallery.appendChild(figure);
      });
      if (!photos.length) gallery.textContent = 'No captures yet.';
    }

    async function refreshStatus() {
      try {
        const response = await fetch('/api/status', { cache: 'no-store' });
        if (!response.ok) throw new Error('HTTP ' + response.status);
        const data = await response.json();
        if (bootClockOffset === null) bootClockOffset = Date.now() - data.uptimeMs;
        document.getElementById('ble-count').textContent =
          data.bleCount < 0 ? 'Scanning...' : data.bleCount;
        document.getElementById('wifi-count').textContent =
          data.wifiDeviceCount;
        document.getElementById('wifi-channel').textContent =
          data.wifiChannel || '--';
        document.getElementById('ble-last-scan').textContent = data.bleLastScanMs
          ? 'Last completed scan: ' + Math.floor((data.uptimeMs - data.bleLastScanMs) / 1000) + ' seconds ago'
          : 'Waiting for scan...';
        document.getElementById('connection').textContent =
          'Online at http://' + data.ip + ' · Wi-Fi ' + (data.wifiConnected ? 'connected' : 'disconnected');
        updateBleList(data.bleDevices, data.bleCount);
        updateWifiList(data.wifiDevices, data.wifiChannel, data.wifiSnifferActive);
        updatePhotoGallery(data.photos);
        document.getElementById('event-log').textContent = data.logs.map(entry =>
          new Date(bootClockOffset + entry.uptimeMs).toLocaleString() + '  ' + entry.message
        ).join('\n') || 'Waiting for events...';
        document.getElementById('updated').textContent =
          'Last updated: ' + new Date().toLocaleTimeString();
      } catch (error) {
        document.getElementById('connection').textContent = 'Dashboard connection lost; retrying...';
      }
    }
    refreshStatus();
    setInterval(refreshStatus, 2000);
    document.getElementById('capture-button').addEventListener('click', async event => {
      const button = event.currentTarget;
      button.disabled = true;
      button.textContent = 'Capturing...';
      try {
        const response = await fetch('/api/capture', { method: 'POST' });
        if (!response.ok) throw new Error('HTTP ' + response.status);
        await refreshStatus();
      } catch (error) {
        document.getElementById('connection').textContent = 'Photo capture failed; check camera status in the event log.';
      } finally {
        button.disabled = false;
        button.textContent = 'Capture photo now';
      }
    });
  </script>
</body>
</html>
)rawliteral";

void logStatus(const char* message) {
  char formattedMessage[96];
  snprintf(formattedMessage, sizeof(formattedMessage), "%s", message);

  portENTER_CRITICAL(&eventLogMux);
  EventLogEntry& entry = eventLog[eventLogWriteIndex];
  entry.id = nextEventId++;
  entry.uptimeMs = millis();
  memcpy(entry.message, formattedMessage, sizeof(entry.message));
  entry.message[sizeof(entry.message) - 1] = '\0';
  eventLogWriteIndex = (eventLogWriteIndex + 1) % eventLogCapacity;
  if (eventLogCount < eventLogCapacity) eventLogCount++;
  portEXIT_CRITICAL(&eventLogMux);
}

void logStatusf(const char* format, ...) {
  char message[96];
  va_list args;
  va_start(args, format);
  vsnprintf(message, sizeof(message), format, args);
  va_end(args);
  logStatus(message);
}

uint8_t* allocatePhotoBuffer(size_t size) {
  uint8_t* buffer = static_cast<uint8_t*>(
    heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!buffer) {
    buffer = static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_8BIT));
  }
  return buffer;
}

void storeRecentPhoto(const uint8_t* data, size_t size) {
  if (!photoMutex) {
    logStatus("ERROR: photo storage is unavailable");
    return;
  }

  uint8_t* copy = allocatePhotoBuffer(size);
  if (!copy) {
    logStatus("ERROR: not enough memory to keep camera image");
    return;
  }
  memcpy(copy, data, size);

  xSemaphoreTake(photoMutex, portMAX_DELAY);
  RecentPhoto& photo = recentPhotos[recentPhotoWriteIndex];
  uint8_t* oldData = photo.data;
  photo.data = copy;
  photo.size = size;
  photo.id = nextPhotoId++;
  photo.uptimeMs = millis();
  uint32_t photoId = photo.id;
  recentPhotoWriteIndex = (recentPhotoWriteIndex + 1) % recentPhotoCapacity;
  if (recentPhotoCount < recentPhotoCapacity) recentPhotoCount++;
  xSemaphoreGive(photoMutex);

  if (oldData) heap_caps_free(oldData);
  logStatusf("Saved camera image %lu (%u bytes)",
             static_cast<unsigned long>(photoId), static_cast<unsigned int>(size));
}

bool copyRecentPhoto(uint32_t photoId, uint8_t** data, size_t* size) {
  if (!photoMutex) return false;

  for (uint8_t attempt = 0; attempt < 2; attempt++) {
    size_t requestedSize = 0;
    xSemaphoreTake(photoMutex, portMAX_DELAY);
    for (uint8_t i = 0; i < recentPhotoCapacity; i++) {
      if (recentPhotos[i].id == photoId && recentPhotos[i].data) {
        requestedSize = recentPhotos[i].size;
        break;
      }
    }
    xSemaphoreGive(photoMutex);
    if (!requestedSize) return false;

    uint8_t* copy = allocatePhotoBuffer(requestedSize);
    if (!copy) return false;

    bool copied = false;
    xSemaphoreTake(photoMutex, portMAX_DELAY);
    for (uint8_t i = 0; i < recentPhotoCapacity; i++) {
      if (recentPhotos[i].id == photoId &&
          recentPhotos[i].data &&
          recentPhotos[i].size == requestedSize) {
        memcpy(copy, recentPhotos[i].data, requestedSize);
        copied = true;
        break;
      }
    }
    xSemaphoreGive(photoMutex);

    if (copied) {
      *data = copy;
      *size = requestedSize;
      return true;
    }
    heap_caps_free(copy);
  }
  return false;
}

camera_fb_t* captureCameraFrame() {
  if (!cameraReady || !cameraMutex) {
    logStatus("Photo capture unavailable: camera is not ready");
    return nullptr;
  }
  if (xSemaphoreTake(cameraMutex, portMAX_DELAY) != pdTRUE) {
    logStatus("ERROR: could not lock camera");
    return nullptr;
  }

  logStatus("Capturing photo...");
  camera_fb_t* frame = esp_camera_fb_get();
  if (!frame) {
    xSemaphoreGive(cameraMutex);
    logStatus("ERROR: camera capture failed");
    return nullptr;
  }

  storeRecentPhoto(frame->buf, frame->len);
  return frame;
}

void releaseCameraFrame(camera_fb_t* frame) {
  esp_camera_fb_return(frame);
  xSemaphoreGive(cameraMutex);
}

void handleCaptureRequest() {
  camera_fb_t* frame = captureCameraFrame();
  if (!frame) {
    dashboardServer.send(503, "application/json", "{\"error\":\"Camera capture failed\"}");
    return;
  }
  releaseCameraFrame(frame);
  dashboardServer.send(201, "application/json", "{\"ok\":true}");
}

void sendRecentPhoto() {
  if (!dashboardServer.hasArg("id")) {
    dashboardServer.send(400, "text/plain", "Missing photo id");
    return;
  }

  uint32_t photoId = static_cast<uint32_t>(dashboardServer.arg("id").toInt());
  uint8_t* photoData = nullptr;
  size_t photoSize = 0;
  if (!copyRecentPhoto(photoId, &photoData, &photoSize)) {
    dashboardServer.send(404, "text/plain", "Photo is no longer available");
    return;
  }

  dashboardServer.sendHeader("Cache-Control", "no-store");
  dashboardServer.setContentLength(photoSize);
  dashboardServer.send(200, "image/jpeg", "");
  dashboardServer.sendContent(reinterpret_cast<const char*>(photoData), photoSize);
  dashboardServer.setContentLength(CONTENT_LENGTH_NOT_SET);
  heap_caps_free(photoData);
}

uint8_t snapshotWifiDevices(WifiDeviceEntry* snapshot) {
  const uint32_t now = millis();
  uint8_t count = 0;
  portENTER_CRITICAL(&wifiDeviceMux);
  for (uint8_t i = 0; i < wifiDeviceDisplayLimit; i++) {
    if (!wifiDevices[i].lastSeenMs) continue;
    if (static_cast<uint32_t>(now - wifiDevices[i].lastSeenMs) > wifiDeviceWindowMs) {
      wifiDevices[i].lastSeenMs = 0;
      continue;
    }
    snapshot[count++] = wifiDevices[i];
  }
  portEXIT_CRITICAL(&wifiDeviceMux);
  return count;
}

void sendDashboardStatus() {
  EventLogEntry snapshot[eventLogCapacity];
  uint8_t count;
  portENTER_CRITICAL(&eventLogMux);
  count = eventLogCount;
  uint8_t first = (eventLogWriteIndex + eventLogCapacity - count) % eventLogCapacity;
  for (uint8_t i = 0; i < count; i++) {
    snapshot[i] = eventLog[(first + i) % eventLogCapacity];
  }
  portEXIT_CRITICAL(&eventLogMux);

  DynamicJsonDocument document(8192);
  document["bleCount"] = bleDeviceCount;
  document["bleLastScanMs"] = lastBleScanMs;
  WifiDeviceEntry wifiSnapshot[wifiDeviceDisplayLimit];
  uint8_t wifiCount = snapshotWifiDevices(wifiSnapshot);
  document["wifiDeviceCount"] = wifiCount;
  document["wifiChannel"] = wifiSnifferChannel;
  document["wifiSnifferActive"] = wifiSnifferActive;
  document["wifiConnected"] = WiFi.status() == WL_CONNECTED;
  document["ip"] = WiFi.localIP().toString();
  document["uptimeMs"] = millis();

  JsonArray bleList = document.createNestedArray("bleDevices");
  for (uint8_t i = 0; i < bleAdvertiserCountDisplayed; i++) {
    JsonObject device = bleList.createNestedObject();
    device["address"] = bleAdvertisers[i].address;
    device["name"] = bleAdvertisers[i].name;
    device["rssi"] = bleAdvertisers[i].rssi;
    device["addressType"] = bleAdvertisers[i].addressType;
  }

  PhotoMetadata photoSnapshot[recentPhotoCapacity];
  uint8_t photosCount = 0;
  if (photoMutex && xSemaphoreTake(photoMutex, portMAX_DELAY) == pdTRUE) {
    photosCount = recentPhotoCount;
    for (uint8_t i = 0; i < photosCount; i++) {
      uint8_t index = (recentPhotoWriteIndex + recentPhotoCapacity - 1 - i) % recentPhotoCapacity;
      photoSnapshot[i].id = recentPhotos[index].id;
      photoSnapshot[i].uptimeMs = recentPhotos[index].uptimeMs;
    }
    xSemaphoreGive(photoMutex);
  }
  JsonArray photos = document.createNestedArray("photos");
  for (uint8_t i = 0; i < photosCount; i++) {
    JsonObject photo = photos.createNestedObject();
    photo["id"] = photoSnapshot[i].id;
    photo["uptimeMs"] = photoSnapshot[i].uptimeMs;
  }

  JsonArray wifiList = document.createNestedArray("wifiDevices");
  for (uint8_t i = 0; i < wifiCount; i++) {
    JsonObject device = wifiList.createNestedObject();
    char address[18];
    snprintf(address, sizeof(address), "%02X:%02X:%02X:%02X:%02X:%02X",
             wifiSnapshot[i].address[0], wifiSnapshot[i].address[1],
             wifiSnapshot[i].address[2], wifiSnapshot[i].address[3],
             wifiSnapshot[i].address[4], wifiSnapshot[i].address[5]);
    device["address"] = address;
    device["rssi"] = wifiSnapshot[i].rssi;
    device["ageMs"] = static_cast<uint32_t>(millis() - wifiSnapshot[i].lastSeenMs);
  }

  JsonArray logs = document.createNestedArray("logs");
  for (uint8_t i = 0; i < count; i++) {
    JsonObject item = logs.createNestedObject();
    item["id"] = snapshot[i].id;
    item["uptimeMs"] = snapshot[i].uptimeMs;
    item["message"] = snapshot[i].message;
  }

  String response;
  serializeJson(document, response);
  dashboardServer.sendHeader("Cache-Control", "no-store");
  dashboardServer.send(200, "application/json", response);
}

void startWebDashboard() {
  dashboardServer.on("/", HTTP_GET, []() {
    dashboardServer.send_P(200, "text/html", dashboardHtml);
  });
  dashboardServer.on("/api/status", HTTP_GET, sendDashboardStatus);
  dashboardServer.on("/api/capture", HTTP_POST, handleCaptureRequest);
  dashboardServer.on("/image", HTTP_GET, sendRecentPhoto);
  dashboardServer.onNotFound([]() {
    dashboardServer.send(404, "text/plain", "Not found");
  });
  dashboardServer.begin();
  logStatusf("Web dashboard started at http://%s", WiFi.localIP().toString().c_str());
}

void recordWifiClientAddress(const uint8_t* address, int8_t rssi) {
  if (!address || (address[0] & 0x01) || memcmp(address, stationMacAddress, 6) == 0 ||
      memcmp(address, connectedApBssid, 6) == 0) {
    return;
  }

  const uint32_t now = millis();
  int matchingSlot = -1;
  int freeSlot = -1;
  int oldestSlot = 0;
  uint32_t oldestAge = 0;

  portENTER_CRITICAL(&wifiDeviceMux);
  for (uint8_t i = 0; i < wifiDeviceDisplayLimit; i++) {
    WifiDeviceEntry& entry = wifiDevices[i];
    if (entry.lastSeenMs &&
        static_cast<uint32_t>(now - entry.lastSeenMs) > wifiDeviceWindowMs) {
      entry.lastSeenMs = 0;
    }
    if (entry.lastSeenMs && memcmp(entry.address, address, 6) == 0) {
      matchingSlot = i;
      break;
    }
    if (!entry.lastSeenMs && freeSlot < 0) {
      freeSlot = i;
    } else if (entry.lastSeenMs) {
      uint32_t age = static_cast<uint32_t>(now - entry.lastSeenMs);
      if (age > oldestAge) {
        oldestAge = age;
        oldestSlot = i;
      }
    }
  }

  int slot = matchingSlot >= 0 ? matchingSlot : (freeSlot >= 0 ? freeSlot : oldestSlot);
  memcpy(wifiDevices[slot].address, address, sizeof(wifiDevices[slot].address));
  wifiDevices[slot].rssi = rssi;
  wifiDevices[slot].lastSeenMs = now;
  portEXIT_CRITICAL(&wifiDeviceMux);
}

void storeBleScanResults(const NimBLEScanResults& results) {
  bleDeviceCount = 0;
  bleAdvertiserCountDisplayed = 0;
  for (int i = 0; i < results.getCount(); i++) {
    const NimBLEAdvertisedDevice* device = results.getDevice(i);
    if (!device || device->getRSSI() < minRssi) continue;
    bleDeviceCount++;
    if (bleAdvertiserCountDisplayed >= bleDisplayLimit) continue;

    BleAdvertiserEntry& entry = bleAdvertisers[bleAdvertiserCountDisplayed++];
    std::string address = device->getAddress().toString();
    std::string name = device->haveName() ? device->getName() : "";
    snprintf(entry.address, sizeof(entry.address), "%s", address.c_str());
    snprintf(entry.name, sizeof(entry.name), "%s", name.c_str());
    entry.rssi = device->getRSSI();
    entry.addressType = device->getAddressType();
  }
}

void wifiPromiscuousCallback(void* buffer, wifi_promiscuous_pkt_type_t packetType) {
  if (!buffer || (packetType != WIFI_PKT_MGMT && packetType != WIFI_PKT_DATA)) return;

  const wifi_promiscuous_pkt_t* packet =
      static_cast<const wifi_promiscuous_pkt_t*>(buffer);
  const uint8_t* frame = packet->payload;
  if (packet->rx_ctrl.sig_len < 24) return;

  const uint16_t frameControl =
      static_cast<uint16_t>(frame[0]) | (static_cast<uint16_t>(frame[1]) << 8);
  const uint8_t frameType = (frameControl >> 2) & 0x03;
  const uint8_t frameSubtype = (frameControl >> 4) & 0x0f;
  const bool toDistributionSystem = (frameControl & 0x0100) != 0;
  const bool fromDistributionSystem = (frameControl & 0x0200) != 0;
  const uint8_t* clientAddress = nullptr;

  if (frameType == 0 && (frameSubtype == 0 || frameSubtype == 2 || frameSubtype == 4)) {
    clientAddress = frame + 10;
  } else if (frameType == 2 && toDistributionSystem && !fromDistributionSystem) {
    clientAddress = frame + 10;
  } else if (frameType == 2 && !toDistributionSystem && fromDistributionSystem &&
             memcmp(frame + 10, connectedApBssid, sizeof(connectedApBssid)) == 0) {
    clientAddress = frame + 4;
  }

  if (clientAddress) recordWifiClientAddress(clientAddress, packet->rx_ctrl.rssi);
}

bool startWifiDeviceDetection() {
  if (WiFi.status() != WL_CONNECTED || !WiFi.BSSID()) {
    logStatus("ERROR: Wi-Fi device detection requires a connected access point");
    return false;
  }

  memcpy(connectedApBssid, WiFi.BSSID(), sizeof(connectedApBssid));
  WiFi.macAddress(stationMacAddress);
  wifiSnifferChannel = WiFi.channel();

  wifi_promiscuous_filter_t filter = {};
  filter.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA;
  esp_err_t result = esp_wifi_set_promiscuous_filter(&filter);
  if (result != ESP_OK) {
    logStatusf("ERROR: could not set Wi-Fi packet filter (%s)", esp_err_to_name(result));
    return false;
  }

  result = esp_wifi_set_promiscuous_rx_cb(wifiPromiscuousCallback);
  if (result != ESP_OK) {
    logStatusf("ERROR: could not register Wi-Fi packet callback (%s)", esp_err_to_name(result));
    return false;
  }

  result = esp_wifi_set_promiscuous(true);
  if (result != ESP_OK) {
    logStatusf("ERROR: could not enable Wi-Fi device detection (%s)", esp_err_to_name(result));
    return false;
  }

  wifiSnifferActive = true;
  logStatusf("Wi-Fi device detection active on channel %u", wifiSnifferChannel);
  return true;
}

// Camera pins for AI Thinker ESP32-CAM
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

bool initCamera() {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0       = Y2_GPIO_NUM;
  config.pin_d1       = Y3_GPIO_NUM;
  config.pin_d2       = Y4_GPIO_NUM;
  config.pin_d3       = Y5_GPIO_NUM;
  config.pin_d4       = Y6_GPIO_NUM;
  config.pin_d5       = Y7_GPIO_NUM;
  config.pin_d6       = Y8_GPIO_NUM;
  config.pin_d7       = Y9_GPIO_NUM;
  config.pin_xclk     = XCLK_GPIO_NUM;
  config.pin_pclk     = PCLK_GPIO_NUM;
  config.pin_vsync    = VSYNC_GPIO_NUM;
  config.pin_href     = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn     = PWDN_GPIO_NUM;
  config.pin_reset    = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  
  // Low resolution = less power + faster (detection priority)
  config.frame_size   = FRAMESIZE_QVGA;   // 320x240
  config.jpeg_quality = 12;               // 0-63 (lower number = higher quality)
  config.fb_count     = 1;
  config.fb_location  = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0
                         ? CAMERA_FB_IN_PSRAM
                         : CAMERA_FB_IN_DRAM;
  config.grab_mode    = CAMERA_GRAB_WHEN_EMPTY;

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    logStatusf("Camera initialization failed: %s (0x%x)", esp_err_to_name(err), err);
  }
  return (err == ESP_OK);
}

void sendPhotoToTelegram() {
  camera_fb_t * fb = captureCameraFrame();
  if (!fb) {
    return;
  }

  secured_client.setCACert(TELEGRAM_CERTIFICATE_ROOT);

  // Simple multipart upload
  String head = "--boundary\r\nContent-Disposition: form-data; name=\"photo\"; filename=\"driveway.jpg\"\r\nContent-Type: image/jpeg\r\n\r\n";
  String tail = "\r\n--boundary--\r\n";

  uint32_t totalLen = head.length() + fb->len + tail.length();

  logStatusf("Photo captured (%u bytes); connecting to Telegram", fb->len);
  if (!secured_client.connect("api.telegram.org", 443)) {
    logStatus("ERROR: could not connect to Telegram");
    releaseCameraFrame(fb);
    return;
  }

  secured_client.println("POST /bot" + String(botToken) + "/sendPhoto?chat_id=" + String(chatId) + " HTTP/1.1");
  secured_client.println("Host: api.telegram.org");
  secured_client.println("Content-Length: " + String(totalLen));
  secured_client.println("Content-Type: multipart/form-data; boundary=boundary");
  secured_client.println();
  secured_client.print(head);
  secured_client.write(fb->buf, fb->len);
  secured_client.print(tail);
  releaseCameraFrame(fb);

  unsigned long responseStart = millis();
  while (secured_client.connected() && !secured_client.available() && millis() - responseStart < 10000) {
    delay(10);
  }
  if (secured_client.available()) {
    String response = secured_client.readStringUntil('\n');
    response.trim();
    logStatusf("Telegram photo response: %s", response.c_str());
  } else {
    logStatus("ERROR: no response from Telegram after photo upload");
  }
  secured_client.stop();
}

void bleAlertWorker(void*) {
  BleDetection detection;
  while (true) {
    if (xQueueReceive(bleAlertQueue, &detection, portMAX_DELAY) != pdTRUE) continue;

    logStatusf("Bluetooth device detected (RSSI %d dBm)", detection.rssi);
    String message = "🚗 Driveway alert!\nDevice: " + String(detection.address) +
                     "\nRSSI: " + String(detection.rssi);
    if (bot.sendMessage(chatId, message, "")) {
      logStatus("Telegram alert sent");
    } else {
      logStatus("ERROR: Telegram alert failed");
    }
    sendPhotoToTelegram();
  }
}

void publishMQTT(String message) {
  if (!mqtt.connected()) {
    logStatus("MQTT publish skipped: broker is disconnected");
    return;
  }

  if (mqtt.publish(mqtt_topic, message.c_str())) {
    logStatusf("MQTT event published to %s", mqtt_topic);
  } else {
    logStatus("ERROR: MQTT publish failed");
  }
}

void publishQueuedMqttEvents() {
  if (!mqttEventQueue) return;
  BleDetection detection;
  while (xQueueReceive(mqttEventQueue, &detection, 0) == pdTRUE) {
    String message = "{\"event\":\"phone_detected\",\"mac\":\"" +
                     String(detection.address) + "\",\"rssi\":" +
                     String(detection.rssi) + "}";
    publishMQTT(message);
  }
}

class MyAdvertisedDeviceCallbacks: public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* advertisedDevice) override {
    if (advertisedDevice->getRSSI() < minAlertRssi) return;

    std::string addr = advertisedDevice->getAddress().toString();
    int rssi = advertisedDevice->getRSSI();
    unsigned long now = millis();

    int matchingSlot = -1;
    int emptySlot = -1;
    for (uint8_t i = 0; i < alertCooldownCapacity; i++) {
      if (alertCooldowns[i].used && strcmp(alertCooldowns[i].address, addr.c_str()) == 0) {
        matchingSlot = i;
        if (now - alertCooldowns[i].alertMs < cooldown) return;
        break;
      }
      if (!alertCooldowns[i].used && emptySlot < 0) emptySlot = i;
    }

    uint8_t slot = matchingSlot >= 0
                     ? matchingSlot
                     : emptySlot >= 0 ? emptySlot : nextAlertCooldownSlot;
    snprintf(alertCooldowns[slot].address, sizeof(alertCooldowns[slot].address), "%s", addr.c_str());
    alertCooldowns[slot].alertMs = now;
    alertCooldowns[slot].used = true;
    nextAlertCooldownSlot = (slot + 1) % alertCooldownCapacity;

    BleDetection detection = {};
    snprintf(detection.address, sizeof(detection.address), "%s", addr.c_str());
    detection.rssi = rssi;
    if (!bleAlertQueue || xQueueSend(bleAlertQueue, &detection, 0) != pdTRUE) {
      logStatus("WARNING: Bluetooth alert queue is full");
    }
    if (!mqttEventQueue || xQueueSend(mqttEventQueue, &detection, 0) != pdTRUE) {
      logStatus("WARNING: MQTT event queue is full");
    }
  }
};

void setup() {
  logStatus("Driveway Detector booting");
  logStatusf("Reset reason code: %d", static_cast<int>(esp_reset_reason()));
  photoMutex = xSemaphoreCreateMutex();
  cameraMutex = xSemaphoreCreateMutex();
  if (!photoMutex || !cameraMutex) {
    logStatus("ERROR: could not create camera/photo locks");
  }
  bleAlertQueue = xQueueCreate(8, sizeof(BleDetection));
  mqttEventQueue = xQueueCreate(8, sizeof(BleDetection));
  if (!bleAlertQueue) {
    logStatus("ERROR: could not create Bluetooth alert queue");
  } else if (xTaskCreate(bleAlertWorker, "ble_alerts", 8192, nullptr, 1, nullptr) != pdPASS) {
    logStatus("ERROR: could not start Bluetooth alert worker");
  }
  if (!mqttEventQueue) logStatus("ERROR: could not create MQTT event queue");

  // Camera
  logStatus("Initializing camera...");
  cameraReady = initCamera();
  if (!cameraReady) {
    logStatus("WARNING: continuing without camera");
  } else {
    logStatus("Camera ready");
  }

  // WiFi
  logStatus("Connecting to Wi-Fi...");
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, password);
  unsigned long lastWifiLog = millis();
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    if (millis() - lastWifiLog >= 5000) {
      logStatusf("Still waiting for Wi-Fi (status %d)", WiFi.status());
      lastWifiLog = millis();
    }
  }
  logStatusf("Wi-Fi connected at %s (RSSI %d dBm)",
             WiFi.localIP().toString().c_str(), WiFi.RSSI());
  startWifiDeviceDetection();

  secured_client.setCACert(TELEGRAM_CERTIFICATE_ROOT);

  // MQTT
  mqtt.setServer(mqtt_server, mqtt_port);
  logStatusf("MQTT broker configured at %s:%d", mqtt_server, mqtt_port);

  // BLE
  logStatus("Starting BLE scanner...");
  NimBLEDevice::init("");
  pBLEScan = NimBLEDevice::getScan();
  pBLEScan->setScanCallbacks(new MyAdvertisedDeviceCallbacks());
  pBLEScan->setActiveScan(true);
  pBLEScan->setInterval(100);
  pBLEScan->setWindow(99);

  startWebDashboard();
  if (MDNS.begin("drivewaydetector")) {
    MDNS.addService("http", "tcp", 80);
    logStatus("Dashboard name: http://drivewaydetector.local");
  } else {
    logStatus("mDNS unavailable; use the device IP from your router");
  }
  if (bot.sendMessage(chatId, "✅ Driveway detector online", "")) {
    logStatus("Startup Telegram message sent");
  } else {
    logStatus("WARNING: startup Telegram message failed");
  }
  logStatus("Setup complete; BLE scanning will begin");
}

void reconnectMQTT() {
  if (mqtt.connected() || millis() - lastMqttAttempt < 5000) return;

  lastMqttAttempt = millis();
  logStatusf("Connecting to MQTT broker %s:%d", mqtt_server, mqtt_port);
  if (mqtt.connect("ESP32CAM_Driveway", mqtt_user, mqtt_pass)) {
    logStatus("MQTT connected");
  } else {
    logStatusf("MQTT connection failed (state %d); will retry", mqtt.state());
  }
}

void loop() {
  dashboardServer.handleClient();

  if (!mqtt.connected()) reconnectMQTT();
  mqtt.loop();
  publishQueuedMqttEvents();

  NimBLEScanResults results = pBLEScan->getResults(scanDurationMs, false);
  int previousBleCount = bleDeviceCount;
  storeBleScanResults(results);
  if (bleDeviceCount != previousBleCount) {
    logStatusf("Bluetooth scan found %d advertiser(s)", bleDeviceCount);
  }
  lastBleScanMs = millis();
  if (millis() - lastBleReportMs >= 15000) {
    logStatusf("BLE scanner active; latest scan found %d advertiser(s)", bleDeviceCount);
    lastBleReportMs = millis();
  }
  pBLEScan->clearResults();
  dashboardServer.handleClient();
  delay(20);
}