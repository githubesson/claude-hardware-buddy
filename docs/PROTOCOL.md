# Hardware Buddy ("Nibblet") — Wire Protocol

Reverse-engineered from Claude Desktop **1.2581.0.0**, verified against
**1.2773.0.0**:
- `app.asar/.vite/build/index.js`  (main process)
- `app.asar/.vite/build/mainView.js` (preload/renderer, BLE transport)

This is not an official spec. Everything here is derived from the bundled
code. Where I'm uncertain, I say so.

---

## 1. Transport — BLE (Nordic UART Service)

### 1.1 Advertising

The device advertises any BLE-compliant way. The app uses `requestDevice`
with `{acceptAllDevices: true, optionalServices: [NUS_UUID]}`, so it
shows every nearby device in the system picker regardless of services.

After a device is connected, **the main process filters on the advertised
local name**: accepted iff `name.toLowerCase()` starts with either
`"nibblet"` or `"claude"`. Anything else is silently dropped.

So in practice your firmware must advertise a name matching
`^(nibblet|claude)` (case-insensitive). Whatever comes after is shown
verbatim in the pairing UI.

### 1.2 GATT profile

Nordic UART Service:

| Role                                    | UUID                                   |
|-----------------------------------------|----------------------------------------|
| Service                                 | `6e400001-b5a3-f393-e0a9-e50e24dcca9e` |
| RX characteristic (PC → device, write)  | `6e400002-b5a3-f393-e0a9-e50e24dcca9e` |
| TX characteristic (device → PC, notify) | `6e400003-b5a3-f393-e0a9-e50e24dcca9e` |

RX must accept **write-without-response**. TX must support notifications.
MTU negotiation is up to the OS; the app hard-codes its write chunk size
to 180 bytes (see §2.1).

### 1.3 Framing

UTF-8 text, one JSON object per line, `\n` (0x0A) terminated. Trailing
`\r` is stripped if present. Non-JSON lines (anything not starting with
`{`) are silently ignored by the app.

The PC appends `\n` after every JSON payload and writes the resulting
buffer in **180-byte chunks** through `writeValueWithoutResponse`:

```js
// from mainView.js, function Gt(e)
const buf = new TextEncoder().encode(line + "\n");
for (let i = 0; i < buf.length; i += 180)
    await rxChar.writeValueWithoutResponse(buf.slice(i, i + 180));
```

The firmware **must** reassemble across writes — a single JSON object can
span many 180-byte fragments. Buffer until you see `\n`, then decode.

On the notify side (TX), the app accumulates decoder output into a string
and splits on `\n` the same way. So the device can stream however it
wants; just make sure every complete JSON message ends with `\n`.

### 1.4 Alternate transports

The JSON layer is transport-agnostic. The M5StickC Plus2 firmware in this
repo uses USB CDC at 115200 8N1 with identical framing. To hook a USB
device to the real Claude app you'd need a WebSerial-based renderer patch
or a BLE peripheral emulator — the protocol bytes are the same either
way.

---

## 2. Message taxonomy

Messages are distinguished by which top-level key is present:

| Top-level key  | Direction       | Meaning                                 |
|----------------|-----------------|-----------------------------------------|
| `cmd`          | PC → device     | request; expects an `ack` reply         |
| `cmd`          | device → PC     | unsolicited event from device           |
| `ack`          | device → PC     | reply to a PC request                   |
| `time`         | PC → device     | time sync (no reply expected)           |
| `evt`          | PC → device     | fire-and-forget event                   |
| `total`/`msg`  | PC → device     | state push (no `cmd`/`evt`/`ack`/`time`)|

The main-process rx parser (`TPi`) first tries `JSON.parse(line)`; then
if `.ack` is a truthy string it's routed to a pending request callback,
else if `.cmd` is truthy it's routed to the device-event handler. Nothing
else is ever inspected.

Lines not starting with `{` are dropped. Parse errors are swallowed.

---

## 3. PC → Device messages

### 3.1 `{time: [epoch_seconds, tz_offset_seconds]}`

Sent once immediately after BLE state flips to connected. No ack.

```json
{"time":[1736900000,-28800]}
```

- `epoch_seconds` — `Math.floor(Date.now()/1000)`
- `tz_offset_seconds` — `-new Date().getTimezoneOffset() * 60`
  (positive east of UTC; e.g. CET = 3600, PST = -28800).

### 3.2 `{cmd: "owner", name: "<first_word, ≤20 chars>"}`

Set the owner name for the device. Sent after a successful connect.
Timeout 3000 ms. Ack key: `"owner"`.

```json
{"cmd":"owner","name":"Username"}
```

- `name` is the user's first name, sliced to 20 characters.
- Source: `fullName` or `displayName`, split by whitespace, first token.
- Skipped silently if no user is signed in.

### 3.3 `{cmd: "status"}`

Ask the device for its own status. Timeout 3000 ms. Ack key: `"status"`.

```json
{"cmd":"status"}
```

Device reply:

```json
{"ack":"status","ok":true,"data":{...opaque, device-defined...}}
```

The app does not inspect `data` for specific fields — it's handed back to
a generic JSON viewer in the pairing window. Firmware is free to return
whatever makes sense (battery, uptime, fw version, etc.).

Three consecutive timeouts produce a `[buddy] 3 status timeouts` warning
in the log.

### 3.4 `{cmd: "name", name: "<≤20 chars>"}`

Set the device's user-visible display name (distinct from the owner
name). Sent by the "Rename" button in the buddy settings window.
Timeout 3000 ms. Ack key: `"name"`.

```json
{"cmd":"name","name":"Lab buddy"}
```

### 3.5 State push — bare object

```json
{
  "total":       2,
  "running":     1,
  "waiting":     0,
  "msg":         "approve: bash",
  "entries":     ["[user] ls -la","[assistant] listed 12 files"],
  "tokens":      18420,
  "tokens_today":61203,
  "prompt": {
    "id":   "req_abc123",
    "tool": "bash",
    "hint": "rm -rf /tmp/cache"
  }
}
```

**No `cmd`, `evt`, `ack`, or `time` keys.** Identified by the presence of
`total` / `msg` / etc.

Fields:

| Field          | Type    | Meaning                                                                     |
|----------------|---------|-----------------------------------------------------------------------------|
| `total`        | int     | number of non-archived sessions                                             |
| `running`      | int     | sessions currently executing                                                |
| `waiting`      | int     | sessions with a pending tool permission                                     |
| `msg`          | string  | short status line, ≤88 chars, priority-ranked (see below)                   |
| `entries`      | string[]| recent message previews, format `"[user] ..."` / `"[assistant] ..."`        |
| `tokens`       | int     | total output tokens since app launch                                        |
| `tokens_today` | int     | output tokens accumulated today                                             |
| `prompt`       | object? | present only when a tool-permission request is pending (see §4)             |

`msg` priority order (first non-empty wins):

1. `"approve: " + prompt.tool`  — pending permission
2. last entry in `entries`
3. `"<running> running"`         — if `running > 0`
4. `"<total> idle"`              — if `total > 0`
5. `"ready"`

Cadence (see `BPi` in `index.js`):

- Immediately on bridge start.
- Debounced 100 ms after any session message event.
- Immediately after handling a permission decision from the device.
- A `setInterval` fires every 1000 ms, but only pushes if ≥10000 ms have
  elapsed since the last push (i.e. an idle heartbeat every 10 s).
- Suppressed entirely while a pack upload is in flight (`goe=true`).

### 3.6 `{evt: "turn", role: "user"|"assistant", content: <raw>}`

Fire-and-forget notification on each user message or assistant reply.
Sent before the debounced state push, so the device can react faster
than the 10 s heartbeat.

```json
{"evt":"turn","role":"assistant","content":[{"type":"text","text":"…"}]}
```

- `role` — `"user"` or `"assistant"`.
- `content` — the raw Anthropic message content: either a string or an
  array of content blocks (`text`, `tool_use`, `tool_result`, …).
- The whole serialized JSON is dropped if its UTF-8 length exceeds
  **4096 bytes**. Firmware should be prepared to receive long lines up
  to that ceiling and to discard them (or truncate their display) if too
  big.

No ack expected.

### 3.7 Pack upload sequence (`char_*` / `file` / `chunk`)

A "character" is a folder of files representing the buddy's look. The
upload is driven by `LPi()`:

```
char_begin (name, total)           ack "char_begin", retry up to 8×, 2 s timeout
  for each file:
    file (path, size)              ack "file", default 5 s timeout
    for each 256-byte slice:
      chunk (d = base64)           ack "chunk", 3 s timeout
    file_end                       ack "file_end", 10 s timeout, must return n = bytes written
char_end                           ack "char_end", 10 s timeout
```

Message shapes:

```json
{"cmd":"char_begin","name":"happy-cat","total":74210}
{"cmd":"file","path":"manifest.json","size":142}
{"cmd":"chunk","d":"iVBORw0KGgoAAAANS…"}
{"cmd":"file_end"}
{"cmd":"char_end"}
```

Constraints:

- Chunk size is exactly 256 bytes decoded (`kDt=256`), except the last
  chunk of a file which can be shorter.
- Field name is **`d`** (base64 string), not `data_b64` or `data`.
- There is **no SHA check**. The only integrity check is `file_end.n`:
  the device must reply with `ack.n = <bytes actually stored>`, and the
  PC fails the upload if `n !== size` from the earlier `file` message.
- Retry budget exists only on `char_begin`: 8 attempts spaced 1 s apart.
  Every other step fails the whole upload on first timeout/error.
- The app refuses to upload packs larger than 1 800 000 bytes total
  (`IDt=18e5`). The device does not need to enforce this itself.
- State pushes (§3.5) are suppressed for the whole duration of the
  upload (`goe` flag).

Manifest (informational, not enforced by the app):
If the pack folder contains `manifest.json` with a top-level string
field `name`, that name is used instead of the folder basename.

---

## 4. Tool-permission flow

The flagship reason the buddy exists: **Claude cannot execute a
permission-requiring tool until the human physically approves it on the
hardware device.**

### 4.1 Request (PC → device)

The pending permission rides along inside a regular state push (§3.5) as
a `prompt` sub-object:

```json
{
  "total": 1, "running": 0, "waiting": 1,
  "msg": "approve: bash",
  "entries": ["[assistant] (called bash)"],
  "tokens": 4210, "tokens_today": 9001,
  "prompt": {
    "id":   "req_7f2a8e0",
    "tool": "bash",
    "hint": "rm -rf /tmp/build"
  }
}
```

- `id` — opaque request id (the app's `requestId`); echo it back
  verbatim in the response.
- `tool` — cleaned-up tool name, ≤18 chars. The app strips the
  `mcp__<server>__` prefix, replaces underscores with spaces, slices.
  Example: `mcp__github__create_pull_request` → `github create pull`.
- `hint` — short summary of what the tool wants to do, ≤42 chars.
  Priority (first non-empty): `command`, last-two-segs of `file_path`,
  last-two-segs of `path`, `pattern`, `url` (minus scheme), `query`,
  `prompt`, else first string value in the tool input. Whitespace
  collapsed.

If the app has multiple pending permissions, only the first one is
attached to the prompt — one at a time.

When the permission is resolved (granted, denied, or the session is
cancelled), the next state push omits the `prompt` field. The firmware
should clear its UI state whenever a new state push arrives with no
`prompt`.

### 4.2 Response (device → PC)

```json
{"cmd":"permission","id":"req_7f2a8e0","decision":"once"}
```

- `id` must match the incoming prompt `id` exactly. Mismatches are
  dropped silently.
- `decision` must be exactly `"once"` or `"deny"`. Any other value is
  dropped silently. Notably **`"always"` is not available via the
  buddy** — by design, physical approval is one-shot only.

No ack is sent for this message. The app will push a fresh state on
the next event; the buddy should clear its "awaiting" UI when that
arrives (or optimistically after sending the decision).

---

## 5. Device → PC messages

### 5.1 Ack

Reply to any `cmd` sent by the PC. Matched by `ack` field = the command
name the PC registered (`"owner"`, `"status"`, `"name"`, `"char_begin"`,
`"file"`, `"chunk"`, `"file_end"`, `"char_end"`):

```json
{"ack":"file_end","ok":true,"n":142}
```

- `ack`     — the command key. Required.
- `ok`      — boolean. Required.
- `n`       — optional integer, used by the app only for `file_end`
              where it must equal the `size` from the prior `file`.
- `data`    — optional, any JSON value. Used for `status`.
- `error`   — optional string, shown in the log if `ok=false`.

An ack arriving with an unknown key is silently dropped. An ack never
arriving causes the corresponding request to reject after its timeout.

### 5.2 Unsolicited `{cmd: "permission", ...}`

See §4.2. This is the only device-initiated `cmd` the app handles. Other
device-initiated `cmd` values are silently dropped.

---

## 6. Connection lifecycle

```
BLE advertise  ──►  user picks in chooser  ──►  name filter (nibblet/claude)
                                                          │
                                                          ▼
               GATT connect, NUS subscribe, notifications on
                                                          │
                                                          ▼
                       main process "connected" state
                                                          │
                          ┌──────── {time: [...]}  ────────►
                          ├──────── {cmd:"owner"} ────────► ◄── ack
                          ├───────── state push ──────────►
                          └── turn events / state pushes / uploads
                                                          │
                         on disconnect:  exponential reconnect backoff
                         (min(2 s × 2^attempt, 60 s))     │
                                                          ▼
                                  back to "advertise"
```

On BLE state change to `"connected"` (`RPi` handler):
1. Reconnect attempt counter reset to 0.
2. Immediate `{time: [...]}` push.
3. Owner sync triggered (`$Pi` → `{cmd:"owner", ...}`).

On disconnect:
- Next reconnect attempt scheduled at `min(2000 * 2^attempts, 60000)` ms.
- Counter resets on successful pair or on successful connect.

---

## 7. Timing & limits (summary)

| What                                | Value        | Source        |
|-------------------------------------|--------------|---------------|
| TX chunk size (BLE write)           | 180 bytes    | `mainView.js` |
| Pack chunk size (decoded)           | 256 bytes    | `kDt`         |
| Pack total size cap                 | 1 800 000 B  | `IDt`         |
| Owner sync ack timeout              | 3000 ms      | `$Pi`         |
| Status ack timeout                  | 3000 ms      | `PPi`         |
| Set-name ack timeout                | 3000 ms      | `FPi.setName` |
| `char_begin` ack timeout            | 2000 ms      | `LPi`         |
| `char_begin` retry count            | 8 (1 s gap)  | `LPi`         |
| `file` ack timeout (implicit)       | 5000 ms      | `yE` default  |
| `chunk` ack timeout                 | 3000 ms      | `LPi`         |
| `file_end` / `char_end` timeout     | 10 000 ms    | `LPi`         |
| Default `yE` timeout                | 5000 ms      | `yE`          |
| State push idle interval            | every 10 s   | `IPi` / `kPi` |
| State push debounce after turn evt  | 100 ms       | `BPi`         |
| Turn event size cap                 | 4096 B       | `BPi`         |
| `msg` length cap                    | 88 chars     | `eCr`         |
| `prompt.tool` length cap            | 18 chars     | `xPi`         |
| `prompt.hint` length cap            | 42 chars     | `CPi`         |
| `owner.name` / `name.name` cap      | 20 chars     | `$Pi`/`FPi`   |
| Exp reconnect backoff               | 2 s..60 s    | `fpe`         |

---

## 8. Firmware implementation checklist

1. **Advertise** as `Nibblet` (or anything beginning with `nibblet` or
   `claude`). Expose the NUS GATT profile.
2. **Line-buffer** incoming RX writes until `\n`. Trim `\r`. Parse JSON;
   drop if parse fails.
3. **Dispatch** on top-level keys (cmd, ack, evt, time, or state-push
   fallback).
4. **On `{time:...}`** — set RTC. No reply.
5. **On `{cmd:"owner"}`** — store owner name, reply `{ack:"owner",ok:true}`.
6. **On `{cmd:"status"}`** — reply `{ack:"status",ok:true,data:{...}}`
   with whatever device state you want to expose.
7. **On `{cmd:"name"}`** — store display name, reply
   `{ack:"name",ok:true}`. Persist so it survives reboot.
8. **On `{cmd:"char_begin"}`** — reset pack state, allocate room (or
   fail fast with `{ack:"char_begin",ok:false,error:"no space"}` — the
   PC will surface the error).
9. **On `{cmd:"file"}`** — open/reset the named file buffer, reply
   `{ack:"file",ok:true}`. Track expected `size` to verify on file_end.
10. **On `{cmd:"chunk"}`** — base64-decode `d` into a 256-byte (or
    shorter) slice, append to the current file, reply
    `{ack:"chunk",ok:true}` as fast as possible.
11. **On `{cmd:"file_end"}`** — close file, reply
    `{ack:"file_end",ok:true,"n":<bytes_written>}`. If the PC sees
    `n !== size` it will fail the whole upload.
12. **On `{cmd:"char_end"}`** — finalize (rebuild sprites / reload pack
    / whatever), reply `{ack:"char_end",ok:true}`.
13. **On state push (bare object with `msg`/`total`)** — update display.
    If `prompt` is present, light the approve/deny UI; if absent, clear it.
14. **On `{evt:"turn"}`** — optionally update display with the latest
    user/assistant text. Optional: if line > 4096 B, it's already been
    dropped by the sender; just expect nothing that big.
15. **Buttons**: when the user presses approve/deny while a prompt is
    active, send
    `{cmd:"permission","id":<stored id>,"decision":"once"|"deny"}`.
    Clear your local prompt state; wait for the next state push.

---

## 9. Things the real app does NOT do (common mis-spec fixes)

- There is **no** `hello` / `hello_ack` / handshake. Connection is
  implicit — just the `{time}` push on connect.
- There is **no** heartbeat from the PC. The only periodic message is
  the state push, and only while idle.
- There is **no** `hello`-level capability negotiation. If the device
  doesn't understand a `cmd`, it just… shouldn't ack, and the PC times
  out 3-5 s later. Most commands are best-effort.
- There is **no** SHA-256 check on pack uploads. Integrity is by
  per-file byte count (`file_end.n`).
- There is **no** `button` event type. Buttons only matter for
  `{cmd:"permission"}` replies during an active prompt.
- The device's `owner_user_id` / per-org / per-user state is not part
  of the protocol. Only a 20-char first name goes over.
- `"always"` is not a valid permission decision. Only `"once"` and
  `"deny"`.

---

## 10. Unknowns / unverified

- The device's `{cmd:"status"}` `data` shape. The app hands it to a
  generic JSON view; firmware authors should pick their own. Typical
  useful fields: `fw`, `uptime_s`, `battery_pct`, `free_bytes`, `pack`.
- Whether the PC ever re-requests an upload without a prior
  `forget-device` — the code paths I saw always call `LPi` from the
  install UI button, so unclear if auto-resync happens.
- Whether the device can send `log`-type messages during operation.
  Grep for `log` in the renderer returns only the IPC channel name,
  not an on-wire format. Safe to assume: no, only `ack` and
  `{cmd:"permission"}`.
