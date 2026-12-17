'use strict'
const crypto=require('node:crypto')
function requireValid(ok,reason) {
  if(!ok) throw new PairingError(reason)
}
// Only constant messages from this module may be displayed.
class PairingError extends Error {}
function records(entries) {
  if(entries==null) return 0
  requireValid(Array.isArray(entries),'controller list is malformed')
  const ids=new Set()
  let admin=false
  for(const value of entries) {
    requireValid(typeof value==='string','controller record is malformed')
    const fields=new URLSearchParams(value)
    const id=fields.get('client_id')
    requireValid(id && !ids.has(id) && [...fields].length===3 &&
      value.startsWith('client_id=') && /^[0-9a-f]{64}$/i.test(fields.get('client_public')||'') &&
      ['0','1'].includes(fields.get('permissions')),'incomplete or duplicate controller record')
    ids.add(id)
    admin ||= fields.get('permissions')==='1'
  }
  requireValid(!entries.length || admin,'controller list lacks an administrator')
  return entries.length
}
function tlv(data) {
  const fields=new Map()
  for(let i=0;i<data.length;) {
    const tag=data[i++],len=data[i++]
    requireValid(i+len<=data.length,'truncated pairing TLV')
    const prior=fields.get(tag)
    requireValid(!prior || prior.length%255===0,'duplicate pairing field')
    const part=data.subarray(i,i+len)
    fields.set(tag,prior?Buffer.concat([prior,part]):part)
    i+=len
  }
  return fields
}
function verifyIdentity(cam,privateKey,client,server,encrypted) {
  // v1.10.0 pkg/hap/server.go PairVerify M2. All primitives use Node/OpenSSL.
  const publicKey=crypto.createPublicKey({format:'jwk',key:{kty:'OKP',crv:'X25519',x:server.toString('base64url')}})
  const shared=crypto.diffieHellman({privateKey,publicKey})
  const key=crypto.hkdfSync('sha512',shared,'Pair-Verify-Encrypt-Salt','Pair-Verify-Encrypt-Info',32)
  const nonce=Buffer.concat([Buffer.alloc(4),Buffer.from('PV-Msg02')])
  const cipher=crypto.createDecipheriv('chacha20-poly1305',key,nonce,{authTagLength:16})
  cipher.setAuthTag(encrypted.subarray(-16))
  const data=tlv(Buffer.concat([cipher.update(encrypted.subarray(0,-16)),cipher.final()]))
  requireValid(data.get(1)?.equals(Buffer.from(cam.device_id)),'active device identity mismatch')
  // calcDevicePrivate hashes the stored 64-character seed string.
  const seed=crypto.createHash('sha512').update(cam.device_private).digest().subarray(0,32)
  const signer=crypto.createPrivateKey({format:'der',type:'pkcs8',
    key:Buffer.concat([Buffer.from('302e020100300506032b657004220420','hex'),seed])})
  requireValid(data.get(10)?.length===64 && crypto.verify(null,
    Buffer.concat([server,data.get(1),client]),crypto.createPublicKey(signer),data.get(10)),
    'active accessory signature mismatch')
}
async function setupChallenge(path,send) {
  // Stop before M3. No PIN, proof or controller material is sent.
  const result=await send(path,'/pair-setup',Buffer.from([6,1,1,0,1,0]))
  requireValid(result.status===200,'Pair Setup M1 rejected, HTTP '+Number(result.status))
  const fields=tlv(result.data)
  requireValid(fields.get(6)?.equals(Buffer.from([2])) && !fields.has(7) &&
    fields.get(2)?.length===16 && fields.get(3)?.length>=380 && fields.get(3).length<=384,
    'Pair Setup M2 challenge incomplete or rejected')
}
function pairingEvent(line,controllers=[]) {
  if(line.includes('[api] POST /pair-setup ')) {
    return 'POST /pair-setup reached HTTP router (initial Pair Setup request)'
  }
  if(/http: panic serving/.test(line)) return 'Go HTTP handler panicked and closed the connection'
  if(line.includes('[api] POST /pair-verify ')) {
    const peer=line.match(/\[api\] POST \/pair-verify (\S+)/)?.[1]
    const origin=peer==='@' || peer?.startsWith('/')?'private socket':'LAN peer'
    return 'Pair Verify M1 reached HTTP router ('+origin+')'
  }
  if(line.includes('VerifyClientAuthenticator')) return 'Pair Setup M3 controller proof rejected'
  const unknown=line.match(/PairVerify (?:from: [^,]+, )?with unknown client_id: ([A-Za-z0-9-]+)/)
  if(unknown) return 'Pair Verify M3 rejected unknown controller ('+
    (controllers.includes(unknown[1])?'present in startup YAML':'absent from startup YAML')+')'
  if(line.includes('with unknown client_id')) return 'Pair Verify M3 rejected unknown controller'
  if(/\[homekit\] stream id=[0-9a-f]+ cmd=1\b/i.test(line)) return 'Encrypted HAP received stream start'
  if(line.includes('[homekit] wrong config')) return 'HomeKit stream parameters rejected'
  if(line.includes('[homekit] get image')) return 'Encrypted HAP requested snapshot'
  if(line.includes('[homekit] add conn rtp ')) return 'HomeKit attached an RTP consumer'
  if(line.includes('[homekit] del conn rtp ')) return 'HomeKit detached an RTP consumer'
  if(/\[homekit\] stream id=[0-9a-f]+ cmd=0\b/i.test(line)) return 'Encrypted HAP received stream end'
  if(line.includes('[exec] run rtsp')) {
    if (/\blaunch=/.test(line)) return 'FFmpeg loopback RTSP producer connected'
    return 'FFmpeg loopback RTSP producer launch requested'
  }
  if(/homekit\/server\.go:118\b/.test(line)) return 'Encrypted HAP handler failed'
  if(line.includes('[homekit] add pair id=')) return 'Controller add requested after setup or authorized pairing change'
  if(line.includes('[homekit] del pair id=')) return 'Controller removal requested'
  if(line.includes("[homekit] can't save")) return 'Controller persistence failed'
  if(line.includes('[homekit]') && line.includes('new conn')) {
    const id=line.match(/\bclient_id=([A-Za-z0-9-]+)/)?.[1]
    const origin='peer'
    const match=id?(controllers.includes(id)?', controller matched startup YAML':', controller absent from startup YAML'):''
    return 'Pair Verify M4 sent, opening encrypted session ('+origin+match+')'
  }
  const setup=/homekit\/server\.go:80\b/.test(line)
  const verify=line.includes('homekit/server.go:88')
  if(!setup && !verify) {
    if(line.includes('[homekit] unknown host:')) return 'No accessory resolved for request Host'
    return
  }
  const stage=setup?'Pair Setup':'Pair Verify'
  if(/tlv8: unmarshal zero data/.test(line)) return stage+' rejected an empty TLV body'
  if(/tlv8: wrong size|tlv8: wrong length/.test(line)) return stage+' rejected a TLV length'
  if(/tlv8:/.test(line)) return stage+' rejected TLV decoding'
  if(/unknown SRP|unknown group|invalid group/i.test(line)) return stage+' SRP group initialization failed'
  if(line.includes('ValidateSignature')) return stage+(setup?' M5':' M3')+' signature rejected'
  if(line.includes('message authentication failed')) return stage+(setup?' M5':' M3')+' authentication failed'
  if(/reset by peer/i.test(line)) return stage+' TCP connection reset by peer'
  if(/broken pipe/i.test(line)) return stage+' peer closed during write'
  if(/EOF/.test(line)) return stage+' peer closed before completion'
  return stage+' exchange failed (stage unavailable)'
}
module.exports={PairingError,records,tlv,verifyIdentity,setupChallenge,pairingEvent}
