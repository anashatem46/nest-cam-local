'use strict'
const http = require('node:http')
const net = require('node:net')
const {PairingError,verifyIdentity,pairingEvent}=require('./pairing')
const crypto = require('node:crypto')
const {setTimeout:delay} = require('node:timers/promises')

// Only constant descriptions and validated codes reach the terminal.
// Never interpolate child output, response bodies, YAML errors or stack traces.
class Failure extends Error {}
function check(ok, message='invalid private configuration') {
  if (!ok) throw new Failure(message)
}
const codes = new Set(['EPERM','EACCES','EADDRINUSE','EADDRNOTAVAIL','ECONNRESET',
  'ECONNREFUSED','EPIPE','ENOENT','EEXIST','ETIMEDOUT','ENETUNREACH','EHOSTUNREACH',
  'ENOTDIR','ENOEXEC','ERR_OSSL_EVP_UNSUPPORTED','HPE_INVALID_CONSTANT'])
function describe(error) {
  if (error instanceof Failure || error instanceof PairingError) return error.message
  const code=codes.has(error?.code) ? error.code : 'unexpected failure'
  if (code==='EPERM' || code==='EACCES') return code+' (access denied)'
  if (code==='EADDRINUSE') return code+' (port already occupied)'
  return code
}
async function stage(name,task) {
  try { return await task() }
  catch (e) { throw new Failure(name+' — '+describe(e)) }
}
function listenerError(line) {
  // The child may print sensitive fields even on a diagnostic line.
  if (!/\b(?:listen|bind)\b/i.test(line)) return
  const reason = [['operation not permitted','EPERM'],['permission denied','EACCES'],
    ['address already in use','EADDRINUSE'],["can't assign requested address",'EADDRNOTAVAIL'],
    ['cannot assign requested address','EADDRNOTAVAIL']].find(([s])=>line.toLowerCase().includes(s))
  if (!reason) return
  const listener = line.includes('api.sock') ? 'private API socket' :
    line.includes('[homekit]') || line.includes(':5353') ? 'Bonjour UDP 5353' :
    line.includes('[rtsp]') || line.includes(':18554') ? 'loopback RTSP TCP 18554' :
    line.includes('[api]') || line.includes(':51926') ? 'HomeKit TCP 51926' :
    line.includes(':18443') ? 'SRTP UDP 18443' : 'go2rtc listener'
  return new Failure(listener+' — '+describe({code:reason[1]}))
}

// A one-shot HTTP connection avoids fetch's version-dependent Connection
// header restrictions. The HAP server expects another message after M2,
// so explicitly destroy the socket when the response is complete.
function request(socketPath,path,body,agent=false) {
  return new Promise((resolve,reject)=>{
    // Do not let a missing socketPath fall through to HTTP over TCP.
    check(typeof socketPath==='string' && socketPath.startsWith('/') && socketPath.endsWith('/api.sock'),
      'missing private API socket')
    const options={socketPath,path,agent,method:body?'POST':'GET'}
    if (body) options.headers={'Content-Type':'application/pairing+tlv8','Content-Length':body.length}
    exchange(options,body,resolve,reject)
  })
}

// Explicit, diagnostic-only HAP challenges to this Mac. Management GETs
// remain restricted to the Unix socket. No redirects and no credentials.
function lanChallenge(ip,path,body,agent=false) {
  return new Promise((resolve,reject)=>{
    check(net.isIPv4(ip) && Object.values(require('node:os').networkInterfaces()).flat()
      .some(a=>a.address===ip),'LAN probe requires an assigned Mac address')
    check(['/pair-setup','/pair-verify'].includes(path) && Buffer.isBuffer(body),
      'unsupported LAN diagnostic')
    const options={host:ip,port:51926,path,agent,method:'POST',headers:{
      'Host':ip+':51926','Content-Type':'application/pairing+tlv8','Content-Length':body.length}}
    exchange(options,body,resolve,reject)
  })
}
function exchange(options,body,resolve,reject) {
  const req=http.request(options,res=>{
    const chunks=[]
    let size=0
    res.on('error',reject)
    res.on('data',chunk=>{
      size+=chunk.length
      if(size>4096) req.destroy(new Failure('oversized HTTP response'))
      else chunks.push(chunk)
    })
    res.on('end',()=>{
      resolve({status:res.statusCode,data:Buffer.concat(chunks)})
      req.destroy()
    })
  })
  req.on('error',reject)
  const timer=setTimeout(()=>req.destroy(new Failure('HTTP timeout')),3000)
  req.on('close',()=>clearTimeout(timer))
  req.end(body)
}
async function probe(socketPath,send=request,cam) {
  const {publicKey,privateKey}=crypto.generateKeyPairSync('x25519')
  const key=Buffer.from(publicKey.export({format:'jwk'}).x,'base64url')
  const {status,data}=await send(socketPath,'/pair-verify',Buffer.concat([Buffer.from([6,1,1,3,32]),key]))
  check(status===200,'expected HTTP 200, received '+status)
  const fields=new Map()
  for(let i=0;i<data.length;) {
    const tag=data[i++],length=data[i++]
    check(i+length<=data.length,'truncated M2 field')
    fields.set(tag,data.subarray(i,i+length))
    i+=length
  }
  check(fields.get(6)?.equals(Buffer.from([2])) && fields.get(3)?.length===32 && fields.get(5)?.length>16,
    'invalid Pair Verify M2')
  if(cam) {
    try { verifyIdentity(cam,privateKey,key,fields.get(3),fields.get(5)) }
    catch(e) {
      if(e instanceof PairingError) throw e
      throw new Failure('Pair Verify M2 authentication failed')
    }
  }
}
function tcp(ip,dial=net.createConnection) {
  return new Promise((resolve,reject)=>{
    const socket=dial({host:ip,port:51926,family:4})
    const timer=setTimeout(()=>socket.destroy(new Failure('connect timeout')),3000)
    socket.once('error',reject)
    socket.once('close',()=>{
      clearTimeout(timer)
      reject(new Failure('closed before TCP connect'))
    })
    socket.once('connect',()=>{
      clearTimeout(timer)
      socket.destroy()
      resolve()
    })
  })
}

async function readiness({ip,socketPath,paired,cam,connect=tcp,send=request,
                          report=console.log,alive=()=>true,wait=delay}) {
  async function attempt(label,task) {
    await stage(label,async()=>{
      for(let i=0;;i++) {
        check(alive(),'go2rtc stopped')
        try {
          await task()
          check(alive(),'go2rtc stopped')
          return
        } catch(e) {
          if(!alive() || i>=2 || !['ECONNREFUSED','ECONNRESET','EPIPE'].includes(e.code)) throw e
          report(label+' — '+describe(e)+' (retry '+(i+1)+'/2)')
          await wait(200*(i+1))
        }
      }
    })
  }
  await attempt('HomeKit TCP 51926',()=>connect(ip))
  report('HomeKit TCP connection accepted.')
  const paths=['/api/config','/api/homekit/accessories','/api/streams','/accessories','/resource','/']
  if(paired) paths.push('/pair-setup')
  for(const path of paths) {
    await attempt('Private API GET '+path,async()=>{
      const {status}=await send(socketPath,path)
      check(status===404,'expected HTTP 404, received '+status)
    })
  }
  report('Private API confirmed blocked management and plaintext routes.')
  await attempt('Private API POST /pair-verify',()=>probe(socketPath,send,cam))
  report(cam?'Pair Verify M2 identity and signature matched. Local probe ends before M3.':'Private API received Pair Verify M2.')
}

function launchOptions(paired,socketPath,reconnect=false) {
  return {api:{unix_listen:socketPath,allow_paths:paired?['/pair-verify']:['/pair-setup','/pair-verify']},
    log:{api:'trace',homekit:reconnect?'trace':'debug',...(reconnect?{exec:'debug'}:{})}}
}

// Both transports use the same Go HTTP mux. Wait for handler registration
// as well as bind success. A 404 before registration proves nothing.
function startupEvents(ip,socketPath,paired,report,controllers=[]) {
  const pending=new Set(['RTSP','HAP TCP','private API','setup policy','verify route'])
  function mark(name) {
    if(pending.delete(name)) report('go2rtc confirmed '+name+'.')
  }
  function line(raw) {
    const event=pairingEvent(raw,controllers)
    if(event) report(new Date().toISOString()+' '+event)
    const error=listenerError(raw)
    if(error) throw error
    if(/\b(?:FTL|ERR|WRN)\b|^panic:/.test(raw)) {
      const module=['api','rtsp','homekit','srtp','exec','ffmpeg'].find(k=>raw.includes('['+k+']'))
      const level=raw.startsWith('panic:')?'panic':raw.match(/\b(FTL|ERR|WRN)\b/)[1]
      const msg='go2rtc '+level+' ('+(module||'process')+', details withheld)'
      if(level==='panic'||level==='FTL'||(level==='ERR' && pending.size)) throw new Failure(msg)
      report(msg)
      return
    }
    if(raw.includes('[rtsp] listen') && raw.includes('127.0.0.1:18554')) mark('RTSP')
    if(raw.includes('[api] listen') && raw.includes(ip+':51926')) mark('HAP TCP')
    if(raw.includes('[api] listen') && raw.includes(socketPath)) mark('private API')
    if(raw.includes('[api] register path')) {
      if(raw.endsWith('path=/pair-verify')) mark('verify route')
      else if(!paired && raw.endsWith('path=/pair-setup')) mark('setup policy')
      else throw new Failure('unexpected HTTP route registration')
    }
    if(paired && raw.includes('[api] ignore path not in allow_paths') &&
       raw.endsWith('path=/pair-setup')) mark('setup policy')
  }
  return {pending,line}
}
module.exports={lanChallenge,check,describe,stage,listenerError,request,probe,tcp,readiness,Failure,launchOptions,startupEvents}
