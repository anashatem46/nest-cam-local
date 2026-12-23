// Comprehensive offline test for explicit host-CSPRNG --seed-file, Mbed TLS CTR-DRBG
// rotation (drbg.seed), single-use consumption, negative/tamper rejection, interrupted
// initialization handling, and full --init -> --enroll -> restart lifecycle.
// Runs identically on Intel macOS and under ARM1176 QEMU (Linux).
const assert = require('node:assert/strict');
const { spawn, execFileSync } = require('node:child_process');
const crypto = require('node:crypto');
const dgram = require('node:dgram');
const { once } = require('node:events');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { setTimeout: delay } = require('node:timers/promises');

const root = path.resolve(__dirname, '../build/native');
const { HttpClient } = require(root + '/controller/node_modules/hap-controller');
const dns = require(root + '/controller/node_modules/dns-packet');
const bin = process.env.NEST_BIN || (root + '/intel/nest-hap-cam');
const runner = process.env.NEST_RUNNER ? process.env.NEST_RUNNER.split(' ').filter(Boolean) : [];
const runCmd = runner[0] || bin;
const runArgs = (args) => (runner.length ? [...runner.slice(1), bin, ...args] : args);

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'nest-seed-test-'));
const ip = '127.0.0.1';
const port = 51930;
const dnsPort = 51931;
let proc, exited;

function runFail(args, label, cwd = dir) {
    let threw = false;
    let out = '';
    try {
        execFileSync(runCmd, runArgs(args), { cwd, stdio: 'pipe', timeout: 10000 });
    } catch (err) {
        threw = true;
        assert.equal(err.status, 1, `${label}: expected exit status 1, got ${err.status}`);
        out = String(err.stderr || '') + String(err.stdout || '');
    }
    assert(threw, `${label}: expected command to fail closed, but it succeeded`);
    return out;
}

function writeSeed(filePath, bytes, mode = 0o600) {
    fs.writeFileSync(filePath, bytes, { mode });
    fs.chmodSync(filePath, mode);
}

async function discover(sf) {
    const sock = dgram.createSocket('udp4');
    try {
        const reply = once(sock, 'message');
        sock.send(dns.encode({ questions: [{ name: '_hap._tcp.local', type: 'PTR' }] }), dnsPort, ip);
        const { answers } = dns.decode((await reply)[0]);
        const txt = answers.find((a) => a.type === 'TXT').data.map((b) => b.toString());
        assert(txt.includes('sf=' + sf), `Expected sf=${sf}, got ${txt}`);
        return txt.find((s) => s.startsWith('id=')).slice(3);
    } finally {
        sock.close();
    }
}

async function start(home, extraArgs = []) {
    proc = spawn(runCmd, runArgs([home, ip, ...extraArgs]), { cwd: dir, stdio: ['ignore', 'pipe', 'pipe'] });
    exited = once(proc, 'exit');
    let stderrBuf = '';
    proc.stderr.on('data', (d) => { stderrBuf += String(d); });
    const first = await Promise.race([once(proc.stderr, 'data'), exited]);
    assert.match(String(first[0]), /Native HAP TCP 51930/, `Unexpected startup stderr: ${stderrBuf}`);
    return () => stderrBuf;
}

async function stop() {
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    assert.deepEqual(await exited, [0, null]);
}

async function test() {
    // ---- 1. Negative seed-file validation tests (must fail closed BEFORE creating state dir) ----
    const badState = path.join(dir, 'bad-state');

    // 1a. Missing seed file
    runFail([badState, '--init', '--seed-file', path.join(dir, 'nonexistent.seed')], 'missing-seed');
    assert(!fs.existsSync(badState), 'Failed --init must not leave partial state dir');

    // 1b. Insecure permissions (0644, 0640)
    const permSeed = path.join(dir, 'perm.seed');
    writeSeed(permSeed, crypto.randomBytes(64), 0o644);
    runFail([badState, '--init', '--seed-file', permSeed], 'mode-0644-seed');
    fs.chmodSync(permSeed, 0o640);
    runFail([badState, '--init', '--seed-file', permSeed], 'mode-0640-seed');
    assert(!fs.existsSync(badState));

    // 1c. Truncated (0 B, 32 B, 63 B) and oversized (65 B, 128 B)
    for (const sz of [0, 32, 63, 65, 128]) {
        const f = path.join(dir, `sz-${sz}.seed`);
        writeSeed(f, crypto.randomBytes(sz), 0o600);
        runFail([badState, '--init', '--seed-file', f], `size-${sz}-seed`);
    }

    // 1d. Malformed / degenerate (all-zero, constant byte)
    const zeroSeed = path.join(dir, 'zero.seed');
    writeSeed(zeroSeed, Buffer.alloc(64, 0x00), 0o600);
    runFail([badState, '--init', '--seed-file', zeroSeed], 'all-zero-seed');

    const constSeed = path.join(dir, 'const.seed');
    writeSeed(constSeed, Buffer.alloc(64, 0xaa), 0o600);
    runFail([badState, '--init', '--seed-file', constSeed], 'constant-byte-seed');

    // 1e. Symlink seed file
    const realSeed = path.join(dir, 'real.seed');
    writeSeed(realSeed, crypto.randomBytes(64), 0o600);
    const symSeed = path.join(dir, 'sym.seed');
    fs.symlinkSync(realSeed, symSeed);
    runFail([badState, '--init', '--seed-file', symSeed], 'symlink-seed');

    // 1f. Hardlinked seed file (st_nlink == 2)
    const hardSeed = path.join(dir, 'hard.seed');
    fs.linkSync(realSeed, hardSeed);
    runFail([badState, '--init', '--seed-file', hardSeed], 'hardlink-seed');
    fs.unlinkSync(hardSeed);

    // 1g. Duplicate --seed-file option
    runFail([badState, '--init', '--seed-file', realSeed, '--seed-file', realSeed], 'duplicate-seed-flag');

    // 1h. Interrupted initialization (directory exists without state, or with only drbg.seed)
    const partialDir = path.join(dir, 'partial-init');
    fs.mkdirSync(partialDir, { mode: 0o700 });
    writeSeed(path.join(partialDir, 'drbg.seed'), crypto.randomBytes(64), 0o600);
    runFail([partialDir, '--init'], 'interrupted-reinit');
    runFail([partialDir, ip, '--enroll'], 'interrupted-start');

    console.log('Negative seed-file checks (missing, 0644/0640, truncated/oversized, degenerate, symlink, hardlink, duplicate, interrupted init) passed');

    // ---- 2. Valid --init with RELATIVE --seed-file (verifies orig_cwd handling + single-use unlink) ----
    const home = path.join(dir, 'cam-live-state');
    const relSeedName = 'init-host.seed';
    const initSeedPath = path.join(dir, relSeedName);
    const hostSeed0 = crypto.randomBytes(64);
    writeSeed(initSeedPath, hostSeed0, 0o600);

    const initOut = execFileSync(runCmd, runArgs([home, '--init', '--seed-file', relSeedName]), {
        cwd: dir,
        encoding: 'utf8',
    });
    const pin = initOut.trim();
    assert.match(pin, /^\d{3}-\d{2}-\d{3}$/, `Unexpected PIN: ${pin}`);
    assert(!initOut.includes(hostSeed0.toString('hex')), 'Seed bytes must never appear in stdout');

    // Verify single-use consumption (host seed file unlinked!)
    assert(!fs.existsSync(initSeedPath), 'Host seed file MUST be unlinked after --init');

    // Verify persisted rotated drbg.seed exists, is 0600, 64 bytes, and differs from hostSeed0
    const drbgPath = path.join(home, 'drbg.seed');
    const st0 = fs.statSync(drbgPath);
    assert.equal(st0.mode & 0o777, 0o600, 'drbg.seed must be 0600');
    assert.equal(st0.size, 64, 'drbg.seed must be 64 bytes');
    const seedAfterInit = fs.readFileSync(drbgPath);
    assert(!seedAfterInit.equals(hostSeed0), 'Persisted drbg.seed must be freshly generated, not raw host seed');
    console.log('--init --seed-file (relative path, single-use unlink, 0600 drbg.seed creation) passed');

    // ---- 3. Full --enroll WITHOUT --seed-file (consumes & rotates drbg.seed) ----
    // Also plant a stale drbg.seed.new to verify power-loss temp-file cleanup!
    writeSeed(path.join(home, 'drbg.seed.new'), Buffer.alloc(17, 0x55), 0o600);

    const getStderr1 = await start(home, ['--enroll']);
    assert(!fs.existsSync(path.join(home, 'drbg.seed.new')), 'Stale drbg.seed.new must be cleaned on startup');
    const seedAfterEnroll = fs.readFileSync(drbgPath);
    assert.equal(seedAfterEnroll.length, 64);
    assert(!seedAfterEnroll.equals(seedAfterInit), 'drbg.seed MUST rotate on --enroll startup');
    assert(!seedAfterEnroll.equals(hostSeed0));

    const id = await discover(1);
    const pc = new HttpClient(id, ip, port);
    await pc.pairSetup(pin, 0);
    const keys = pc.getLongTermData();
    assert.equal(await discover(0), id);

    const client = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });
    const jpg1 = await client.getImage(640, 360, 1);
    assert(jpg1.length > 1000 && jpg1[0] === 0xff && jpg1[1] === 0xd8);
    await client.close();
    assert(!getStderr1().includes(seedAfterInit.toString('hex')), 'Seed material must never appear in stderr');
    await stop();
    console.log('--enroll without --seed-file (stale temp cleanup, drbg.seed rotation, Pair Setup, snapshot) passed');

    // ---- 4. Paired restart WITHOUT --enroll and WITHOUT --seed-file (rotates drbg.seed again) ----
    await start(home, []);
    const seedAfterRestart = fs.readFileSync(drbgPath);
    assert.equal(seedAfterRestart.length, 64);
    assert(!seedAfterRestart.equals(seedAfterEnroll), 'drbg.seed MUST rotate on every restart');
    assert(!seedAfterRestart.equals(seedAfterInit));
    assert.equal(await discover(0), id);

    const client2 = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });
    const acc = (await client2.getAccessories()).accessories[0];
    assert(acc.services.length >= 6);
    await client2.close();
    await stop();
    console.log('Paired restart without --seed-file (2nd drbg.seed rotation, Pair Verify, /accessories) passed');

    // ---- 5. Tampered persisted drbg.seed must ALWAYS fail closed ----
    const savedGoodSeed = fs.readFileSync(drbgPath);

    fs.chmodSync(drbgPath, 0o644);
    runFail([home, ip], 'tampered-drbg-0644');
    fs.chmodSync(drbgPath, 0o600);

    fs.writeFileSync(drbgPath, savedGoodSeed.subarray(0, 32), { mode: 0o600 });
    fs.chmodSync(drbgPath, 0o600);
    runFail([home, ip], 'tampered-drbg-truncated');

    fs.writeFileSync(drbgPath, Buffer.alloc(64, 0x00), { mode: 0o600 });
    fs.chmodSync(drbgPath, 0o600);
    runFail([home, ip], 'tampered-drbg-all-zero');

    fs.unlinkSync(drbgPath);
    fs.symlinkSync(realSeed, drbgPath);
    runFail([home, ip], 'tampered-drbg-symlink');
    fs.unlinkSync(drbgPath);

    // Restore valid drbg.seed and verify explicit reseed on restart consumes new seed & rotates
    writeSeed(drbgPath, savedGoodSeed, 0o600);
    const reseedPath = path.join(dir, 'reseed.bin');
    const freshHostSeed = crypto.randomBytes(64);
    writeSeed(reseedPath, freshHostSeed, 0o600);
    await start(home, ['--seed-file', reseedPath]);
    assert(!fs.existsSync(reseedPath), 'Explicit reseed --seed-file must be unlinked on startup');
    const seedAfterReseed = fs.readFileSync(drbgPath);
    assert(!seedAfterReseed.equals(savedGoodSeed) && !seedAfterReseed.equals(freshHostSeed));

    const client3 = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });
    await client3.removePairing(keys.iOSDevicePairingID);
    await client3.close();
    await delay(700);
    assert.equal(proc.exitCode, 0, 'Expected clean exit 0 after final admin removal');
    console.log('Tampered drbg.seed rejection, explicit reseed consumption, and revocation passed');
}

const timeout = setTimeout(() => { console.error('Seed lifecycle test timeout'); process.exit(1); }, runner.length ? 150000 : 40000);
process.on('exit', () => {
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    fs.rmSync(dir, { recursive: true, force: true });
});
test().catch((err) => {
    console.error(err.stack || err.message);
    process.exitCode = 1;
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
}).finally(() => clearTimeout(timeout));
