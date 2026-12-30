/*
 * LAN HTTP Book Upload (Unlimited Size via Streaming EPUB Media/Font Compactor
 * + Dual LittleFS /files & /books_ext), Rich Markdown, Chat Export, Clock Sync & Wi-Fi OTA Portal
 */
#include "note4_http_server.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "driver/gpio.h"
#include "esp_app_format.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "sdkconfig.h"

#include "note4_companion.h"
#include "note4_epub.h"
#include "note4_nfc_nt3h.h"
#include "note4_pins.h"
#include "note4_rtc_pcf8563.h"

extern "C" {
#include "muse_battery.h"
#include "muse_input.h"
#include "muse_link.h"
#include "muse_wifi.h"
typedef enum { OTA_OWNER_NONE = 0, OTA_OWNER_WIFI = 1, OTA_OWNER_BLE = 2 } ota_owner_t;
bool ota_claim(ota_owner_t who);
void ota_release(ota_owner_t who);
}

static const char *TAG = "note4_http";

#ifndef CONFIG_NOTE4_UPLOAD_SERVER_PORT
#define CONFIG_NOTE4_UPLOAD_SERVER_PORT 80
#endif

#ifndef CONFIG_NOTE4_UPLOAD_SERVER_PIN
#define CONFIG_NOTE4_UPLOAD_SERVER_PIN ""
#endif

namespace {

httpd_handle_t s_server = nullptr;
char s_lan_ip[24] = {0};
bool s_events_registered = false;
esp_timer_handle_t s_ota_reboot_timer = nullptr;

void TouchPortalActivity()
{
    note4_companion_note_user_activity();
    muse_input_keep_lit("http portal");
}

struct ScopedWifiTransferHold {
    ScopedWifiTransferHold()
    {
        TouchPortalActivity();
        muse_wifi_keep_awake(true);
    }
    ~ScopedWifiTransferHold()
    {
        muse_wifi_keep_awake(false);
        TouchPortalActivity();
    }
};

void OnOtaRebootTimer(void *arg)
{
    (void)arg;
    gpio_hold_dis(NOTE4_PIN_VBAT_LATCH);
    gpio_set_level(NOTE4_PIN_VBAT_LATCH, 1);
    gpio_hold_en(NOTE4_PIN_VBAT_LATCH);
    esp_restart();
}

std::string JsonEscape(const char *s)
{
    std::string out;
    if (!s) return out;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20U) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string UrlDecode(const char *raw)
{
    std::string out;
    if (!raw) return out;
    for (size_t i = 0; raw[i] != '\0'; ++i) {
        if (raw[i] == '%' &&
            std::isxdigit(static_cast<unsigned char>(raw[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(raw[i + 2]))) {
            char hex[3] = { raw[i + 1], raw[i + 2], 0 };
            out.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
            i += 2;
        } else if (raw[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

constexpr const char kPortalHtml[] = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Muse NOTE4 Desk Companion</title>
<style>
  :root{--bg:#f4f3ee;--ink:#141413;--muted:#5c5b57;--card:#ffffff;--line:#141413;--soft:#faf9f5;}
  *{box-sizing:border-box}
  body{margin:0;padding:22px 14px;background:var(--bg);color:var(--ink);
       font:14.5px/1.5 -apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;}
  .wrap{max-width:860px;margin:0 auto;}
  header{display:flex;justify-content:space-between;align-items:center;
         border-bottom:2px solid var(--line);padding-bottom:10px;margin-bottom:18px;flex-wrap:wrap;gap:8px}
  h1{font-size:21px;margin:0;letter-spacing:-0.02em}
  .pill{font-size:12px;border:1.5px solid var(--line);border-radius:99px;padding:3px 10px;background:var(--card);font-weight:600}
  .grid{display:grid;grid-template-columns:1fr;gap:16px}
  @media(min-width:700px){.grid{grid-template-columns:1.22fr 1fr}}
  .card{background:var(--card);border:2px solid var(--line);border-radius:10px;padding:15px;box-shadow:3px 3px 0 var(--line);margin-bottom:16px}
  h2{font-size:13.5px;text-transform:uppercase;letter-spacing:0.05em;margin:0 0 10px 0}
  .drop{border:2px dashed var(--line);border-radius:8px;padding:15px;text-align:center;cursor:pointer;background:var(--soft);display:block}
  .drop:hover{background:#eceae2}
  input[type=file]{display:none}
  input[type=text],input[type=password],select,textarea{
    width:100%;border:1.5px solid var(--line);border-radius:6px;padding:7px 9px;font:inherit;background:#fff;margin-bottom:8px}
  button,.btn{border:1.5px solid var(--line);border-radius:6px;background:var(--ink);color:#fff;padding:6px 12px;
         font:600 12.5px inherit;cursor:pointer;text-decoration:none;display:inline-block}
  button.sec,.btn.sec{background:#fff;color:var(--ink)}
  .bar{height:10px;border:1.5px solid var(--line);border-radius:5px;margin-top:8px;display:none;overflow:hidden}
  .bar>div{height:100%;background:var(--ink);width:0%}
  ul.books{list-style:none;padding:0;margin:8px 0 0 0}
  ul.books li{display:flex;justify-content:space-between;align-items:center;gap:6px;
              padding:7px 0;border-top:1px solid #e2e0d8;font-size:13px}
  .screen{width:100%;border:1.5px solid var(--line);border-radius:6px;image-rendering:pixelated;background:#fff}
  .muted{color:var(--muted);font-size:12px}
  .row{display:flex;gap:8px;align-items:center;flex-wrap:wrap}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <h1>Muse NOTE4 &middot; E-Paper Companion</h1>
    <span class="pill" id="statPill">Connecting...</span>
  </header>

  <div id="pinWrap" class="card" style="display:none">
    <input type="password" id="pinIn" placeholder="LAN Upload PIN" style="margin:0">
  </div>

  <div class="grid">
    <div>
      <div class="card">
        <h2>Upload EPUB / TXT / Markdown Books</h2>
        <label class="drop" id="dropZone">
          <input type="file" id="fileIn" accept=".epub,.txt,.md">
          <strong>Click or drop an .epub, .txt, or .md file (no size limit)</strong><br>
          <span class="muted">Auto-strips embedded fonts/media &amp; streams into 6 MB dual-LittleFS library</span>
        </label>
        <div class="row" style="margin-top:8px">
          <label class="muted"><input type="checkbox" id="keepLib" checked> Keep in multi-book library</label>
        </div>
        <div class="bar" id="pBar"><div id="pFill"></div></div>
        <div class="muted" id="upMsg" style="margin-top:6px"></div>
      </div>

      <div class="card">
        <div class="row" style="justify-content:space-between">
          <h2 style="margin:0">On-Device Library</h2>
          <span class="muted" id="fsInfo"></span>
        </div>
        <ul class="books" id="bookList"><li class="muted">Loading...</li></ul>
      </div>

      <div class="card">
        <h2>Desk Sticky Memo &amp; Interactive Checklist</h2>
        <textarea id="memoTxt" rows="4" maxlength="2000" placeholder="- [ ] Review chapter 3&#10;- [x] Flash NOTE4 v5"></textarea>
        <div class="row">
          <button onclick="pushMemo(true)">Push &amp; Open Checklist</button>
          <button class="sec" onclick="pushMemo(false)">Save Quietly</button>
          <span class="muted" id="memoMsg"></span>
        </div>
      </div>

      <div class="card">
        <h2>Push Full-Screen Rich Markdown</h2>
        <input type="text" id="mdTitle" placeholder="Optional Title (e.g. Study Sheet)">
        <textarea id="mdBody" rows="4" maxlength="16000" placeholder="Supports # Headings, **bold**, `code`, - [ ] tasks, and | pipe | tables..."></textarea>
        <div class="row">
          <button onclick="pushMd()">Render Full-Screen on E-Paper</button>
          <span class="muted" id="mdMsg"></span>
        </div>
      </div>
    </div>

    <div>
      <div class="card">
        <div class="row" style="justify-content:space-between;margin-bottom:8px">
          <h2 style="margin:0">Live E-Paper Frame</h2>
          <div class="row">
            <a class="btn sec" href="/api/chat.md" download="note4-chat.md">Export Chat .md</a>
            <button class="sec" onclick="reloadBmp()">Refresh</button>
          </div>
        </div>
        <img class="screen" id="epdImg" src="/api/screen.bmp" alt="E-paper preview">
        <p class="muted" style="margin:10px 0 0 0">
          <strong>1&times; OK</strong> Face &harr; Text &middot;
          <strong>2&times; OK</strong> Muse &harr; eBook &middot;
          <strong>Hold OK</strong> Talk (incl. eBook page Q&amp;A!) &middot;
          <strong>UP+OK</strong> Menu &middot;
          <strong>UP+DOWN</strong> Reset.
        </p>
      </div>

      <div class="card">
        <h2>Clock, Timezone &amp; Zero-mW Sleep</h2>
        <div class="row" style="margin-bottom:8px">
          <select id="tzSel" style="flex:1;margin:0">
            <option value="-480">UTC-8 (PST)</option>
            <option value="-300">UTC-5 (EST)</option>
            <option value="0">UTC+0 (GMT)</option>
            <option value="60">UTC+1 (CET / DE)</option>
            <option value="120">UTC+2 (CEST)</option>
            <option value="330">UTC+5:30 (IST)</option>
            <option value="420">UTC+7 (ICT)</option>
            <option value="480" selected>UTC+8 (HKT / CST)</option>
            <option value="540">UTC+9 (JST / KST)</option>
            <option value="600">UTC+10 (AEST)</option>
          </select>
          <select id="stbySel" style="width:135px;margin:0">
            <option value="0">Standby: OFF</option>
            <option value="3">Standby: 3m</option>
            <option value="5" selected>Standby: 5m</option>
            <option value="15">Standby: 15m</option>
          </select>
        </div>
        <div class="row">
          <button onclick="syncClock(true)">Sync Browser Time to RTC</button>
          <button class="sec" onclick="syncClock(false)">Save Settings</button>
          <span class="muted" id="cfgMsg"></span>
        </div>
      </div>

      <div class="card">
        <div class="row" style="justify-content:space-between;margin-bottom:8px">
          <h2 style="margin:0">Battery &amp; Light-Sleep Monitor</h2>
          <div class="row">
            <button class="sec" onclick="loadPower(false)">Refresh</button>
            <button class="sec" onclick="loadPower(true)">Reset Meter</button>
          </div>
        </div>
        <div id="pwrSummary" class="muted" style="line-height:1.55">Loading battery telemetry...</div>
      </div>

      <div class="card">
        <h2>Wi-Fi Firmware OTA Update</h2>
        <label class="drop" id="otaDrop">
          <input type="file" id="otaIn" accept=".bin">
          <strong>Drop signed <code>muse-gadget.bin</code> here</strong><br>
          <span class="muted">Verifies RSA signature &amp; reboots automatically</span>
        </label>
        <div class="bar" id="otaBar"><div id="otaFill"></div></div>
        <div class="muted" id="otaMsg" style="margin-top:6px"></div>
      </div>
    </div>
  </div>
</div>
<script>
const $=id=>document.getElementById(id);
function pinHdr(){const p=$('pinIn').value.trim();return p?{'X-Note4-Pin':p}:{};}
function reloadBmp(){$('epdImg').src='/api/screen.bmp?t='+Date.now();}
async function refreshStatus(){
  try{
    const r=await fetch('/api/status');const s=await r.json();
    $('statPill').textContent=`${s.local_time} · Bat ${s.battery_pct}% · ${s.rotation_deg}° · ${s.mode}`;
    $('fsInfo').textContent=`${(s.fs_used/1048576).toFixed(2)} / ${(s.fs_total/1048576).toFixed(2)} MB`;
    if(s.pin_required)$('pinWrap').style.display='block';
    if(s.memo && !$('memoTxt').dataset.loaded){$('memoTxt').value=s.memo;$('memoTxt').dataset.loaded='1';}
    if(!document.activeElement || (document.activeElement.id!=='tzSel' && document.activeElement.id!=='stbySel')){
      if(s.tz_offset_min!==undefined)$('tzSel').value=String(s.tz_offset_min);
      if(s.standby_minutes!==undefined)$('stbySel').value=String(s.standby_minutes);
    }
  }catch(e){$('statPill').textContent='Offline';}
  try{
    const rb=await fetch('/api/books');const b=await rb.json();
    const ul=$('bookList');ul.innerHTML='';
    if(!b.books||!b.books.length){ul.innerHTML='<li class="muted">No books uploaded yet.</li>';return;}
    for(const it of b.books){
      const li=document.createElement('li');
      const kb=(it.size/1024).toFixed(1)+' KB';
      const act=it.active?' <strong>[Active]</strong>':'';
      li.innerHTML=`<span>${it.name} <span class="muted">(${kb})</span>${act}</span>
        <span class="row"><button class="sec" onclick="selBook('${encodeURIComponent(it.name)}')">Read</button>
        <button class="sec" onclick="delBook('${encodeURIComponent(it.name)}')">Del</button></span>`;
      ul.appendChild(li);
    }
  }catch(e){}
}
async function selBook(n){
  await fetch('/api/books/select?name='+n,{method:'POST',headers:pinHdr()});
  await refreshStatus();setTimeout(reloadBmp,600);
}
async function delBook(n){
  if(!confirm('Delete '+decodeURIComponent(n)+'?'))return;
  await fetch('/api/books?name='+n,{method:'DELETE',headers:pinHdr()});
  await refreshStatus();
}
async function pushMemo(show){
  $('memoMsg').textContent='Saving...';
  const r=await fetch('/api/memo?show='+(show?'1':'0'),{method:'POST',headers:pinHdr(),body:$('memoTxt').value});
  $('memoMsg').textContent=r.ok?'Updated!':'Failed ('+r.status+')';
  await refreshStatus();if(show)setTimeout(reloadBmp,650);
}
async function pushMd(){
  $('mdMsg').textContent='Rendering...';
  const t=encodeURIComponent($('mdTitle').value.trim());
  const r=await fetch('/api/markdown?title='+t,{method:'POST',headers:pinHdr(),body:$('mdBody').value});
  $('mdMsg').textContent=r.ok?'Displayed!':'Failed ('+r.status+')';
  if(r.ok)setTimeout(reloadBmp,650);
}
async function syncClock(withEpoch){
  $('cfgMsg').textContent='Syncing...';
  const ep=withEpoch?Math.floor(Date.now()/1000):0;
  const tz=parseInt($('tzSel').value,10);
  const sb=parseInt($('stbySel').value,10);
  const r=await fetch(`/api/config?epoch=${ep}&tz=${tz}&standby=${sb}`,{method:'POST',headers:pinHdr()});
  $('cfgMsg').textContent=r.ok?'Synced to RTC!':'Failed';
  await refreshStatus();setTimeout(reloadBmp,600);
}
function keepZipAsset(nm,csz){
  if(!nm||nm.endsWith('/'))return false;
  if(nm==='mimetype')return true;
  const lc=nm.toLowerCase();
  const drop=['.ttf','.otf','.ttc','.woff','.woff2','.eot','.jpg','.jpeg','.png','.gif','.webp','.bmp','.tif','.tiff','.ico','.svg','.avif','.heic','.mp3','.m4a','.aac','.ogg','.wav','.flac','.mp4','.m4v','.webm','.mov','.avi','.pdf','.swf'];
  for(const e of drop)if(lc.endsWith(e))return false;
  if(lc.endsWith('.css')||lc.endsWith('.js'))return csz>0&&csz<=8192;
  const keep=['.xml','.opf','.ncx','.xhtml','.html','.htm','.txt','.md'];
  for(const e of keep)if(lc.endsWith(e))return true;
  return csz<=32768;
}
async function compactEpubBlob(file){
  if(!file.name.toLowerCase().endsWith('.epub')||file.size<524288)return {blob:file,stripped:0};
  try{
    const tailLen=Math.min(file.size,65557);
    const tailBuf=new Uint8Array(await file.slice(file.size-tailLen,file.size).arrayBuffer());
    const dv=new DataView(tailBuf.buffer);
    let eocd=-1;
    for(let k=tailLen-22;k>=0;k--){if(dv.getUint32(k,true)===0x06054b50){eocd=k;break;}}
    if(eocd<0)return {blob:file,stripped:0};
    const totalEnt=dv.getUint16(eocd+10,true);
    const cdSize=dv.getUint32(eocd+12,true);
    const cdOfs=dv.getUint32(eocd+16,true);
    if(cdOfs>=file.size||cdSize===0||cdSize>8388608)return {blob:file,stripped:0};
    const cdBuf=new Uint8Array(await file.slice(cdOfs,cdOfs+cdSize).arrayBuffer());
    const cdv=new DataView(cdBuf.buffer);
    const dec=new TextDecoder();
    const enc=new TextEncoder();
    const parts=[];
    const cdParts=[];
    let outOfs=0,pos=0,kept=0,stripped=0;
    for(let i=0;i<totalEnt&&pos+46<=cdSize;i++){
      if(cdv.getUint32(pos,true)!==0x02014b50)break;
      const verNeed=cdv.getUint16(pos+6,true);
      const flg=cdv.getUint16(pos+8,true)&~0x0008;
      const mth=cdv.getUint16(pos+10,true);
      const mtime=cdv.getUint16(pos+12,true);
      const mdate=cdv.getUint16(pos+14,true);
      const crc=cdv.getUint32(pos+16,true);
      const csz=cdv.getUint32(pos+20,true);
      const usz=cdv.getUint32(pos+24,true);
      const nlen=cdv.getUint16(pos+28,true);
      const elen=cdv.getUint16(pos+30,true);
      const clen=cdv.getUint16(pos+32,true);
      const lofs=cdv.getUint32(pos+42,true);
      if(pos+46+nlen>cdSize)break;
      const nameBytes=cdBuf.subarray(pos+46,pos+46+nlen);
      const nm=dec.decode(nameBytes);
      pos+=46+nlen+elen+clen;
      if(!keepZipAsset(nm,csz)){if(!nm.endsWith('/'))stripped++;continue;}
      const lhBuf=new Uint8Array(await file.slice(lofs,lofs+30).arrayBuffer());
      const ldv=new DataView(lhBuf.buffer);
      if(ldv.getUint32(0,true)!==0x04034b50)return {blob:file,stripped:0};
      const lnlen=ldv.getUint16(26,true),lelen=ldv.getUint16(28,true);
      const dataStart=lofs+30+lnlen+lelen;
      const newLh=new Uint8Array(30+ nameBytes.length);
      const nldv=new DataView(newLh.buffer);
      nldv.setUint32(0,0x04034b50,true);nldv.setUint16(4,verNeed||20,true);
      nldv.setUint16(6,flg,true);nldv.setUint16(8,mth,true);
      nldv.setUint16(10,mtime,true);nldv.setUint16(12,mdate,true);
      nldv.setUint32(14,crc,true);nldv.setUint32(18,csz,true);
      nldv.setUint32(22,usz,true);nldv.setUint16(26,nameBytes.length,true);nldv.setUint16(28,0,true);
      newLh.set(nameBytes,30);
      const thisLocalOfs=outOfs;
      parts.push(newLh);
      parts.push(file.slice(dataStart,dataStart+csz));
      outOfs+=newLh.length+csz;
      const newCd=new Uint8Array(46+nameBytes.length);
      const ncdv=new DataView(newCd.buffer);
      ncdv.setUint32(0,0x02014b50,true);ncdv.setUint16(4,20,true);ncdv.setUint16(6,verNeed||20,true);
      ncdv.setUint16(8,flg,true);ncdv.setUint16(10,mth,true);
      ncdv.setUint16(12,mtime,true);ncdv.setUint16(14,mdate,true);
      ncdv.setUint32(16,crc,true);ncdv.setUint32(20,csz,true);ncdv.setUint32(24,usz,true);
      ncdv.setUint16(28,nameBytes.length,true);ncdv.setUint32(42,thisLocalOfs,true);
      newCd.set(nameBytes,46);
      cdParts.push(newCd);
      kept++;
    }
    if(kept===0||stripped===0)return {blob:file,stripped:0};
    let newCdSz=0;for(const c of cdParts){parts.push(c);newCdSz+=c.length;}
    const eocdOut=new Uint8Array(22);const edv=new DataView(eocdOut.buffer);
    edv.setUint32(0,0x06054b50,true);edv.setUint16(8,kept,true);edv.setUint16(10,kept,true);
    edv.setUint32(12,newCdSz,true);edv.setUint32(16,outOfs,true);
    parts.push(eocdOut);
    return {blob:new Blob(parts,{type:'application/epub+zip'}),stripped};
  }catch(e){return {blob:file,stripped:0};}
}
async function uploadFile(file){
  if(!file)return;
  const lib=$('keepLib').checked;
  const url=lib?('/api/books?name='+encodeURIComponent(file.name)):'/book';
  $('pBar').style.display='block';$('pFill').style.width='0%';
  $('upMsg').textContent='Preparing '+file.name+' ('+(file.size/1048576).toFixed(2)+' MB)...';
  const prep=await compactEpubBlob(file);
  const sendBlob=prep.blob;
  $('upMsg').textContent=prep.stripped>0
    ?`Uploading ${file.name} (compacted ${(file.size/1048576).toFixed(1)} MB → ${(sendBlob.size/1024).toFixed(0)} KB, stripped ${prep.stripped} fonts/images)...`
    :`Uploading ${file.name}...`;
  const xhr=new XMLHttpRequest();
  xhr.open('PUT',url,true);
  const p=$('pinIn').value.trim();if(p)xhr.setRequestHeader('X-Note4-Pin',p);
  xhr.upload.onprogress=e=>{if(e.lengthComputable)$('pFill').style.width=Math.round(e.loaded*100/e.total)+'%';};
  xhr.onload=async()=>{
    if(xhr.status===200){
      let info=`Uploaded ${file.name}`;
      try{
        const j=JSON.parse(xhr.responseText);
        const totStrip=(prep.stripped||0)+(j.stripped_assets||0);
        info+=` (stored ${(j.bytes_stored/1024).toFixed(1)} KB`+(totStrip?`, stripped ${totStrip} media/font assets`:'')+`)`;
      }catch(e){}
      $('upMsg').textContent=info;
    }else{
      $('upMsg').textContent='Error '+xhr.status+': '+xhr.responseText;
    }
    await refreshStatus();setTimeout(reloadBmp,700);
  };
  xhr.onerror=()=>{$('upMsg').textContent='Network error during upload';};
  xhr.send(sendBlob);
}
function uploadOta(file){
  if(!file)return;
  if(!confirm('Flash firmware '+file.name+' ('+(file.size/1048576).toFixed(2)+' MB) and reboot NOTE4?'))return;
  $('otaBar').style.display='block';$('otaFill').style.width='0%';
  $('otaMsg').textContent='Streaming & verifying signature...';
  const xhr=new XMLHttpRequest();
  xhr.open('POST','/api/ota',true);
  const p=$('pinIn').value.trim();if(p)xhr.setRequestHeader('X-Note4-Pin',p);
  xhr.upload.onprogress=e=>{if(e.lengthComputable)$('otaFill').style.width=Math.round(e.loaded*100/e.total)+'%';};
  xhr.onload=()=>{
    $('otaMsg').textContent=xhr.status===200?'Verified! Rebooting NOTE4...':('OTA failed ('+xhr.status+'): '+xhr.responseText);
    if(xhr.status===200)setTimeout(refreshStatus,5500);
  };
  xhr.onerror=()=>{$('otaMsg').textContent='Network error during OTA';};
  xhr.send(file);
}
$('fileIn').onchange=e=>uploadFile(e.target.files[0]);
const dz=$('dropZone');
dz.ondragover=e=>e.preventDefault();
dz.ondrop=e=>{e.preventDefault();if(e.dataTransfer.files.length)uploadFile(e.dataTransfer.files[0]);};
$('otaIn').onchange=e=>uploadOta(e.target.files[0]);
const od=$('otaDrop');
od.ondragover=e=>e.preventDefault();
od.ondrop=e=>{e.preventDefault();if(e.dataTransfer.files.length)uploadOta(e.dataTransfer.files[0]);};
async function loadPower(reset){
  if(reset && !confirm('Reset on-device battery & light-sleep run counters?'))return;
  try{
    const r=await fetch(reset?'/api/power?reset=1':'/api/power',{method:reset?'POST':'GET',headers:pinHdr()});
    const d=await r.json();
    const m=d.live||{};
    const bPct=Array.isArray(m.battery_pct)?`${m.battery_pct[0]}% &rarr; ${m.battery_pct[1]}%`:'--';
    const bMv=Array.isArray(m.battery_mv)?`${m.battery_mv[0]} &rarr; ${m.battery_mv[1]} mV`:'--';
    const hrs=m.secs?((m.secs/3600).toFixed(2)+' h'):'0.00 h';
    const drain=(d.drain_pct_per_h!==null && d.drain_pct_per_h!==undefined)
      ?` &middot; <strong>${d.drain_pct_per_h.toFixed(1)}%/h</strong> (~${d.est_full_hours}h full)`
      :'';
    const locks=Array.isArray(m.locks)&&m.locks.length
      ?m.locks.slice(0,4).map(l=>`${l.name}:${l.held}%`).join(', ')
      :'none';
    const vmUp=d.vm_channel_online?'Online':'Reconnecting/Offline';
    $('pwrSummary').innerHTML=
      `<strong>${m.running?'On Battery':'USB Connected'}</strong> &middot; Run: ${hrs}${drain} &middot; Tool Channel: <strong>${vmUp}</strong><br>`+
      `Gauge: ${bPct} (${bMv})<br>`+
      `Light Sleep: <strong>${m.slept??0}%</strong> (${m.sleept??m.sleeps??0} wakes) &middot; Resting: ${m.resting??0}% &middot; Busy: ${m.busy??0}%<br>`+
      `Top PM Locks: <code>${locks}</code>`;
  }catch(e){$('pwrSummary').textContent='Battery telemetry unavailable';}
}
refreshStatus();
loadPower(false);
</script>
</body>
</html>
)HTML";

bool CheckPinAuth(httpd_req_t *req)
{
    const char *configured = CONFIG_NOTE4_UPLOAD_SERVER_PIN;
    if (!configured || configured[0] == '\0') {
        return true;
    }

    char hdr[64] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-Note4-Pin", hdr, sizeof(hdr)) == ESP_OK &&
        std::strcmp(hdr, configured) == 0) {
        return true;
    }

    char query[160] = {0};
    char qpin[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "pin", qpin, sizeof(qpin)) == ESP_OK &&
        std::strcmp(qpin, configured) == 0) {
        return true;
    }

    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_sendstr(req, "Invalid or missing X-Note4-Pin");
    return false;
}

std::string SanitizeBookFilename(const char *raw)
{
    if (!raw) return "book.epub";
    std::string decoded = UrlDecode(raw);

    /* Strip any directory prefix */
    const size_t slash = decoded.find_last_of("/\\");
    if (slash != std::string::npos) {
        decoded = decoded.substr(slash + 1);
    }

    std::string clean;
    for (size_t i = 0; i < decoded.size(); ++i) {
        const unsigned char uch = static_cast<unsigned char>(decoded[i]);
        if (std::isalnum(uch) || uch == '.' || uch == '-' || uch == '_' || uch >= 0x80U) {
            clean.push_back(static_cast<char>(uch));
        } else if (uch == ' ') {
            clean.push_back('_');
        }
    }
    while (!clean.empty() && clean.front() == '.') {
        clean.erase(clean.begin());
    }
    while (clean.find("..") != std::string::npos) {
        const size_t p = clean.find("..");
        clean.replace(p, 2, ".");
    }
    if (clean.empty()) {
        clean = "book.epub";
    }
    if (clean.size() > 56) {
        /* Preserve file extension and UTF-8 character boundary */
        const size_t dot = clean.find_last_of('.');
        const std::string ext = (dot != std::string::npos && clean.size() - dot <= 8)
                                    ? clean.substr(dot)
                                    : std::string();
        size_t keep = 56 - ext.size();
        while (keep > 0 && (static_cast<unsigned char>(clean[keep]) & 0xC0U) == 0x80U) {
            --keep;
        }
        clean = clean.substr(0, keep) + ext;
    }
    return clean;
}

void GetCombinedBookStorageInfo(size_t *out_total, size_t *out_used,
                                size_t *out_files_free, size_t *out_ext_free)
{
    note4_companion_ensure_storage();
    size_t f_tot = 0, f_used = 0;
    size_t e_tot = 0, e_used = 0;
    (void)esp_littlefs_info("files", &f_tot, &f_used);
    if (note4_companion_has_ext_book_storage()) {
        (void)esp_littlefs_info("apps", &e_tot, &e_used);
    }
    if (out_total) *out_total = f_tot + e_tot;
    if (out_used) *out_used = f_used + e_used;
    if (out_files_free) *out_files_free = (f_tot > f_used) ? (f_tot - f_used) : 0;
    if (out_ext_free) *out_ext_free = (e_tot > e_used) ? (e_tot - e_used) : 0;
}

std::string ResolveExistingBookPath(const std::string &clean_name)
{
    if (clean_name == "book.epub") {
        struct stat sb;
        if (stat("/files/book.epub", &sb) == 0) return "/files/book.epub";
    }
    const std::string p1 = "/files/books/" + clean_name;
    struct stat sb1;
    if (stat(p1.c_str(), &sb1) == 0) return p1;

    if (note4_companion_has_ext_book_storage()) {
        const std::string p2 = "/books_ext/" + clean_name;
        struct stat sb2;
        if (stat(p2.c_str(), &sb2) == 0) return p2;
    }
    return std::string();
}

std::string ChooseDestBookPath(const std::string &clean_name, bool default_slot, size_t *out_vol_free)
{
    size_t f_free = 0, e_free = 0;
    GetCombinedBookStorageInfo(nullptr, nullptr, &f_free, &e_free);

    if (default_slot || clean_name == "book.epub") {
        if (f_free >= 262144 || !note4_companion_has_ext_book_storage() || f_free >= e_free) {
            if (out_vol_free) *out_vol_free = f_free;
            return "/files/book.epub";
        }
        if (out_vol_free) *out_vol_free = e_free;
        return "/books_ext/book.epub";
    }

    const std::string existing = ResolveExistingBookPath(clean_name);
    if (!existing.empty()) {
        struct stat sb;
        const size_t reclaim = (stat(existing.c_str(), &sb) == 0 && sb.st_size > 0)
                                   ? static_cast<size_t>(sb.st_size)
                                   : 0;
        const bool on_ext = (existing.compare(0, 11, "/books_ext/") == 0);
        if (out_vol_free) *out_vol_free = (on_ext ? e_free : f_free) + reclaim;
        return existing;
    }

    if (note4_companion_has_ext_book_storage() && e_free > f_free + 131072) {
        if (out_vol_free) *out_vol_free = e_free;
        return "/books_ext/" + clean_name;
    }
    if (out_vol_free) *out_vol_free = f_free;
    return "/files/books/" + clean_name;
}

struct UploadStats {
    uint64_t bytes_received = 0;
    uint64_t bytes_stored = 0;
    size_t stripped_assets = 0;
};

esp_err_t StreamBookUploadToStorage(httpd_req_t *req,
                                    const std::string &dest_path,
                                    size_t max_output_bytes,
                                    UploadStats *out_stats)
{
    char te_hdr[48] = {0};
    const bool is_chunked =
        (httpd_req_get_hdr_value_str(req, "Transfer-Encoding", te_hdr, sizeof(te_hdr)) == ESP_OK &&
         strcasestr(te_hdr, "chunked") != nullptr);

    if (req->content_len == 0 && !is_chunked) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty upload body");
        return ESP_FAIL;
    }

    ScopedWifiTransferHold wifi_hold;
    note4_companion_ensure_storage();
    mkdir("/files/books", 0755);

    const std::string tmp_path = dest_path + ".part";
    std::FILE *fp = std::fopen(tmp_path.c_str(), "wb");
    if (!fp) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed opening LittleFS file");
        return ESP_FAIL;
    }

    constexpr size_t kChunk = 8192;
    uint8_t *buf = static_cast<uint8_t *>(heap_caps_malloc(kChunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) buf = static_cast<uint8_t *>(heap_caps_malloc(kChunk, MALLOC_CAP_8BIT));
    if (!buf) {
        std::fclose(fp);
        unlink(tmp_path.c_str());
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }

    /* Leave 32 KB LittleFS metadata headroom for state/card/event stores */
    const size_t safe_out_cap = (max_output_bytes > 49152) ? (max_output_bytes - 32768) : max_output_bytes;
    note4::EpubStreamCompactor compactor(fp, safe_out_cap);

    size_t remaining = req->content_len;
    for (;;) {
        if (!is_chunked && remaining == 0) {
            break;
        }
        const int to_recv = is_chunked
                                ? static_cast<int>(kChunk)
                                : static_cast<int>(std::min(remaining, kChunk));
        const int got = httpd_req_recv(req, reinterpret_cast<char *>(buf), to_recv);
        if (got == 0 && is_chunked) {
            break;
        }
        if (got <= 0) {
            heap_caps_free(buf);
            std::fclose(fp);
            unlink(tmp_path.c_str());
            if (got == HTTPD_SOCK_ERR_TIMEOUT) {
                httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "Upload timed out");
            }
            return ESP_FAIL;
        }
        if (!compactor.Feed(buf, static_cast<size_t>(got))) {
            heap_caps_free(buf);
            std::fclose(fp);
            unlink(tmp_path.c_str());
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                compactor.ErrorMessage().c_str());
            return ESP_FAIL;
        }
        TouchPortalActivity();
        if (!is_chunked) {
            remaining -= static_cast<size_t>(got);
        }
    }

    heap_caps_free(buf);
    if (!compactor.Finish()) {
        std::fclose(fp);
        unlink(tmp_path.c_str());
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, compactor.ErrorMessage().c_str());
        return ESP_FAIL;
    }

    std::fflush(fp);
    std::fclose(fp);

    unlink(dest_path.c_str());
    if (std::rename(tmp_path.c_str(), dest_path.c_str()) != 0) {
        unlink(tmp_path.c_str());
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Atomic rename failed");
        return ESP_FAIL;
    }

    if (out_stats) {
        out_stats->bytes_received = compactor.BytesReceived();
        out_stats->bytes_stored = compactor.BytesWritten();
        out_stats->stripped_assets = compactor.StrippedEntries();
    }
    ESP_LOGI(TAG, "Stored book (%llu B received -> %llu B stored, %u media/font assets stripped)",
             static_cast<unsigned long long>(compactor.BytesReceived()),
             static_cast<unsigned long long>(compactor.BytesWritten()),
             static_cast<unsigned>(compactor.StrippedEntries()));
    return ESP_OK;
}

esp_err_t HandleGetRoot(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, kPortalHtml, HTTPD_RESP_USE_STRLEN);
}

esp_err_t HandlePutDefaultBook(httpd_req_t *req)
{
    if (!CheckPinAuth(req)) return ESP_OK;
    size_t vol_free = 0;
    const std::string target = ChooseDestBookPath("book.epub", true, &vol_free);
    UploadStats st{};
    if (StreamBookUploadToStorage(req, target, vol_free, &st) != ESP_OK) {
        return ESP_FAIL;
    }
    note4_companion_select_book(target.c_str(), true);
    char resp[256];
    std::snprintf(resp, sizeof(resp),
                  "{\"ok\":true,\"path\":\"%s\",\"bytes_received\":%llu,\"bytes_stored\":%llu,\"stripped_assets\":%u}",
                  JsonEscape(target.c_str()).c_str(),
                  static_cast<unsigned long long>(st.bytes_received),
                  static_cast<unsigned long long>(st.bytes_stored),
                  static_cast<unsigned>(st.stripped_assets));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

esp_err_t HandleGetStatus(httpd_req_t *req)
{
    note4_companion_status_t st;
    note4_companion_get_status(&st);

    size_t fs_total = 0, fs_used = 0;
    GetCombinedBookStorageInfo(&fs_total, &fs_used, nullptr, nullptr);

    std::string json = "{";
    char num_buf[512];
    std::snprintf(num_buf, sizeof(num_buf),
                  "\"battery_pct\":%d,\"battery_mv\":%d,\"charging\":%s,\"rotation_deg\":%d,"
                  "\"tz_offset_min\":%d,\"standby_minutes\":%d,\"standby_active\":%s,"
                  "\"vm_channel_online\":%s,\"voice_boost\":%s,\"chat_turns\":%d,"
                  "\"chapter\":%d,\"chapter_total\":%d,\"page\":%d,\"page_total\":%d,"
                  "\"fs_total\":%zu,\"fs_used\":%zu,\"pin_required\":%s,",
                  st.battery_pct, st.battery_mv, st.charging ? "true" : "false",
                  st.rotation_deg, st.tz_offset_min, st.standby_minutes,
                  st.standby_active ? "true" : "false",
                  muse_link_req_ready() ? "true" : "false",
                  st.voice_boost_on ? "true" : "false", st.chat_turn_count,
                  st.chapter_index + 1, st.chapter_total,
                  st.page_index + 1, st.page_total,
                  fs_total, fs_used,
                  (CONFIG_NOTE4_UPLOAD_SERVER_PIN[0] != '\0') ? "true" : "false");
    json += num_buf;
    const char *mode_str = st.standby_active
                               ? "Standby Clock"
                               : (st.companion_active ? "eBook Reader" : "Muse Companion");
    json += "\"mode\":\"" + std::string(mode_str) + "\",";
    json += "\"local_time\":\"" + JsonEscape(st.local_time_str) + "\",";
    json += "\"active_book\":\"" + JsonEscape(st.active_book_path) + "\",";
    json += "\"book_title\":\"" + JsonEscape(st.book_title) + "\",";
    json += "\"memo\":\"" + JsonEscape(st.memo_preview) + "\"}";

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json.c_str());
}

esp_err_t HandleGetBooks(httpd_req_t *req)
{
    note4_companion_ensure_storage();
    note4_companion_status_t st;
    note4_companion_get_status(&st);

    std::string json = "{\"books\":[";
    bool first = true;

    auto add_entry = [&](const char *rel_name, const char *full_path) {
        struct stat sb;
        if (stat(full_path, &sb) == 0 && S_ISREG(sb.st_mode)) {
            if (!first) json.push_back(',');
            first = false;
            const bool active = (std::strcmp(st.active_book_path, full_path) == 0);
            char sz_buf[64];
            std::snprintf(sz_buf, sizeof(sz_buf), "%ld", static_cast<long>(sb.st_size));
            json += "{\"name\":\"" + JsonEscape(rel_name) + "\",";
            json += "\"path\":\"" + JsonEscape(full_path) + "\",";
            json += "\"size\":" + std::string(sz_buf) + ",";
            json += "\"active\":" + std::string(active ? "true" : "false") + "}";
        }
    };

    add_entry("book.epub", "/files/book.epub");

    auto scan_dir = [&](const char *dir_path) {
        DIR *dir = opendir(dir_path);
        if (!dir) return;
        struct dirent *de = nullptr;
        while ((de = readdir(dir)) != nullptr) {
            if (de->d_name[0] == '.') continue;
            std::string nm(de->d_name);
            if (nm.size() > 5 && nm.substr(nm.size() - 5) == ".part") continue;
            if (nm.size() > 4 && nm.substr(nm.size() - 4) == ".tmp") continue;
            std::string full = std::string(dir_path) + "/" + nm;
            add_entry(nm.c_str(), full.c_str());
        }
        closedir(dir);
    };

    scan_dir("/files/books");
    if (note4_companion_has_ext_book_storage()) {
        scan_dir("/books_ext");
    }
    json += "]}";

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json.c_str());
}

esp_err_t HandlePutNamedBook(httpd_req_t *req)
{
    if (!CheckPinAuth(req)) return ESP_OK;

    char query[256] = {0};
    char raw_name[128] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        (void)httpd_query_key_value(query, "name", raw_name, sizeof(raw_name));
    }
    const std::string clean_name = SanitizeBookFilename(raw_name[0] ? raw_name : "book.epub");
    size_t vol_free = 0;
    const std::string dest = ChooseDestBookPath(clean_name, false, &vol_free);

    UploadStats st{};
    if (StreamBookUploadToStorage(req, dest, vol_free, &st) != ESP_OK) {
        return ESP_FAIL;
    }
    note4_companion_select_book(dest.c_str(), true);
    char resp[256];
    std::snprintf(resp, sizeof(resp),
                  "{\"ok\":true,\"path\":\"%s\",\"bytes_received\":%llu,\"bytes_stored\":%llu,\"stripped_assets\":%u}",
                  JsonEscape(dest.c_str()).c_str(),
                  static_cast<unsigned long long>(st.bytes_received),
                  static_cast<unsigned long long>(st.bytes_stored),
                  static_cast<unsigned>(st.stripped_assets));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

esp_err_t HandleSelectBook(httpd_req_t *req)
{
    if (!CheckPinAuth(req)) return ESP_OK;

    char query[256] = {0};
    char raw_name[128] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", raw_name, sizeof(raw_name)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ?name=");
    }
    const std::string clean = SanitizeBookFilename(raw_name);
    const std::string full = ResolveExistingBookPath(clean);
    if (full.empty()) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Book not found");
    }
    note4_companion_select_book(full.c_str(), false);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t HandleDeleteBook(httpd_req_t *req)
{
    if (!CheckPinAuth(req)) return ESP_OK;

    char query[256] = {0};
    char raw_name[128] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", raw_name, sizeof(raw_name)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ?name=");
    }
    const std::string clean = SanitizeBookFilename(raw_name);
    const std::string full = ResolveExistingBookPath(clean);
    if (!full.empty()) {
        unlink(full.c_str());
        note4_companion_notify_book_deleted(full.c_str());
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t HandlePostMemo(httpd_req_t *req)
{
    if (!CheckPinAuth(req)) return ESP_OK;
    if (req->content_len > 3072) {
        return httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "Memo > 3 KB");
    }

    std::string body(req->content_len, '\0');
    size_t got_total = 0;
    while (got_total < req->content_len) {
        int r = httpd_req_recv(req, &body[got_total], req->content_len - got_total);
        if (r <= 0) return ESP_FAIL;
        got_total += static_cast<size_t>(r);
    }

    bool show_now = false;
    char query[64] = {0};
    char show_val[8] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "show", show_val, sizeof(show_val)) == ESP_OK) {
        show_now = (show_val[0] == '1');
    }

    note4_companion_set_memo(body.c_str(), show_now);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t HandlePostMarkdown(httpd_req_t *req)
{
    if (!CheckPinAuth(req)) return ESP_OK;
    if (req->content_len == 0 || req->content_len > 24576) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Markdown must be 1..24576 bytes");
    }

    std::string body(req->content_len, '\0');
    size_t got_total = 0;
    while (got_total < req->content_len) {
        int r = httpd_req_recv(req, &body[got_total], req->content_len - got_total);
        if (r <= 0) return ESP_FAIL;
        got_total += static_cast<size_t>(r);
    }

    char query[256] = {0};
    char raw_title[128] = {0};
    char save_val[8] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        (void)httpd_query_key_value(query, "title", raw_title, sizeof(raw_title));
        (void)httpd_query_key_value(query, "save_memo", save_val, sizeof(save_val));
    }
    const std::string title = UrlDecode(raw_title);
    note4_agent_show_markdown(title.c_str(), body.c_str(), save_val[0] == '1');
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t HandleGetChatMarkdown(httpd_req_t *req)
{
    constexpr size_t kExportCap = 65536;
    char *buf = static_cast<char *>(heap_caps_malloc(kExportCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) {
        buf = static_cast<char *>(heap_caps_malloc(16384, MALLOC_CAP_8BIT));
        if (!buf) return httpd_resp_send_500(req);
        const size_t n = note4_companion_export_chat_markdown(buf, 16384);
        httpd_resp_set_type(req, "text/markdown; charset=utf-8");
        httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"note4-chat.md\"");
        esp_err_t err = httpd_resp_send(req, buf, static_cast<ssize_t>(n));
        heap_caps_free(buf);
        return err;
    }
    const size_t n = note4_companion_export_chat_markdown(buf, kExportCap);
    httpd_resp_set_type(req, "text/markdown; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"note4-chat.md\"");
    esp_err_t err = httpd_resp_send(req, buf, static_cast<ssize_t>(n));
    heap_caps_free(buf);
    return err;
}

esp_err_t HandlePostConfig(httpd_req_t *req)
{
    if (!CheckPinAuth(req)) return ESP_OK;

    int64_t epoch = 0;
    int tz_min = 9999;
    int standby_min = -1;

    char query[192] = {0};
    char v_ep[32] = {0}, v_tz[16] = {0}, v_sb[16] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "epoch", v_ep, sizeof(v_ep)) == ESP_OK) {
            epoch = std::strtoll(v_ep, nullptr, 10);
        }
        if (httpd_query_key_value(query, "tz", v_tz, sizeof(v_tz)) == ESP_OK) {
            tz_min = static_cast<int>(std::strtol(v_tz, nullptr, 10));
        }
        if (httpd_query_key_value(query, "standby", v_sb, sizeof(v_sb)) == ESP_OK) {
            standby_min = static_cast<int>(std::strtol(v_sb, nullptr, 10));
        }
    }

    note4_companion_set_clock_config(epoch, tz_min, standby_min);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t HandlePostOta(httpd_req_t *req)
{
    if (!CheckPinAuth(req)) return ESP_OK;
    if (req->content_len < 65536) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid firmware binary size");
    }

    const esp_partition_t *part = esp_ota_get_next_update_partition(nullptr);
    if (!part || req->content_len > part->size) {
        return httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "Firmware exceeds 4 MB OTA slot");
    }

    if (!ota_claim(OTA_OWNER_WIFI)) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Another OTA update is already running");
    }
    ScopedWifiTransferHold wifi_hold;

    constexpr size_t kChunk = 4096;
    uint8_t *buf = static_cast<uint8_t *>(heap_caps_malloc(kChunk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!buf) {
        ota_release(OTA_OWNER_WIFI);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of internal RAM");
    }

    esp_ota_handle_t ota_h = 0;
    bool begun = false;
    size_t remaining = req->content_len;
    bool first_chunk = true;

    while (remaining > 0) {
        const int to_recv = static_cast<int>(std::min(remaining, kChunk));
        const int got = httpd_req_recv(req, reinterpret_cast<char *>(buf), to_recv);
        if (got <= 0) {
            if (begun) (void)esp_ota_abort(ota_h);
            heap_caps_free(buf);
            ota_release(OTA_OWNER_WIFI);
            return httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "OTA stream interrupted");
        }

        if (first_chunk) {
            first_chunk = false;
            if (buf[0] != ESP_IMAGE_HEADER_MAGIC) {
                heap_caps_free(buf);
                ota_release(OTA_OWNER_WIFI);
                return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                           "Not an ESP-IDF app image (upload build-muse-zectrix-note4/muse-gadget.bin)");
            }
            if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &ota_h) != ESP_OK) {
                heap_caps_free(buf);
                ota_release(OTA_OWNER_WIFI);
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "esp_ota_begin failed");
            }
            begun = true;
        }

        if (esp_ota_write(ota_h, buf, static_cast<size_t>(got)) != ESP_OK) {
            (void)esp_ota_abort(ota_h);
            heap_caps_free(buf);
            ota_release(OTA_OWNER_WIFI);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Flash write error");
        }
        TouchPortalActivity();
        remaining -= static_cast<size_t>(got);
    }

    heap_caps_free(buf);

    esp_err_t end_err = esp_ota_end(ota_h);
    if (end_err != ESP_OK) {
        ota_release(OTA_OWNER_WIFI);
        ESP_LOGE(TAG, "esp_ota_end verification failed: %s", esp_err_to_name(end_err));
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "Firmware SHA-256 / signature verification failed");
    }

    esp_err_t boot_err = esp_ota_set_boot_partition(part);
    if (boot_err != ESP_OK) {
        ota_release(OTA_OWNER_WIFI);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "esp_ota_set_boot_partition failed");
    }

    ESP_LOGI(TAG, "Wi-Fi OTA verified & installed to partition '%s' (%u bytes); rebooting in 800 ms",
             part->label, static_cast<unsigned>(req->content_len));

    httpd_resp_set_type(req, "application/json");
    (void)httpd_resp_sendstr(req, "{\"ok\":true,\"rebooting\":true}");

    if (!s_ota_reboot_timer) {
        esp_timer_create_args_t targs;
        std::memset(&targs, 0, sizeof(targs));
        targs.callback = &OnOtaRebootTimer;
        targs.dispatch_method = ESP_TIMER_TASK;
        targs.name = "note4_ota_rst";
        (void)esp_timer_create(&targs, &s_ota_reboot_timer);
    }
    if (s_ota_reboot_timer) {
        (void)esp_timer_start_once(s_ota_reboot_timer, 800ULL * 1000ULL);
    }
    return ESP_OK;
}

esp_err_t HandlePower(httpd_req_t *req)
{
    char query[64] = {0};
    char rst[8] = {0};
    const bool do_reset =
        (req->method == HTTP_POST) &&
        (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
         httpd_query_key_value(query, "reset", rst, sizeof(rst)) == ESP_OK &&
         rst[0] == '1');
    if (do_reset) {
        if (!CheckPinAuth(req)) return ESP_OK;
        muse_battery_reset();
    }

    muse_battery_t b{};
    muse_battery_read(&b);
    int rate10 = 0, full_h = 0;
    const bool has_drain = muse_battery_drain(&b, &rate10, &full_h);

    constexpr size_t kCap = 2048;
    char *live = static_cast<char *>(heap_caps_malloc(kCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!live) live = static_cast<char *>(heap_caps_malloc(kCap, MALLOC_CAP_8BIT));
    if (!live) {
        return httpd_resp_send_500(req);
    }
    muse_battery_json(live, kCap);
    const char *saved = muse_battery_saved_json();

    std::string out = "{\"vm_channel_online\":";
    out += muse_link_req_ready() ? "true," : "false,";
    if (has_drain) {
        char dbuf[96];
        std::snprintf(dbuf, sizeof(dbuf), "\"drain_pct_per_h\":%d.%d,\"est_full_hours\":%d,",
                      rate10 / 10, rate10 % 10, full_h);
        out += dbuf;
    } else {
        out += "\"drain_pct_per_h\":null,\"est_full_hours\":null,";
    }
    out += "\"live\":";
    out += (live[0] != '\0') ? live : "{}";
    out += ",\"saved\":";
    out += (saved && saved[0] != '\0') ? saved : "null";
    out += "}";
    heap_caps_free(live);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, out.c_str());
}

esp_err_t HandleGetScreenBmp(httpd_req_t *req)
{
    constexpr size_t kBmpCap = 17000;
    uint8_t *bmp = static_cast<uint8_t *>(heap_caps_malloc(kBmpCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!bmp) bmp = static_cast<uint8_t *>(heap_caps_malloc(kBmpCap, MALLOC_CAP_8BIT));
    if (!bmp) {
        return httpd_resp_send_500(req);
    }
    const size_t bmp_len = note4_companion_capture_bmp(bmp, kBmpCap);
    if (bmp_len == 0) {
        heap_caps_free(bmp);
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "image/bmp");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, reinterpret_cast<const char *>(bmp),
                                    static_cast<ssize_t>(bmp_len));
    heap_caps_free(bmp);
    return err;
}

void OnIpEvent(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = static_cast<const ip_event_got_ip_t *>(data);
        std::snprintf(s_lan_ip, sizeof(s_lan_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        ESP_LOGI(TAG, "Wi-Fi station IP acquired: %s", s_lan_ip);

#if CONFIG_NOTE4_UPLOAD_SERVER_ENABLED
        (void)note4_http_server_start();
#endif

#if CONFIG_NOTE4_FEATURE_NFC_PORTAL
        char portal_url[56];
        if (CONFIG_NOTE4_UPLOAD_SERVER_PORT == 80) {
            std::snprintf(portal_url, sizeof(portal_url), "http://%s/", s_lan_ip);
        } else {
            std::snprintf(portal_url, sizeof(portal_url), "http://%s:%d/",
                          s_lan_ip, CONFIG_NOTE4_UPLOAD_SERVER_PORT);
        }
        (void)note4_nfc_write_http_url(portal_url);
#endif
        (void)note4_rtc_sync_from_system_time();
        note4_companion_notify_network_change();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_lan_ip[0] = '\0';
        note4_http_server_stop();
        note4_companion_notify_network_change();
    }
}

}  // namespace

extern "C" esp_err_t note4_http_server_register_events(void)
{
    if (s_events_registered) {
        return ESP_OK;
    }
    esp_err_t err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               &OnIpEvent, nullptr);
    if (err == ESP_OK) {
        err = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                         &OnIpEvent, nullptr);
    }
    if (err == ESP_OK) {
        s_events_registered = true;
    }
    return err;
}

extern "C" esp_err_t note4_http_server_start(void)
{
#if !CONFIG_NOTE4_UPLOAD_SERVER_ENABLED
    return ESP_OK;
#else
    if (s_server != nullptr) {
        return ESP_OK;
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = CONFIG_NOTE4_UPLOAD_SERVER_PORT;
    cfg.max_uri_handlers = 20;
    cfg.stack_size = 8192;
    cfg.recv_wait_timeout = 45;
    cfg.send_wait_timeout = 15;
    cfg.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed starting HTTP portal on port %d: %s",
                 cfg.server_port, esp_err_to_name(err));
        return err;
    }

    const auto register_route = [](const char *uri, httpd_method_t method,
                                   esp_err_t (*handler)(httpd_req_t *)) {
        httpd_uri_t r;
        std::memset(&r, 0, sizeof(r));
        r.uri = uri;
        r.method = method;
        r.handler = handler;
        r.user_ctx = nullptr;
        (void)httpd_register_uri_handler(s_server, &r);
    };
    register_route("/",                 HTTP_GET,    HandleGetRoot);
    register_route("/book",             HTTP_PUT,    HandlePutDefaultBook);
    register_route("/book",             HTTP_POST,   HandlePutDefaultBook);
    register_route("/api/status",       HTTP_GET,    HandleGetStatus);
    register_route("/api/books",        HTTP_GET,    HandleGetBooks);
    register_route("/api/books",        HTTP_PUT,    HandlePutNamedBook);
    register_route("/api/books",        HTTP_POST,   HandlePutNamedBook);
    register_route("/api/books",        HTTP_DELETE, HandleDeleteBook);
    register_route("/api/books/select", HTTP_POST,   HandleSelectBook);
    register_route("/api/memo",         HTTP_POST,   HandlePostMemo);
    register_route("/api/markdown",     HTTP_POST,   HandlePostMarkdown);
    register_route("/api/chat.md",      HTTP_GET,    HandleGetChatMarkdown);
    register_route("/api/config",       HTTP_POST,   HandlePostConfig);
    register_route("/api/ota",          HTTP_POST,   HandlePostOta);
    register_route("/api/ota",          HTTP_PUT,    HandlePostOta);
    register_route("/api/power",        HTTP_GET,    HandlePower);
    register_route("/api/power",        HTTP_POST,   HandlePower);
    register_route("/api/screen.bmp",   HTTP_GET,    HandleGetScreenBmp);

    ESP_LOGI(TAG, "NOTE4 Desk Companion & OTA Portal listening on http://%s:%d/",
             s_lan_ip[0] ? s_lan_ip : "0.0.0.0", cfg.server_port);
    return ESP_OK;
#endif
}

extern "C" void note4_http_server_stop(void)
{
    if (s_server != nullptr) {
        httpd_stop(s_server);
        s_server = nullptr;
    }
}

extern "C" bool note4_http_server_is_running(void)
{
    return s_server != nullptr;
}

extern "C" bool note4_http_get_lan_ip(char *out_ip, int max_len)
{
    if (!out_ip || max_len <= 0) return false;
    if (s_lan_ip[0] == '\0') {
        esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        esp_netif_ip_info_t info;
        if (sta && esp_netif_get_ip_info(sta, &info) == ESP_OK && info.ip.addr != 0) {
            std::snprintf(s_lan_ip, sizeof(s_lan_ip), IPSTR, IP2STR(&info.ip));
        }
    }
    if (s_lan_ip[0] == '\0') {
        out_ip[0] = '\0';
        return false;
    }
    const size_t copy_n = std::min(std::strlen(s_lan_ip), static_cast<size_t>(max_len - 1));
    std::memcpy(out_ip, s_lan_ip, copy_n);
    out_ip[copy_n] = '\0';
    return true;
}
