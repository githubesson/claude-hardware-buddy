#!/usr/bin/env node
// Claude Hardware Buddy — local install patcher (Windows only, for now).
//
// One-shot interactive CLI that:
//   1. Finds the stock Claude Desktop install under WindowsApps
//   2. Copies it to a writable location (you pick where)
//   3. Flips the EnableEmbeddedAsarIntegrityValidation Electron fuse OFF
//      on the copied claude.exe (so the asar patch we're about to make
//      won't be rejected at launch)
//   4. Patches app.asar — single-line change that makes the
//      hardwareBuddyEnabled GrowthBook gate always return true, so the
//      "Developer → Open Hardware Buddy…" menu appears
//   5. Writes %APPDATA%\Claude\developer_settings.json with
//      {"allowDevTools":true} so the Developer menu itself is visible
//   6. Optionally launches the patched copy
//
// Everything happens on a COPY. Your original Claude install is never
// touched. To uninstall the patch, delete the patched directory and
// delete %APPDATA%\Claude\developer_settings.json.

import fs from 'node:fs';
import fsp from 'node:fs/promises';
import path from 'node:path';
import os from 'node:os';
import readline from 'node:readline/promises';
import { stdin, stdout } from 'node:process';
import { spawn } from 'node:child_process';

import * as asar from '@electron/asar';
import { flipFuses, FuseV1Options, FuseVersion } from '@electron/fuses';

// ---- ansi helpers ---------------------------------------------------------
const ansi = {
    b:      (s) => `\x1b[1m${s}\x1b[22m`,
    dim:    (s) => `\x1b[2m${s}\x1b[22m`,
    red:    (s) => `\x1b[31m${s}\x1b[39m`,
    green:  (s) => `\x1b[32m${s}\x1b[39m`,
    yellow: (s) => `\x1b[33m${s}\x1b[39m`,
    cyan:   (s) => `\x1b[36m${s}\x1b[39m`,
};
const { b, dim, red, green, yellow, cyan } = ansi;

const log  = (...a) => console.log(...a);
const warn = (...a) => console.log(yellow('!'), ...a);
const err  = (...a) => console.log(red('x'), ...a);
const ok   = (...a) => console.log(green('+'), ...a);
const step = (n, total, label) => console.log(`\n${b(`[${n}/${total}]`)} ${label}`);

// ---- argv parsing ---------------------------------------------------------
const argv = process.argv.slice(2);
const flag = (name) => argv.includes(`--${name}`);
const arg  = (name) => {
    const i = argv.indexOf(`--${name}`);
    return i >= 0 ? argv[i + 1] : null;
};
const YES = flag('yes') || flag('y');

// ---- interactive prompts --------------------------------------------------
const rl = readline.createInterface({ input: stdin, output: stdout });

async function confirm(q, def = true) {
    if (YES) { log(`${q} ${def ? 'Y' : 'N'} ${dim('(--yes)')}`); return def; }
    const hint = def ? 'Y/n' : 'y/N';
    const a = (await rl.question(`${q} ${dim(`[${hint}]`)} `)).trim().toLowerCase();
    if (a === '') return def;
    return a === 'y' || a === 'yes';
}

async function askPath(q, def) {
    if (YES) { log(`${q} ${def} ${dim('(--yes)')}`); return def; }
    const a = (await rl.question(`${q} ${dim(`[${def}]`)} `)).trim();
    return a === '' ? def : path.resolve(a);
}

// ---- step 1: find Claude --------------------------------------------------
const WINDOWS_APPS = 'C:\\Program Files\\WindowsApps';

function versionCompare(a, b) {
    const as = a.split('.').map(Number);
    const bs = b.split('.').map(Number);
    const len = Math.max(as.length, bs.length);
    for (let i = 0; i < len; i++) {
        const diff = (as[i] || 0) - (bs[i] || 0);
        if (diff !== 0) return diff;
    }
    return 0;
}

async function findClaude() {
    const override = arg('install-path');
    if (override) {
        const exe = path.join(override, 'claude.exe');
        if (!fs.existsSync(exe)) {
            throw new Error(`--install-path set but no claude.exe at ${override}`);
        }
        return { path: override, version: 'custom' };
    }
    if (!fs.existsSync(WINDOWS_APPS)) {
        throw new Error(
            `WindowsApps folder not found at ${WINDOWS_APPS}. ` +
            `Is Claude Desktop installed? Get it at https://claude.ai/download`
        );
    }
    let entries;
    try {
        entries = await fsp.readdir(WINDOWS_APPS);
    } catch (e) {
        throw new Error(
            `Can't read ${WINDOWS_APPS}: ${e.message}. On some setups you may ` +
            `need to open an admin PowerShell once and run: ` +
            `takeown /f "${WINDOWS_APPS}" /r /d y (not required for a normal install).`
        );
    }
    const candidates = entries
        .filter(n => n.startsWith('Claude_') && n.includes('_x64__'))
        .map(n => ({
            path:    path.join(WINDOWS_APPS, n, 'app'),
            version: n.match(/^Claude_([\d.]+)_/)?.[1] ?? '0',
        }))
        .filter(c => fs.existsSync(path.join(c.path, 'claude.exe')))
        .sort((a, b) => versionCompare(b.version, a.version));
    if (candidates.length === 0) {
        throw new Error(
            `No Claude Desktop install found under WindowsApps. ` +
            `Install it from https://claude.ai/download, or pass ` +
            `--install-path <dir-containing-claude.exe> if yours lives elsewhere.`
        );
    }
    return candidates[0];
}

// ---- step 2: copy to writable location -----------------------------------
async function copyClaude(src, dest) {
    if (fs.existsSync(dest)) {
        warn(`${dest} already exists.`);
        if (!await confirm('Overwrite it?', false)) {
            throw new Error('Aborted: destination already exists');
        }
        log(`  removing ${dest}...`);
        await fsp.rm(dest, { recursive: true, force: true });
    }
    log(`  source:      ${src}`);
    log(`  destination: ${dest}`);
    log(`  copying ~500 MB — 20–60 s...`);
    const t0 = Date.now();
    await fsp.cp(src, dest, { recursive: true, force: true });
    log('  clearing Windows ReadOnly attributes...');
    await clearReadOnly(dest);
    const s = ((Date.now() - t0) / 1000).toFixed(1);
    ok(`copied in ${s}s`);
}

async function clearReadOnly(dir) {
    // WindowsApps inherits ReadOnly; Node's fs.chmod doesn't touch this attr.
    // Shell out to PowerShell to clear it recursively.
    await new Promise((resolve, reject) => {
        const p = spawn('powershell', [
            '-NoProfile', '-Command',
            `Get-ChildItem -Recurse -LiteralPath '${dir}' | ForEach-Object { if ($_.Attributes -band [System.IO.FileAttributes]::ReadOnly) { $_.Attributes = $_.Attributes -band -bnot [System.IO.FileAttributes]::ReadOnly } }`,
        ], { stdio: 'ignore' });
        p.on('exit', code => code === 0 ? resolve() : reject(new Error(`powershell exit ${code}`)));
        p.on('error', reject);
    });
}

// ---- step 3: flip fuse ----------------------------------------------------
async function flipFuse(exe) {
    log(`  exe: ${exe}`);
    await flipFuses(exe, {
        version: FuseVersion.V1,
        [FuseV1Options.EnableEmbeddedAsarIntegrityValidation]: false,
        resetAdHocDarwinSignature: false,
    });
    ok('fuse 4 (EnableEmbeddedAsarIntegrityValidation) DISABLED');
}

// ---- step 4: patch the asar ----------------------------------------------
//
// There are (currently) two gate functions in the bundle — both need to
// return true for full functionality:
//
//   Gate A  (menu visibility, original):
//     const $2i="2358734848",Jwr=()=>Wr($2i);
//     → const $2i="2358734848",Jwr=()=>!0;
//
//   Gate B  (auto-reconnect after disconnect, new in Claude 1.2773+):
//     const e2i=()=>Br("hardwareBuddyEnabled");
//     → const e2i=()=>!0;
//
// Gate A alone unlocks the menu. Gate B unpatched means the device
// won't auto-reconnect after a BLE drop — functional but annoying.
// We patch both when found.

const GATE_FLAG_ID = '2358734848';          // hardwareBuddyEnabled GrowthBook id
const IDENT = '[\\w$]+';                    // minifier may use $ in names

async function patchAsar(asarPath) {
    const tmp = path.join(os.tmpdir(), `claude-asar-${Date.now()}`);
    log(`  extracting ${asarPath}`);
    asar.extractAll(asarPath, tmp);

    const indexJs = path.join(tmp, '.vite', 'build', 'index.js');
    if (!fs.existsSync(indexJs)) {
        throw new Error(
            `${indexJs} missing after extraction — Claude's bundle layout ` +
            `changed. Please open an issue with your Claude version.`
        );
    }
    let src = await fsp.readFile(indexJs, 'utf8');
    const original = src;

    // --- Gate A: numeric-flag variant (menu) -----------------------------
    const reA = new RegExp(
        `const (${IDENT})="${GATE_FLAG_ID}"\\s*,\\s*(${IDENT})\\s*=\\s*\\(\\)\\s*=>\\s*${IDENT}\\(\\1\\)\\s*;`
    );
    const alreadyA = new RegExp(
        `"${GATE_FLAG_ID}"\\s*,\\s*${IDENT}\\s*=\\s*\\(\\)\\s*=>\\s*!0`
    );
    let gateAdone = false;
    const mA = src.match(reA);
    if (mA) {
        log(`  gate A: ${dim(mA[0].length > 64 ? mA[0].slice(0, 61) + '...' : mA[0])}`);
        src = src.replace(reA, `const $1="${GATE_FLAG_ID}",$2=()=>!0;`);
        gateAdone = true;
    } else if (alreadyA.test(src)) {
        log('  gate A already patched');
        gateAdone = true;
    }

    // --- Gate B: string-based variant (reconnect), 1.2773+ --------------
    const reB = new RegExp(
        `const (${IDENT})\\s*=\\s*\\(\\)\\s*=>\\s*${IDENT}\\("hardwareBuddyEnabled"\\)\\s*;`
    );
    const alreadyB = /const [\w$]+\s*=\s*\(\)\s*=>\s*!0\s*;\s*function [\w$]+\(t\)\{[\w$]+\("hardwareBuddyEnabled"/;
    let gateBdone = false;
    const mB = src.match(reB);
    if (mB) {
        log(`  gate B: ${dim(mB[0].length > 64 ? mB[0].slice(0, 61) + '...' : mB[0])}`);
        src = src.replace(reB, `const $1=()=>!0;`);
        gateBdone = true;
    } else if (alreadyB.test(src)) {
        log('  gate B already patched');
        gateBdone = true;
    } else {
        // Gate B didn't exist in versions < 1.2773. Its absence is fine.
        log('  gate B: not present (older Claude version) — ok');
        gateBdone = true;
    }

    if (!gateAdone) {
        throw new Error(
            `Gate-flag pattern not found in .vite/build/index.js.\n` +
            `Claude Desktop was likely updated past what this patcher knows.\n` +
            `Flag id searched: "${GATE_FLAG_ID}"\n` +
            `Open an issue with your Claude version and we'll refresh the regex.`
        );
    }

    if (src !== original) {
        await fsp.writeFile(indexJs, src);
        log('  repacking asar...');
        await asar.createPackage(tmp, asarPath);
        const size = (await fsp.stat(asarPath)).size;
        ok(`asar patched (${(size / 1024 / 1024).toFixed(1)} MB)`);
    } else {
        ok('asar already fully patched (idempotent rerun)');
    }

    await fsp.rm(tmp, { recursive: true, force: true });
}

// ---- step 5: developer_settings.json -------------------------------------
async function enableDeveloperMenu() {
    const appdata = process.env.APPDATA;
    if (!appdata) throw new Error('APPDATA env var not set (are we on Windows?)');
    const dir = path.join(appdata, 'Claude');
    await fsp.mkdir(dir, { recursive: true });
    const f = path.join(dir, 'developer_settings.json');
    let obj = {};
    if (fs.existsSync(f)) {
        try {
            const raw = await fsp.readFile(f, 'utf8');
            const parsed = JSON.parse(raw);
            if (parsed && typeof parsed === 'object') obj = parsed;
        } catch {
            warn(`${f} wasn't valid JSON; overwriting.`);
        }
    }
    obj.allowDevTools = true;
    await fsp.writeFile(f, JSON.stringify(obj, null, 2) + '\n');
    ok(`${f}`);
}

// ---- step 6: launch (optional) -------------------------------------------
function listClaudePids() {
    return new Promise((resolve) => {
        let out = '';
        const p = spawn('powershell', [
            '-NoProfile', '-Command',
            `Get-Process claude -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Id`,
        ]);
        p.stdout.on('data', d => out += d);
        p.on('exit', () => {
            const ids = out.trim().split(/\s+/).filter(Boolean)
                .map(Number).filter(Number.isFinite);
            resolve(ids);
        });
        p.on('error', () => resolve([]));
    });
}

function killPids(pids) {
    return new Promise((resolve, reject) => {
        const p = spawn('powershell', [
            '-NoProfile', '-Command',
            `Stop-Process -Id ${pids.join(',')} -Force`,
        ], { stdio: 'ignore' });
        p.on('exit', code => code === 0 ? resolve() : reject(new Error('kill failed')));
        p.on('error', reject);
    });
}

async function launchPatched(exe) {
    const pids = await listClaudePids();
    if (pids.length > 0) {
        warn(`Claude Desktop is already running (PID${pids.length > 1 ? 's' : ''}: ${pids.join(', ')}).`);
        warn('Windows single-instance lock will hand your launch to that process, so the patch won\'t take effect.');
        if (await confirm('Kill them first?', true)) {
            await killPids(pids);
            log('  killed.');
        } else {
            warn('Skipping launch. Quit Claude from the system tray first, then double-click claude.exe manually.');
            return;
        }
    }
    log(`  launching ${exe}`);
    spawn(exe, { detached: true, stdio: 'ignore' }).unref();
}

// ---- main ----------------------------------------------------------------
async function main() {
    log(cyan(b('Claude Hardware Buddy — menu unlock patcher')));
    log(dim('Unlocks the hidden "Developer → Open Hardware Buddy…" menu item'));
    log(dim('in a COPY of Claude Desktop. Your real install is never modified.'));

    if (process.platform !== 'win32') {
        log('');
        err(`Sorry, this patcher currently only runs on Windows. Detected: ${process.platform}`);
        err(`Adapting it for macOS would mean patching Claude.app/Contents/Resources/app.asar`);
        err(`and re-signing with ad-hoc signature. PRs welcome.`);
        process.exit(1);
    }

    try {
        step(1, 5, 'Finding Claude Desktop installation');
        const install = await findClaude();
        ok(`path:    ${install.path}`);
        log(`  version: ${install.version}`);
        if (!await confirm('Patch a copy of this install?', true)) {
            log('Aborted.');
            return;
        }

        step(2, 5, 'Copying Claude to writable location');
        // Default to user home so running from anywhere doesn't dump 500 MB
        // inside the repo by accident.
        const defDest = path.join(os.homedir(), 'claude-patched');
        const destArg = arg('dest');
        const dest = destArg ? path.resolve(destArg) : await askPath('Destination directory', defDest);
        await copyClaude(install.path, dest);

        step(3, 5, 'Flipping asar-integrity fuse on claude.exe');
        await flipFuse(path.join(dest, 'claude.exe'));

        step(4, 5, 'Patching app.asar (unlocking Hardware Buddy menu)');
        await patchAsar(path.join(dest, 'resources', 'app.asar'));

        step(5, 5, 'Enabling Developer menu');
        await enableDeveloperMenu();

        const exe = path.join(dest, 'claude.exe');
        log('');
        log(green(b('Done.')) + ' Patched Claude:');
        log(`  ${cyan(exe)}`);
        log('');

        if (!flag('no-launch') && await confirm('Launch it now?', true)) {
            await launchPatched(exe);
        }

        log('');
        log(b('Next:'));
        log('  1. In Claude: Developer → Open Hardware Buddy…');
        log('  2. To connect a physical device, see firmware/README.md');
        log('');
        log(dim('Uninstall: delete the patched dir and remove'));
        log(dim(`  ${path.join(process.env.APPDATA ?? '%APPDATA%', 'Claude', 'developer_settings.json')}`));
    } catch (e) {
        log('');
        err(e.message);
        process.exit(1);
    } finally {
        rl.close();
    }
}

main();
