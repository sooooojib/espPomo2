// ======================================================
// IPHONE BLUETOOTH TIME  (BLE Current Time Service 0x1805)
//
// iPhones share their clock with paired Bluetooth accessories (the same
// way a watch sets its time). When the ESP32 has no time (no WiFi/NTP),
// it switches BLE on and advertises as "Pomodoro". The paired iPhone
// connects, we read its Current Time (0x2A2B) and set the clock, then BLE
// is switched OFF again so it adds no heat during normal use.
//
// When BLE runs:
//   * Pairing window: 3 min, once per boot while no iPhone is paired yet
//     (starts once the clock has synced, so it never slows WiFi at boot)
//     (pair once: iPhone Settings > Bluetooth > "Pomodoro" > Pair).
//   * Clock rescue (WiFi first, then Bluetooth):
//       - WiFi not found at boot (setup() already tried ~4 s) -> BLE at once
//       - WiFi connected but no internet time within 8 s     -> BLE
// BLE stops as soon as the clock has the time (from WiFi or the iPhone).
// ======================================================

#define BLE_DEVICE_NAME "Pomodoro"
#define BLE_NTP_GRACE_MS 8000UL // WiFi up: wait this long for internet time
#define BLE_PAIRING_WINDOW_MS 180000UL // first pairing: 3 min from BLE start
#define BLE_UNENCRYPTED_MAX_MS 30000UL // drop links that never pair (scanners)
#define BLE_NO_CONN 0xFFFF
#define BLE_ANCS_LINGER_MS 15000UL // stay connected so "Allow" can be tapped

static NimBLEServer *bleServer = nullptr;
static volatile uint16_t bleConnHandle = BLE_NO_CONN;
volatile bool bleTimeActive = false; // BLE stack is running
static bool bleTimeStarted = false;  // started once this boot
static Preferences blePrefs;
// GATT client for the current link. NimBLEServer::getClient() wipes the
// client's discovered services each call, so call it once per connection.
static NimBLEClient *bleClient = nullptr;
static volatile uint16_t bleClientHandle = BLE_NO_CONN; // reset on disconnect
static int8_t blePairedCache = -1; // -1 = not read from flash yet

bool blePaired() {
  if (blePairedCache < 0) {
    bool opened = blePrefs.begin("bletime", true);
    blePairedCache = (opened && blePrefs.getBool("paired", false)) ? 1 : 0;
    blePrefs.end();
  }
  return blePairedCache == 1;
}

void setBlePaired(bool paired) {
  if (blePaired() == paired)
    return; // already saved
  blePairedCache = paired ? 1 : 0;
  bool opened = blePrefs.begin("bletime", false);
  size_t written = opened ? blePrefs.putBool("paired", paired) : 0;
  blePrefs.end();
  if (!written)
    LOGF("[BLE] could not save paired flag\n");
}

class BleTimeCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *server, NimBLEConnInfo &info) override {
    bleConnHandle = info.getConnHandle();
    LOGF("[BLE] iPhone connected\n");
    // iOS only shares the time over an encrypted (paired) link: ask for it.
    // First time this shows the iPhone's "Pair" popup. (Encryption state is
    // checked live in bleTimeTask - callbacks can arrive in either order.)
    if (!info.isEncrypted())
      NimBLEDevice::startSecurity(info.getConnHandle());
  }

  void onDisconnect(NimBLEServer *server, NimBLEConnInfo &info,
                    int reason) override {
    bleConnHandle = BLE_NO_CONN;
    bleClientHandle = BLE_NO_CONN; // handles get reused: never reuse a client
    LOGF("[BLE] disconnected (reason %d)\n", reason);
  }

  void onAuthenticationComplete(NimBLEConnInfo &info) override {
    if (info.isEncrypted()) {
      // We always request bonding, so an encrypted link means a paired
      // iPhone. (Don't wait for isBonded(): on a brand-new pairing the keys
      // are stored only after this event, so it can still read false.)
      setBlePaired(true);
      LOGF("[BLE] paired / encrypted\n");
    } else {
      // Pairing was cancelled, failed, or the link dropped mid-way. Keep the
      // saved iPhone bond (deleting it here would break a good pairing);
      // if the iPhone itself "forgot" us, NimBLE handles the re-pair.
      LOGF("[BLE] pairing/encryption failed - disconnecting\n");
      bleServer->disconnect(info);
    }
  }
};

// Reads the iPhone's Current Time and sets the system clock.
// CTS gives the phone's LOCAL time; mktime() reads it in our TZ (BST-6).
NimBLEClient *clientFor(uint16_t connHandle) {
  if (connHandle != bleClientHandle) {
    bleClient = bleServer->getClient(connHandle);
    bleClientHandle = connHandle;
  }
  return bleClient;
}

bool readIphoneTime(uint16_t connHandle) {
  NimBLEClient *client = clientFor(connHandle);
  if (!client) {
    LOGF("[BLE] no client for connection\n");
    return false;
  }
  NimBLERemoteService *svc = client->getService(NimBLEUUID((uint16_t)0x1805));
  if (!svc) {
    LOGF("[BLE] no Current Time Service on phone\n");
    return false;
  }
  NimBLERemoteCharacteristic *chr =
      svc->getCharacteristic(NimBLEUUID((uint16_t)0x2A2B));
  if (!chr || !chr->canRead()) {
    LOGF("[BLE] Current Time characteristic missing/unreadable\n");
    return false;
  }

  NimBLEAttValue v = chr->readValue();
  if (v.size() < 7) {
    LOGF("[BLE] time read failed (%u bytes)\n", (unsigned)v.size());
    return false;
  }
  const uint8_t *d = v.data();

  struct tm t = {};
  t.tm_year = (int)(d[0] | (d[1] << 8)) - 1900;
  t.tm_mon = d[2] - 1;
  t.tm_mday = d[3];
  t.tm_hour = d[4];
  t.tm_min = d[5];
  t.tm_sec = d[6];
  t.tm_isdst = -1;
  if (t.tm_year < 124 || t.tm_mon < 0 || t.tm_mon > 11 || t.tm_mday < 1 ||
      t.tm_mday > 31 || t.tm_hour > 23 || t.tm_min > 59 || t.tm_sec > 59) {
    LOGF("[BLE] phone sent an invalid date\n");
    return false;
  }

  struct timeval tv;
  tv.tv_sec = mktime(&t);
  tv.tv_usec = (v.size() >= 9) ? (long)d[8] * 1000000L / 256 : 0;
  settimeofday(&tv, nullptr);
  LOGF("[BLE] clock set from iPhone: %04d-%02d-%02d %02d:%02d:%02d\n",
       t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min,
       t.tm_sec);
  return true;
}

// Subscribes to the iPhone's notification source (ANCS). This is what makes
// iOS ask "Allow Pomodoro to receive your notifications?" and then treat the
// ESP32 like a watch: it reconnects by itself whenever the ESP32 advertises.
// Incoming notification events are ignored - we only want the reconnects.
// Returns true when there is nothing more to try on this connection.
bool subscribeAncs(uint16_t connHandle) {
  NimBLEClient *client = clientFor(connHandle);
  if (!client)
    return false;
  NimBLERemoteService *svc =
      client->getService(NimBLEUUID("7905F431-B5CE-4E99-A40F-4B1E122D00D0"));
  if (!svc) {
    LOGF("[BLE] iPhone has no ANCS on this link\n");
    return true;
  }
  NimBLERemoteCharacteristic *src = svc->getCharacteristic(
      NimBLEUUID("9FBF120D-6301-42D9-8C58-25E699A21DBD"));
  if (!src || !src->canNotify()) {
    LOGF("[BLE] ANCS notification source missing\n");
    return true;
  }
  bool ok = src->subscribe(true,
                           [](NimBLERemoteCharacteristic *, uint8_t *, size_t,
                              bool) { /* ignored on purpose */ },
                           true);
  LOGF("[BLE] ANCS subscribe %s\n", ok ? "OK" : "refused (Allow on iPhone?)");
  return true;
}

void bleTimeTask(void *param) {
  NimBLEDevice::init(BLE_DEVICE_NAME);
  NimBLEDevice::setSecurityAuth(true, false, true); // bond, no MITM, SC
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT); // "Just Works"

  bleServer = NimBLEDevice::createServer();
  bleServer->setCallbacks(new BleTimeCallbacks());
  bleServer->advertiseOnDisconnect(true);

  // Advertising packet (max 31 bytes):
  //  - solicit Current Time Service (0x1805): we want the phone's time
  //  - solicit Apple Notification Center Service (ANCS): iOS automatically
  //    reconnects to paired accessories that use ANCS (like watches do),
  //    so the iPhone connects without a tap. We never read notifications.
  // The name goes in the scan response to keep the packet small.
  NimBLEAdvertisementData ad;
  ad.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  const uint8_t solicitCts[] = {3, 0x14, 0x05, 0x18}; // len, type, 0x1805
  ad.addData(solicitCts, sizeof(solicitCts));
  const uint8_t solicitAncs[] = {// len, type 0x15, ANCS UUID little-endian
                                 17,   0x15, 0xD0, 0x00, 0x2D, 0x12,
                                 0x1E, 0x4B, 0x0F, 0xA4, 0x99, 0x4E,
                                 0xCE, 0xB5, 0x31, 0xF4, 0x05, 0x79};
  ad.addData(solicitAncs, sizeof(solicitAncs));
  NimBLEAdvertisementData scanResp;
  scanResp.setName(BLE_DEVICE_NAME);

  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  adv->setAdvertisementData(ad);
  adv->setScanResponseData(scanResp);
  adv->enableScanResponse(true);
  adv->setMinInterval(32); // 20-30 ms for the first 30 s so the iPhone
  adv->setMaxInterval(48); // finds it fast; then slowed down (see below)
  adv->start();
  LOGF("[BLE] advertising as \"%s\"\n", BLE_DEVICE_NAME);

  uint32_t lastTry = 0, ancsAt = 0, unencryptedSince = 0;
  const uint32_t bleStart = millis();
  bool slowAdv = false;
  uint16_t ancsTriedOn = BLE_NO_CONN; // connection we already subscribed on
  while (true) {
    struct tm now;
    bool haveTime = getClock(&now);
    // First-pairing window counts from when BLE started, not from boot
    bool pairingWindow =
        !blePaired() && millis() - bleStart < BLE_PAIRING_WINDOW_MS;

    uint16_t h = bleConnHandle;
    // Ask the stack whether this link is encrypted right now
    bool encrypted =
        h != BLE_NO_CONN && bleServer->getPeerInfoByHandle(h).isEncrypted();

    // Connected but not encrypted yet = pairing in progress. Don't shut
    // down in the middle of it, but drop links that never pair (scanners).
    bool pairingNow = (h != BLE_NO_CONN && !encrypted);
    if (!pairingNow) {
      unencryptedSince = 0;
    } else if (unencryptedSince == 0) {
      unencryptedSince = millis() | 1;
    } else if (millis() - unencryptedSince > BLE_UNENCRYPTED_MAX_MS) {
      LOGF("[BLE] link never paired - dropping it\n");
      bleServer->disconnect(h);
      unencryptedSince = 0;
    }

    if (encrypted && !haveTime && millis() - lastTry >= 2000) {
      lastTry = millis();
      LOGF("[BLE] reading iPhone time...\n");
      haveTime = readIphoneTime(h);
    }
    // Subscribe to ANCS only once the clock is set: no more GATT reads run
    // on this link afterwards, so this task and the BLE host task (which
    // delivers the notifications) never use the client at the same time.
    if (encrypted && haveTime && h != ancsTriedOn) {
      if (subscribeAncs(h)) {
        ancsTriedOn = h;
        ancsAt = millis();
      }
    }

    // After subscribing, stay connected a little while so iOS can show
    // (and remember) the "Allow notifications" choice.
    bool lingering = ancsAt && bleConnHandle != BLE_NO_CONN &&
                     millis() - ancsAt < BLE_ANCS_LINGER_MS;
    if (haveTime && !pairingWindow && !lingering && !pairingNow)
      break; // clock is set and nobody needs to pair: done

    if (bleConnHandle == BLE_NO_CONN)
      ancsTriedOn = BLE_NO_CONN; // next connection gets a fresh attempt

    // No iPhone after 30 s: advertise only about once a second (Apple's
    // slow rate) so a long wait costs almost no power or heat.
    if (!slowAdv && millis() - bleStart >= 30000UL &&
        bleConnHandle == BLE_NO_CONN) {
      adv->stop();
      adv->setMinInterval(1636); // 1022.5 ms
      adv->setMaxInterval(1700); // ~1062 ms
      slowAdv = adv->start();    // false (e.g. restarted meanwhile): retry
      if (slowAdv)
        LOGF("[BLE] no iPhone yet - slow advertising\n");
    }
    vTaskDelay(pdMS_TO_TICKS(200));
  }

  LOGF("[BLE] done - switching Bluetooth off\n");
  NimBLEDevice::deinit(true);
  bleServer = nullptr;
  bleClient = nullptr;
  bleClientHandle = BLE_NO_CONN;
  bleConnHandle = BLE_NO_CONN;
  bleTimeActive = false;
  vTaskDelete(nullptr);
}

// Called from loop(): starts BLE once per boot when it is needed.
static bool wifiGraceRunning = false; // NTP grace period in progress
static uint32_t wifiUpSince = 0;      // when it began
void serviceBleTime() {
  if (bleTimeStarted)
    return;
  struct tm now;
  bool haveTime = getClock(&now);
  if (!haveTime) {
    // WiFi first. loop() only runs after setup() tried WiFi, so "not
    // connected" here means WiFi wasn't found -> use Bluetooth right away.
    // If WiFi IS connected, give internet time a short grace period (BLE
    // shares the radio and would slow the NTP sync).
    if (WiFi.status() == WL_CONNECTED ||
        (bootWifiConnected && millis() < BLE_NTP_GRACE_MS + 5000UL)) {
      // (WiFi joined at boot: ignore a momentary status flicker)
      if (!wifiGraceRunning) {
        wifiGraceRunning = true;
        wifiUpSince = millis();
      }
      if (millis() - wifiUpSince < BLE_NTP_GRACE_MS)
        return;
    } else {
      wifiGraceRunning = false;
    }
  }
  bool needPairing = !blePaired(); // never paired: open a pairing window
  bool needTime = !haveTime;
  if (!needPairing && !needTime) {
    bleTimeStarted = true; // clock set and iPhone paired: no BLE this boot
    return;
  }
  bleTimeStarted = true;
  bleTimeActive = true;
  LOGF("[BLE] starting: %s\n", needTime ? "no clock time" : "pairing window");
  // No WiFi: stop the driver's non-stop retry scanning so the shared radio
  // is free for Bluetooth (the worker still retries WiFi every 20-60 s).
  if (needTime && WiFi.status() != WL_CONNECTED)
    WiFi.setAutoReconnect(false);
  xTaskCreatePinnedToCore(bleTimeTask, "BleTime", 8192, nullptr, 1, nullptr,
                          0);
}
