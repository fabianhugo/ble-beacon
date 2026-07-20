# Device colour picker & peer-colour display — notes & decisions

## 2026-07-20 — feature added

**Request.** On very first boot, or after a full reset (10 s BOOT hold, which
already forgets all pairings), run a colour picker: cycle the rainbow on all
LEDs; a short press captures the on-screen colour and saves it as *this*
device's colour. When a paired peer comes close, show the *peer's* chosen
colour instead of the previous fixed magenta. The advert must carry the colour.

**Design decisions.**
- **Colour = 1 hue byte (0–255), not RGB.** The picker cycles hue, so a single
  byte captures the choice, keeps the advert small, and maps directly to
  `CHSV(hue,255,val)`. Alternative (3-byte RGB) rejected as unnecessary — the
  picker only ever produces saturated rainbow colours.
- **Provisioned-state detection via `prefs.isKey("hue")`.** No separate flag.
  First boot → key absent → run picker. `loadColor()` sets `myHue` +
  `hueProvisioned`.
- **Full reset re-provisions.** The 10 s hold path (`forgetAllPairs`) now also
  `prefs.remove("hue")` and calls `runColorPicker()` inline, then rebuilds the
  advert with the new hue.
- **Picker is blocking.** BLE runs on the NimBLE task, so a blocking picker in
  `loop()`/`setup()` doesn't stall advertising/scanning. Picker waits for
  button *release* first (it may be entered with BOOT still held from the 10 s
  reset), then samples the next press as the deliberate selection. If the user
  never presses, the device stays in the picker — intentional: it has no colour
  to broadcast yet.
- **Advert layout extended 8→9 bytes.** New byte `[8]` = hue. `MFR_LEN` bumped
  to 9. **Protocol break:** old 8-byte firmware peers are now rejected on RX
  (`mfr.size() < MFR_LEN`). All devices must run this firmware.
- **Peer colour display — initially single-peer, then per-peer.** First cut
  tracked only the last-heard peer's hue. Superseded same day (2026-07-20, see
  below) by a per-peer model at the user's request.

**Files.** All in `src/main.cpp`: `myHue`/`peerHue`/`hueProvisioned` globals,
`saveColor`/`loadColor`/`runColorPicker`, `buildAdvert` (extra byte),
`onResult` (peerHue), `setup` (first-boot picker), `loop` forget branch
(re-pick), proximity render block.

## 2026-07-20 — per-peer colour cycling

**Request.** Show *every* nearby paired peer's colour, one after another,
instead of only the most-recently-heard peer.

**Design.**
- **Per-peer proximity state, indexed 1:1 with `pairedIds[]`.** Replaced the
  single `peerSeen`/`lastSeenMs`/`lastRSSI`/`peerHue` scalars with arrays
  `peerSeenAt[]`, `peerRssi[]`, `peerHue[]` (BLE-task writes, lock-free single
  word) plus `smoothRssi[]` (loop-task EMA, one per peer). `pairIndex(id)`
  (new) returns the slot; `isPaired` is now `pairIndex(id) >= 0`; `onResult`
  writes the sighting into that slot.
- **Slot hygiene.** `addPair` zeroes the new slot's `peerSeenAt` (a reused index
  from a forgotten peer could otherwise show stale colour); `forgetAllPairs`
  and radio-off zero all `peerSeenAt`.
- **Render = timed slideshow.** Each frame `loop()` builds the list of peers
  seen within `TIMEOUT_MS`. If none → idle rainbow. Otherwise it shows one
  peer's colour for `PEER_CYCLE_MS` (2000 ms), advancing `cycleIdx % nPresent`,
  with a `PEER_GAP_MS` (250 ms) blank at the end of each slot *only when >1 peer
  is present* so adjacent peers read as distinct (single peer = steady, no
  blink). `prevPresent` resets the cycle cleanly on the 0→N transition.
  Brightness within a slot still encodes that peer's proximity (near = breathe,
  far = dim, same math as before).
- Constants `PEER_CYCLE_MS` / `PEER_GAP_MS` added near `TIMEOUT_MS`.

**Note / possible follow-up.** With many peers present the round-robin means an
individual peer's colour is only visible 1/N of the time and its RSSI-driven
brightness updates only while shown. Fine for the expected handful of peers;
revisit (e.g. spatial split across the strip) if peer counts grow.
