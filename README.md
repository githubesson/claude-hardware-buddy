# Claude Hardware Buddy

<p align="center">
  <img src="docs/media/nibblet-in-hand.jpg" width="320" alt="Nibblet — the physical Hardware Buddy running on an M5StickC Plus2" />
</p>

> **Unofficial and unaffiliated.** This project is not endorsed by,
> sponsored by, or affiliated with Anthropic. It is a fan/community
> reverse-engineering effort that modifies a **local copy** of Claude
> Desktop on the user's own machine for personal, non-commercial use.
> Do not redistribute patched binaries. If Anthropic ships the Hardware
> Buddy feature officially, please use that instead.

Tooling to unlock Claude Desktop's hidden **Hardware Buddy** menu and
talk to a physical device from it. Includes:

- An **interactive patcher** that builds a modified local copy of Claude
  Desktop with the menu enabled. Your real Claude install is never touched.
- **Firmware** for the **M5StickC Plus2** (an $30 ESP32 keychain device)
  that pairs over Bluetooth LE, displays a Tamagotchi-style pet, and
  physically approves/denies tool-use requests from Claude via button press.

> **Status:** tested against Claude Desktop 1.2581.0.0 and 1.2773.0.0 on
> Windows. The patcher's regex survives minifier variable renames, but a
> deeper bundle refactor will break it — open an issue with your Claude
> version when that happens.

## What you'll get

Once patched and paired:

- `Developer → Open Hardware Buddy…` menu appears in Claude.
- A small keychain device advertises as **Nibblet**, pairs from Claude's
  Bluetooth picker.
- When Claude wants to use a tool (bash, edit, etc.), the stick flashes
  `APPROVE?` with the tool name + command preview.
- **Button A** = approve once, **Button B** = deny.
- Device shows a pet with `mood`/`fed`/`energy` stats, `approved` / `denied`
  / `napped` counters, token counts, and a level that rises with use.

## Requirements

- Windows 10/11
- **Claude Desktop** installed from https://claude.ai/download
- **Node.js 18+** to run the patcher — get it at https://nodejs.org
- **USB Bluetooth 4.0+ adapter** if your PC doesn't have BT built in
  (~$10 on Amazon, tested with ASUS USB-BT500)
- **M5StickC Plus2** device — https://shop.m5stack.com/products/m5stickc-plus2-esp32-mini-iot-development-kit
- **VS Code + PlatformIO extension** to flash the firmware (one-click)

## Quick start

### 1. Patch Claude Desktop

```powershell
git clone <this-repo>
cd claude-hardware-buddy\patcher
npm install
node patch.mjs
```

The patcher will:
1. Find your Claude install
2. Copy it (~500 MB, 30 s) to `./claude-patched/`
3. Disable the asar-integrity fuse on the copied exe
4. Patch `app.asar` with a one-line change that always enables the
   Hardware Buddy menu
5. Set `%APPDATA%\Claude\developer_settings.json` to `{"allowDevTools": true}`
6. Optionally launch the patched copy

Answer `Y` when prompted. The whole thing takes ~1 minute.

If your PC already has a stock Claude running, the patcher will offer to
kill it (needed because of Windows' single-instance lock).

### 2. Flash the firmware

See [firmware/m5stickc-plus2/README.md](firmware/m5stickc-plus2/README.md).
Short version: open the `firmware/m5stickc-plus2` folder in VS Code with
the PlatformIO extension installed, plug in your stick, click the
**Upload** arrow in the status bar.

### 3. Pair

1. Plug in your BT dongle. Confirm Windows shows it as active in
   Settings → Bluetooth & devices.
2. Make sure the patched Claude is running (`claude-patched\claude.exe`).
3. Menu: **Developer → Open Hardware Buddy…**
4. Click **Pair device** → select **Nibblet** → **Connect**.

The stick's top-left indicator should go green (`* LINK`). The main status
becomes your pet. Ask Claude to use a tool and watch the approval prompt
appear on the stick.

## Uninstalling

- Delete the patched directory (`claude-patched/` by default).
- Delete `%APPDATA%\Claude\developer_settings.json`.
- That's it. Your real Claude install was never modified.

## How it works

Two gates kept the menu hidden:

1. **Developer menu itself** is hidden unless
   `%APPDATA%\Claude\developer_settings.json` exists with
   `{"allowDevTools": true}`. Trivial to flip — just write the file.

2. **The "Open Hardware Buddy…" item** inside Developer is built only if
   GrowthBook flag `hardwareBuddyEnabled` (numeric id `2358734848`)
   returns `true` from Anthropic's server. The server does not return it
   on for public accounts. We patch the flag check in `app.asar` to
   always return `true`.

The asar edit is a single-statement replacement in
`.vite/build/index.js`:

```js
// before
const jPi="2358734848",aCr=()=>Yr(jPi);

// after
const jPi="2358734848",aCr=()=>!0;
```

Electron refuses to load a modified asar unless we flip the
`EnableEmbeddedAsarIntegrityValidation` fuse on `claude.exe` first — hence
step 3 of the patcher.

### Wire protocol

The device speaks a small JSON-lines protocol over BLE Nordic UART
Service. See [docs/PROTOCOL.md](docs/PROTOCOL.md) for the full spec,
reverse-engineered from the app's bundle. Summary:

- PC → device: `{time}`, `{cmd:"owner"}`, `{cmd:"status"}`, character-pack
  uploads, periodic state pushes with `prompt` for permission requests
- Device → PC: `{ack,...}` replies, `{cmd:"permission", id, decision}`
  when you press approve/deny

## Troubleshooting

**"No Claude Desktop install found under WindowsApps"** — Claude isn't
installed yet. Get it at https://claude.ai/download, then rerun.

**"Gate-flag pattern not found"** — Claude auto-updated past what this
patcher knows. Open an issue with your Claude version (or try to find it yourself and open a pull req) and we'll refresh
the regex.

**Nibblet not in the Bluetooth picker** —
- Confirm the stick is powered on (press the side power button).
- Check a generic Windows BT scan sees it (Settings → Bluetooth → Add device).
- Keep the stick within 1 m of the dongle for initial pair.

**Pairs but never shows data** — Stock Claude may still be running and
intercepting the launch. Quit the tray icon and start the patched copy
again.

**Screen flickers** — you're on an older firmware. Flash the latest
(current: v0.6.1 with sprite double-buffering).

## Security and legal notes

- This tool modifies a local **copy** of Claude Desktop. The original
  install under `WindowsApps` is never touched.
- The patched exe has asar integrity validation disabled. **Do not
  redistribute** the patched copy — you're removing a tamper-resistance
  feature meant to protect the user's install.
- Everything here is reverse-engineered from the publicly-installed
  Claude Desktop binary on the user's own machine. No Anthropic source
  was accessed.
- Anthropic may enable this feature officially at some point, at which
  point this tooling becomes obsolete (a happy outcome).

## Credits

- Anthropic for building the Hardware Buddy feature in the first place.
- The M5Stack folks for cheap, hackable hardware.
- [`@electron/asar`](https://github.com/electron/asar) and
  [`@electron/fuses`](https://github.com/electron/fuses) for the low-level
  bits.

## License

MIT. See [LICENSE](LICENSE).
