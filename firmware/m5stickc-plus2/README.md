# Nibblet firmware — M5StickC Plus2

Firmware for the physical "Hardware Buddy" device. Runs on an
[M5StickC Plus2](https://shop.m5stack.com/products/m5stickc-plus2-esp32-mini-iot-development-kit)
(~$30, ESP32-PICO-V3-02 with a built-in 135×240 TFT, two buttons, and BLE).

## What it does

- Advertises as `Nibblet` over Bluetooth LE (Nordic UART Service)
- Accepts the full JSON protocol described in [docs/PROTOCOL.md](../../docs/PROTOCOL.md)
- Renders a Tamagotchi-style pet with mood / fed / energy stats
- Shows `APPROVE?` prompts when Claude needs tool permission
- Button A = approve once, Button B = deny
- Double-tap A = pet the creature (just for fun)
- Persists owner name, device name, pack id, and lifetime counters
  (approved / denied / napped / petted) to NVS

## What you need

- M5StickC Plus2 (not the original StickC or Plus — the Plus2 specifically)
- USB-C cable
- VS Code — https://code.visualstudio.com/
- PlatformIO IDE extension for VS Code

## Flash it

The easy path:

1. **Install VS Code** if you don't have it.

2. **Install the PlatformIO extension.** In VS Code:
   `View → Extensions` (Ctrl+Shift+X), search **PlatformIO IDE**,
   Install. First-time install takes ~2 min while it downloads a
   bundled Python and the core toolchain.

3. **Open this folder.** In VS Code: `File → Open Folder…` and pick
   `firmware/m5stickc-plus2`. PlatformIO auto-detects the project and
   populates the sidebar.

4. **Plug in your StickC Plus2** with a USB-C cable. Windows should
   recognize it automatically (the M5 has a built-in USB-to-serial
   bridge). If Device Manager shows it as "Unknown device", install the
   driver from [M5Stack's guide](https://docs.m5stack.com/en/arduino/arduino_development).

5. **Click Upload.** In VS Code's bottom status bar, the **→** arrow
   ("PlatformIO: Upload") flashes the firmware. First build takes
   ~5 min — PlatformIO downloads the ESP32 toolchain, M5Unified,
   ArduinoJson, and NimBLE-Arduino. Subsequent builds are ~15 s.

6. After "SUCCESS" the stick reboots. You should see the Nibblet
   splash, then a waiting-state pet on a 240×135 portrait display.

## Test without Claude Desktop (optional)

The `test/` folder contains a Node.js host that speaks the PC side of
the protocol over USB serial, so you can exercise every feature without
any BLE hardware or a patched Claude install. To use it, flash the
**USB variant** of the firmware instead:

```powershell
pio run -e m5stickc-plus2-usb -t upload
cd test
npm install
node host.mjs COM5     # replace COMx with your StickC's serial port
```

See `test/host.mjs` for REPL commands (`ask`, `up`, `turn`, …).

## Configuration

Interesting constants at the top of `src/main.cpp`:

```cpp
static const char*    BLE_NAME          = "Nibblet";    // must start with "nibblet" or "claude"
static const uint32_t DIM_AFTER_MS      = 30000;        // dim screen after 30 s
static const uint32_t OFF_AFTER_MS      = 120000;       // full backlight off after 2 min
static const int      LOW_BATT_PCT      = 15;           // "feed me!" threshold
```

The device name (shown in the top bar) is separate from the advertising
name — set via `{cmd:"name"}` from the host side. Default is "Nibblet".

## Customizing the pet

Search for `sprite_draw_pet(` in `src/main.cpp`. The body colors and
shapes are plain LovyanGFX primitives — change `COL_PET_BODY`,
`COL_PET_BELLY`, or the `fillEllipse` / `fillCircle` calls to reskin.

## Power

The 200 mAh battery gives ~6 h with the display auto-off engaged. For
longer runtime, keep it plugged in via USB-C. Battery % shows in the
top-right.

## Troubleshooting

**`UnknownBoard: 'm5stack-stickc-plus2'`** — your PlatformIO platform
package is outdated. We use generic `esp32dev` so this shouldn't happen,
but if it does, update: `pio pkg update -g -p espressif32`.

**Boot-loops** — open a serial monitor (`pio device monitor`) to see
error output. Most likely a heap-allocation failure for the sprite
buffer (~22 KB). Check `ESP.getFreeHeap()` by querying status with the
test host.

**Buttons do nothing** — you need an active `APPROVE?` prompt to trigger
approve/deny. Without a prompt, BtnA singles do nothing; double-tap A
triggers the "pet" action.

**Pairs but top bar stays grey `o WAIT`** — the firmware hasn't received
any messages from the PC. The PC side only starts pushing state after
`{time}` + `{cmd:"owner"}` complete. Usually means the pairing didn't
fully establish — try removing + re-pairing.
