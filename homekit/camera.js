'use strict'
const fs = require('node:fs')
const os = require('node:os')
const crypto = require('node:crypto')
const {spawn, execFileSync} = require('node:child_process')
const {isDeepStrictEqual} = require('node:util')
const {isIPv4} = require('node:net')
const path = require('node:path')
const yaml = require('yaml')
const {records,setupChallenge}=require('./pairing')
const qr = require('qrcode')
const home = os.homedir()
const dir = process.env.NEST_HAP_STATE || home + '/.local/state/nest-homekit'
const bin = process.env.GO2RTC_BIN || '/usr/local/bin/go2rtc'
const ff = process.env.NEST_FFMPEG_DIR || '/usr/local/bin'
const source = 'exec:ffmpeg -nostdin -loglevel error -re -f lavfi -i testsrc2=size=1280x720:rate=30 -re -f lavfi -i sine=frequency=440:sample_rate=16000 -c:v libopenh264 -profile:v constrained_baseline -b:v 1200k -g 30 -c:a libopus -ar 16000 -ac 1 -b:a 24k -frame_duration 20 -f rtsp -rtsp_transport tcp {output}'
const hash = data => crypto.createHash('sha256').update(data).digest('hex')
const {check,describe,stage,readiness,launchOptions,startupEvents,Failure,request,lanChallenge}=require('./startup')
function allowed(pin) {
  return /^\d{8}$/.test(pin) && !/^(\d)\1{7}$/.test(pin) &&
    !['12345678','87654321','19550224'].includes(pin)
}
function identity() {
  let pin
  do { pin = String(crypto.randomInt(100000000)).padStart(8,'0') } while (!allowed(pin))
  const id = crypto.randomBytes(6)
  id[0] = (id[0] & 252) | 2
  return {pin, name:'Nest Lab ' + id.toString('hex').slice(-6),
    device_id:id.toString('hex').toUpperCase().match(/../g).join(':'),
    device_private:crypto.randomBytes(32).toString('hex'), category_id:'17'}
}
// v1.10.0 calcDevicePrivate uses a nonempty short string as a secret seed.
// calcSetupID takes two nonadjacent SHA-512 bytes from the stream name.
function payload(key,pin) {
  const b = crypto.createHash('sha512').update(key).digest()
  const setup = Buffer.from([b[44],b[46]]).toString('hex').toUpperCase()
  const bits = 17 * 2**31 + 2 * 2**27 + Number(pin)
  return 'X-HM://' + bits.toString(36).toUpperCase().padStart(9,'0') + setup
}
function config(ip,key,cam) {
  return {api:{listen:ip+':51926',allow_paths:['/pair-setup','/pair-verify']},
    rtsp:{listen:'127.0.0.1:18554'},webrtc:{listen:''},srtp:{listen:ip+':18443'},
    exec:{allow_paths:['ffmpeg']},streams:{[key]:source},homekit:{[key]:cam}}
}
// The paired accessory keeps its stream key. go2rtc reads the synthetic base
// file first for pairing writes, then a private media-only override.
function camera1Media(key, credentials) {
  check(/^lab[0-9a-f]{16}$/.test(key), 'invalid accessory stream key')
  check(credentials && Object.keys(credentials).length===3 && isIPv4(credentials.host) &&
    [credentials.username,credentials.password].every(value=>
      typeof value==='string' && value.length>0 && value.length<=256 &&
      !/[\x00-\x1f\x7f]/.test(value)), 'invalid Camera 1 credentials file')
  const user=encodeURIComponent(credentials.username)
  const password=encodeURIComponent(credentials.password)
  return {streams:{[key]:[
    'rtsp://'+user+':'+password+'@'+credentials.host+':554/stream1#backchannel=0',
    'ffmpeg:'+key+'#audio=opus'
  ]}}
}
function readCamera1Media(base,key) {
  const file=base+'/camera1-rtsp.json'
  secure(file)
  check(fs.statSync(file).size<=4096,'Camera 1 credentials file exceeds size limit')
  return camera1Media(key,JSON.parse(fs.readFileSync(file,'utf8')))
}
function secure(path,folder=false) {
  const s = fs.lstatSync(path)
  check((folder?s.isDirectory():s.isFile() && s.nlink===1) && s.uid===process.getuid() && !(s.mode & 0o077),folder?'unsafe state directory type, owner or permissions':'unsafe state file type, owner, links or permissions')
}
async function prepare(base,ip) {
  const file = base+'/go2rtc.yaml'
  let fresh=false
  fs.mkdirSync(path.dirname(base),{mode:0o700,recursive:true})
  try { fs.mkdirSync(base,{mode:0o700}); fresh=true } catch(e) { if(e.code!=='EEXIST') throw e }
  secure(base,true)
  if (fresh) {
    const key='lab'+crypto.randomBytes(8).toString('hex')
    const cam=identity()
    const data = await qr.toBuffer(payload(key,cam.pin),{width:420,margin:4})
    const opts = {flag:'wx',mode:0o600}
    fs.writeFileSync(base+'/setup.png',data,opts)
    fs.writeFileSync(file,yaml.stringify(config(ip,key,cam),{lineWidth:0}),opts)
  }
  const {key,cam,previous}=await readState(base)
  if(previous!==ip) {
    const temp=file+'.new'
    fs.writeFileSync(temp,yaml.stringify(config(ip,key,cam),{lineWidth:0}),{flag:'wx',mode:0o600})
    fs.renameSync(temp,file)
  }
  return {file,key,cam}
}
async function readState(base) {
  secure(base,true)
  const file=base+'/go2rtc.yaml'
  secure(file)
  secure(base+'/setup.png')
  const cfg = yaml.parse(fs.readFileSync(file,'utf8'),{maxAliasCount:0})
  const [key]=Object.keys(cfg.homekit)
  const cam=cfg.homekit[key]
  check(/^lab[0-9a-f]{16}$/.test(key) && typeof cam.pin==='string' && allowed(cam.pin))
  check(/^[0-9a-f]{64}$/.test(cam.device_private) && /^([A-F0-9]{2}:){5}[A-F0-9]{2}$/.test(cam.device_id))
  check(cam.category_id==='17' && /^Nest Lab [a-f0-9]{6}$/.test(cam.name))
  check(Object.keys(cam).every(k=>['pin','device_id','device_private','name','category_id','pairings'].includes(k)))
  records(cam.pairings)
  const previous=cfg.api.listen.split(':')[0]
  check(isDeepStrictEqual(cfg,config(previous,key,cam)),'unexpected stream or listener configuration')
  check(fs.readFileSync(base+'/setup.png').equals(await qr.toBuffer(payload(key,cam.pin),{width:420,margin:4})),'setup image does not match identity')
  return {file,key,cam,previous}
}
function local(ip) {
  return ip==='127.0.0.1' || /^(10\.|192\.168\.|172\.(1[6-9]|2\d|3[01])\.)/.test(ip) &&
    Object.values(os.networkInterfaces()).flat().some(a=>a.family==='IPv4' && a.address===ip && !a.internal)
}
function address(arg) {
  if (arg!==undefined) return arg
  const addresses=(os.networkInterfaces().en0||[]).filter(a=>a.family==='IPv4' && !a.internal)
  check(addresses.length===1,'expected a unique IPv4 address on en0, pass an assigned private IPv4 explicitly')
  return addresses[0].address
}
async function run() {
  process.umask(0o077)
  console.log('Nest Lab • '+process.platform+'/'+process.arch+' Node '+process.version)
  const ip=await stage('Wi-Fi address',()=>{
    const ip=address(process.argv[2])
    check(local(ip),'expected a local private IPv4 or loopback, omit the argument for en0')
    return ip
  })
  const env={HOME:home,PATH:ff+':/usr/bin:/bin',DYLD_LIBRARY_PATH:process.env.NEST_FFMPEG_LIB_DIR || ff}
  await stage('go2rtc darwin/amd64',()=>{
    check(hash(fs.readFileSync(bin))==='8bbd5366abedb1da3a1e007d114e5061f7515e24ecb3f6b435943036c2e827be','SHA-256 mismatch')
    fs.accessSync(bin,fs.constants.X_OK)
  })
  for(const tool of ['ffmpeg','ffprobe']) {
    await stage(tool+' x86_64',()=>execFileSync(ff+'/'+tool,['-version'],{env,stdio:'ignore',timeout:5000}))
  }
  const camera1=process.argv.includes('--camera1')
  const preflight=process.argv.includes('--check-camera1')
  const reconnect=process.argv.includes('--diagnose-reconnect')
  check(Number(camera1)+Number(preflight)+Number(reconnect)<=1,'choose one diagnostic or media mode')
  const {file,key,cam}=await stage('Private state',async()=>{
    if(!reconnect && !camera1 && !preflight) return prepare(dir,ip)
    const saved=await readState(dir)
    check(saved.previous===ip,'this mode must use the saved LAN address')
    check(records(saved.cam.pairings)>0,'this mode requires saved synthetic pairing')
    return saved
  })
  const media=camera1||preflight?await stage('Camera 1 private RTSP settings',()=>readCamera1Media(dir,key)):null
  if(preflight) {
    console.log('Camera 1 media configuration valid. Existing identity and controller verified. No network access attempted.')
    return
  }
  console.log(camera1?'Media source: Camera 1 read-only RTSP when requested.':'Media source: synthetic video and audio.')
  console.log('Verified binaries and private state. Starting HomeKit on '+ip+':51926.')
  const paired=!!cam.pairings?.length
  // go2rtc unlinks unix_listen at startup. Allocate a unique private path
  // for this child so another lab process can never lose its socket.
  const runtime=fs.mkdtempSync(dir+'/run-')
  const socketPath=runtime+'/api.sock'
  const extraArgs=[]
  const mediaFile=runtime+'/camera1-media.json'
  if (media) {
    try {
      fs.writeFileSync(mediaFile,JSON.stringify(media),{flag:'wx',mode:0o600})
      extraArgs.push('-c',mediaFile)
    } catch(error) {
      fs.rmSync(mediaFile,{force:true})
      fs.rmdirSync(runtime)
      throw error
    }
  }
  const override=JSON.stringify(launchOptions(paired,socketPath,reconnect||camera1))
  const controllers=(cam.pairings||[]).map(entry=>new URLSearchParams(entry).get('client_id'))
  const events=startupEvents(ip,socketPath,paired,console.log,controllers)
  const child=spawn(bin,['-c',file,...extraArgs,'-c',override],{cwd:dir,env,stdio:['ignore','pipe','pipe']})
  console.log('Lab child PID '+child.pid+'. Saved controllers '+records(cam.pairings)+'. Enrollment '+(paired?'closed':'open')+'.')
  let stopping=false
  let notify
  const bound=new Promise(resolve=>{notify=resolve})
  const {pending}=events
  const timeout=setTimeout(()=>fail(new Failure('go2rtc listener startup timed out ('+[...pending].join(', ')+')')),10000)
  function stop() {
    stopping=true
    clearTimeout(timeout)
    notify()
    if(child.pid && child.exitCode===null && !child.signalCode) child.kill()
  }
  for(const signal of ['SIGTERM','SIGINT']) process.once(signal,stop)
  function fail(error) {
    if(stopping) return
    console.error('Stopped. '+describe(error))
    process.exitCode=1
    stop()
  }
  child.on('error',e=>fail(new Failure('go2rtc launch — '+describe(e))))
  child.once('exit',(code,signal)=>{
    console.log('go2rtc exited '+(signal||'with status '+code)+(stopping?' after stop request.':' unexpectedly.'))
    if(!stopping) fail(new Failure('go2rtc exited before shutdown'))
  })
  child.once('close',()=>{
    try {
      fs.rmSync(socketPath,{force:true})
      if(media) fs.rmSync(mediaFile,{force:true})
      fs.rmdirSync(runtime)
    } catch(e) {
      console.error('Private runtime cleanup failed — '+describe(e))
      process.exitCode=1
    }
  })
  for(const pipe of [child.stdout,child.stderr]) {
    const lines=require('node:readline').createInterface({input:pipe})
    lines.on('line',line=>{
      try { events.line(line) }
      catch(error) {
        if(stopping) console.error('Additional diagnostic — '+describe(error))
        else fail(error)
        return
      }
      if(!pending.size) {
        clearTimeout(timeout)
        notify()
      }
    })
  }
  try {
    await bound
    if(stopping) return
    if (process.argv.includes('--diagnose-pair-setup') && !paired) {
      console.log('Running two M1-only probes. A server EOF after M2 is expected.')
      for (const [label,destination,send] of [
        ['private socket',socketPath,request],['LAN TCP 51926',ip,lanChallenge]
      ]) {
        if(stopping) break
        try {
          await setupChallenge(destination,send)
          console.log('Pair Setup '+label+' M2 received.')
        } catch(e) {
          console.error('Pair Setup '+label+' failed before confirmed M2 — '+describe(e))
        }
      }
      console.log('Pair Setup probes finished. Checking launcher readiness.')
    }
    await readiness({ip,socketPath,paired,cam,alive:()=>!stopping && child.exitCode===null && !child.signalCode})
    if(stopping) return
    check(child.exitCode===null && !child.signalCode,'go2rtc exited during startup')
    if(reconnect) {
      const saved=await stage('Saved identity and pairing readback',()=>readState(dir))
      check(saved.key===key && isDeepStrictEqual(saved.cam,cam),
        'saved accessory or controller records changed during startup')
      console.log('Startup YAML readback matches accessory key and all controller IDs/public keys.')
      console.log('Reconnect diagnostic ready. Open the existing Apple Home camera card once.')
    }
    console.log(cam.name+' running. Check Bonjour discovery in Apple Home.')
    if (!cam.pairings?.length) {
      console.log('Private pairing image at '+dir+'/setup.png')
      let readErrors=0
      const timer=setInterval(()=>{
        try {
          secure(file)
          const current=yaml.parse(fs.readFileSync(file,'utf8'),{maxAliasCount:0})
          const entry=Object.values(current.homekit)[0]
          check(entry.device_id===cam.device_id,'unexpected identity change')
          readErrors=0
          if(records(entry.pairings)) {
            clearInterval(timer)
            console.log('Pairing record saved. Finish adding in Home, then restart the lab to close enrollment and test reconnect.')
          }
        } catch(e) {
          // The config writer updates in place. Allow a bounded transient read failure.
          console.error('Pairing state read failed — '+describe(e))
          if(++readErrors>=3) {
            clearInterval(timer)
            fail(new Failure('persistent pairing state read failure'))
          }
        }
      },2000)
      child.once('exit',()=>clearInterval(timer))
      timer.unref()
    } else console.log('Stored pairing found. Enrollment endpoint closed.')
  } catch(e) {
    fail(e)
  }
}
module.exports={camera1Media,readState,prepare,allowed,payload,source,ff,local}
if(require.main===module) run().catch(e=>{ console.error('Stopped. '+describe(e));process.exitCode=1 })
