/*
 * LAN HTTP Book Upload & Desk Companion Web Portal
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

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "sdkconfig.h"

#include "note4_companion.h"
#include "note4_nfc_nt3h.h"
#include "note4_rtc_pcf8563.h"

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

constexpr const char kPortalHtml[] = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Muse NOTE4 Desk Companion</title>
<style>
  :root{--bg:#f6f5f0;--ink:#161616;--muted:#5c5b57;--card:#ffffff;--line:#161616;}
  *{box-sizing:border-box}
  body{margin:0;padding:24px 16px;background:var(--bg);color:var(--ink);
       font:15px/1.5 -apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;}
  .wrap{max-width:760px;margin:0 auto;}
  header{display:flex;justify-content:space-between;align-items:baseline;
         border-bottom:2px solid var(--line);padding-bottom:10px;margin-bottom:20px;flex-wrap:wrap;gap:8px}
  h1{font-size:22px;margin:0;letter-spacing:-0.02em}
  .pill{font-size:12px;border:1.5px solid var(--line);padding:2px 8px;background:var(--card);font-weight:600}
  .grid{display:grid;grid-template-columns:1fr;gap:16px}
  @media(min-width:660px){.grid{grid-template-columns:1.25fr 1fr}}
  .card{background:var(--card);border:2px solid var(--line);padding:16px;box-shadow:4px 4px 0 var(--line)}
  h2{font-size:15px;text-transform:uppercase;letter-spacing:0.05em;margin:0 0 10px 0}
  .drop{border:2px dashed var(--line);padding:18px;text-align:center;cursor:pointer;background:#faf9f5;display:block}
  .drop:hover{background:#efede6}
  input[type=file]{display:none}
  input[type=text],input[type=password],textarea{
    width:100%;border:1.5px solid var(--line);padding:8px 10px;font:inherit;background:#fff;margin-bottom:8px}
  button{border:1.5px solid var(--line);background:var(--ink);color:#fff;padding:7px 13px;
         font:600 13px inherit;cursor:pointer}
  button.sec{background:#fff;color:var(--ink)}
  .bar{height:10px;border:1.5px solid var(--line);margin-top:10px;display:none}
  .bar>div{height:100%;background:var(--ink);width:0%}
  ul.books{list-style:none;padding:0;margin:8px 0 0 0}
  ul.books li{display:flex;justify-content:space-between;align-items:center;gap:6px;
              padding:7px 0;border-top:1px solid #ddd;font-size:13px}
  .screen{width:100%;border:1.5px solid var(--line);image-rendering:pixelated;background:#fff}
  .muted{color:var(--muted);font-size:12.5px}
  .row{display:flex;gap:8px;align-items:center;flex-wrap:wrap}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <h1>Muse NOTE4 &middot; E-Paper Companion</h1>
    <span class="pill" id="statPill">Connecting...</span>
  </header>

  <div class="grid">
    <div>
      <div class="card" style="margin-bottom:16px">
        <h2>Upload EPUB / TXT / Markdown</h2>
        <div id="pinWrap" style="display:none">
          <input type="password" id="pinIn" placeholder="LAN Upload PIN">
        </div>
        <label class="drop" id="dropZone">
          <input type="file" id="fileIn" accept=".epub,.txt,.md">
          <strong>Click or drop an .epub, .txt, or .md file</strong><br>
          <span class="muted">Streams via <code>PUT /book</code> or <code>/api/books</code> to LittleFS</span>
        </label>
        <div class="row" style="margin-top:10px">
          <label class="muted"><input type="checkbox" id="keepLib" checked> Save in multi-book library (<code>/files/books/</code>)</label>
        </div>
        <div class="bar" id="pBar"><div id="pFill"></div></div>
        <div class="muted" id="upMsg" style="margin-top:6px"></div>
      </div>

      <div class="card" style="margin-bottom:16px">
        <div class="row" style="justify-content:space-between">
          <h2 style="margin:0">On-Device Library</h2>
          <span class="muted" id="fsInfo"></span>
        </div>
        <ul class="books" id="bookList"><li class="muted">Loading...</li></ul>
      </div>

      <div class="card">
        <h2>Desk Sticky Memo</h2>
        <textarea id="memoTxt" rows="4" maxlength="900" placeholder="Push a checklist, formula, or desk reminder to e-paper..."></textarea>
        <div class="row">
          <button onclick="pushMemo(true)">Push &amp; Show on Screen</button>
          <button class="sec" onclick="pushMemo(false)">Save Quietly</button>
          <span class="muted" id="memoMsg"></span>
        </div>
      </div>
    </div>

    <div>
      <div class="card">
        <div class="row" style="justify-content:space-between;margin-bottom:8px">
          <h2 style="margin:0">Live E-Paper Frame</h2>
          <button class="sec" onclick="reloadBmp()">Refresh</button>
        </div>
        <img class="screen" id="epdImg" src="/api/screen.bmp" alt="E-paper preview">
        <p class="muted" style="margin:10px 0 0 0">
          Buttons on NOTE4: <strong>OK</strong> switches FACE &harr; TEXT &middot;
          <strong>2&times; OK</strong> switches Muse &harr; eBook &middot;
          <strong>Hold OK</strong> talks via mic &middot;
          <strong>UP / DOWN</strong> adjusts volume or scrolls pages &middot;
          <strong>Hold UP + OK</strong> opens Menu &middot;
          <strong>Hold UP + DOWN</strong> resets device.
        </p>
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
    $('statPill').textContent=`Bat ${s.battery_pct}% (${s.battery_mv}mV) · ${s.rotation_deg}° · ${s.mode}`;
    $('fsInfo').textContent=`${(s.fs_used/1048576).toFixed(2)} / ${(s.fs_total/1048576).toFixed(2)} MB`;
    if(s.pin_required)$('pinWrap').style.display='block';
    if(s.memo && !$('memoTxt').dataset.loaded){$('memoTxt').value=s.memo;$('memoTxt').dataset.loaded='1';}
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
  await refreshStatus();if(show)setTimeout(reloadBmp,700);
}
function uploadFile(file){
  if(!file)return;
  const lib=$('keepLib').checked;
  const url=lib?('/api/books?name='+encodeURIComponent(file.name)):'/book';
  $('pBar').style.display='block';$('pFill').style.width='0%';
  $('upMsg').textContent='Uploading '+file.name+'...';
  const xhr=new XMLHttpRequest();
  xhr.open('PUT',url,true);
  const p=$('pinIn').value.trim();if(p)xhr.setRequestHeader('X-Note4-Pin',p);
  xhr.upload.onprogress=e=>{if(e.lengthComputable)$('pFill').style.width=Math.round(e.loaded*100/e.total)+'%';};
  xhr.onload=async()=>{
    $('upMsg').textContent=xhr.status===200?('Uploaded '+file.name+' ('+(file.size/1024).toFixed(1)+' KB)'):('Error '+xhr.status+': '+xhr.responseText);
    await refreshStatus();setTimeout(reloadBmp,700);
  };
  xhr.onerror=()=>{$('upMsg').textContent='Network error during upload';};
  xhr.send(file);
}
$('fileIn').onchange=e=>uploadFile(e.target.files[0]);
const dz=$('dropZone');
dz.ondragover=e=>{e.preventDefault();};
dz.ondrop=e=>{e.preventDefault();if(e.dataTransfer.files.length)uploadFile(e.dataTransfer.files[0]);};
refreshStatus();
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
    std::string decoded;
    for (size_t i = 0; raw[i] != '\0'; ++i) {
        if (raw[i] == '%' && std::isxdigit(static_cast<unsigned char>(raw[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(raw[i + 2]))) {
            char hex[3] = { raw[i + 1], raw[i + 2], 0 };
            decoded.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
            i += 2;
        } else if (raw[i] == '+') {
            decoded.push_back('_');
        } else {
            decoded.push_back(raw[i]);
        }
    }

    std::string clean;
    for (char ch : decoded) {
        if (std::isalnum(static_cast<unsigned char>(ch)) ||
            ch == '.' || ch == '-' || ch == '_' || ch == ' ') {
            if (ch == ' ') ch = '_';
            clean.push_back(ch);
        }
    }
    while (!clean.empty() && clean.front() == '.') {
        clean.erase(clean.begin());
    }
    if (clean.empty()) {
        clean = "book.epub";
    }
    if (clean.size() > 56) {
        clean = clean.substr(clean.size() - 56);
    }
    return clean;
}

esp_err_t StreamBodyToFile(httpd_req_t *req, const std::string &dest_path, size_t max_bytes)
{
    if (req->content_len == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty upload body");
        return ESP_FAIL;
    }
    if (req->content_len > max_bytes) {
        httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "File exceeds LittleFS limit");
        return ESP_FAIL;
    }

    note4_companion_ensure_storage();
    mkdir("/files/books", 0755);

    const std::string tmp_path = dest_path + ".part";
    std::FILE *fp = std::fopen(tmp_path.c_str(), "wb");
    if (!fp) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed opening LittleFS file");
        return ESP_FAIL;
    }

    constexpr size_t kChunk = 4096;
    uint8_t *buf = static_cast<uint8_t *>(heap_caps_malloc(kChunk, MALLOC_CAP_8BIT));
    if (!buf) {
        std::fclose(fp);
        unlink(tmp_path.c_str());
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }

    size_t remaining = req->content_len;
    while (remaining > 0) {
        const int to_recv = static_cast<int>(std::min(remaining, kChunk));
        const int got = httpd_req_recv(req, reinterpret_cast<char *>(buf), to_recv);
        if (got <= 0) {
            heap_caps_free(buf);
            std::fclose(fp);
            unlink(tmp_path.c_str());
            if (got == HTTPD_SOCK_ERR_TIMEOUT) {
                httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "Upload timed out");
            }
            return ESP_FAIL;
        }
        if (std::fwrite(buf, 1, static_cast<size_t>(got), fp) != static_cast<size_t>(got)) {
            heap_caps_free(buf);
            std::fclose(fp);
            unlink(tmp_path.c_str());
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "LittleFS full or write error");
            return ESP_FAIL;
        }
        remaining -= static_cast<size_t>(got);
    }

    heap_caps_free(buf);
    std::fflush(fp);
    std::fclose(fp);

    unlink(dest_path.c_str());
    if (std::rename(tmp_path.c_str(), dest_path.c_str()) != 0) {
        unlink(tmp_path.c_str());
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Atomic rename failed");
        return ESP_FAIL;
    }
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
    const std::string target = "/files/book.epub";
    if (StreamBodyToFile(req, target, 10 * 1024 * 1024) != ESP_OK) {
        return ESP_FAIL;
    }
    note4_companion_select_book(target.c_str(), true);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"path\":\"/files/book.epub\"}");
}

esp_err_t HandleGetStatus(httpd_req_t *req)
{
    note4_companion_status_t st;
    note4_companion_get_status(&st);

    size_t fs_total = 0, fs_used = 0;
    note4_companion_ensure_storage();
    (void)esp_littlefs_info("files", &fs_total, &fs_used);

    std::string json = "{";
    char num_buf[256];
    std::snprintf(num_buf, sizeof(num_buf),
                  "\"battery_pct\":%d,\"battery_mv\":%d,\"charging\":%s,\"rotation_deg\":%d,"
                  "\"chapter\":%d,\"chapter_total\":%d,\"fs_total\":%zu,\"fs_used\":%zu,"
                  "\"pin_required\":%s,",
                  st.battery_pct, st.battery_mv, st.charging ? "true" : "false",
                  st.rotation_deg, st.chapter_index + 1, st.chapter_total,
                  fs_total, fs_used,
                  (CONFIG_NOTE4_UPLOAD_SERVER_PIN[0] != '\0') ? "true" : "false");
    json += num_buf;
    json += "\"mode\":\"" + std::string(st.companion_active ? "Companion/Reader" : "Muse Voice") + "\",";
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

    DIR *dir = opendir("/files/books");
    if (dir) {
        struct dirent *de = nullptr;
        while ((de = readdir(dir)) != nullptr) {
            if (de->d_name[0] == '.') continue;
            std::string nm(de->d_name);
            if (nm.size() > 5 && nm.substr(nm.size() - 5) == ".part") continue;
            std::string full = std::string("/files/books/") + nm;
            add_entry(nm.c_str(), full.c_str());
        }
        closedir(dir);
    }
    json += "]}";

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json.c_str());
}

esp_err_t HandlePutNamedBook(httpd_req_t *req)
{
    if (!CheckPinAuth(req)) return ESP_OK;

    char query[192] = {0};
    char raw_name[96] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        (void)httpd_query_key_value(query, "name", raw_name, sizeof(raw_name));
    }
    const std::string clean_name = SanitizeBookFilename(raw_name[0] ? raw_name : "book.epub");
    const std::string dest = (clean_name == "book.epub")
                                 ? "/files/book.epub"
                                 : (std::string("/files/books/") + clean_name);

    if (StreamBodyToFile(req, dest, 10 * 1024 * 1024) != ESP_OK) {
        return ESP_FAIL;
    }
    note4_companion_select_book(dest.c_str(), true);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t HandleSelectBook(httpd_req_t *req)
{
    if (!CheckPinAuth(req)) return ESP_OK;

    char query[192] = {0};
    char raw_name[96] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", raw_name, sizeof(raw_name)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ?name=");
    }
    const std::string clean = SanitizeBookFilename(raw_name);
    const std::string full = (clean == "book.epub")
                                 ? "/files/book.epub"
                                 : (std::string("/files/books/") + clean);
    struct stat sb;
    if (stat(full.c_str(), &sb) != 0) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Book not found");
    }
    note4_companion_select_book(full.c_str(), false);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t HandleDeleteBook(httpd_req_t *req)
{
    if (!CheckPinAuth(req)) return ESP_OK;

    char query[192] = {0};
    char raw_name[96] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", raw_name, sizeof(raw_name)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ?name=");
    }
    const std::string clean = SanitizeBookFilename(raw_name);
    const std::string full = (clean == "book.epub")
                                 ? "/files/book.epub"
                                 : (std::string("/files/books/") + clean);
    unlink(full.c_str());
    note4_companion_notify_book_deleted(full.c_str());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t HandlePostMemo(httpd_req_t *req)
{
    if (!CheckPinAuth(req)) return ESP_OK;
    if (req->content_len > 2048) {
        return httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "Memo > 2 KB");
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

esp_err_t HandleGetScreenBmp(httpd_req_t *req)
{
    constexpr size_t kBmpCap = 17000;
    uint8_t *bmp = static_cast<uint8_t *>(heap_caps_malloc(kBmpCap, MALLOC_CAP_8BIT));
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
    cfg.max_uri_handlers = 12;
    cfg.stack_size = 8192;
    cfg.recv_wait_timeout = 25;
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
    register_route("/",                HTTP_GET,    HandleGetRoot);
    register_route("/book",            HTTP_PUT,    HandlePutDefaultBook);
    register_route("/book",            HTTP_POST,   HandlePutDefaultBook);
    register_route("/api/status",      HTTP_GET,    HandleGetStatus);
    register_route("/api/books",       HTTP_GET,    HandleGetBooks);
    register_route("/api/books",       HTTP_PUT,    HandlePutNamedBook);
    register_route("/api/books",       HTTP_POST,   HandlePutNamedBook);
    register_route("/api/books",       HTTP_DELETE, HandleDeleteBook);
    register_route("/api/books/select",HTTP_POST,   HandleSelectBook);
    register_route("/api/memo",        HTTP_POST,   HandlePostMemo);
    register_route("/api/screen.bmp",  HTTP_GET,    HandleGetScreenBmp);

    ESP_LOGI(TAG, "NOTE4 Book Upload & Desk Portal listening on http://%s:%d/",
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
    std::snprintf(out_ip, static_cast<size_t>(max_len), "%s", s_lan_ip);
    return true;
}
