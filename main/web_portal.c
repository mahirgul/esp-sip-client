#include "web_portal.h"
#include "app_config.h"
#include "app_state.h"
#include "wifi_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TAG "web_portal"

static httpd_handle_t s_server = NULL;
static char s_session_token[33] = {0};

static void rotate_session_token(void)
{
    uint8_t rnd[16];
    esp_fill_random(rnd, sizeof(rnd));
    for (int i = 0; i < 16; i++) {
        snprintf(s_session_token + i * 2, 3, "%02x", rnd[i]);
    }
}

static bool const_time_eq(const char *a, const char *b)
{
    if (!a || !b) return false;
    size_t la = strlen(a), lb = strlen(b);
    if (la != lb) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < la; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

static bool is_authenticated(httpd_req_t *req)
{
    if (s_session_token[0] == '\0') return false;
    char cookie[256] = {0};
    if (httpd_req_get_hdr_value_str(req, "Cookie", cookie, sizeof(cookie)) != ESP_OK) {
        return false;
    }
    const char *p = strstr(cookie, "aipbx_sid=");
    if (!p) return false;
    p += 10;
    char tok[33] = {0};
    for (int i = 0; i < 32 && p[i] && p[i] != ';' && p[i] != ' '; i++) {
        tok[i] = p[i];
    }
    return const_time_eq(tok, s_session_token);
}

static esp_err_t require_auth(httpd_req_t *req)
{
    if (is_authenticated(req)) return ESP_OK;
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"error\":\"unauthorized\"}");
    return ESP_FAIL;
}

static const char INDEX_HTML[] =
"<!doctype html><html lang='en'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>ESP-SIP-Client Settings</title>"
"<link rel='icon' type='image/svg+xml' href='/favicon.ico'>"
"<style>"
":root{--bg:#f1f5f9;--card:#ffffff;--bd:#cbd5e1;--tx:#0f172a;--mut:#475569;--ac:#0284c7;--acbg:#e0f2fe;--ok:#16a34a;--err:#dc2626;--in:#f8fafc}"
"*{box-sizing:border-box}body{margin:0;font-family:system-ui,-apple-system,sans-serif;background:var(--bg);color:var(--tx);padding:18px}"
".wrap{max-width:720px;margin:0 auto}.hdr{display:flex;justify-content:space-between;align-items:center;margin-bottom:14px}"
"h1{font-size:22px;margin:0;display:flex;align-items:center;gap:10px;color:#0f172a}"
".badge{font-size:12px;font-weight:600;padding:4px 10px;border-radius:999px;background:var(--acbg);color:var(--ac)}"
".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(145px,1fr));gap:10px;margin-bottom:16px}"
".stat{background:var(--card);border:1px solid var(--bd);border-radius:12px;padding:11px 13px;box-shadow:0 1px 3px rgba(15,23,42,.05)}"
".stat small{display:block;color:var(--mut);font-size:11px;font-weight:600;text-transform:uppercase;letter-spacing:.3px}.stat b{font-size:15px;color:var(--tx)}"
".tabs{display:flex;gap:6px;background:#e2e8f0;padding:5px;border-radius:12px;margin-bottom:14px;overflow-x:auto}"
".tab{flex:1;min-width:90px;border:0;background:transparent;color:var(--mut);font-weight:600;font-size:14px;padding:9px 12px;border-radius:9px;cursor:pointer;transition:.15s}"
".tab.active{background:var(--card);color:var(--ac);box-shadow:0 1px 4px rgba(15,23,42,.1)}"
".card{background:var(--card);border:1px solid var(--bd);border-radius:14px;padding:18px;margin-bottom:14px;box-shadow:0 2px 6px rgba(15,23,42,.05)}"
".card h2{font-size:16px;margin:0 0 12px;color:#0f172a;border-bottom:1px solid #e2e8f0;padding-bottom:8px}"
"label{display:block;font-size:12px;font-weight:600;color:var(--mut);margin:10px 0 4px}"
"input,select{width:100%;padding:9px 11px;border-radius:8px;border:1px solid var(--bd);background:var(--in);color:var(--tx);font-size:14px}"
"input:focus,select:focus{outline:none;border-color:var(--ac);background:#fff;box-shadow:0 0 0 3px rgba(2,132,199,.12)}"
".row{display:grid;grid-template-columns:1fr 1fr;gap:12px}"
".btn{border:0;border-radius:9px;padding:10px 16px;font-weight:600;cursor:pointer;font-size:14px;color:#fff;background:var(--ac);transition:.15s}"
".btn:hover{filter:brightness(1.06)}.btn.sec{background:#e2e8f0;color:#1e293b}.btn.ok{background:var(--ok)}.btn.err{background:var(--err)}"
".btns{display:flex;flex-wrap:wrap;gap:8px;margin-top:12px}"
".scan-list{margin-top:8px;display:flex;flex-direction:column;gap:6px;max-height:190px;overflow:auto}"
".net{display:flex;justify-content:space-between;padding:8px 11px;border-radius:8px;background:var(--in);border:1px solid var(--bd);cursor:pointer;font-size:13px}"
".net:hover{border-color:var(--ac);background:var(--acbg)}.chk{display:flex;align-items:center;gap:8px;margin-top:12px;color:var(--tx);font-size:14px}.chk input{width:auto}"
".danger{margin-top:16px;padding-top:12px;border-top:1px solid #e2e8f0}"
"#msg,#loginMsg{margin-top:10px;font-size:13px;font-weight:600;min-height:18px}"
".login-box{max-width:380px;margin:70px auto}.hide{display:none}"
"@media(max-width:520px){.row{grid-template-columns:1fr}}"
"</style></head><body>"
"<div id='loginView' class='login-box hide'><div class='card'>"
"<h2>ESP-SIP-Client Sign In</h2>"
"<label>Admin Password</label>"
"<input id='loginPass' type='password' placeholder='Enter password' onkeydown='if(event.key===\"Enter\")doLogin()'>"
"<div class='btns'><button class='btn ok' style='width:100%' onclick='doLogin()'>Sign In</button></div>"
"<div id='loginMsg'></div></div></div>"
"<div id='appView' class='wrap hide'>"
"<div class='hdr'><h1>ESP-SIP-Client <span id='modeBadge' class='badge'>...</span></h1>"
"<button class='btn sec' onclick='doLogout()'>Sign Out</button></div>"
"<div class='grid'>"
"<div class='stat'><small>Network / IP</small><b id='stIp'>-</b></div>"
"<div class='stat'><small>Voice Status</small><b id='stSip'>-</b></div>"
"<div class='stat'><small>Extension</small><b id='stExt'>-</b></div>"
"<div class='stat'><small>Battery</small><b id='stBat'>-</b></div>"
"</div>"
"<div class='tabs'>"
"<button class='tab active' data-tab='sip' onclick='openTab(\"sip\")'>SIP / Cloud</button>"
"<button class='tab' data-tab='pb' onclick='openTab(\"pb\")'>Phonebook</button>"
"<button class='tab' data-tab='wifi' onclick='openTab(\"wifi\")'>Wi-Fi</button>"
"<button class='tab' data-tab='dev' onclick='openTab(\"dev\")'>Device</button>"
"</div>"
"<div id='tab-sip' class='card'><h2>Voice Connection</h2>"
"<label>Connection Mode</label>"
"<select id='conn_mode' onchange='toggleMode()'>"
"<option value='0'>Local SIP (LAN Direct UDP)</option>"
"<option value='1'>Cloud WSS (Internet TLS :443)</option>"
"</select>"
"<div id='box-sip'>"
"<div class='row'><div><label>SIP Server (IP / Host)</label><input id='sip_server' placeholder='192.168.1.10'></div>"
"<div><label>SIP Port</label><input id='sip_port' type='number' value='5060'></div></div>"
"<div class='row'><div><label>SIP Password <span id='sipPassHint' style='color:#16a34a'></span></label>"
"<input id='sip_pass' type='password' placeholder='Leave blank to keep current'></div>"
"<div><label>Display Name</label><input id='sip_display_name' placeholder='AiPBX Box'></div></div>"
"<label>Codec</label><select id='sip_codec'><option value='PCMA'>G.711 A-law (PCMA)</option><option value='PCMU'>G.711 u-law (PCMU)</option></select>"
"</div>"
"<div id='box-wss' class='hide'>"
"<label>Cloud Bridge WSS URL</label><input id='wss_url' placeholder='wss://pbx.example.com/api/plugins/wss-voice-bridge/ws'>"
"<label>Device Auth Token <span id='wssTokHint' style='color:#16a34a'></span></label>"
"<input id='wss_token' type='password' placeholder='Leave blank to keep current'>"
"<label class='chk'><input id='wss_insecure' type='checkbox'> Skip TLS certificate check (self-signed)</label>"
"</div>"
"<div class='row'><div><label>Extension (Username)</label><input id='sip_user' placeholder='101'></div>"
"<div><label>Speed Dial Extension</label><input id='sip_speed_dial' placeholder='e.g. 100'></div></div>"
"<label class='chk'><input id='sip_auto_answer' type='checkbox'> Auto-answer incoming calls</label>"
"</div>"
"<div id='tab-pb' class='card hide'><h2>Phonebook (Up to 10 Contacts)</h2>"
"<div id='pbRows'></div>"
"</div>"
"<div id='tab-wifi' class='card hide'><h2>Wi-Fi Settings</h2>"
"<div class='btns' style='margin-top:0'><button class='btn sec' type='button' onclick='scanWifi()'>Scan Networks</button></div>"
"<div id='scanList' class='scan-list'></div>"
"<label>Wi-Fi SSID</label><input id='wifi_ssid' placeholder='e.g. OfficeWiFi'>"
"<label>Wi-Fi Password <span id='wifiPassHint' style='color:#16a34a'></span></label>"
"<input id='wifi_pass' type='password' placeholder='Leave blank to keep current'>"
"<label>Hostname (mDNS .local)</label><input id='hostname' placeholder='aipbx-box'>"
"</div>"
"<div id='tab-dev' class='card hide'><h2>Audio, Display &amp; Security</h2>"
"<div class='row'><div><label>Speaker Volume (<span id='vSpk'>75</span>%)</label>"
"<input id='speaker_volume' type='range' min='0' max='100' value='75' oninput='vSpk.textContent=this.value'></div>"
"<div><label>Microphone Gain (<span id='vMic'>60</span>%)</label>"
"<input id='mic_gain' type='range' min='0' max='100' value='60' oninput='vMic.textContent=this.value'></div></div>"
"<div class='row'><div><label>Screen Brightness (<span id='vBrt'>80</span>%)</label>"
"<input id='screen_brightness' type='range' min='10' max='100' value='80' oninput='vBrt.textContent=this.value'></div>"
"<div><label>Screen Sleep Timeout (sec, 0=Never)</label>"
"<input id='screen_timeout_sec' type='number' min='0' max='3600' value='30'></div></div>"
"<label>Screen Dial Hold Time</label>"
"<select id='dial_hold_sec'><option value='0'>Instant (Tap)</option><option value='1'>1 Second (Hold)</option><option value='2'>2 Seconds (Hold)</option></select>"
"<label>Web Admin Password <span style='color:#16a34a'>(set)</span></label>"
"<input id='web_pass' type='password' placeholder='Leave blank to keep current'>"
"<div class='danger btns'>"
"<button class='btn sec' type='button' onclick='postAct(\"/api/reboot\",\"Rebooting device...\")'>Reboot Device</button>"
"<button class='btn err' type='button' onclick='factoryReset()'>Factory Reset</button>"
"</div></div>"
"<div class='btns'>"
"<button class='btn ok' onclick='saveCfg(true)'>Save &amp; Reboot</button>"
"<button class='btn' onclick='saveCfg(false)'>Save Only</button>"
"</div><div id='msg'></div></div>"
"<script>"
"const $=id=>document.getElementById(id);"
"let pollTimer=null;"
"function openTab(t){['sip','pb','wifi','dev'].forEach(k=>{$('tab-'+k).classList.toggle('hide',k!==t);});"
"document.querySelectorAll('.tab').forEach(b=>b.classList.toggle('active',b.dataset.tab===t));}"
"function toggleMode(){const w=$('conn_mode').value==='1';$('box-sip').classList.toggle('hide',w);$('box-wss').classList.toggle('hide',!w);}"
"function setMsg(t,ok=true){$('msg').style.color=ok?'#16a34a':'#dc2626';$('msg').textContent=t;}"
"function showLogin(){$('appView').classList.add('hide');$('loginView').classList.remove('hide');if(pollTimer){clearInterval(pollTimer);pollTimer=null;}$('loginPass').focus();}"
"function showApp(){$('loginView').classList.add('hide');$('appView').classList.remove('hide');}"
"async function doLogin(){"
"$('loginMsg').textContent='';"
"const r=await fetch('/api/login',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({password:$('loginPass').value})});"
"if(r.ok){$('loginPass').value='';showApp();await loadCfg();await loadStatus();pollTimer=setInterval(loadStatus,3000);}"
"else{$('loginMsg').style.color='#dc2626';$('loginMsg').textContent='Invalid password.';}}"
"async function doLogout(){await fetch('/api/logout',{method:'POST'});showLogin();}"
"async function loadStatus(){"
"const r=await fetch('/api/status');if(r.status===401){showLogin();return false;}"
"const s=await r.json();"
"$('modeBadge').textContent=s.mode==='ap'?'Hotspot Setup':'Wi-Fi ('+s.rssi+' dBm)';"
"$('stIp').textContent=s.ip||'-';$('stSip').textContent=s.sip_state;"
"$('stExt').textContent=s.sip_ext||'-';"
"$('stBat').textContent=s.battery_pct+'%'+(s.charging?' (Chg)':'');return true;}"
"async function loadCfg(){"
"const r=await fetch('/api/config');if(r.status===401){showLogin();return;}"
"const c=await r.json();"
"$('wifi_ssid').value=c.wifi_ssid||'';$('hostname').value=c.hostname||'aipbx-box';"
"$('wifiPassHint').textContent=c.wifi_pass_set?'(saved)':'';"
"$('conn_mode').value=String(c.conn_mode||0);toggleMode();"
"$('wss_url').value=c.wss_url||'';$('wssTokHint').textContent=c.wss_token_set?'(saved)':'';"
"$('wss_insecure').checked=!!c.wss_insecure;"
"$('sip_server').value=c.sip_server||'';$('sip_port').value=c.sip_port||5060;"
"$('sip_user').value=c.sip_user||'';$('sip_display_name').value=c.sip_display_name||'';"
"$('sipPassHint').textContent=c.sip_pass_set?'(saved)':'';"
"$('sip_codec').value=c.sip_codec||'PCMA';$('sip_speed_dial').value=c.sip_speed_dial||'';"
"$('sip_auto_answer').checked=!!c.sip_auto_answer;"
"$('speaker_volume').value=c.speaker_volume;$('vSpk').textContent=c.speaker_volume;"
"$('mic_gain').value=c.mic_gain;$('vMic').textContent=c.mic_gain;"
"$('screen_brightness').value=c.screen_brightness||80;$('vBrt').textContent=c.screen_brightness||80;"
"$('screen_timeout_sec').value=(c.screen_timeout_sec!==undefined)?c.screen_timeout_sec:30;"
"$('dial_hold_sec').value=(c.dial_hold_sec!==undefined)?String(c.dial_hold_sec):'1';"
"const pb=c.phonebook||[];const pbEl=$('pbRows');pbEl.textContent='';"
"for(let i=0;i<10;i++){const e=pb[i]||{name:'',number:''};"
"const row=document.createElement('div');row.className='row';row.style.marginBottom='8px';"
"const i1=document.createElement('input');i1.id='pb_n'+i;i1.placeholder='Name #'+(i+1);i1.value=e.name||'';"
"const i2=document.createElement('input');i2.id='pb_e'+i;i2.placeholder='Extension / Number';i2.value=e.number||'';"
"row.appendChild(i1);row.appendChild(i2);pbEl.appendChild(row);}}"
"async function scanWifi(){"
"const sl=$('scanList');sl.innerHTML='<div class=net>Scanning...</div>';"
"try{const r=await fetch('/api/scan');if(r.status===401){showLogin();return;}const list=await r.json();"
"if(!list.length){sl.innerHTML='<div class=net>No networks found</div>';return;}"
"sl.textContent='';list.forEach(n=>{"
"const d=document.createElement('div');d.className='net';"
"const s1=document.createElement('span');s1.textContent=n.ssid||'';"
"const s2=document.createElement('span');s2.textContent=(n.rssi||0)+' dBm';"
"d.appendChild(s1);d.appendChild(s2);"
"d.onclick=()=>{$('wifi_ssid').value=n.ssid||'';$('wifi_pass').focus();};"
"sl.appendChild(d);});}catch(e){sl.innerHTML='<div class=net>Scan failed</div>';}}"
"async function saveCfg(reboot){"
"const pb=[];for(let i=0;i<10;i++){pb.push({name:($('pb_n'+i)?.value||'').trim(),number:($('pb_e'+i)?.value||'').trim()});}"
"const body={wifi_ssid:$('wifi_ssid').value.trim(),wifi_pass:$('wifi_pass').value,"
"hostname:$('hostname').value.trim(),web_pass:$('web_pass').value,"
"conn_mode:parseInt($('conn_mode').value||'0',10),wss_url:$('wss_url').value.trim(),"
"wss_token:$('wss_token').value,wss_insecure:$('wss_insecure').checked,"
"sip_server:$('sip_server').value.trim(),sip_port:parseInt($('sip_port').value||'5060',10),"
"sip_user:$('sip_user').value.trim(),sip_pass:$('sip_pass').value,"
"sip_display_name:$('sip_display_name').value.trim(),sip_codec:$('sip_codec').value,"
"sip_speed_dial:$('sip_speed_dial').value.trim(),sip_auto_answer:$('sip_auto_answer').checked,"
"speaker_volume:parseInt($('speaker_volume').value,10),mic_gain:parseInt($('mic_gain').value,10),"
"screen_brightness:parseInt($('screen_brightness').value,10),screen_timeout_sec:parseInt($('screen_timeout_sec').value||'0',10),"
"dial_hold_sec:parseInt($('dial_hold_sec').value||'1',10),phonebook:pb,reboot:reboot};"
"const r=await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});"
"if(r.status===401){showLogin();return;}"
"if(r.ok){$('wifi_pass').value='';$('sip_pass').value='';$('wss_token').value='';$('web_pass').value='';"
"setMsg(reboot?'Saved! Rebooting device...':'Settings saved.');if(!reboot)loadCfg();}else{setMsg('Save failed!',false);}}"
"async function postAct(url,m){const r=await fetch(url,{method:'POST'});if(r.status===401){showLogin();return;}setMsg(m);}"
"async function factoryReset(){if(confirm('Reset all Wi-Fi and SIP settings to defaults?')){"
"await postAct('/api/factory-reset','Factory resetting and rebooting...');}}"
"(async()=>{if(await loadStatus()){showApp();await loadCfg();pollTimer=setInterval(loadStatus,3000);}})();"
"</script></body></html>";

static void delayed_reboot_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!str) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, str);
    free(str);
    return err;
}

static char *read_req_body(httpd_req_t *req, int max_len)
{
    int total = req->content_len;
    if (total <= 0 || total > max_len) return NULL;
    char *buf = malloc(total + 1);
    if (!buf) return NULL;
    int recvd = 0;
    while (recvd < total) {
        int r = httpd_req_recv(req, buf + recvd, total - recvd);
        if (r <= 0) {
            free(buf);
            return NULL;
        }
        recvd += r;
    }
    buf[total] = '\0';
    return buf;
}

static const char FAVICON_SVG[] =
"<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'>"
"<circle cx='32' cy='32' r='30' fill='#0f172a' stroke='#16a34a' stroke-width='4'/>"
"<path d='M22 19c-2 0-4 2-4 4 0 13 10 23 23 23 2 0 4-2 4-4v-5c0-1-1-2-2-2l-5-1c-1 0-2 0-3 1l-2 2c-4-2-7-5-9-9l2-2c1-1 1-2 1-3l-1-5c0-1-1-2-2-2h-2z' fill='#22c55e'/>"
"</svg>";

static esp_err_t handle_favicon(httpd_req_t *req)
{
    httpd_resp_set_type(req, "image/svg+xml");
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
    return httpd_resp_send(req, FAVICON_SVG, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_captive_redirect(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t handle_api_login(httpd_req_t *req)
{
    char *buf = read_req_body(req, 512);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request");
        return ESP_FAIL;
    }
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON *pw = cJSON_GetObjectItem(root, "password");
    static app_config_t cfg;
    app_config_get(&cfg);

    bool ok = (cJSON_IsString(pw) && pw->valuestring && const_time_eq(pw->valuestring, cfg.web_pass));
    cJSON_Delete(root);

    if (!ok) {
        vTaskDelay(pdMS_TO_TICKS(400)); // Rate-limit failed login attempts
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false}");
    }

    rotate_session_token();
    char cookie_hdr[128];
    snprintf(cookie_hdr, sizeof(cookie_hdr),
             "aipbx_sid=%s; HttpOnly; SameSite=Strict; Path=/", s_session_token);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie_hdr);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_json(req, resp);
}

static esp_err_t handle_api_logout(httpd_req_t *req)
{
    s_session_token[0] = '\0';
    httpd_resp_set_hdr(req, "Set-Cookie", "aipbx_sid=; HttpOnly; SameSite=Strict; Path=/; Max-Age=0");
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_json(req, resp);
}

static esp_err_t handle_api_status(httpd_req_t *req)
{
    if (require_auth(req) != ESP_OK) return ESP_OK;

    static app_state_t st;
    app_state_get(&st);

    const char *sip_str = "Not Configured";
    if (st.sip_state == SIP_STATE_REGISTERING) sip_str = "Registering";
    else if (st.sip_state == SIP_STATE_REGISTERED) sip_str = "Registered";
    else if (st.sip_state == SIP_STATE_REG_FAILED) sip_str = "Auth/Reg Error";

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "mode", wifi_manager_is_ap_mode() ? "ap" : "sta");
    cJSON_AddStringToObject(root, "ssid", wifi_manager_is_ap_mode() ? st.ap_ssid : st.sta_ssid);
    cJSON_AddStringToObject(root, "ip", st.ip_addr);
    cJSON_AddNumberToObject(root, "rssi", st.wifi_rssi);
    cJSON_AddStringToObject(root, "sip_state", sip_str);
    cJSON_AddStringToObject(root, "sip_ext", st.sip_ext);
    cJSON_AddNumberToObject(root, "battery_mv", st.battery_mv);
    cJSON_AddNumberToObject(root, "battery_pct", st.battery_pct);
    cJSON_AddBoolToObject(root, "charging", st.is_charging);
    cJSON_AddStringToObject(root, "mac", mac_str);
    return send_json(req, root);
}

static esp_err_t handle_api_config_get(httpd_req_t *req)
{
    if (require_auth(req) != ESP_OK) return ESP_OK;

    static app_config_t cfg;
    app_config_get(&cfg);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "wifi_ssid", cfg.wifi_ssid);
    cJSON_AddBoolToObject(root, "wifi_pass_set", cfg.wifi_pass[0] != '\0');
    cJSON_AddStringToObject(root, "hostname", cfg.hostname);
    cJSON_AddNumberToObject(root, "conn_mode", cfg.conn_mode);
    cJSON_AddStringToObject(root, "wss_url", cfg.wss_url);
    cJSON_AddBoolToObject(root, "wss_token_set", cfg.wss_token[0] != '\0');
    cJSON_AddBoolToObject(root, "wss_insecure", cfg.wss_insecure);
    cJSON_AddStringToObject(root, "sip_server", cfg.sip_server);
    cJSON_AddNumberToObject(root, "sip_port", cfg.sip_port);
    cJSON_AddStringToObject(root, "sip_user", cfg.sip_user);
    cJSON_AddBoolToObject(root, "sip_pass_set", cfg.sip_pass[0] != '\0');
    cJSON_AddStringToObject(root, "sip_display_name", cfg.sip_display_name);
    cJSON_AddStringToObject(root, "sip_codec", cfg.sip_codec);
    cJSON_AddStringToObject(root, "sip_speed_dial", cfg.sip_speed_dial);
    cJSON_AddBoolToObject(root, "sip_auto_answer", cfg.sip_auto_answer);
    cJSON_AddNumberToObject(root, "speaker_volume", cfg.speaker_volume);
    cJSON_AddNumberToObject(root, "mic_gain", cfg.mic_gain);
    cJSON_AddNumberToObject(root, "screen_brightness", cfg.screen_brightness);
    cJSON_AddNumberToObject(root, "screen_timeout_sec", cfg.screen_timeout_sec);
    cJSON_AddNumberToObject(root, "dial_hold_sec", cfg.dial_hold_sec);

    cJSON *pb = cJSON_CreateArray();
    for (int i = 0; i < PHONEBOOK_MAX_ENTRIES; i++) {
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", cfg.phonebook[i].name);
        cJSON_AddStringToObject(entry, "number", cfg.phonebook[i].number);
        cJSON_AddItemToArray(pb, entry);
    }
    cJSON_AddItemToObject(root, "phonebook", pb);
    return send_json(req, root);
}

static void copy_json_str(cJSON *root, const char *key, char *dst, size_t dst_len, bool keep_if_empty)
{
    cJSON *item = cJSON_GetObjectItem(root, key);
    if (!cJSON_IsString(item) || !item->valuestring) return;
    if (keep_if_empty && item->valuestring[0] == '\0') return;
    strncpy(dst, item->valuestring, dst_len - 1);
    dst[dst_len - 1] = '\0';
}

static esp_err_t handle_api_config_post(httpd_req_t *req)
{
    if (require_auth(req) != ESP_OK) return ESP_OK;

    char *buf = read_req_body(req, 4096);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    static app_config_t cfg;
    app_config_get(&cfg);

    copy_json_str(root, "wifi_ssid", cfg.wifi_ssid, sizeof(cfg.wifi_ssid), false);
    copy_json_str(root, "wifi_pass", cfg.wifi_pass, sizeof(cfg.wifi_pass), true);
    copy_json_str(root, "hostname", cfg.hostname, sizeof(cfg.hostname), true);
    copy_json_str(root, "web_pass", cfg.web_pass, sizeof(cfg.web_pass), true);

    copy_json_str(root, "wss_url", cfg.wss_url, sizeof(cfg.wss_url), false);
    copy_json_str(root, "wss_token", cfg.wss_token, sizeof(cfg.wss_token), true);
    cJSON *cm = cJSON_GetObjectItem(root, "conn_mode");
    if (cJSON_IsNumber(cm) && cm->valueint >= 0 && cm->valueint <= CONN_MODE_WSS) {
        cfg.conn_mode = (uint8_t)cm->valueint;
    }
    cJSON *wi = cJSON_GetObjectItem(root, "wss_insecure");
    if (cJSON_IsBool(wi)) {
        cfg.wss_insecure = cJSON_IsTrue(wi);
    }

    copy_json_str(root, "sip_server", cfg.sip_server, sizeof(cfg.sip_server), false);
    copy_json_str(root, "sip_user", cfg.sip_user, sizeof(cfg.sip_user), false);
    copy_json_str(root, "sip_pass", cfg.sip_pass, sizeof(cfg.sip_pass), true);
    copy_json_str(root, "sip_display_name", cfg.sip_display_name, sizeof(cfg.sip_display_name), false);
    copy_json_str(root, "sip_codec", cfg.sip_codec, sizeof(cfg.sip_codec), true);
    copy_json_str(root, "sip_speed_dial", cfg.sip_speed_dial, sizeof(cfg.sip_speed_dial), false);

    cJSON *it = cJSON_GetObjectItem(root, "sip_port");
    if (cJSON_IsNumber(it) && it->valueint > 0 && it->valueint <= 65535) {
        cfg.sip_port = (uint16_t)it->valueint;
    }
    it = cJSON_GetObjectItem(root, "sip_auto_answer");
    if (cJSON_IsBool(it)) {
        cfg.sip_auto_answer = cJSON_IsTrue(it);
    }
    it = cJSON_GetObjectItem(root, "speaker_volume");
    if (cJSON_IsNumber(it) && it->valueint >= 0 && it->valueint <= 100) {
        cfg.speaker_volume = (uint8_t)it->valueint;
    }
    it = cJSON_GetObjectItem(root, "mic_gain");
    if (cJSON_IsNumber(it) && it->valueint >= 0 && it->valueint <= 100) {
        cfg.mic_gain = (uint8_t)it->valueint;
    }
    it = cJSON_GetObjectItem(root, "screen_brightness");
    if (cJSON_IsNumber(it) && it->valueint >= 10 && it->valueint <= 100) {
        cfg.screen_brightness = (uint8_t)it->valueint;
    }
    it = cJSON_GetObjectItem(root, "screen_timeout_sec");
    if (cJSON_IsNumber(it) && it->valueint >= 0 && it->valueint <= 3600) {
        cfg.screen_timeout_sec = (uint16_t)it->valueint;
    }
    it = cJSON_GetObjectItem(root, "dial_hold_sec");
    if (cJSON_IsNumber(it) && it->valueint >= 0 && it->valueint <= 2) {
        cfg.dial_hold_sec = (uint8_t)it->valueint;
    }

    cJSON *pb = cJSON_GetObjectItem(root, "phonebook");
    if (cJSON_IsArray(pb)) {
        memset(cfg.phonebook, 0, sizeof(cfg.phonebook));
        int n = cJSON_GetArraySize(pb);
        if (n > PHONEBOOK_MAX_ENTRIES) n = PHONEBOOK_MAX_ENTRIES;
        for (int i = 0; i < n; i++) {
            cJSON *item = cJSON_GetArrayItem(pb, i);
            if (!cJSON_IsObject(item)) continue;
            copy_json_str(item, "name", cfg.phonebook[i].name, sizeof(cfg.phonebook[i].name), false);
            copy_json_str(item, "number", cfg.phonebook[i].number, sizeof(cfg.phonebook[i].number), false);
        }
    }

    bool do_reboot = cJSON_IsTrue(cJSON_GetObjectItem(root, "reboot"));
    cJSON_Delete(root);

    esp_err_t err = app_config_save(&cfg);
    if (err != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    // Push live volume, brightness & auto-answer to state so UI & audio update immediately
    static app_state_t s_web_st;
    app_state_get(&s_web_st);
    app_state_set_settings(cfg.speaker_volume, cfg.screen_brightness,
                           s_web_st.settings_sel, cfg.sip_auto_answer);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "rebooting", do_reboot);
    esp_err_t res = send_json(req, resp);

    if (do_reboot) {
        xTaskCreate(delayed_reboot_task, "reboot_task", 2048, NULL, 5, NULL);
    }
    return res;
}

static esp_err_t handle_api_scan(httpd_req_t *req)
{
    if (require_auth(req) != ESP_OK) return ESP_OK;

    static wifi_scan_item_t items[15];
    int count = wifi_manager_scan(items, 15);

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < count; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", items[i].ssid);
        cJSON_AddNumberToObject(o, "rssi", items[i].rssi);
        cJSON_AddNumberToObject(o, "auth", items[i].authmode);
        cJSON_AddItemToArray(arr, o);
    }
    return send_json(req, arr);
}

static esp_err_t handle_api_reboot(httpd_req_t *req)
{
    if (require_auth(req) != ESP_OK) return ESP_OK;

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    esp_err_t res = send_json(req, resp);
    xTaskCreate(delayed_reboot_task, "reboot_task", 2048, NULL, 5, NULL);
    return res;
}

static esp_err_t handle_api_factory_reset(httpd_req_t *req)
{
    if (require_auth(req) != ESP_OK) return ESP_OK;

    app_config_factory_reset();
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    esp_err_t res = send_json(req, resp);
    xTaskCreate(delayed_reboot_task, "reboot_task", 2048, NULL, 5, NULL);
    return res;
}

esp_err_t web_portal_start(void)
{
    if (s_server) return ESP_OK;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 20;
    cfg.stack_size = 6144;
    cfg.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",                   .method = HTTP_GET,  .handler = handle_index },
        { .uri = "/favicon.ico",        .method = HTTP_GET,  .handler = handle_favicon },
        { .uri = "/api/login",          .method = HTTP_POST, .handler = handle_api_login },
        { .uri = "/api/logout",         .method = HTTP_POST, .handler = handle_api_logout },
        { .uri = "/api/status",         .method = HTTP_GET,  .handler = handle_api_status },
        { .uri = "/api/config",         .method = HTTP_GET,  .handler = handle_api_config_get },
        { .uri = "/api/config",         .method = HTTP_POST, .handler = handle_api_config_post },
        { .uri = "/api/scan",           .method = HTTP_GET,  .handler = handle_api_scan },
        { .uri = "/api/reboot",         .method = HTTP_POST, .handler = handle_api_reboot },
        { .uri = "/api/factory-reset",  .method = HTTP_POST, .handler = handle_api_factory_reset },
        // Captive portal probe endpoints
        { .uri = "/generate_204",       .method = HTTP_GET,  .handler = handle_captive_redirect },
        { .uri = "/hotspot-detect.html",.method = HTTP_GET,  .handler = handle_captive_redirect },
        { .uri = "/connecttest.txt",    .method = HTTP_GET,  .handler = handle_captive_redirect },
        { .uri = "/ncsi.txt",           .method = HTTP_GET,  .handler = handle_captive_redirect },
        { .uri = "/fwlink",             .method = HTTP_GET,  .handler = handle_captive_redirect },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_server, &uris[i]);
    }

    ESP_LOGI(TAG, "Unified Web Portal started on HTTP port 80 (auth enabled)");
    return ESP_OK;
}

void web_portal_stop(void)
{
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
}
