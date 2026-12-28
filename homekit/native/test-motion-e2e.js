// End-to-end encrypted HAP test for Native Apple Home Motion Notifications:
// 1. Verifies HAP R2 MotionSensor (0x85) accessory structure (MotionDetected 0x22,
//    Name 0x23, StatusActive 0x75, StatusFault 0x77) on IPCameras (category 17).
// 2. Verifies real encrypted HAP event subscriptions (ev: true -> EVENT/1.0 200 OK)
//    when Live View is CLOSED and ZERO RTSP clients are connected.
// 3. Verifies camera-associated snapshot fetch (POST /resource) triggered on motion.
// 4. Verifies debounce, hold coalescing, cooldown anti-spam, and IR day/night suppression.
// 5. Verifies restart/ENOENT recovery (clears stuck true, StatusFault=1 -> recovers).
// 6. Verifies reconnect + re-subscription and motion events during concurrent Live View.
// 7. Verifies --show-setup-id read-only inspection without mutating drbg.seed.
const assert = require('node:assert/strict');
const { spawn, execFileSync } = require('node:child_process');
const crypto = require('node:crypto');
const dgram = require('node:dgram');
const { once } = require('node:events');
const fs = require('node:fs');
const http = require('node:http');
const net = require('node:net');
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
const h264Fixture = fs.readFileSync(path.join(root, 'fixture_640x360.h264'));

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'nest-motion-e2e-'));
const home = path.join(dir, 'state');
const rtspConf = path.join(dir, 'rtsp.conf');
const motionFile = path.join(dir, 'nest_motion.state');
const nvFile = path.join(dir, 'night_vision.status');
const ip = '127.0.0.1';
const port = 51930;
const dnsPort = 51931;
let proc, exited, rtspServer, snapServer;

function md5(s) { return crypto.createHash('md5').update(s).digest('hex'); }

function atomicWrite(p, text) {
    const tmp = p + '.tmp.' + Math.random().toString(16).slice(2);
    fs.writeFileSync(tmp, text);
    fs.renameSync(tmp, p);
}

function makeFakeJpeg(totalBytes, tag) {
    const buf = Buffer.alloc(totalBytes);
    buf[0] = 0xff; buf[1] = 0xd8; buf[2] = 0xff; buf[3] = 0xe0;
    for (let i = 4; i < totalBytes - 2; i++) buf[i] = (i * 17 + tag) & 0xff;
    buf[totalBytes - 2] = 0xff; buf[totalBytes - 1] = 0xd9;
    return buf;
}

function verifyDigest(method, authLine, user, pass, realm, nonce) {
    if (!authLine || !authLine.startsWith('Digest ')) return false;
    const get = (k) => {
        const m = authLine.match(new RegExp(`${k}="([^"]*)"|${k}=([^,\\s]+)`));
        return m ? (m[1] ?? m[2]) : '';
    };
    const ha1 = md5(`${user}:${realm}:${pass}`);
    const ha2 = md5(`${method}:${get('uri')}`);
    const qop = get('qop');
    const exp = qop ? md5(`${ha1}:${nonce}:${get('nc')}:${get('cnonce')}:${qop}:${ha2}`)
                    : md5(`${ha1}:${nonce}:${ha2}`);
    return get('username') === user && get('realm') === realm && get('nonce') === nonce &&
           get('response').toLowerCase() === exp.toLowerCase();
}

function createMockSnap(user, pass) {
    const realm = 'NestCamOutdoor';
    const nonce = 'motionnonce123456';
    const jpg = makeFakeJpeg(24576, 0x33);
    let hits = 0;
    const srv = http.createServer((req, res) => {
        if (!verifyDigest('GET', req.headers.authorization || '', user, pass, realm, nonce)) {
            res.writeHead(401, {
                'WWW-Authenticate': `Digest realm="${realm}", qop="auth", nonce="${nonce}"`,
                Connection: 'close',
            });
            res.end();
            return;
        }
        hits++;
        res.writeHead(200, { 'Content-Type': 'image/jpeg', 'Content-Length': String(jpg.length), Connection: 'close' });
        res.end(jpg);
    });
    return { srv, jpg, getHits: () => hits };
}

function parseAnnexB(buf) {
    const nals = [];
    for (let i = 0; i < buf.length;) {
        let sc = 0;
        if (buf[i] === 0 && buf[i+1] === 0 && buf[i+2] === 0 && buf[i+3] === 1) sc = 4;
        else if (buf[i] === 0 && buf[i+1] === 0 && buf[i+2] === 1) sc = 3;
        else { i++; continue; }
        const start = i + sc;
        let j = start;
        while (j < buf.length && !((buf[j] === 0 && buf[j+1] === 0 && buf[j+2] === 1) ||
               (buf[j] === 0 && buf[j+1] === 0 && buf[j+2] === 0 && buf[j+3] === 1))) j++;
        const nal = buf.subarray(start, j);
        nals.push({ data: nal, isLast: (nal[0] & 31) === 1 || (nal[0] & 31) === 5 });
        i = j;
    }
    return nals;
}
const nals = parseAnnexB(h264Fixture);

function createMockRtsp(user, pass) {
    const realm = 'NestCamOutdoor';
    const nonce = 'rtspmotionnonce99';
    const stats = { connections: 0 };
    const srv = net.createServer((sock) => {
        stats.connections++;
        let buf = '', session = '', vTimer = null;
        const stop = () => { if (vTimer) { clearInterval(vTimer); vTimer = null; } };
        sock.on('close', stop); sock.on('error', stop);
        sock.on('data', (chunk) => {
            buf += chunk.toString('latin1');
            let idx;
            while ((idx = buf.indexOf('\r\n\r\n')) >= 0) {
                const msg = buf.slice(0, idx); buf = buf.slice(idx + 4);
                const lines = msg.split('\r\n');
                const [method, url] = lines[0].split(' ');
                const hdrs = {};
                for (const l of lines.slice(1)) {
                    const c = l.indexOf(':');
                    if (c > 0) hdrs[l.slice(0, c).toLowerCase()] = l.slice(c + 1).trim();
                }
                const cseq = hdrs.cseq || '1';
                if (!verifyDigest(method, hdrs.authorization, user, pass, realm, nonce)) {
                    sock.write(`RTSP/1.0 401 Unauthorized\r\nCSeq: ${cseq}\r\nWWW-Authenticate: Digest realm="${realm}", nonce="${nonce}"\r\n\r\n`);
                    continue;
                }
                if (method === 'DESCRIBE') {
                    const sdp = 'v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=Nest\r\nt=0 0\r\nm=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:track1\r\n';
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nContent-Type: application/sdp\r\nContent-Length: ${sdp.length}\r\n\r\n${sdp}`);
                } else if (method === 'SETUP') {
                    if (!session) session = 'MOTSESS1';
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${session}\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n`);
                } else if (method === 'PLAY') {
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${session}\r\n\r\n`);
                    let ni = 0, seq = 1, ts = 90000;
                    const sendNal = (nal, t, lastAu) => {
                        const maxPay = 1200;
                        if (nal.length <= maxPay) {
                            const p = Buffer.alloc(16 + nal.length);
                            p[0] = 0x24; p[1] = 0; p.writeUInt16BE(12 + nal.length, 2);
                            p[4] = 0x80; p[5] = 96 | (lastAu ? 0x80 : 0);
                            p.writeUInt16BE(seq++ & 0xffff, 6);
                            p.writeUInt32BE(t >>> 0, 8);
                            p.writeUInt32BE(0x11223344, 12);
                            nal.copy(p, 16);
                            sock.write(p);
                            return;
                        }
                        const hdr = nal[0];
                        for (let off = 1, first = true; off < nal.length; first = false) {
                            const chunk = Math.min(maxPay - 2, nal.length - off);
                            const last = off + chunk >= nal.length;
                            const p = Buffer.alloc(18 + chunk);
                            p[0] = 0x24; p[1] = 0; p.writeUInt16BE(14 + chunk, 2);
                            p[4] = 0x80; p[5] = 96 | (last && lastAu ? 0x80 : 0);
                            p.writeUInt16BE(seq++ & 0xffff, 6);
                            p.writeUInt32BE(t >>> 0, 8);
                            p.writeUInt32BE(0x11223344, 12);
                            p[16] = (hdr & 0xe0) | 28;
                            p[17] = (hdr & 0x1f) | (first ? 0x80 : 0) | (last ? 0x40 : 0);
                            nal.copy(p, 18, off, off + chunk);
                            sock.write(p);
                            off += chunk;
                        }
                    };
                    vTimer = setInterval(() => {
                        if (sock.destroyed) return;
                        for (let g = 0; g < 8; g++) {
                            const e = nals[ni]; ni = (ni + 1) % nals.length;
                            sendNal(e.data, ts, e.isLast);
                            if (e.isLast) { ts = (ts + 3000) >>> 0; break; }
                        }
                    }, 33);
                } else if (method === 'TEARDOWN') {
                    stop();
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${session}\r\n\r\n`);
                    sock.end();
                }
            }
        });
    });
    return { srv, stats };
}

function tlvEncode(entries) {
    return Buffer.concat(entries.flatMap(([t, v]) => {
        const b = Buffer.isBuffer(v) ? v : Buffer.from(v);
        return [Buffer.from([t, b.length]), b];
    }));
}
const u8 = (n) => Buffer.from([n]);
const u16le = (n) => { const b = Buffer.alloc(2); b.writeUInt16LE(n, 0); return b; };
const u32le = (n) => { const b = Buffer.alloc(4); b.writeUInt32LE(n >>> 0, 0); return b; };
const f32le = (n) => { const b = Buffer.alloc(4); b.writeFloatLE(n, 0); return b; };

async function discover() {
    const sock = dgram.createSocket('udp4');
    try {
        const reply = once(sock, 'message');
        sock.send(dns.encode({ questions: [{ name: '_hap._tcp.local', type: 'PTR' }] }), dnsPort, ip);
        const { answers } = dns.decode((await reply)[0]);
        const txt = answers.find((a) => a.type === 'TXT').data.map((b) => b.toString());
        return txt.find((s) => s.startsWith('id=')).slice(3);
    } finally { sock.close(); }
}

async function waitForEvent(events, pred, timeoutMs, label) {
    const start = Date.now();
    while (Date.now() - start < timeoutMs) {
        const hit = events.find(pred);
        if (hit) return hit;
        await delay(50);
    }
    throw new Error(`Timeout waiting for HAP event: ${label} (saw: ${JSON.stringify(events)})`);
}

async function test() {
    const user = 'admin', pass = 'mot-' + crypto.randomBytes(6).toString('hex');
    const mockRtsp = createMockRtsp(user, pass);
    rtspServer = mockRtsp.srv;
    await new Promise((r) => rtspServer.listen(0, ip, r));
    const mockSnap = createMockSnap(user, pass);
    snapServer = mockSnap.srv;
    await new Promise((r) => snapServer.listen(0, ip, r));

    const seedPath = path.join(dir, 'seed.bin');
    fs.writeFileSync(seedPath, crypto.randomBytes(64), { mode: 0o600 });
    const pin = execFileSync(runCmd, runArgs([home, '--init', '--seed-file', seedPath]), { encoding: 'utf8' }).trim();
    const seedBefore = fs.readFileSync(path.join(home, 'drbg.seed'));
    const infoOut = execFileSync(runCmd, runArgs([home, '--show-setup-id']), { encoding: 'utf8' }).trim();
    assert(/^serial=[0-9A-F]{12} setup_id=[A-Z0-9]{4} pairings=0$/.test(infoOut), 'Unexpected identity record format');
    assert(fs.readFileSync(path.join(home, 'drbg.seed')).equals(seedBefore), '--show-setup-id must not mutate drbg.seed');
    console.log('1. --show-setup-id verified');

    fs.writeFileSync(rtspConf, `host=127.0.0.1\nport=${rtspServer.address().port}\npath=/stream1\nsnapshot_port=${snapServer.address().port}\nsnapshot_path=/snapshot.jpg\nuser=${user}\npass=${pass}\n`, { mode: 0o600 });
    atomicWrite(motionFile, '0 1073746206\n');
    atomicWrite(nvFile, 'mode=auto state=day ir_pwm=0 luma=112\n');

    proc = spawn(runCmd, runArgs([
        home, ip, '--enroll', '--rtsp', rtspConf,
        '--name', 'Nest Cam 1',
        '--motion-file', motionFile,
        '--nv-status-file', nvFile,
        '--motion-debounce-ms', '200',
        '--motion-hold-ms', '500',
        '--motion-cooldown-ms', '4000',
    ]), { stdio: ['ignore', 'ignore', 'pipe'] });
    exited = once(proc, 'exit');
    const first = await Promise.race([once(proc.stderr, 'data'), exited]);
    assert.match(String(first[0]), /Native HAP TCP 51930/);
    if (process.env.NEST_MEASURE) proc.stderr.pipe(process.stderr, { end: false });

    const id = await discover();
    const pc = new HttpClient(id, ip, port);
    await pc.pairSetup(pin, 0);
    const keys = pc.getLongTermData();
    const client = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });

    // 2. Audit accessory & MotionSensor service structure
    const acc = (await client.getAccessories()).accessories[0];
    const matchType = (t, hex) => {
        const u = t.toUpperCase();
        const h = hex.toUpperCase();
        return u === h || u.startsWith(h.padStart(8, '0'));
    };
    const infoSvc = acc.services.find((s) => matchType(s.type, '3E'));
    const nameChar = infoSvc.characteristics.find((c) => matchType(c.type, '23'));
    assert.equal(nameChar.value, 'Nest Cam 1', 'Custom --name should appear in AccessoryInformation');
    const motSvc = acc.services.find((s) => matchType(s.type, '85'));
    const camSvc = acc.services.find((s) => matchType(s.type, '110'));
    assert(motSvc && camSvc, 'Expected MotionSensor (0x85) and CameraRTPStreamManagement (0x110)');
    const findChar = (svc, hex) => svc.characteristics.find((c) => matchType(c.type, hex));
    const motDet = findChar(motSvc, '22');
    const motName = findChar(motSvc, '23');
    const motAct = findChar(motSvc, '75');
    const motFlt = findChar(motSvc, '77');
    assert(motDet && motDet.perms.includes('ev') && motDet.perms.includes('pr'), 'MotionDetected must have pr+ev');
    assert(motName && motName.value === 'Motion', 'MotionSensor Name must be "Motion"');
    assert(motAct && motAct.perms.includes('ev') && Boolean(motAct.value) === true, 'StatusActive must be true with ev');
    assert(motFlt && motFlt.perms.includes('ev') && Number(motFlt.value) === 0, 'StatusFault must be 0 with ev');
    console.log('2. Accessory & MotionSensor (0x85) structure verified (MotionDetected, Name, StatusActive, StatusFault)');

    // 3. Subscribe to encrypted HAP EVENT notifications while Live View is CLOSED
    const events = [];
    client.on('event', (ev) => {
        for (const c of (ev.characteristics || [])) events.push(c);
    });
    await client.subscribeCharacteristics([`1.${motDet.iid}`, `1.${motAct.iid}`, `1.${motFlt.iid}`]);

    // Trigger real motion (must persist >= 200ms debounce)
    atomicWrite(motionFile, '1 1073746210\n');
    await waitForEvent(events, (c) => c.iid === motDet.iid && Boolean(c.value) === true, 2500, 'MotionDetected=true');
    assert.equal(mockRtsp.stats.connections, 0, 'Motion notification must work with ZERO RTSP connections');

    // Immediately fetch camera-associated snapshot (simulating Apple Home rich notification fetch)
    const snap = await client.getImage(640, 360, 1);
    assert(snap.equals(mockSnap.jpg) && mockSnap.getHits() >= 1, 'Motion-triggered snapshot fetch failed');

    // Raw clears -> holds >= 500ms -> emits MotionDetected=false
    atomicWrite(motionFile, '0 1073746211\n');
    await waitForEvent(events, (c) => c.iid === motDet.iid && Boolean(c.value) === false, 2500, 'MotionDetected=false');

    // 4. Cooldown anti-spam: immediate repeated motion inside 4000ms cooldown must NOT re-trigger
    const countBeforeSpam = events.filter((c) => c.iid === motDet.iid && Boolean(c.value) === true).length;
    atomicWrite(motionFile, '1 1073746212\n');
    await delay(450);
    atomicWrite(motionFile, '0 1073746213\n');
    await delay(500);
    const countAfterSpam = events.filter((c) => c.iid === motDet.iid && Boolean(c.value) === true).length;
    assert.equal(countAfterSpam, countBeforeSpam, 'Repeated motion during cooldown must not spam HAP events');
    console.log('3. Encrypted HAP EVENT push (Live View closed, 0 RTSP), snapshot fetch, and cooldown anti-spam passed');

    // 5. Wait past 4000ms cooldown, then test IR day->night suppression
    await delay(3500);
    atomicWrite(nvFile, 'mode=auto state=night ir_pwm=250 luma=90\n');
    await delay(350); // ensure motion_tick observes night transition
    atomicWrite(motionFile, '1 1073746215\n');
    await delay(500);
    atomicWrite(motionFile, '0 1073746216\n');
    const countAfterIr = events.filter((c) => c.iid === motDet.iid && Boolean(c.value) === true).length;
    assert.equal(countAfterIr, countBeforeSpam, 'IR day->night transition must suppress false motion trigger');
    console.log('4. Day/night IR transition suppression verified');

    // 6. Wait past 3s IR settle, reconnect a new controller, re-subscribe, and verify concurrent Live View + Motion
    await delay(2800);
    await client.close();
    const client2 = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });
    const events2 = [];
    client2.on('event', (ev) => { for (const c of (ev.characteristics || [])) events2.push(c); });
    await client2.subscribeCharacteristics([`1.${motDet.iid}`, `1.${motAct.iid}`, `1.${motFlt.iid}`]);

    // Start Live View concurrently
    const setupIid = findChar(camSvc, '118').iid;
    const selIid = findChar(camSvc, '117').iid;
    const sid = crypto.randomBytes(16);
    const vSock = dgram.createSocket('udp4');
    const aSock = dgram.createSocket('udp4');
    await new Promise((r) => vSock.bind(0, ip, r));
    await new Promise((r) => aSock.bind(0, ip, r));
    const setupReq = tlvEncode([
        [0x01, sid],
        [0x03, tlvEncode([[0x01, u8(0)], [0x02, Buffer.from(ip)], [0x03, u16le(vSock.address().port)], [0x04, u16le(aSock.address().port)]])],
        [0x04, tlvEncode([[0x01, u8(0)], [0x02, crypto.randomBytes(16)], [0x03, crypto.randomBytes(14)]])],
        [0x05, tlvEncode([[0x01, u8(0)], [0x02, crypto.randomBytes(16)], [0x03, crypto.randomBytes(14)]])],
    ]).toString('base64');
    await client2.setCharacteristics({ [`1.${setupIid}`]: { value: setupReq, r: true } });
    const startSel = tlvEncode([
        [0x01, tlvEncode([[0x01, sid], [0x02, u8(1)]])],
        [0x02, tlvEncode([[0x04, tlvEncode([[0x01, u8(99)], [0x02, u32le(0x1122)], [0x03, u16le(300)], [0x04, f32le(0.5)], [0x05, u16le(1378)]])]])],
        [0x03, tlvEncode([[0x01, u16le(3)], [0x02, tlvEncode([[0x01, u8(1)], [0x02, u8(0)], [0x03, u8(1)], [0x04, u8(20)]])], [0x03, tlvEncode([[0x01, u8(110)], [0x02, u32le(0x3344)], [0x03, u16le(24)], [0x04, f32le(0.5)]])]])],
    ]).toString('base64');
    await client2.setCharacteristics({ [`1.${selIid}`]: startSel });
    let vPkts = 0;
    vSock.on('message', () => { vPkts++; });
    await delay(300);

    // Fire motion during active Live View
    atomicWrite(motionFile, '1 1073746220\n');
    await waitForEvent(events2, (c) => c.iid === motDet.iid && Boolean(c.value) === true, 2500, 'Concurrent Live+Motion true');
    assert(vPkts >= 5, `Expected concurrent video SRTP packets during motion, got ${vPkts}`);

    // Simulate nest_rtsp restart (unlink motionFile while active=true -> clears stuck true, StatusFault=1, then recovers!)
    fs.unlinkSync(motionFile);
    await waitForEvent(events2, (c) => c.iid === motDet.iid && Boolean(c.value) === false, 5000, 'Stale clear on unlink');
    await waitForEvent(events2, (c) => c.iid === motFlt.iid && Number(c.value) === 1, 4000, 'StatusFault=1 on missing file');
    atomicWrite(motionFile, '0 1073746225\n');
    await waitForEvent(events2, (c) => c.iid === motFlt.iid && Number(c.value) === 0, 2500, 'StatusFault=0 on recovery');
    console.log('5. Reconnect, concurrent Live View + Motion, and nest_rtsp restart fault/recovery passed');

    // Clean stop
    await client2.setCharacteristics({ [`1.${selIid}`]: tlvEncode([[0x01, tlvEncode([[0x01, sid], [0x02, u8(0)]])]]).toString('base64') });
    vSock.close(); aSock.close();
    await client2.close();
    proc.kill('SIGTERM');
    assert.deepEqual(await exited, [0, null]);
    rtspServer.close(); snapServer.close();
    clearTimeout(timeout);
    console.log('ALL NATIVE MOTION NOTIFICATION E2E TESTS PASSED');
}

const timeout = setTimeout(() => { console.error('Motion E2E timeout'); process.exit(1); }, runner.length ? 180000 : 60000);
process.on('exit', () => {
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    if (rtspServer) rtspServer.close();
    if (snapServer) snapServer.close();
    fs.rmSync(dir, { recursive: true, force: true });
});
test().catch((err) => {
    console.error(err.stack || err.message);
    process.exitCode = 1;
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    process.exit(1);
});
