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
- **Peer colour display.** `onResult` records `peerHue` from `mfr[8]` for the
  last-heard paired peer (same single-peer proximity model as before —
  whichever paired peer was heard most recently wins). Proximity now drives
  *brightness*: near = breathing at high value, far = dimmer, all in the peer's
  hue. Replaces the old blue→magenta gradient.

**Files.** All in `src/main.cpp`: `myHue`/`peerHue`/`hueProvisioned` globals,
`saveColor`/`loadColor`/`runColorPicker`, `buildAdvert` (extra byte),
`onResult` (peerHue), `setup` (first-boot picker), `loop` forget branch
(re-pick), proximity render block.
