# Power optimization — working notes & decisions

## 2026-07-20 — burst scanning vs. continuous windowed scan

**Context.** After the "reduce scanning duty cycle, implement deepsleep" commit
(9e834d7), measured current is still ~90 mA. User confirmed the 1 s reaction
latency to a nearby paired peer can be relaxed to ~10 s, and asked whether
there are common, tested send/receive duty-cycle patterns that exploit that
slack. This entry is the analysis given in response; no code was changed yet
— it's a proposal pending the user's go-ahead.

**Current scheme (`src/main.cpp`):**
- `ADV_INTERVAL` = 1600 units = 1000 ms — advertises continuously at 1 Hz.
- Scan: `setInterval(160)` / `setWindow(48)` = 100 ms period, 30 ms RX → 30%
  duty cycle, run *continuously* (NimBLE controller hardware duty-cycles the
  radio; `onScanEnd()` always restarts it while `radioEnabled`).
- `TIMEOUT_MS` = 8000 — peer considered gone after ~8 missed adverts.
- Catch probability per `TIMEOUT_MS` window: 8 independent 30%-duty tries
  against a 1 Hz advertiser ⇒ miss-all ≈ 0.7^8 ≈ 5.8%, catch ≈ 94%.

**Finding.** The continuous windowed scan already lets the radio go idle in
the gaps between windows (that's the point of window < interval), but the
gaps are only ~70 ms long, 10×/second, forever. Each scan-window open/close
is a radio state transition with a largely fixed energy cost (calibration,
oscillator settle) independent of how short the RX burst is — paying that
tax 10×/s adds up, and gaps that short don't let `esp_pm` reach its deeper
idle states even though light-sleep is enabled. Continuous small-window
duty-cycling optimizes the wrong thing once multi-second latency is
acceptable.

**Standard low-power pattern (asset-tag / beacon-scanner practice):**
periodic **burst scanning** — stop the radio entirely for a long stretch,
then run one active scan burst long enough to guarantee catching at least
one advertisement from the peer, then stop again. Rule of thumb: burst
length ≥ peer's advertising interval (+ drift margin), which turns "catch
probability" from a statistical accumulation over many small tries into a
near-certain single catch per cycle — at a *lower* average duty cycle,
because the "off" phase is one uninterrupted stretch the MCU/radio can sleep
through instead of 70 ms fragments.

**Concrete proposal (not yet applied):**
- Keep `ADV_INTERVAL` at 1 s (TX is already a minor contributor, ~1–3 mA) —
  or relax it to 3–5 s for a small further win, if the burst scan is sized to
  match.
- Replace the continuous windowed scan with an app-driven burst cycle: scan
  burst ≈ 1.2–1.3 s (100% RX during the burst, i.e. window == interval),
  sleep phase ≈ 6.7–8.7 s, total cycle ≈ 8–10 s. Use NimBLE's
  `scan->start(durationMs)` so it auto-stops; don't restart from
  `onScanEnd()` — let a `millis()` timer in `loop()` own the burst/sleep
  state machine instead (this needs `onScanEnd()` to stop fighting the app
  state, since today it unconditionally restarts scanning).
- Raise `TIMEOUT_MS` to ~16–20 s (2–3 cycle misses of tolerance) so one bad
  cycle (collision, brief occlusion) doesn't flap the LED state, while still
  landing within the ~10 s reaction budget on average.
- Expected effect: duty cycle drops from 30% (continuous) to ~15% (bursty),
  *and* the sleep phase is one long low-power stretch instead of 67
  fragments per 8 s — should beat the current draw by more than the raw
  duty-cycle ratio suggests, because per-transition radio energy tax is paid
  far less often.

**Open question / secondary lever flagged, not confirmed:** ESP32-S3 boards
with `ARDUINO_USB_CDC_ON_BOOT=1` (both envs here use it) are known in the
field to prevent `esp_pm` light sleep from engaging while the USB
Serial/JTAG peripheral is active, independent of the BLE duty cycle. Worth
testing current draw powered from a bench supply/battery with USB physically
unplugged, since a USB-tethered measurement may never show the sleep gains
regardless of scan pattern. Not verified against this hardware — flagged as
a hypothesis to check before concluding the burst-scan change under-delivers.

**Decision:** none yet — analysis presented to user, implementation deferred
until they confirm the approach (particularly the `TIMEOUT_MS` /
reaction-latency tradeoff and whether to also relax `ADV_INTERVAL`).

## 2026-07-20 — USB CDC test result: no change. Root cause found: CONFIG_PM_ENABLE is unset

**Test.** Built `beacon_c3` with `ARDUINO_USB_CDC_ON_BOOT=0` (overriding the
board's default of 1 — confirmed via `compile_commands.json` that our `=0`
is the last `-D` on the command line, so it wins) using
`~/fw/WLED/pioVENV`. Flashed to the Xiao C3. User confirmed Serial is indeed
silent (expected) but **measured current is still ~90 mA, unchanged**. USB
CDC is ruled out as the (sole) explanation.

**Root cause found.** `platformio.ini` uses plain `framework = arduino`
(espressif32@^6.9.0, arduino-esp32 core 3.20017). This framework links
**precompiled** static libs from
`~/.platformio/packages/framework-arduinoespressif32/tools/sdk/<chip>/*.a`,
built against a fixed `sdkconfig` baked into the package — it is NOT
rebuilt from source, so nothing in `platformio.ini` (`build_flags`,
`board_build.*`) can change sdkconfig options for it. Checked that baked-in
sdkconfig directly:

```
$ grep PM_ENABLE tools/sdk/esp32c3/sdkconfig
# CONFIG_PM_ENABLE is not set
```

Same result for `esp32` and `esp32s3` sdkconfig in this same core release —
**`CONFIG_PM_ENABLE` is unset for every target**, not just C3. Per ESP-IDF's
documented behavior, `esp_pm_configure()` compiled against a
`CONFIG_PM_ENABLE`-disabled build returns `ESP_ERR_NOT_SUPPORTED` and does
nothing: no DFS, no automatic light sleep. (Not yet confirmed live via the
serial printout in `setup()` — that line was silent in this test build
because Serial was disabled for the same run. Worth a follow-up build with
Serial back on, just to see `pmErr` printed, if we want direct runtime
confirmation rather than static sdkconfig inspection.)

This means the entire `esp_pm_configure()` call added in commit `9e834d7`
("reduce scanning duty cycle, implement deepsleep") has almost certainly
been a silent no-op the whole time, on both boards — which explains why
current draw didn't move between that commit, the scan-duty-cycle tuning,
and this USB CDC test: none of the "sleep" machinery was ever actually
engaging. The CPU has likely been spinning at full clock (no DFS) this
entire time.

Confirmed this is a limitation of the `framework = arduino` build path
specifically: `builder/frameworks/arduino.py` only wires up sdkconfig
customization when `espidf` is also in `PIOFRAMEWORK` (i.e. hybrid
`framework = arduino, espidf`, which recompiles the Arduino core as an IDF
component instead of linking prebuilt libs). Plain `arduino` framework has
no sdkconfig hook at all — confirmed by grepping for `sdkconfig` in
`arduino.py` vs. `espidf.py` in the installed platform package.

**Way forward without a full build-system migration:** `esp_light_sleep_start()`
(manual/explicit light sleep) is a *different* API from the automatic,
idle-task-driven light sleep that `esp_pm_configure(light_sleep_enable=true)`
enables — the manual entry point does not require `CONFIG_PM_ENABLE` and is
available unconditionally. Rather than fixing the sdkconfig (which would mean
migrating to hybrid `arduino, espidf` framework — a real restructuring
effort), the burst-scan design already proposed (2026-07-20, above) can call
`esp_light_sleep_start()` explicitly during its "sleep phase" — the BLE
radio is already fully stopped there by design, so there's no conflict with
scan/advertising state. This should be the more direct path to actually
observing a current drop.

**Decision:** none yet. Two possible next steps, pending user direction:
(a) do a quick serial-enabled build purely to confirm `pmErr != ESP_OK` at
runtime, for certainty; (b) go straight to implementing the burst-scan +
explicit `esp_light_sleep_start()` design, which sidesteps the
`CONFIG_PM_ENABLE` limitation entirely and is the actual fix regardless of
what the confirmation would show.

**Runtime confirmation (same day).** Added a temporary `beacon_c3_debugpm`
env in `platformio.ini` (`extends = env:beacon_c3`, just flips
`ARDUINO_USB_CDC_ON_BOOT` back to 1 so Serial works) purely to read the boot
log; not for power measurement. Flashed to the Xiao C3 on `/dev/ttyACM0`
(`pio run -e beacon_c3_debugpm -t upload --upload-port /dev/ttyACM0`).
`pio device monitor` doesn't work non-interactively in this environment
(needs a real tty for miniterm) — read the boot log instead with a small
pyserial script that opens the port, toggles DTR/RTS to reset the board, and
reads for a few seconds. Boot log:

```
PM config: max=80 min=40 light_sleep=1  result=ESP_ERR_NOT_SUPPORTED
```

Confirms the static-analysis hypothesis exactly: `esp_pm_configure()`
returns `ESP_ERR_NOT_SUPPORTED` at runtime. Root cause fully confirmed, both
statically (`CONFIG_PM_ENABLE` unset in the precompiled sdkconfig) and at
runtime (the actual boot-time error code). No further verification needed —
next step is implementing the `esp_light_sleep_start()`-based fix, which
does not depend on `CONFIG_PM_ENABLE`.

Note: `src/main.cpp` was independently edited in a different session while
this test ran (added a colour-picker feature, id/hue fields, renamed
`peerSeen` → `peerSeenAt` etc. — one leftover reference caused a compile
error mid-test, already fixed elsewhere before the debug build succeeded).
The debug build and this finding are orthogonal to those changes.

**Housekeeping:** `platformio.ini` currently has `beacon_c3`'s
`ARDUINO_USB_CDC_ON_BOOT` left at `0` from the earlier USB-CDC test (ruled
out as a factor, but harmless to leave off — Serial is unused for power
measurement anyway) and the temporary `beacon_c3_debugpm` env is still
present for future debugging. Neither has been reverted; flag for cleanup
once the real fix lands.

## 2026-07-20 — implemented burst-scan + manual light sleep

**What changed (`src/main.cpp`):** replaced the continuous small-window scan
with a burst/sleep cycle, and replaced the tail `delay(100)` in `loop()`
with manual `esp_light_sleep_start()` during the gap between bursts.
Advertising is left continuous (unchanged, `ADV_INTERVAL` still 1s) — only
deliberately, since duty-cycling advertising too would need synchronized
windows on both peers to ever overlap (see reasoning already captured
above); duty-cycling only the receive side, with burst length ≥ the peer's
(fixed) advertising interval, guarantees a catch regardless of phase.

- `SCAN_BURST_MS = 1300`, `SCAN_SLEEP_MS = 8700` (10 s cycle). Burst is
  `window == interval` (~100% RX) via `NimBLEScan::start(SCAN_BURST_MS)`;
  `onScanEnd()` marks `scanActive = false` and sets
  `nextBurstAt = millis() + SCAN_SLEEP_MS` instead of auto-restarting like
  the old design. `loop()` starts the next burst once `nextBurstAt` passes.
- `TIMEOUT_MS` raised from 8000 → 25000 (2.5 cycles of tolerance) so a
  missed burst doesn't flap a paired peer's presence.
- `idleWait()` replaces the old `delay(100)`: during a burst, plain
  `delay(100)` (don't disturb active RX); otherwise
  `esp_sleep_enable_timer_wakeup(100000); esp_light_sleep_start();` — manual
  light sleep in ~100 ms increments, matching the existing loop cadence
  (button/long-press timing and LED animation frame rate are unaffected).
  100 ms increments were chosen specifically over one long ~8.7 s sleep
  block because advertising keeps running throughout — a short increment
  limits how long a still-ticking once-per-second advertisement could be
  delayed if `esp_light_sleep_start()` isn't fully coordinated with the BLE
  controller's own scheduling (it doesn't need `CONFIG_PM_ENABLE`, but it's
  also not designed with BT-coexistence in mind the way the automatic
  esp_pm-driven light sleep is).

**Empirical validation (not just code review).** Whether manual light sleep
actually coexists safely with a continuously-advertising NimBLE stack was a
real open question (manual sleep isn't the "officially coordinated" path;
that's what the broken automatic esp_pm mechanism was for). Rather than
assume, tested on real hardware: flashed to the Xiao C3 via the
`beacon_c3_debugpm` env (Serial on) and read the boot + status log over ~25
continuous seconds spanning more than two full 10 s burst/sleep cycles —
no crash, no hang, no reset; `present=…` status lines kept printing at the
expected ~1 Hz. One cosmetic artifact: a log line came through garbled once
(dropped prefix) right around a sleep transition — consistent with light
sleep perturbing the USB CDC peripheral mid-transmission, harmless, and
irrelevant to the production build anyway (CDC is off there). Did not have
a second paired peer on hand to verify advertising is still received by
another node during this test — worth confirming with two boards.

**Deployed for measurement:** flashed the production `beacon_c3` build
(`ARDUINO_USB_CDC_ON_BOOT=0`, same as the earlier USB-CDC test) to the board
now connected — user swapped which physical microcontroller is attached
mid-session, so this is a fresh flash of the new board, not a continuation
of the earlier one. Awaiting the current-draw measurement.

**Decision:** proceed with this design over pursuing the `CONFIG_PM_ENABLE`
sdkconfig fix (hybrid `arduino, espidf` framework migration) for now, since
it doesn't require a build-system migration and is empirically stable.
Revisit the hybrid-framework path only if this doesn't move the measured
current enough on its own.

## 2026-07-20 — manual light sleep confirmed to break BLE advertising; reverted

**Result from the user's actual measurement:** current dropped a lot (30 mA
baseline, occasional 90 mA bursts — matches the burst-scan duty cycle
exactly), so the manual `esp_light_sleep_start()` genuinely was engaging.
But: **the two paired nodes stopped finding each other.** This is exactly
the coexistence risk flagged (but not confirmed) when the design was first
proposed — manual light sleep isn't coordinated with the BLE controller's
own scheduling the way the automatic, `esp_pm`-driven light sleep would be
(that coordination is precisely what `CONFIG_PM_ENABLE` gates, and it's
unset here). The 25 s stability test done before handing this off only
checked "does it crash" on a single board — it didn't (and with only one
board on hand, couldn't) check "is the advertisement still reliably
receivable by a second node," which is exactly where it silently broke.
Lesson: a stability smoke test on one node is not equivalent to an
end-to-end functional test across two.

Further, mildly corroborating evidence: while reflashing the fix, the
board's USB CDC port kept re-enumerating (`/dev/ttyACM0` → `ttyACM2` →
dropped mid-upload with `BrokenPipeError`/`Input/output error`) — consistent
with light sleep also perturbing the USB peripheral, not just BLE. Not
conclusive on its own, but points the same direction.

**Reverted:** `idleWait()` no longer calls `esp_light_sleep_start()` —
back to a plain `delay(100)` for the scan-off gap. The burst-scan duty
cycling itself (1.3 s active / 8.7 s off, `TIMEOUT_MS` at 25 s) is kept —
it doesn't touch CPU sleep at all, so it's not implicated in the pairing
failure, and should still give a real (if smaller) win purely from less
scan RX time. Flashed this reverted build to the board on this machine.

**Still outstanding:**
- Confirm burst-scan-only (no light sleep) restores pairing between the two
  boards, and re-measure current with just that change.
- The *other* physical board (not attached to this dev machine right now)
  is presumably still running the light-sleep build that broke pairing —
  needs reflashing with the reverted firmware too.
- Real CPU-level sleep savings remain blocked on either (a) properly fixing
  `CONFIG_PM_ENABLE` via the hybrid `arduino, espidf` framework migration
  (the coordinated, BT-aware path), or (b) a lower-risk lever that doesn't
  touch sleep at all, e.g. a static `setCpuFrequencyMhz()` reduction (a
  simple clock-divider change, not the automatic-scaling framework, so it
  shouldn't need `CONFIG_PM_ENABLE` or risk BT desync the way sleep does —
  unverified, would need the same kind of two-board empirical check before
  trusting it).

## 2026-07-20 — found the real pairing bug; re-enabled light sleep to isolate the confound

User reported (after the burst-scan-only revert): current draw not visibly
reduced (expected — scan RX was only ~5-10 mA of the 40-90 mA total per the
README's own estimate, so 30%→13% duty barely moves the needle; the earlier
90→30 mA drop came almost entirely from the reverted light sleep). They then
asked, pointedly, whether light sleep was *also* responsible for the pairing
failure specifically — a good question that surfaced a real, independent bug.

**Found:** `PAIRING_WINDOW_MS` (10,000 ms) equals `SCAN_CYCLE_MS`
(1300+8700 = 10,000 ms) — no margin at all. During any single pairing
attempt, a device gets exactly one ~1.3 s scan burst opportunity to catch
the peer's pairing-flagged advert, and depending on phase alignment between
the two independent 10 s timers, that one opportunity can easily fall
entirely outside the peer's pairing window. Unlike steady-state detection —
where the peer advertises indefinitely, so eventually any burst lands
inside it, and `TIMEOUT_MS` (25 s) tolerates a couple of misses anyway —
pairing is a single 10 s shot with zero slack. This alone could fully
explain "the two microcontrollers do not find each other anymore," since
the hardware swap earlier in the session meant that test necessarily
exercised fresh, unpaired boards — i.e. it exercised pairing, not just
steady-state redetection, and the two failure modes were confounded in that
one test. Root cause was never confirmed to be light sleep specifically;
it was inferred, and this alternative explanation had equal or better
standing.

**Fixed:** pairing mode now bypasses the burst schedule entirely.
`startContinuousScan()` (`NimBLEScan::start(0)` — scan forever) is called
when entering pairing mode (long-press) and `startScanBurst()` resumes the
normal schedule when pairing mode ends (window expiry, or the forget-hold
path) — see `src/main.cpp` around the `pairingMode` transitions. Pairing is
rare, short, and user-initiated, so spending full power on reliability for
those 10 s is the right trade. This also means `scanActive` stays true for
the whole pairing window, so `idleWait()` naturally skips light sleep
throughout pairing too — not just incidentally convenient, but arguably the
correct behavior regardless of what we conclude about light sleep generally.

**Re-enabled light sleep in `idleWait()`** (undoing the prior revert) now
that the pairing confound is removed, specifically to let the user isolate
whether light sleep alone still breaks anything — steady-state proximity
detection between two *already-paired* nodes, in particular — with a clean
test. Flashed to both physical boards (now both attached to this machine
simultaneously: `/dev/ttyACM0` serial `24:EC:4A:CE:24:FC`, `/dev/ttyACM2`
serial `58:8C:81:9D:17:2C`). Both are on the `beacon_c3` env
(`ARDUINO_USB_CDC_ON_BOOT=0`), so no serial output is available to verify
boot from here — verification now depends on the physical
pairing/proximity test and a current measurement, which only the user can
do.

**Awaiting:** does pairing now succeed reliably with light sleep active?
Does steady-state proximity detection hold up once paired? Does current
return to the ~30 mA seen in the first light-sleep attempt? If pairing
works now but steady-state detection still breaks, that would (finally)
implicate light sleep's effect on continuous advertising specifically,
isolated from the pairing-window bug.

## 2026-07-20 — light sleep root-caused and reverted; back to the original continuous scan

**Dual-board test result:** with the pairing-window bug fixed and light
sleep re-enabled, captured serial logs from both boards simultaneously
(powered on, adjacent, both paired to each other from an earlier NVS state
— `present=0/1` on each). Over ~40 s spanning 4 scan bursts per board (8
burst-windows total), confirmed the burst/sleep cycle timing itself was
correct (~10.06-10.08 s between consecutive `Scan burst END` events,
matching `SCAN_BURST_MS + SCAN_SLEEP_MS` almost exactly — the earlier
"11.4 s burst" reading was a mis-read of a too-short, truncated capture,
not a real timing bug). But: **zero `RX id=...` lines on either board,
ever** — neither board heard anything from the other, despite proximity
and despite 8 total burst-window opportunities.

**Root cause:** `esp_light_sleep_start()` is a whole-chip power state, not
a per-task delay — calling it from the loop task halts the entire SoC,
including whatever internal timer the BLE controller depends on to fire
its own scheduled advertising event. Only one wakeup source was configured
(`esp_sleep_enable_timer_wakeup(100000)`, a plain 100 ms RTC timer) —
nothing coordinates the sleep/wake cycle with the BT stack's independent
1 Hz advertising schedule the way `CONFIG_PM_ENABLE`'s automatic light
sleep would. Practical effect: advertising was very likely almost entirely
suppressed during the ~8.7 s "off" gap, becoming accidentally confined to
each board's own ~1.3 s scan-burst window (the only time the chip stays
awake for reasons unrelated to sleep). Since two boards' burst schedules
run on independent, unsynchronized phases from power-on, whether their
windows overlap is down to chance — matching "sometimes they find each
other, sometimes they just don't" exactly. This was the user's own
hypothesis, going in, and the dual-board capture confirmed it directly
rather than just circumstantially.

**Decision:** revert the scanning mechanism entirely back to the original
pre-session design (continuous small-window scan: `setInterval(160)`,
`setWindow(48)` — 30 ms RX every 100 ms, 30% duty, `scan->start(0)`,
`onScanEnd()` auto-restarts) and drop manual light sleep. User's framing:
if power can't reliably be saved, saving it isn't worth breaking core
functionality for right now. `TIMEOUT_MS` reverted to 8000 (its
original, duty-cycle-matched value). All burst/sleep state
(`scanActive`, `nextBurstAt`, `SCAN_BURST_MS`/`SCAN_SLEEP_MS`/
`SCAN_CYCLE_MS`, `startScanBurst()`/`startContinuousScan()`, `idleWait()`)
removed from `src/main.cpp`; `loop()` tail is back to a plain `delay(100)`.
Kept from this session: the per-packet `RX id=...` debug log in
`onResult()` (harmless, useful for future debugging) and
`ARDUINO_USB_CDC_ON_BOOT=1` on `beacon_c3` (serial debugging, per explicit
request — flip to 0 for a clean power measurement). The `esp_pm_configure()`
call in `setup()` is left in place (harmless no-op, diagnostic, free upside
if a future core ships with `CONFIG_PM_ENABLE` on).

**Net position:** back to the ~90 mA baseline from the very start of this
investigation, but with reliable pairing/detection restored. Both boards
reflashed and verified booting cleanly with no USB port instability (a
nice side confirmation: the port flakiness seen throughout this session
while light-sleep firmware was running is gone now that it's removed).

**If power optimization is revisited later**, the two credible paths
remain, in order of how much they've been de-risked by this session's
findings:
1. Fix `CONFIG_PM_ENABLE` via the hybrid `arduino, espidf` framework
   migration — the only path that gets BT-coordinated automatic light
   sleep, avoiding exactly the failure mode found here. Bigger lift
   (build-system migration), but the "correct" answer.
2. A static `setCpuFrequencyMhz()` reduction — doesn't touch sleep states
   at all, so shouldn't have this failure mode, but still unverified and
   would need the same kind of two-board empirical check before trusting
   it (a lower clock could still affect BLE controller timing margins in
   ways worth confirming, not just assuming).
Burst-scan duty cycling on its own (without CPU sleep) was shown to save
very little (~a few mA) and isn't worth its added complexity or the
pairing-window fragility it introduced, so it wasn't kept either.
