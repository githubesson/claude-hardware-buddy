// Test host for the M5StickC Plus2 buddy firmware.
// Implements the PC side of the protocol in docs/BLE-PROTOCOL.md over USB
// serial. Exactly mirrors what Claude Desktop does on a successful BLE
// connect: emits {time:[...]}, then {cmd:"owner"}, then periodic state
// pushes, and handles {cmd:"permission"} replies from the device.
//
// Usage:
//   npm install
//   node host.mjs COM5            # Windows
//   node host.mjs /dev/ttyUSB0    # Linux
//
// Interactive REPL (type + Enter):
//   s        send {cmd:"status"} and print the ack
//   n <name> send {cmd:"name", name:"..."}
//   o <name> send {cmd:"owner", name:"..."}
//   tick     push a plain state (no prompt)
//   ask      push a state with a tool-permission prompt and wait for decision
//   turn     send an {evt:"turn"} event
//   up       run a fake 2-file pack upload end-to-end
//   q        quit

import { SerialPort } from 'serialport';
import { ReadlineParser } from '@serialport/parser-readline';
import readline from 'node:readline';

const portPath = process.argv[2];
if (!portPath) {
    console.error('usage: node host.mjs <port>');
    process.exit(1);
}

const port = new SerialPort({ path: portPath, baudRate: 115200 });
const parser = port.pipe(new ReadlineParser({ delimiter: '\n' }));

// ---- Framing ----------------------------------------------------------------

function writeLine(obj) {
    const s = JSON.stringify(obj);
    const preview = s.length <= 140 ? s : s.slice(0, 137) + '...';
    console.log('->', preview);
    port.write(s + '\n');
}

// ---- Request / response correlator (equivalent to yE in the real app) ------

const pending = new Map();   // key -> { resolve, reject, timer }

function request(obj, key, timeoutMs = 5000) {
    // If another call is already pending under this key, supersede it.
    const prev = pending.get(key);
    if (prev) { clearTimeout(prev.timer); prev.reject(new Error(`${key} superseded`)); }

    return new Promise((resolve, reject) => {
        const timer = setTimeout(() => {
            if (pending.get(key)) { pending.delete(key); reject(new Error(`${key} ack timeout`)); }
        }, timeoutMs);
        pending.set(key, { resolve, reject, timer });
        writeLine(obj);
    });
}

// ---- Incoming --------------------------------------------------------------

let onPermission = null;

parser.on('data', line => {
    line = line.trim();
    if (!line) return;
    if (!line.startsWith('{')) {
        // device log or stray output — just show it
        console.log('<-', line);
        return;
    }
    let msg;
    try { msg = JSON.parse(line); }
    catch { console.log('<- (bad json)', line); return; }

    if (msg.ack) {
        const entry = pending.get(msg.ack);
        if (entry) {
            pending.delete(msg.ack);
            clearTimeout(entry.timer);
            entry.resolve({ ack: msg.ack, ok: !!msg.ok, n: msg.n ?? 0,
                            data: msg.data, error: msg.error });
        }
        const compact = { ack: msg.ack, ok: msg.ok, n: msg.n, error: msg.error };
        if (msg.data !== undefined) compact.data = msg.data;
        console.log('<-', JSON.stringify(compact));
        return;
    }
    if (msg.cmd === 'permission' && typeof msg.id === 'string') {
        console.log('<-', JSON.stringify(msg));
        if (onPermission) onPermission(msg);
        return;
    }
    console.log('<- (unhandled)', JSON.stringify(msg));
});

// ---- Connect lifecycle -----------------------------------------------------

port.on('open', async () => {
    console.log(`connected to ${portPath} @ 115200`);
    // Let the ESP32 finish booting before we fire off the connect sequence.
    await new Promise(r => setTimeout(r, 1500));

    // 1. Time sync (no ack).
    writeLine({
        time: [
            Math.floor(Date.now() / 1000),
            -new Date().getTimezoneOffset() * 60,
        ],
    });

    // 2. Owner sync (3 s ack).
    try {
        const r = await request({ cmd: 'owner', name: 'Username' }, 'owner', 3000);
        if (!r.ok) console.warn('owner ack !ok:', r.error);
    } catch (e) { console.warn('owner sync:', e.message); }

    // 3. First state push.
    pushState({ msg: 'ready' });

    // Idle heartbeat at 10 s.
    setInterval(() => pushState({ msg: pendingPrompt ? `approve: ${pendingPrompt.tool}` : 'idle' }),
                10000);
});

port.on('error', err => console.error('serial error:', err.message));

// ---- State push helpers ----------------------------------------------------

let totalTokens = 0;
let todaysTokens = 0;
let pendingPrompt = null;       // { id, tool, hint }
let entries = [];

function pushState(overrides = {}) {
    const state = {
        total:        overrides.total        ?? 1,
        running:      overrides.running      ?? 0,
        waiting:      pendingPrompt ? 1 : (overrides.waiting ?? 0),
        msg:          overrides.msg          ?? 'ready',
        entries:      entries.slice(-5),
        tokens:       totalTokens,
        tokens_today: todaysTokens,
    };
    if (pendingPrompt) state.prompt = pendingPrompt;
    writeLine(state);
}

function addEntry(role, text) {
    entries.push(`[${role}] ${text.slice(0, 80)}`);
    if (entries.length > 8) entries.shift();
}

// ---- REPL ------------------------------------------------------------------

const rl = readline.createInterface({ input: process.stdin, output: process.stdout });

async function askCmd() {
    if (pendingPrompt) { console.log('already waiting on a prompt'); return; }
    pendingPrompt = {
        id:   'req_' + Math.random().toString(36).slice(2, 10),
        tool: 'bash',
        hint: 'rm -rf /tmp/build-cache',
    };
    addEntry('assistant', `(called ${pendingPrompt.tool})`);
    pushState({ msg: `approve: ${pendingPrompt.tool}` });

    onPermission = (msg) => {
        if (msg.id !== pendingPrompt.id) {
            console.log('permission id mismatch, ignoring');
            return;
        }
        console.log(`decision=${msg.decision}`);
        onPermission = null;
        pendingPrompt = null;
        addEntry('assistant', msg.decision === 'once' ? '(approved)' : '(denied)');
        pushState({ msg: 'ready' });
    };
}

async function uploadDemo() {
    console.log('uploading demo pack (manifest.json + face.bin)');
    const r1 = await request({ cmd: 'char_begin', name: 'demo', total: 512 },
                             'char_begin', 2000);
    if (!r1.ok) return console.error('char_begin failed:', r1.error);

    // two small "files"
    const files = [
        { path: 'manifest.json', body: Buffer.from(JSON.stringify({ name: 'demo', frames: 4 })) },
        { path: 'face.bin',      body: Buffer.alloc(320, 0xA5) },
    ];

    for (const f of files) {
        const rf = await request({ cmd: 'file', path: f.path, size: f.body.length },
                                 'file', 5000);
        if (!rf.ok) return console.error(`file ${f.path} failed:`, rf.error);

        // 256-byte chunks
        for (let i = 0; i < f.body.length; i += 256) {
            const slice = f.body.subarray(i, Math.min(i + 256, f.body.length));
            const rc = await request({ cmd: 'chunk', d: slice.toString('base64') },
                                     'chunk', 3000);
            if (!rc.ok) return console.error(`chunk ${f.path}+${i} failed:`, rc.error);
        }
        const re = await request({ cmd: 'file_end' }, 'file_end', 10000);
        if (!re.ok || re.n !== f.body.length) {
            return console.error(`${f.path}: wrote ${re.n} of ${f.body.length}`);
        }
    }
    const rend = await request({ cmd: 'char_end' }, 'char_end', 10000);
    if (!rend.ok) return console.error('char_end failed:', rend.error);
    console.log('pack installed.');
}

rl.on('line', async raw => {
    const line = raw.trim();
    if (!line) return;
    const [cmd, ...rest] = line.split(/\s+/);
    const arg = rest.join(' ');
    try {
        switch (cmd) {
            case 's': {
                const r = await request({ cmd: 'status' }, 'status', 3000);
                console.log('status:', JSON.stringify(r.data, null, 2));
                break;
            }
            case 'n': {
                if (!arg) { console.log('usage: n <name>'); break; }
                const r = await request({ cmd: 'name', name: arg.slice(0, 20) }, 'name', 3000);
                console.log('set name:', r.ok);
                break;
            }
            case 'o': {
                if (!arg) { console.log('usage: o <name>'); break; }
                const r = await request({ cmd: 'owner', name: arg.slice(0, 20) }, 'owner', 3000);
                console.log('set owner:', r.ok);
                break;
            }
            case 'tick':
                pushState({ msg: 'ready' });
                break;
            case 'ask':
                askCmd();
                break;
            case 'turn':
                addEntry('assistant', 'Here is the refactor you asked for.');
                totalTokens += 128;
                todaysTokens += 128;
                writeLine({
                    evt: 'turn',
                    role: 'assistant',
                    content: [{ type: 'text', text: 'Here is the refactor you asked for.' }],
                });
                pushState();
                break;
            case 'up':
                uploadDemo();
                break;
            case 'q':
                for (const [, e] of pending) { clearTimeout(e.timer); e.reject(new Error('quit')); }
                port.close();
                rl.close();
                process.exit(0);
            default:
                console.log('commands: s n o tick ask turn up q');
        }
    } catch (e) {
        console.error('cmd failed:', e.message);
    }
});
