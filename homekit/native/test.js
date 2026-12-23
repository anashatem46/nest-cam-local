// Controller-only dependencies stay in the ignored build tree.
const assert = require('node:assert/strict');
const {spawn, execFileSync} = require('node:child_process');
const {once} = require('node:events');
const fs = require('node:fs');
const path = require('node:path');
const {setTimeout: delay} = require('node:timers/promises');
const root = path.resolve(__dirname, '../build/native');
const {HttpClient} = require(root + '/controller/node_modules/hap-controller');
const dns = require(root + '/controller/node_modules/dns-packet');
const bin = process.env.NEST_BIN || (root + '/intel/nest-hap');
const runner = process.env.NEST_RUNNER ? process.env.NEST_RUNNER.split(' ').filter(Boolean) : [];
const runCmd = runner[0] || bin;
const runArgs = args => (runner.length ? [...runner.slice(1), bin, ...args] : args);
const dir = fs.mkdtempSync(require('node:os').tmpdir() + '/nest-test-');
const home = dir + '/state';
const ip = '127.0.0.1';
let proc, exited;

async function start(...args) {
    proc = spawn(runCmd, runArgs([home, ip, ...args]), {stdio: ['ignore','ignore','pipe']});
    exited = once(proc, 'exit');
    const line = await Promise.race([once(proc.stderr, 'data'), exited]);
    assert.match(String(line[0]), /Native HAP TCP/);
    if (process.env.NEST_MEASURE)
        proc.stderr.pipe(process.stderr, {end:false});
}

async function stop() {
    if (proc.exitCode === null) proc.kill('SIGTERM');
    assert.deepEqual(await exited, [0, null]);
}

async function discover(sf) {
    const sock = require('node:dgram').createSocket('udp4');
    try {
        const reply = once(sock, 'message');
        sock.send(dns.encode({questions:[{name:'_hap._tcp.local', type:'PTR'}]}), 51929, ip);
        const {answers} = dns.decode((await reply)[0]);
        const value = type => answers.find(a => a.type === type).data;
        assert.match(value('PTR'), /^Nest Native Dev /);
        assert.equal(value('SRV').port, 51928);
        assert.equal(value('A'), ip);
        const txt = value('TXT').map(b => b.toString());
        assert(txt.includes('sf=' + sf));
        assert(txt.includes('ci=5'));
        return txt.find(s => s.startsWith('id=')).slice(3);
    } finally { sock.close(); }
}

async function test() {
    const pin = execFileSync(runCmd, runArgs([home, '--init']), {encoding:'utf8'}).trim();
    assert.match(pin, /^\d{3}-\d{2}-\d{3}$/);
    const denied = args => assert.throws(
        () => execFileSync(runCmd, runArgs(args), {stdio:'ignore',timeout:5000}), err => err.status === 1);
    denied([home, '--init']);
    denied([home, ip]);
    denied([home, '0.0.0.0', '--enroll']);
    await start('--enroll');
    denied([home, ip, '--enroll']);
    const id = await discover(1);
    const controller = data => new HttpClient(id, ip, 51928, data);
    const response = await fetch('http://127.0.0.1:51928/accessories');
    assert.equal(response.status, 470);
    const wrong = pin.replace(/\d$/, d => String((Number(d) + 1) % 10));
    await assert.rejects(controller().pairSetup(wrong, 0));
    const client = controller();
    await client.pairSetup(pin, 0);
    const keys = client.getLongTermData();
    assert.equal(Buffer.from(keys.AccessoryPairingID,'hex').toString(), id);
    assert.equal(await discover(0), id);
    const read = async () => (await controller(keys).getAccessories()).accessories[0];
    const on = a => a.services.flatMap(s => s.characteristics)
        .find(c => c.type.startsWith('00000025'));
    const original = on(await read());
    await controller(keys).setCharacteristics({['1.' + original.iid]: !original.value});
    const first = await read();
    assert.equal(Boolean(on(first).value), !original.value);
    await delay(350);
    assert(first.services.length >= 3);
    console.log('Discovery, plaintext denial, wrong PIN, Pair Setup and encrypted read passed');
    await stop();
    await start();
    assert.equal(await discover(0), id);
    assert.deepEqual(await read(), first);
    await delay(350);
    await assert.rejects(controller().pairSetup(pin, 0));
    console.log('Persistent identity, Pair Verify and closed enrollment passed');
    await controller(keys).removePairing(keys.iOSDevicePairingID);
    await delay(700);
    assert.equal(proc.exitCode, 0);
    await start('--enroll');
    assert.equal(await discover(1), id);
    await assert.rejects(read());
    await stop();
    denied([home,ip]);
    const file = home + '/state';
    fs.chmodSync(file, 0o644);
    denied([home, ip, '--enroll']);
    fs.chmodSync(file, 0o600);
    const bytes = fs.readFileSync(file);
    bytes[50] ^= 1;
    fs.writeFileSync(file, bytes);
    assert.throws(() => execFileSync(runCmd, runArgs([home,ip,'--enroll']), {stdio:'ignore',timeout:5000}),
                  err => err.status === 1);
    console.log('Revocation and corrupt state rejection passed');
}
const timeout = setTimeout(() => { console.error('Test timeout'); process.exit(1); }, runner.length ? 120000 : 30000);
process.on('exit', () => {
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    fs.rmSync(dir, {recursive:true,force:true});
});
test().catch(err => {
    console.error(err.stack.split('\n').slice(0,5).join('\n'));
    process.exitCode = 1;
    if (proc) proc.kill();
}).finally(() => clearTimeout(timeout));
