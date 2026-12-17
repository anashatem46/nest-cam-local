'use strict'
const assert=require('node:assert/strict')
const http=require('node:http')
const {Duplex}=require('node:stream')
const {EventEmitter}=require('node:events')
const {setupChallenge,pairingEvent}=require('./pairing')
const {describe,listenerError,request,readiness,stage,launchOptions,startupEvents,tcp}=require('./startup')

// Exercise Node's actual HTTP serializer/parser, with an in-memory socket.
class Fixture extends Duplex {
  constructor() {
    super()
    this.bytes=Buffer.alloc(0)
  }
  _read() {}
  _write(data,encoding,done) {
    this.bytes=Buffer.concat([this.bytes,data])
    const split=this.bytes.indexOf('\r\n\r\n')
    if(split>=0) {
      const headers=this.bytes.subarray(0,split).toString()
      const size=Number(headers.match(/content-length: (\d+)/i)?.[1]||0)
      if(this.bytes.length===split+4+size) {
        const isVerify=headers.startsWith('POST /pair-verify HTTP/1.1')
        const m2=Buffer.concat([Buffer.from([6,1,2,3,32]),Buffer.alloc(32),Buffer.from([5,24]),Buffer.alloc(24)])
        const reply=isVerify?m2:Buffer.from('not found')
        const status=isVerify?'200 OK':'404 Not Found'
        this.push(Buffer.from('HTTP/1.1 '+status+'\r\nContent-Length: '+reply.length+'\r\n\r\n'))
        this.push(reply)
      }
    }
    done()
  }
}
async function test() {
  const agent=new http.Agent({keepAlive:false})
  const sockets=[]
  const ip='192.0.2.10',socketPath='/private/test/api.sock'
  const notes=[]
  const report=msg=>notes.push(msg)
  const reset=()=>Object.assign(Error('SENSITIVE_FIXTURE'),{code:'ECONNRESET'})
  // Pair Setup probes must use M1 only and never interpret a reset as M2.
  const setupM2=Buffer.concat([
    Buffer.from([6,1,2,2,16]),Buffer.alloc(16),
    Buffer.from([3,255]),Buffer.alloc(255),Buffer.from([3,129]),Buffer.alloc(129)
  ])
  await setupChallenge(socketPath,async(destination,path,body)=>{
    assert.equal(destination,socketPath)
    assert.equal(path,'/pair-setup')
    assert.deepEqual([...body],[6,1,1,0,1,0])
    return {status:200,data:setupM2}
  })
  await assert.rejects(setupChallenge(ip,async()=>{throw reset()}),{code:'ECONNRESET'})
  assert.equal(pairingEvent('ERR internal/homekit/server.go:80 error="tlv8: unmarshal zero data SENSITIVE_FIXTURE"'),
    'Pair Setup rejected an empty TLV body')
  assert.equal(pairingEvent('http: panic serving SENSITIVE_FIXTURE'),
    'Go HTTP handler panicked and closed the connection')
  assert.equal(pairingEvent('DBG [exec] run rtsp args=SENSITIVE_FIXTURE'),
    'FFmpeg loopback RTSP producer launch requested')
  assert.equal(pairingEvent('DBG [exec] run rtsp launch=25.0ms'),
    'FFmpeg loopback RTSP producer connected')
  const wait=async()=>{}
  const paired=true
  const opts={ip,socketPath,paired,report,wait}
  for(const enrolled of [true,false]) {
    const override=launchOptions(enrolled,socketPath)
    assert.equal(override.api.unix_listen,socketPath)
    assert.deepEqual(override.api.allow_paths,enrolled?['/pair-verify']:['/pair-setup','/pair-verify'])
    const events=startupEvents(ip,socketPath,enrolled,report)
    events.line('INF [api] listen addr='+ip+':51926')
    events.line('INF [rtsp] listen addr=127.0.0.1:18554')
    events.line('INF [api] listen addr='+socketPath)
    assert.equal(events.pending.size,2)
    events.line('TRC [api] register path path=/pair-verify')
    assert(events.pending.has('setup policy'))
    events.line('TRC [api] '+(enrolled?'ignore path not in allow_paths':'register path')+' path=/pair-setup')
    assert.equal(events.pending.size,0)
    assert.throws(()=>events.line('TRC [api] register path path=/api/config'),/unexpected HTTP route/)
    if(enrolled) assert.throws(()=>events.line('TRC [api] register path path=/pair-setup'),/unexpected HTTP route/)
    events.line('WRN [rtsp] SENSITIVE_FIXTURE')
  }
  const routes=[]
  let dials=0
  const connect=host=>tcp(host,options=>{
    assert.deepEqual(options,{host:ip,port:51926,family:4})
    ++dials
    const s=new EventEmitter()
    // No write method. The LAN probe must only connect and close.
    s.destroy=()=>queueMicrotask(()=>s.emit('close'))
    queueMicrotask(()=>s.emit('connect'))
    return s
  })
  agent.createConnection=options=>{
    assert.equal(options.socketPath,socketPath)
    assert.equal(options.path,socketPath)
    const s=new Fixture()
    sockets.push(s)
    return s
  }
  // Reproduce the old Terminal failure if a management request ever
  // reaches the HAP endpoint. A blocked HTTP route must still be checked.
  const send=async(destination,path,body)=>{
    if(destination===ip && path==='/api/config') throw reset()
    assert.equal(destination,socketPath)
    routes.push(path)
    return request(destination,path,body,agent)
  }
  await assert.rejects(send(ip,'/api/config'),{code:'ECONNRESET'})
  await assert.rejects(request(ip,'/api/config'),/private API socket/)
  await readiness({...opts,connect,send})
  assert.equal(dials,1)
  assert.deepEqual(routes,['/api/config','/api/homekit/accessories','/api/streams','/accessories','/resource','/','/pair-setup','/pair-verify'])
  await new Promise(resolve=>setImmediate(resolve))
  assert.equal(sockets.length,8)
  assert(sockets.every(s=>s.destroyed))
  assert(sockets[6].bytes.toString().startsWith('GET /pair-setup '))
  const packet=sockets[7].bytes
  const head=packet.subarray(0,packet.indexOf('\r\n\r\n')).toString()
  assert.match(head,/Connection: close/i)
  assert.match(head,/Content-Length: 37/i)
  assert.match(head,/Content-Type: application\/pairing\+tlv8/i)
  assert.deepEqual([...packet.subarray(-37,-32)],[6,1,1,3,32])
  let attempts=0
  await readiness({...opts,connect,send:async(...args)=>{
    if(args[1]==='/api/config' && ++attempts===1) throw reset()
    return send(...args)
  }})
  assert.equal(attempts,2)
  assert(notes.some(m=>m.includes('ECONNRESET') && m.includes('retry 1/2')))
  attempts=0
  await assert.rejects(readiness({...opts,connect,send:async()=>{attempts++;throw reset()}}),
    /Private API GET .*config.*ECONNRESET/)
  assert.equal(attempts,3)
  attempts=0
  await assert.rejects(readiness({...opts,connect,send:async()=>{attempts++;return {status:200}}}),/api\/config.*404.*200/)
  assert.equal(attempts,1)
  await assert.rejects(readiness({...opts,connect,send:async(_,path)=>path==='/pair-verify'?
    {status:200,data:Buffer.from([6,1])}:{status:404}}),/truncated M2/)
  let running=true
  await assert.rejects(readiness({...opts,connect:async()=>{running=false},alive:()=>running,
    send:async()=>assert.fail('HTTP check after child exit')}),/go2rtc stopped/)
  await assert.rejects(readiness({...opts,connect:async()=>{throw reset()},send}),/HomeKit TCP 51926.*ECONNRESET/)
  assert(!notes.join('').includes('SENSITIVE_FIXTURE'))
  agent.destroy()
  const marker='SENSITIVE_FIXTURE'
  await assert.rejects(stage('Private state',()=>{throw Error(marker)}),e=>!describe(e).includes(marker))
  for(const [label,port] of [['rtsp',18554],['api',51926],['homekit',5353]]) {
    const msg=describe(listenerError('ERR ['+label+'] listen error="bind: address already in use" '+marker))
    assert(msg.includes(String(port)) && msg.includes('EADDRINUSE') && !msg.includes(marker))
  }
  assert.equal(listenerError('INF [api] listen addr=127.0.0.1:51926'),undefined)
  console.log('PASS TCP-only HAP, private HTTP, ECONNRESET, child exit, route policy, M2, cleanup and log filtering',process.version)
}
test().catch(e=>{console.error(e);process.exitCode=1})
