#include <Arduino.h>
#include <NimBLEDevice.h>
#include <FastLED.h>
#include <Preferences.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_pm.h"
#include "esp_sleep.h"

// ── Configuration — adjust per deployment ────────────────────────────────────

// Protocol magic — identifies beacons running THIS firmware (formerly GROUP_ID).
// Only advertisements carrying this byte are considered; foreign 0xFFFF beacons
// are ignored. Change it to isolate a deployment that must not interact.
static constexpr uint8_t PROTO_MAGIC = 0xBE;

// Manufacturer-data layout (MFR_LEN bytes):
//   [0]=0xFF [1]=0xFF   company id (unregistered / test range)
//   [2]=PROTO_MAGIC
//   [3]=flags           bit0 (FLAG_PAIRING) = sender is currently in pairing mode
//   [4..7]=node id       little-endian, derived from the chip MAC
//   [8]=colour hue       this device's chosen colour (0–255), shown by paired
//                        peers when near. Set via the boot/reset colour picker.
// NOTE: this is 1 byte longer than the pre-colour (8-byte) protocol; peers
// running that older firmware are rejected on RX and must be reflashed.
static constexpr size_t  MFR_LEN      = 9;
static constexpr uint8_t FLAG_PAIRING = 0x01;

// RSSI threshold above which a paired peer is considered "close" (full magenta).
// NOTE: colour only, NOT detection range — any decodable packet from a paired
// peer marks it present. Coded PHY sensitivity bottoms out around -103 dBm.
//   -65 dBm ≈ 1 m  |  -75 dBm ≈ 3 m  |  -85 dBm ≈ 8 m  |  -95 dBm ≈ 25 m
static constexpr int8_t RSSI_NEAR = -95;

// How long without a packet before a paired peer is considered gone (ms).
// Must comfortably exceed SCAN_CYCLE_MS (below) so a couple of missed bursts
// (collision, brief occlusion) don't flap a paired peer's presence.
static constexpr uint32_t TIMEOUT_MS = 25000;

// Scan duty cycle: a periodic burst-and-sleep instead of small continuous
// windows. Peers advertise continuously at ADV_INTERVAL (1 Hz); a burst at
// least that long (with margin) is enough to guarantee catching one advert
// per cycle, regardless of the burst's phase — no coordination with peers
// needed, unlike duty-cycling advertising too, which would need synchronized
// windows on both sides to ever overlap. This also leaves one long, genuinely
// idle stretch (SCAN_SLEEP_MS) instead of many ~70 ms gaps, which is what
// actually lets the loop's idle wait (see idleWait()) put the chip in light
// sleep for meaningful stretches rather than paying a radio wake-up tax
// 10x/second.
static constexpr uint32_t SCAN_BURST_MS = 1300;  // active RX burst (1.3x ADV_INTERVAL)
static constexpr uint32_t SCAN_SLEEP_MS = 8700;  // fully-off stretch between bursts
static constexpr uint32_t SCAN_CYCLE_MS = SCAN_BURST_MS + SCAN_SLEEP_MS; // 10 s

// When several paired peers are near at once, their colours are shown one after
// another. PEER_CYCLE_MS = how long each peer's colour holds; PEER_GAP_MS = a
// short blank at the end of each slot so adjacent peers read as distinct (only
// applied when more than one peer is present).
static constexpr uint32_t PEER_CYCLE_MS = 2000;
static constexpr uint32_t PEER_GAP_MS   = 250;

// BLE advertising interval in units of 0.625 ms. 1600 = 1000 ms.
static constexpr uint16_t ADV_INTERVAL = 1600;

// TX power in dBm. ESP32-S3 tops out near +20 dBm; the chip clamps to its
// ceiling and the boot log prints what was actually applied.
static constexpr int TX_POWER_DBM = 20;

// Pairing.
static constexpr int      MAX_PAIRS         = 16;    // max paired peers stored
static constexpr uint32_t PAIRING_WINDOW_MS = 10000; // long-press pairing window
static constexpr uint32_t FORGET_HOLD_MS    = 10000; // hold BOOT this long to forget all

// LED strip wiring. Override per board from platformio.ini build_flags
// (e.g. -DLED_PIN=10 -DNUM_LEDS=1); the defaults below target the lolin_s3_mini.
#ifndef LED_PIN
#define LED_PIN 48          // WS2812B data GPIO (48 = onboard LED on lolin_s3_mini)
#endif
#ifndef NUM_LEDS
#define NUM_LEDS 10         // strip length
#endif
static constexpr uint8_t BRIGHTNESS = 60; // global FastLED brightness (0–255)

// Peak per-channel brightness for every LED effect (0–255). One knob to dim all
// modes together — idle rainbow, proximity magenta/gradient, pairing pulse and
// the feedback flashes. The global FastLED BRIGHTNESS scales on top of this.
static constexpr uint8_t MAX_BRIGHT = 128;

// BOOT button (active-low). Short press = radio on/off, long press = pairing.
// GPIO0 on most ESP32-S3 boards; GPIO9 on most ESP32-C3 boards incl. Xiao C3.
#ifndef BOOT_BUTTON_PIN
#define BOOT_BUTTON_PIN 0
#endif
static constexpr uint32_t LONG_PRESS_MS = 1000; // hold this long for a long press

// RSSI exponential moving average. Lower = smoother but slower to react.
static constexpr float ALPHA = 0.2f;

// ─────────────────────────────────────────────────────────────────────────────

CRGB leds[NUM_LEDS];

// This node's unique id, derived from the chip MAC in setup().
static uint32_t myId = 0;

// This node's chosen colour, as a hue (0–255). Broadcast in the advert and
// shown by paired peers when we're near. Chosen via runColorPicker() on first
// boot / full reset; persisted to NVS. hueProvisioned tracks whether a colour
// has ever been picked (i.e. whether the NVS key exists).
static uint8_t myHue         = 0;
static bool    hueProvisioned = false;

// Radio on/off (short press) and pairing window (long press). Both are read on
// the BLE task and written on the loop task, so volatile.
static volatile bool radioEnabled = true;
static volatile bool pairingMode  = false;

// Scan burst scheduling (see SCAN_BURST_MS/SCAN_SLEEP_MS above). scanActive is
// written on both the loop task (starting a burst) and the BLE host task
// (onScanEnd, when a burst ends) — single-word bool access is atomic, so no
// lock. nextBurstAt is only written from onScanEnd() and only read from loop().
static volatile bool     scanActive  = false;
static volatile uint32_t nextBurstAt = 0;

// Per-peer proximity, indexed 1:1 with pairedIds[]. Written by the scan callback
// when that paired peer is heard, read by loop() to render. uint32_t/int8_t/
// uint8_t single-word access is atomic on Xtensa/RISC-V, so no lock is needed
// for these fields (the id→index mapping is what pairMux protects).
//   peerSeenAt = millis() of last sighting (0 = never seen this power cycle)
//   peerRssi   = raw RSSI of that sighting
//   peerHue    = the peer's own chosen colour, from advert byte [8]
static volatile uint32_t peerSeenAt[MAX_PAIRS] = {0};
static volatile int8_t   peerRssi  [MAX_PAIRS];
static volatile uint8_t  peerHue   [MAX_PAIRS];
// Per-peer smoothed RSSI (loop task only) — one EMA per peer so each peer's
// brightness reacts independently while its colour is on screen.
static float smoothRssi[MAX_PAIRS];

// Paired-peer id set. Read on the BLE task (isPaired), written on the loop task
// (addPair) — guarded by a spinlock. Persisted to NVS.
static portMUX_TYPE pairMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t pairedIds[MAX_PAIRS];
static int      pairedCount = 0;

// New pairing candidates discovered on the BLE task, drained by loop() which
// owns the NVS write + LED feedback. FreeRTOS queues are task-safe.
static QueueHandle_t pairQueue = nullptr;

static Preferences prefs;

// ── Paired-set helpers ──────────────────────────────────────────────────────

// Index of `id` in the paired set, or -1 if not paired.
static int pairIndex(uint32_t id) {
  int idx = -1;
  portENTER_CRITICAL(&pairMux);
  for (int i = 0; i < pairedCount; i++) {
    if (pairedIds[i] == id) { idx = i; break; }
  }
  portEXIT_CRITICAL(&pairMux);
  return idx;
}

static bool isPaired(uint32_t id) { return pairIndex(id) >= 0; }

// Add to the in-RAM set. Returns false if already present or full. Loop task
// only; the caller persists with savePairs().
static bool addPair(uint32_t id) {
  if (isPaired(id)) return false;
  bool ok = false;
  portENTER_CRITICAL(&pairMux);
  if (pairedCount < MAX_PAIRS) {
    const int idx      = pairedCount;
    pairedIds[idx]     = id;
    peerSeenAt[idx]    = 0; // no sighting yet — clear any slot left by a forgotten peer
    pairedCount++;
    ok = true;
  }
  portEXIT_CRITICAL(&pairMux);
  return ok;
}

// NVS lives in its own partition and survives a normal `pio run -t upload`
// (only the app partition is rewritten). A full `erase_flash` still clears it.
static void loadPairs() {
  prefs.begin("beacon", false);
  size_t len = prefs.getBytes("pairs", pairedIds, sizeof(pairedIds));
  pairedCount = len / sizeof(uint32_t);
}

static void savePairs() {
  // Loop task is the only writer, so pairedIds is stable here.
  prefs.putBytes("pairs", pairedIds, pairedCount * sizeof(uint32_t));
}

// Device colour (hue) persistence. Loaded once in setup(); the presence of the
// key doubles as the "has this device been provisioned?" flag.
static void loadColor() {
  if (prefs.isKey("hue")) {
    myHue          = prefs.getUChar("hue", 0);
    hueProvisioned = true;
  }
}

static void saveColor(uint8_t h) {
  myHue          = h;
  hueProvisioned = true;
  prefs.putUChar("hue", h);
}

// Wipe all pairings from RAM and NVS. Loop task only.
static void forgetAllPairs() {
  portENTER_CRITICAL(&pairMux);
  pairedCount = 0;
  for (int i = 0; i < MAX_PAIRS; i++) peerSeenAt[i] = 0; // drop all proximity state
  portEXIT_CRITICAL(&pairMux);
  prefs.remove("pairs");
  prefs.remove("hue");      // force re-provisioning of the device colour
  hueProvisioned = false;
}

// ── BLE scan callback ───────────────────────────────────────────────────────

class BeaconCallbacks : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* dev) override {
    if (!dev->haveManufacturerData()) return;
    auto mfr = dev->getManufacturerData();
    if (mfr.size() < MFR_LEN) return;
    if (static_cast<uint8_t>(mfr[2]) != PROTO_MAGIC) return;

    const uint8_t  flags = static_cast<uint8_t>(mfr[3]);
    const uint32_t id    = static_cast<uint32_t>(static_cast<uint8_t>(mfr[4]))
                         | (static_cast<uint32_t>(static_cast<uint8_t>(mfr[5])) << 8)
                         | (static_cast<uint32_t>(static_cast<uint8_t>(mfr[6])) << 16)
                         | (static_cast<uint32_t>(static_cast<uint8_t>(mfr[7])) << 24);
    if (id == myId) return; // ignore our own echo, just in case

    const int idx = pairIndex(id);

    // Debug: every matching-magic advert we actually hear, paired or not —
    // lets us tell "peer's packet never arrived this burst" apart from
    // "arrived but something else dropped it" when detection misses.
    Serial.printf("RX id=0x%08X rssi=%d paired=%d peerPairing=%d at %lu\n",
                  id, dev->getRSSI(), idx >= 0, (flags & FLAG_PAIRING) != 0, millis());

    // Pairing forms only when BOTH nodes are in pairing mode. Hand the
    // candidate to loop() (which owns NVS writes + feedback); don't touch flash
    // from the BLE task.
    if (pairingMode && (flags & FLAG_PAIRING) && idx < 0) {
      xQueueSend(pairQueue, &id, 0);
    }

    // Proximity colour reacts to PAIRED peers only. Unpaired ids are ignored.
    // Record this sighting against the peer's own slot so loop() can render
    // each present peer's colour in turn.
    if (idx >= 0) {
      peerSeenAt[idx] = millis();
      peerRssi[idx]   = dev->getRSSI();
      peerHue[idx]    = static_cast<uint8_t>(mfr[8]); // the peer's chosen colour
    }
  }

  // Fires whenever a burst ends — naturally after SCAN_BURST_MS, or if
  // stop()/deinit() cut it short (radio toggled off). Either way: mark the
  // burst over and schedule the next one: loop()'s idleWait() sees
  // !scanActive and starts light-sleeping in SCAN_SLEEP_MS-worth of 100 ms
  // increments until nextBurstAt, instead of immediately restarting like the
  // old continuous-scan design did.
  void onScanEnd(const NimBLEScanResults&, int reason) override {
    scanActive  = false;
    nextBurstAt = millis() + SCAN_SLEEP_MS;
    Serial.printf("Scan burst END at %lu (reason=%d) — next burst due at %lu\n",
                  millis(), reason, nextBurstAt);
  }
};

// ── Radio control & advertising ─────────────────────────────────────────────

// Single reusable callback instance: NimBLEScan doesn't delete its callbacks and
// deinit(true) deletes the scan object, so a `new` would leak on every re-enable.
static BeaconCallbacks scanCallbacks;

// (Re)build the extended advertisement with the current node id and pairing
// flag. `restart` stops instance 0 first (needed to update data on-air while
// advertising); at first start there is nothing to stop.
static void buildAdvert(bool pairing, bool restart) {
  NimBLEExtAdvertising* adv = NimBLEDevice::getAdvertising();
  if (restart) adv->stop(0);

  NimBLEExtAdvertisement adData(BLE_HCI_LE_PHY_CODED, BLE_HCI_LE_PHY_CODED);
  adData.setTxPower(TX_POWER_DBM);
  adData.setLegacyAdvertising(false);
  adData.setScannable(false);
  adData.setConnectable(false);
  adData.setMinInterval(ADV_INTERVAL);
  adData.setMaxInterval(ADV_INTERVAL);

  uint8_t mfr[MFR_LEN] = {
      0xFF, 0xFF, PROTO_MAGIC,
      static_cast<uint8_t>(pairing ? FLAG_PAIRING : 0x00),
      static_cast<uint8_t>(myId & 0xFF),
      static_cast<uint8_t>((myId >> 8) & 0xFF),
      static_cast<uint8_t>((myId >> 16) & 0xFF),
      static_cast<uint8_t>((myId >> 24) & 0xFF),
      myHue, // [8] this device's chosen colour
  };
  adData.setManufacturerData(mfr, sizeof(mfr));

  adv->setInstanceData(0, adData);
  adv->start(0);
}

// Start one scan burst (SCAN_BURST_MS long); onScanEnd() marks it over and
// schedules the next one. Called from startBle() (first burst), from loop()
// (every subsequent burst, once nextBurstAt has passed), and when pairing
// mode ends (to resume the normal schedule immediately rather than waiting
// out whatever's left of SCAN_SLEEP_MS).
static void startScanBurst() {
  NimBLEDevice::getScan()->start(SCAN_BURST_MS);
  scanActive = true;
  Serial.printf("Scan burst START at %lu (%ums)\n", millis(), SCAN_BURST_MS);
}

// Scan indefinitely (duration 0 = forever), bypassing the burst/sleep
// schedule entirely. Used only while pairingMode is active: the pairing
// window is short (PAIRING_WINDOW_MS), rare, and user-initiated, so
// reliability matters far more than power there — a single missed burst
// would otherwise mean a whole retry. NimBLEScan::start() stops any
// in-progress burst first (default restart=true), so this is safe to call
// mid-burst. scanActive stays true throughout, which also makes idleWait()
// skip light sleep for the whole pairing window — not just a side effect,
// exactly the behaviour wanted here too.
static void startContinuousScan() {
  NimBLEDevice::getScan()->start(0);
  scanActive = true;
  Serial.printf("Continuous scan START at %lu (pairing mode)\n", millis());
}

// Fully bring up BLE: init, configure Coded-PHY advertising + bursty scan.
// Safe to call after deinit() — getScan()/getAdvertising() recreate their objects.
static void startBle() {
  NimBLEDevice::init("beacon");
  NimBLEDevice::setPower(TX_POWER_DBM);

  Serial.printf("TX power applied: requested=%d  adv=%d  scan=%d dBm\n",
                TX_POWER_DBM,
                NimBLEDevice::getPower(NimBLETxPowerType::Advertise),
                NimBLEDevice::getPower(NimBLETxPowerType::Scan));

  buildAdvert(pairingMode, false); // configure + start advertising

  // Scan burst setup: window == interval → ~100% RX while a burst is running
  // (the burst itself is what's duty-cycled, via startScanBurst()/onScanEnd(),
  // not this HCI-level window/interval — see SCAN_BURST_MS/SCAN_SLEEP_MS).
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&scanCallbacks, false);
  scan->setActiveScan(false);
  scan->setPhy(NimBLEScan::SCAN_CODED);
  scan->setInterval(48);
  scan->setWindow(48);
  scan->setDuplicateFilter(0); // report every packet; must follow setScanCallbacks
  scanActive  = false;
  nextBurstAt = 0; // start the first burst immediately
  startScanBurst();

  Serial.printf("BLE beacon started  id=0x%08X  paired=%d  rssi_near=%d dBm  "
                "scan burst=%ums sleep=%ums\n",
                myId, pairedCount, RSSI_NEAR, SCAN_BURST_MS, SCAN_SLEEP_MS);
}

// Turn the radio fully on or off. ON re-initialises the stack; OFF stops
// advertising (per-instance — no-arg stop() uses ext_adv_clear which fails while
// active) and scanning, then deinit(true) powers down the BLE controller.
static void setRadio(bool on) {
  if (on) {
    startBle();
  } else {
    NimBLEDevice::getScan()->stop();
    NimBLEDevice::getAdvertising()->stop(0);
    pairingMode = false; // can't pair with the radio off
    scanActive  = false; // no burst to resume once the radio comes back on
    for (int i = 0; i < MAX_PAIRS; i++) peerSeenAt[i] = 0; // let LEDs lapse to idle
    NimBLEDevice::deinit(true);
  }
}

// Replaces a plain delay(100) at the end of loop(). During a scan burst (or
// pairing mode's continuous scan — see startContinuousScan()), just delay
// normally: RX is active and shouldn't be disturbed. Otherwise, manual light
// sleep: esp_pm's automatic light sleep never actually engages on this core
// (CONFIG_PM_ENABLE is unset in the precompiled libs esp_pm_configure() links
// against here — confirmed at runtime, see docs/claude-power-optimization.md).
//
// First attempt at this (2026-07-20) dropped current a lot but also broke
// peers finding each other — suspected cause was light sleep disrupting the
// BLE controller's advertising schedule, but the actual failure may equally
// have been the pairing-window/burst-cycle mismatch fixed by
// startContinuousScan() above (that test used fresh, never-paired hardware,
// so it necessarily exercised pairing too, confounding the two). Re-enabled
// now that the pairing gap is fixed, to isolate whether light sleep alone is
// actually the problem. 100 ms increments (matching the loop's cadence)
// rather than one long block, in case a still-ticking once-per-second
// advertisement can be meaningfully delayed by sleeping too long at once.
static void idleWait() {
  if (scanActive) {
    delay(100);
    return;
  }
  esp_sleep_enable_timer_wakeup(100000); // 100 ms, in µs
  esp_light_sleep_start();
}

// ── Visual feedback ─────────────────────────────────────────────────────────

// Blink the whole strip a solid colour `times` times. Blocks briefly; the next
// loop() redraw restores the pattern.
static void flashFeedback(const CRGB& color, int times) {
  CRGB c = color;
  c.nscale8(MAX_BRIGHT); // cap feedback at the shared peak brightness
  for (int i = 0; i < times; i++) {
    fill_solid(leds, NUM_LEDS, c);
    FastLED.show();
    delay(120);
    fill_solid(leds, NUM_LEDS, CRGB::Black);
    FastLED.show();
    delay(120);
  }
}

// Pairing indicator: all pixels pulse yellow together — a clear "searching"
// heartbeat. Works identically for one LED or a full strip. Called every frame
// from loop() while pairing mode is active.
static void renderPairingScan() {
  uint8_t b = beatsin8(90, 20, MAX_BRIGHT); // ~1.5 Hz pulse
  fill_solid(leds, NUM_LEDS, CRGB(b, b, 0)); // equal red+green = yellow
}

// ── Device colour picker ──────────────────────────────────────────────────────

// Blocking colour picker, run on first boot and after a full reset. All LEDs
// cycle through the rainbow together; a short BOOT press captures the colour
// currently on screen and saves it as this device's colour. BLE runs on its
// own task, so advertising/scanning continue while this blocks loop()/setup().
static void runColorPicker() {
  Serial.println("── Colour picker: cycling rainbow — short-press BOOT to save device colour ──");

  // We may be entered with BOOT still held (the 10 s full-reset path). Wait for
  // release so the tail of that hold isn't mistaken for the selection press.
  while (digitalRead(BOOT_BUTTON_PIN) == LOW) delay(10);
  delay(50); // settle/debounce

  uint8_t hue = 0;
  for (;;) {
    fill_solid(leds, NUM_LEDS, CHSV(hue, 255, MAX_BRIGHT));
    FastLED.show();

    if (digitalRead(BOOT_BUTTON_PIN) == LOW) {     // selection press
      saveColor(hue);                              // capture the on-screen colour
      Serial.printf("Device colour saved: hue=%u\n", hue);
      while (digitalRead(BOOT_BUTTON_PIN) == LOW) delay(10); // wait for release
      flashFeedback(CHSV(hue, 255, 255), 2);       // confirm in the chosen colour
      return;
    }

    hue += 1;    // ~7.7 s for a full rainbow at delay(30)
    delay(30);
  }
}

// ── Setup ─────────────────────────────────────────────────────────────────────

void setup() {
  Serial.begin(115200);
  // With ARDUINO_USB_CDC_ON_BOOT, Serial is native USB CDC and re-enumerates on
  // reset — wait up to 3 s for the host so boot prints aren't lost.
  for (uint32_t t0 = millis(); !Serial && millis() - t0 < 3000;) {
    delay(10);
  }
  delay(100);

  // Attempt automatic DFS + light sleep. On this toolchain (arduino-esp32
  // 3.20017 via plain `framework = arduino`, which links precompiled libs
  // rather than rebuilding from source) CONFIG_PM_ENABLE is unset for every
  // target, so this reliably returns ESP_ERR_NOT_SUPPORTED and configures
  // nothing — confirmed via the printf below at runtime, not just inferred.
  // Kept anyway: harmless if it fails, and free extra savings if a future
  // core/build ever ships with CONFIG_PM_ENABLE on. The real sleep mechanism
  // right now is idleWait()'s manual esp_light_sleep_start(), which doesn't
  // depend on this. Config struct is target-specific — no unified typedef
  // across IDF targets.
#if CONFIG_IDF_TARGET_ESP32S3
  esp_pm_config_esp32s3_t pmConfig = {
#elif CONFIG_IDF_TARGET_ESP32C3
  esp_pm_config_esp32c3_t pmConfig = {
#endif
      .max_freq_mhz       = 80,
      .min_freq_mhz       = 40,
      .light_sleep_enable = true,
  };
  esp_err_t pmErr = esp_pm_configure(&pmConfig);
  Serial.printf("PM config: max=80 min=40 light_sleep=1  result=%s\n",
                pmErr == ESP_OK ? "OK" : esp_err_to_name(pmErr));

  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP); // BOOT is active-low

  FastLED.addLeds<WS2812B, LED_PIN, GRB>(leds, NUM_LEDS);
  FastLED.setBrightness(BRIGHTNESS);
  fill_solid(leds, NUM_LEDS, CRGB::Black);
  FastLED.show();

  // Unique id from the factory MAC (low 32 bits) — no storage needed for it.
  myId = static_cast<uint32_t>(ESP.getEfuseMac() & 0xFFFFFFFFULL);
  loadPairs();
  loadColor();
  pairQueue = xQueueCreate(8, sizeof(uint32_t));

  Serial.printf("Node id=0x%08X  loaded %d pairing(s)  hue=%u provisioned=%d\n",
                myId, pairedCount, myHue, hueProvisioned);

  // First boot (no colour ever picked): provision the device colour before the
  // radio starts so the very first advert already carries it.
  if (!hueProvisioned) runColorPicker();

  startBle();
}

// ── Main loop ─────────────────────────────────────────────────────────────────

void loop() {
  const uint32_t now = millis();

  // Start the next scan burst once its sleep phase has elapsed. Only loop()
  // starts bursts; onScanEnd() (BLE host task) only ever ends them and sets
  // nextBurstAt — no race on who calls scan->start().
  if (radioEnabled && !scanActive && now >= nextBurstAt) {
    startScanBurst();
  }

  static uint32_t pairingUntil = 0; // millis() deadline for the pairing window

  // ── BOOT button ─────────────────────────────────────────────────────────────
  //   short press (< 1 s) ....... radio on/off
  //   hold ≥ 1 s ................ pairing mode (fast rainbow, 10 s window)
  //   hold ≥ 10 s ............... forget all pairings (passes through pairing)
  static bool     btnDown     = false;
  static uint32_t btnDownAt   = 0;
  static bool     longFired   = false;
  static bool     forgetFired = false;
  const bool      pressed     = (digitalRead(BOOT_BUTTON_PIN) == LOW);
  const uint32_t  held        = now - btnDownAt; // only meaningful while btnDown

  if (pressed && !btnDown) {                 // press began
    btnDown     = true;
    btnDownAt   = now;
    longFired   = false;
    forgetFired = false;
  } else if (pressed && btnDown && !longFired && held >= LONG_PRESS_MS) {
    longFired = true;                        // ≥1 s → enter pairing mode
    if (radioEnabled) {
      pairingMode  = true;
      pairingUntil = now + PAIRING_WINDOW_MS;
      buildAdvert(true, true);               // advertise the pairing flag
      startContinuousScan();                 // reliability over power for this short window
      Serial.println("Pairing mode ON (10 s)");
    } else {
      Serial.println("Long press ignored — radio is off");
    }
  } else if (pressed && btnDown && !forgetFired && held >= FORGET_HOLD_MS) {
    forgetFired = true;                      // ≥10 s → forget all pairings
    pairingMode = false;                     // cancel the pairing window we passed through
    if (radioEnabled) {
      buildAdvert(false, true);
      startScanBurst();                      // back to the normal burst/sleep schedule
    }
    forgetAllPairs();
    Serial.println("All pairings FORGOTTEN (10 s hold)");
    flashFeedback(CRGB::Red, 5);
    runColorPicker();                        // re-provision the device colour
    if (radioEnabled) buildAdvert(false, true); // broadcast the new hue
  } else if (!pressed && btnDown) {          // released
    btnDown = false;
    if (!longFired && !forgetFired) {        // SHORT PRESS → toggle radio
      radioEnabled = !radioEnabled;
      setRadio(radioEnabled);
      flashFeedback(radioEnabled ? CRGB::Green : CRGB::Red, 3);
      Serial.printf("Radio %s (short press)\n", radioEnabled ? "ENABLED" : "DISABLED");
    }
  }

  // Drain pairing candidates found on the BLE task; persist + acknowledge each.
  if (pairQueue) {
    uint32_t id;
    while (xQueueReceive(pairQueue, &id, 0) == pdTRUE) {
      if (addPair(id)) {
        savePairs();
        Serial.printf("Paired with 0x%08X  (total %d)\n", id, pairedCount);
        flashFeedback(CRGB::Blue, 5);
      }
    }
  }

  // Expire the pairing window and drop the pairing flag from the advert.
  if (pairingMode && now >= pairingUntil) {
    pairingMode = false;
    if (radioEnabled) {
      buildAdvert(false, true);
      startScanBurst(); // back to the normal burst/sleep schedule
    }
    Serial.println("Pairing mode OFF");
  }

  // ── Proximity → colour (paired peers only) ──────────────────────────────────
  // Collect the paired peers heard within TIMEOUT_MS and advance their per-peer
  // RSSI EMAs; peers gone silent decay back to the floor. pairedCount/pairedIds
  // are written only on this (loop) task, so reading them here is lock-free.
  int present[MAX_PAIRS];
  int nPresent = 0;
  for (int i = 0; i < pairedCount; i++) {
    if (peerSeenAt[i] != 0 && (now - peerSeenAt[i]) < TIMEOUT_MS) {
      smoothRssi[i] = ALPHA * peerRssi[i] + (1.0f - ALPHA) * smoothRssi[i];
      present[nPresent++] = i;
    } else {
      smoothRssi[i] = -127.0f;
    }
  }

  static uint8_t  hue         = 0; // idle rainbow phase
  static uint32_t cycleIdx    = 0; // which present peer's colour is showing
  static uint32_t slotSince   = 0; // millis() the current slot began
  static int      prevPresent = 0;
  if (prevPresent == 0 && nPresent > 0) { cycleIdx = 0; slotSince = now; } // clean start
  prevPresent = nPresent;

  int shownPeer = -1; // for diagnostics
  if (pairingMode) {
    renderPairingScan(); // yellow pulse — "searching"
  } else if (nPresent == 0) {
    hue += 1; // slow idle rainbow
    fill_rainbow(leds, NUM_LEDS, hue, 255 / NUM_LEDS);
    for (int i = 0; i < NUM_LEDS; i++) leds[i].nscale8(MAX_BRIGHT); // cap peak
  } else {
    // Show each present peer's own colour in turn, PEER_CYCLE_MS per peer.
    if (now - slotSince >= PEER_CYCLE_MS) { cycleIdx++; slotSince = now; }
    const int      i      = present[cycleIdx % nPresent];
    const uint32_t inSlot = now - slotSince;
    shownPeer = i;

    if (nPresent > 1 && inSlot >= PEER_CYCLE_MS - PEER_GAP_MS) {
      fill_solid(leds, NUM_LEDS, CRGB::Black); // brief gap so peers read as distinct
    } else if (smoothRssi[i] >= RSSI_NEAR) {
      // Near: breathe this peer's own colour at high brightness.
      uint8_t pulse = beatsin8(40, 40, MAX_BRIGHT); // ~1.5 s breathe
      fill_solid(leds, NUM_LEDS, CHSV(peerHue[i], 255, pulse));
    } else {
      // Farther out: same peer colour, brightness scaled by proximity so the
      // strip fades up as the peer approaches (floor keeps it faintly visible).
      float t = constrain((smoothRssi[i] + 127.0f) / (RSSI_NEAR + 127.0f), 0.0f, 1.0f);
      uint8_t val = 30 + static_cast<uint8_t>((MAX_BRIGHT - 30) * t);
      fill_solid(leds, NUM_LEDS, CHSV(peerHue[i], 255, val));
    }
  }
  FastLED.show();

  // Diagnostic line throttled to ~1 Hz (was every 100 ms loop) — status doesn't
  // need finer resolution and this cuts USB CDC activity by 10x. Button/pairing
  // events above still log immediately regardless of this gate.
  static uint32_t lastStatusPrint = 0;
  if (now - lastStatusPrint >= 1000) {
    lastStatusPrint = now;
    if (shownPeer >= 0) {
      Serial.printf("present=%d/%d  pairing=%d  showing 0x%08X hue=%u smooth=%.1f\n",
                    nPresent, pairedCount, pairingMode,
                    pairedIds[shownPeer], peerHue[shownPeer], smoothRssi[shownPeer]);
    } else {
      Serial.printf("present=%d/%d  pairing=%d  (idle)\n",
                    nPresent, pairedCount, pairingMode);
    }
  }

  idleWait();
}
