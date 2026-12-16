#include "sip_client.h"
#include "app_config.h"
#include "app_state.h"
#include "audio_hal.h"

#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mbedtls/md5.h"

#define TAG "sip_client"

#define SIP_LOCAL_PORT  5060
#define RTP_LOCAL_PORT  10000
#define REG_EXPIRES_SEC 120

typedef struct {
    char call_id[96];
    char from_hdr[192];
    char to_hdr[192];
    char via_hdr[192];
    char remote_uri[128];
    char peer_display[48];
    char local_tag[24];
    char remote_tag[64];
    char invite_branch[24];
    uint32_t cseq;
    char remote_rtp_ip[24];
    uint16_t remote_rtp_port;
    uint8_t payload_type; // 8 = PCMA, 0 = PCMU
    bool is_outgoing;
    int64_t call_start_us;
} sip_dialog_t;

static volatile bool s_running = false;
static int s_sip_sock = -1;
static int s_rtp_sock = -1;
static struct sockaddr_in s_srv_addr;
static char s_local_ip[20] = {0};

static app_config_t s_cfg;
static char s_reg_call_id[48] = {0};
static char s_reg_tag[20] = {0};
static uint32_t s_reg_cseq = 1;
static bool s_registered = false;
static int64_t s_last_reg_us = 0;

static SemaphoreHandle_t s_dlg_lock = NULL;
static call_state_t s_call_state = CALL_STATE_IDLE;
static sip_dialog_t s_dlg;

static volatile bool s_rtp_active = false;
static volatile bool s_muted = false;
static volatile uint8_t s_mic_level = 0;
static volatile uint8_t s_spk_level = 0;
static TaskHandle_t s_rtp_tx_task = NULL;
static TaskHandle_t s_rtp_rx_task = NULL;

// --- Small helpers ---

static void md5_hex(const char *in, char out[33])
{
    uint8_t digest[16];
    mbedtls_md5((const unsigned char *)in, strlen(in), digest);
    for (int i = 0; i < 16; i++) {
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    }
    out[32] = '\0';
}

static void rand_hex(char *out, int bytes)
{
    uint8_t b[16];
    if (bytes > 16) bytes = 16;
    esp_fill_random(b, bytes);
    for (int i = 0; i < bytes; i++) {
        snprintf(out + i * 2, 3, "%02x", b[i]);
    }
    out[bytes * 2] = '\0';
}

static const char *find_header(const char *msg, const char *name, char *out, size_t out_len)
{
    size_t nlen = strlen(name);
    const char *p = msg;
    while (p && *p) {
        const char *eol = strstr(p, "\r\n");
        if (!eol || eol == p) break;
        if ((size_t)(eol - p) > nlen && strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *val = p + nlen + 1;
            while (val < eol && (*val == ' ' || *val == '\t')) val++;
            size_t vlen = (size_t)(eol - val);
            if (vlen >= out_len) vlen = out_len - 1;
            memcpy(out, val, vlen);
            out[vlen] = '\0';
            return out;
        }
        p = eol + 2;
    }
    if (out && out_len > 0) out[0] = '\0';
    return NULL;
}

static bool extract_param(const char *hdr, const char *key, char *out, size_t out_len)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "%s=", key);
    const char *p = strstr(hdr, pat);
    if (!p) return false;
    p += strlen(pat);
    if (*p == '"') {
        p++;
        const char *end = strchr(p, '"');
        if (!end) return false;
        size_t len = (size_t)(end - p);
        if (len >= out_len) len = out_len - 1;
        memcpy(out, p, len);
        out[len] = '\0';
        return true;
    } else {
        size_t i = 0;
        while (p[i] && p[i] != ',' && p[i] != ' ' && p[i] != ';' && p[i] != '\r' && i + 1 < out_len) {
            out[i] = p[i];
            i++;
        }
        out[i] = '\0';
        return i > 0;
    }
}

static void extract_caller_id(const char *from_hdr, char *out, size_t out_len)
{
    // Try sip:user@host
    const char *s = strstr(from_hdr, "sip:");
    if (s) {
        s += 4;
        const char *at = strchr(s, '@');
        const char *gt = strchr(s, '>');
        const char *end = at ? at : gt;
        if (end && end > s) {
            size_t len = (size_t)(end - s);
            if (len >= out_len) len = out_len - 1;
            memcpy(out, s, len);
            out[len] = '\0';
            return;
        }
    }
    strncpy(out, "Unknown", out_len - 1);
    out[out_len - 1] = '\0';
}

static void extract_uri(const char *hdr, char *out, size_t out_len)
{
    const char *lt = strchr(hdr, '<');
    const char *gt = lt ? strchr(lt, '>') : NULL;
    if (lt && gt && gt > lt + 1) {
        size_t len = (size_t)(gt - lt - 1);
        if (len >= out_len) len = out_len - 1;
        memcpy(out, lt + 1, len);
        out[len] = '\0';
        return;
    }
    const char *s = strstr(hdr, "sip:");
    if (s) {
        size_t i = 0;
        while (s[i] && s[i] != ';' && s[i] != ' ' && s[i] != '>' && i + 1 < out_len) {
            out[i] = s[i];
            i++;
        }
        out[i] = '\0';
        return;
    }
    out[0] = '\0';
}

static bool parse_sdp(const char *msg, char *ip_out, size_t ip_len, uint16_t *port_out, uint8_t *pt_out)
{
    const char *body = strstr(msg, "\r\n\r\n");
    if (!body) return false;
    body += 4;

    ip_out[0] = '\0';
    *port_out = 0;
    *pt_out = (strcmp(s_cfg.sip_codec, "PCMU") == 0) ? 0 : 8;

    const char *c = strstr(body, "c=IN IP4 ");
    if (c) {
        c += 9;
        size_t i = 0;
        while (c[i] && c[i] != '\r' && c[i] != '\n' && c[i] != ' ' && c[i] != '/' && i + 1 < ip_len) {
            ip_out[i] = c[i];
            i++;
        }
        ip_out[i] = '\0';
    }

    const char *m = strstr(body, "m=audio ");
    if (m) {
        m += 8;
        *port_out = (uint16_t)atoi(m);
        // Check offered payload types
        const char *avp = strstr(m, "RTP/AVP ");
        if (avp) {
            avp += 8;
            bool has_pcma = false, has_pcmu = false;
            const char *p = avp;
            while (*p && *p != '\r' && *p != '\n') {
                while (*p == ' ') p++;
                int pt = atoi(p);
                if (pt == 8) has_pcma = true;
                if (pt == 0) has_pcmu = true;
                while (*p && *p != ' ' && *p != '\r' && *p != '\n') p++;
            }
            if (strcmp(s_cfg.sip_codec, "PCMU") == 0) {
                if (has_pcmu) *pt_out = 0;
                else if (has_pcma) *pt_out = 8;
            } else {
                if (has_pcma) *pt_out = 8;
                else if (has_pcmu) *pt_out = 0;
            }
        }
    }

    return ip_out[0] != '\0' && *port_out > 0;
}

static void build_digest_auth(const char *auth_hdr, const char *method, const char *uri,
                              char *out, size_t out_len)
{
    char realm[96] = {0}, nonce[128] = {0}, qop[32] = {0}, opaque[128] = {0};
    extract_param(auth_hdr, "realm", realm, sizeof(realm));
    extract_param(auth_hdr, "nonce", nonce, sizeof(nonce));
    extract_param(auth_hdr, "qop", qop, sizeof(qop));
    extract_param(auth_hdr, "opaque", opaque, sizeof(opaque));

    char ha1_in[256], ha1[33];
    snprintf(ha1_in, sizeof(ha1_in), "%s:%s:%s", s_cfg.sip_user, realm, s_cfg.sip_pass);
    md5_hex(ha1_in, ha1);

    char ha2_in[256], ha2[33];
    snprintf(ha2_in, sizeof(ha2_in), "%s:%s", method, uri);
    md5_hex(ha2_in, ha2);

    char resp_in[384], resp[33];
    bool use_qop = (strstr(qop, "auth") != NULL);
    char cnonce[17] = {0};
    if (use_qop) {
        rand_hex(cnonce, 8);
        snprintf(resp_in, sizeof(resp_in), "%s:%s:00000001:%s:auth:%s", ha1, nonce, cnonce, ha2);
    } else {
        snprintf(resp_in, sizeof(resp_in), "%s:%s:%s", ha1, nonce, ha2);
    }
    md5_hex(resp_in, resp);

    if (use_qop) {
        snprintf(out, out_len,
                 "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", "
                 "response=\"%s\", algorithm=MD5, qop=auth, nc=00000001, cnonce=\"%s\"%s%s%s",
                 s_cfg.sip_user, realm, nonce, uri, resp, cnonce,
                 opaque[0] ? ", opaque=\"" : "", opaque, opaque[0] ? "\"" : "");
    } else {
        snprintf(out, out_len,
                 "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", "
                 "response=\"%s\", algorithm=MD5%s%s%s",
                 s_cfg.sip_user, realm, nonce, uri, resp,
                 opaque[0] ? ", opaque=\"" : "", opaque, opaque[0] ? "\"" : "");
    }
}

static void sip_send(const char *msg)
{
    if (s_sip_sock < 0) return;
    sendto(s_sip_sock, msg, strlen(msg), 0, (struct sockaddr *)&s_srv_addr, sizeof(s_srv_addr));
}

static int build_local_sdp(char *sdp, size_t len, uint8_t preferred_pt)
{
    if (preferred_pt == 0) {
        return snprintf(sdp, len,
            "v=0\r\n"
            "o=aipbx 1000 1000 IN IP4 %s\r\n"
            "s=AiPBX Box\r\n"
            "c=IN IP4 %s\r\n"
            "t=0 0\r\n"
            "m=audio %d RTP/AVP 0 8\r\n"
            "a=rtpmap:0 PCMU/8000\r\n"
            "a=rtpmap:8 PCMA/8000\r\n"
            "a=ptime:20\r\n"
            "a=sendrecv\r\n",
            s_local_ip, s_local_ip, RTP_LOCAL_PORT);
    }
    return snprintf(sdp, len,
        "v=0\r\n"
        "o=aipbx 1000 1000 IN IP4 %s\r\n"
        "s=AiPBX Box\r\n"
        "c=IN IP4 %s\r\n"
        "t=0 0\r\n"
        "m=audio %d RTP/AVP 8 0\r\n"
        "a=rtpmap:8 PCMA/8000\r\n"
        "a=rtpmap:0 PCMU/8000\r\n"
        "a=ptime:20\r\n"
        "a=sendrecv\r\n",
        s_local_ip, s_local_ip, RTP_LOCAL_PORT);
}

// --- Full-Duplex RTP Audio Tasks ---

static void rtp_tx_task(void *arg)
{
    int16_t pcm[AUDIO_FRAME_SAMPLES];
    uint8_t pkt[12 + AUDIO_FRAME_SAMPLES];

    uint16_t seq = (uint16_t)(esp_random() & 0xFFFF);
    uint32_t ts = esp_random();
    uint32_t ssrc = esp_random();

    struct sockaddr_in dst = {
        .sin_family = AF_INET,
        .sin_port = htons(s_dlg.remote_rtp_port),
    };
    inet_pton(AF_INET, s_dlg.remote_rtp_ip, &dst.sin_addr);

    uint8_t pt = s_dlg.payload_type;
    ESP_LOGI(TAG, "RTP TX started -> %s:%u (PT=%u)", s_dlg.remote_rtp_ip, s_dlg.remote_rtp_port, pt);

    uint32_t tx_pkts = 0;
    int16_t peak = 0;
    int64_t last_log = esp_timer_get_time();

    while (s_rtp_active) {
        int n = audio_hal_read_pcm(pcm, AUDIO_FRAME_SAMPLES, 50);
        if (n != AUDIO_FRAME_SAMPLES) continue;

        int16_t frame_peak = 0;
        for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
            int16_t a = pcm[i] < 0 ? (int16_t)(-pcm[i]) : pcm[i];
            if (a > frame_peak) frame_peak = a;
            if (a > peak) peak = a;
        }
        if (s_muted) {
            s_mic_level = 0;
        } else {
            int lvl = (frame_peak * 100) / 10000;
            if (lvl > 100) lvl = 100;
            s_mic_level = (uint8_t)((s_mic_level * 2 + lvl * 3) / 5);
        }

        pkt[0] = 0x80; // V=2
        pkt[1] = pt & 0x7F;
        pkt[2] = (uint8_t)(seq >> 8);
        pkt[3] = (uint8_t)(seq & 0xFF);
        pkt[4] = (uint8_t)(ts >> 24);
        pkt[5] = (uint8_t)(ts >> 16);
        pkt[6] = (uint8_t)(ts >> 8);
        pkt[7] = (uint8_t)(ts & 0xFF);
        pkt[8] = (uint8_t)(ssrc >> 24);
        pkt[9] = (uint8_t)(ssrc >> 16);
        pkt[10] = (uint8_t)(ssrc >> 8);
        pkt[11] = (uint8_t)(ssrc & 0xFF);

        if (s_muted) {
            memset(pkt + 12, (pt == 0) ? 0xFF : 0xD5, AUDIO_FRAME_SAMPLES);
        } else if (pt == 0) {
            for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
                pkt[12 + i] = g711_linear_to_ulaw(pcm[i]);
            }
        } else {
            for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
                pkt[12 + i] = g711_linear_to_alaw(pcm[i]);
            }
        }

        sendto(s_rtp_sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst));
        seq++;
        ts += AUDIO_FRAME_SAMPLES;
        tx_pkts++;

        int64_t now = esp_timer_get_time();
        if (now - last_log >= 2000000LL) {
            ESP_LOGI(TAG, "RTP TX: pkts=%lu mic_peak=%d -> %s:%u",
                     (unsigned long)tx_pkts, (int)peak, s_dlg.remote_rtp_ip, s_dlg.remote_rtp_port);
            peak = 0;
            last_log = now;
        }
    }

    ESP_LOGI(TAG, "RTP TX stopped");
    s_rtp_tx_task = NULL;
    vTaskDelete(NULL);
}

static void rtp_rx_task(void *arg)
{
    uint8_t pkt[512];
    int16_t pcm[AUDIO_FRAME_SAMPLES * 2];

    struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
    setsockopt(s_rtp_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    ESP_LOGI(TAG, "RTP RX started on UDP %d", RTP_LOCAL_PORT);

    uint32_t rx_pkts = 0;
    int16_t rx_peak = 0;
    int64_t last_log = esp_timer_get_time();

    while (s_rtp_active) {
        int len = recvfrom(s_rtp_sock, pkt, sizeof(pkt), 0, NULL, NULL);
        int64_t now = esp_timer_get_time();
        if (now - last_log >= 2000000LL) {
            ESP_LOGI(TAG, "RTP RX: pkts=%lu spk_peak=%d", (unsigned long)rx_pkts, (int)rx_peak);
            rx_peak = 0;
            last_log = now;
        }
        if (len <= 12) continue;

        int csrc_cnt = pkt[0] & 0x0F;
        int hdr_len = 12 + csrc_cnt * 4;
        if (len <= hdr_len) continue;

        uint8_t pt = pkt[1] & 0x7F;
        int payload_len = len - hdr_len;
        if (payload_len > AUDIO_FRAME_SAMPLES * 2) payload_len = AUDIO_FRAME_SAMPLES * 2;

        int16_t frame_peak = 0;
        if (pt == 0) {
            for (int i = 0; i < payload_len; i++) {
                pcm[i] = g711_ulaw_to_linear(pkt[hdr_len + i]);
                int16_t a = pcm[i] < 0 ? (int16_t)(-pcm[i]) : pcm[i];
                if (a > frame_peak) frame_peak = a;
                if (a > rx_peak) rx_peak = a;
            }
            rx_pkts++;
            audio_hal_write_pcm(pcm, payload_len, 50);
        } else if (pt == 8) {
            for (int i = 0; i < payload_len; i++) {
                pcm[i] = g711_alaw_to_linear(pkt[hdr_len + i]);
                int16_t a = pcm[i] < 0 ? (int16_t)(-pcm[i]) : pcm[i];
                if (a > frame_peak) frame_peak = a;
                if (a > rx_peak) rx_peak = a;
            }
            rx_pkts++;
            audio_hal_write_pcm(pcm, payload_len, 50);
        }
        int slvl = (frame_peak * 100) / 10000;
        if (slvl > 100) slvl = 100;
        s_spk_level = (uint8_t)((s_spk_level * 2 + slvl * 3) / 5);
    }

    ESP_LOGI(TAG, "RTP RX stopped");
    s_rtp_rx_task = NULL;
    vTaskDelete(NULL);
}

static void start_rtp(void)
{
    if (s_rtp_active) return;
    audio_hal_ring_stop();
    audio_hal_set_pa_enabled(true);

    s_rtp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_rtp_sock < 0) {
        ESP_LOGE(TAG, "RTP socket failed");
        return;
    }
    int opt = 1;
    setsockopt(s_rtp_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(RTP_LOCAL_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    bind(s_rtp_sock, (struct sockaddr *)&addr, sizeof(addr));

    s_rtp_active = true;
    xTaskCreate(rtp_rx_task, "rtp_rx", 4096, NULL, 7, &s_rtp_rx_task);
    xTaskCreate(rtp_tx_task, "rtp_tx", 4096, NULL, 7, &s_rtp_tx_task);
}

static void stop_rtp(void)
{
    audio_hal_ring_stop();
    s_rtp_active = false;
    int wait = 30;
    while ((s_rtp_tx_task || s_rtp_rx_task) && wait-- > 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_rtp_sock >= 0) {
        close(s_rtp_sock);
        s_rtp_sock = -1;
    }
    audio_hal_set_pa_enabled(false);
}

static void reset_call_idle(void)
{
    stop_rtp();
    s_muted = false;
    s_mic_level = 0;
    s_spk_level = 0;
    s_call_state = CALL_STATE_IDLE;
    memset(&s_dlg, 0, sizeof(s_dlg));
    app_state_set_muted(false);
    app_state_set_call(CALL_STATE_IDLE, "", 0);
}

// --- SIP Message Builders (static scratch buffers, protected by s_dlg_lock) ---
static char s_sip_tx[2048];
static char s_sdp_buf[512];
static char s_auth_line[512];
static char s_digest_buf[448];

static void send_register(const char *auth_hdr, bool is_proxy_auth)
{
    char branch[20];
    rand_hex(branch, 8);
    char uri[96];
    snprintf(uri, sizeof(uri), "sip:%s:%u", s_cfg.sip_server, s_cfg.sip_port);

    s_auth_line[0] = '\0';
    if (auth_hdr && auth_hdr[0]) {
        build_digest_auth(auth_hdr, "REGISTER", uri, s_digest_buf, sizeof(s_digest_buf));
        snprintf(s_auth_line, sizeof(s_auth_line), "%s: %s\r\n",
                 is_proxy_auth ? "Proxy-Authorization" : "Authorization", s_digest_buf);
    }

    snprintf(s_sip_tx, sizeof(s_sip_tx),
        "REGISTER %s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;rport;branch=z9hG4bK%s\r\n"
        "Max-Forwards: 70\r\n"
        "From: \"%s\" <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %lu REGISTER\r\n"
        "Contact: <sip:%s@%s:%d>\r\n"
        "Expires: %d\r\n"
        "User-Agent: AiPBX-ESP32S3/1.0\r\n"
        "%s"
        "Content-Length: 0\r\n\r\n",
        uri, s_local_ip, SIP_LOCAL_PORT, branch,
        s_cfg.sip_display_name, s_cfg.sip_user, s_cfg.sip_server, s_reg_tag,
        s_cfg.sip_user, s_cfg.sip_server,
        s_reg_call_id, (unsigned long)s_reg_cseq++,
        s_cfg.sip_user, s_local_ip, SIP_LOCAL_PORT,
        REG_EXPIRES_SEC, s_auth_line);

    sip_send(s_sip_tx);
    s_last_reg_us = esp_timer_get_time();
}

static void send_simple_response(const char *status_line, const char *req_msg, const char *extra_to_tag)
{
    char via[192], from[192], to[192], cid[96], cseq[64];
    find_header(req_msg, "Via", via, sizeof(via));
    find_header(req_msg, "From", from, sizeof(from));
    find_header(req_msg, "To", to, sizeof(to));
    find_header(req_msg, "Call-ID", cid, sizeof(cid));
    find_header(req_msg, "CSeq", cseq, sizeof(cseq));

    char to_final[240];
    if (extra_to_tag && extra_to_tag[0] && strstr(to, ";tag=") == NULL) {
        snprintf(to_final, sizeof(to_final), "%s;tag=%s", to, extra_to_tag);
    } else {
        snprintf(to_final, sizeof(to_final), "%s", to);
    }

    snprintf(s_sip_tx, sizeof(s_sip_tx),
        "SIP/2.0 %s\r\n"
        "Via: %s\r\n"
        "From: %s\r\n"
        "To: %s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %s\r\n"
        "Contact: <sip:%s@%s:%d>\r\n"
        "User-Agent: AiPBX-ESP32S3/1.0\r\n"
        "Content-Length: 0\r\n\r\n",
        status_line, via, from, to_final, cid, cseq,
        s_cfg.sip_user, s_local_ip, SIP_LOCAL_PORT);

    sip_send(s_sip_tx);
}

static void answer_incoming_call(void)
{
    if (s_call_state != CALL_STATE_RINGING_IN) return;

    int sdp_len = build_local_sdp(s_sdp_buf, sizeof(s_sdp_buf), s_dlg.payload_type);

    char to_final[240];
    if (strstr(s_dlg.to_hdr, ";tag=") == NULL) {
        snprintf(to_final, sizeof(to_final), "%s;tag=%s", s_dlg.to_hdr, s_dlg.local_tag);
    } else {
        snprintf(to_final, sizeof(to_final), "%s", s_dlg.to_hdr);
    }

    snprintf(s_sip_tx, sizeof(s_sip_tx),
        "SIP/2.0 200 OK\r\n"
        "Via: %s\r\n"
        "From: %s\r\n"
        "To: %s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %lu INVITE\r\n"
        "Contact: <sip:%s@%s:%d>\r\n"
        "Content-Type: application/sdp\r\n"
        "Content-Length: %d\r\n\r\n"
        "%s",
        s_dlg.via_hdr, s_dlg.from_hdr, to_final, s_dlg.call_id,
        (unsigned long)s_dlg.cseq,
        s_cfg.sip_user, s_local_ip, SIP_LOCAL_PORT,
        sdp_len, s_sdp_buf);

    sip_send(s_sip_tx);
    s_call_state = CALL_STATE_IN_CALL;
    s_dlg.call_start_us = esp_timer_get_time();
    app_state_set_call(CALL_STATE_IN_CALL, s_dlg.peer_display, 0);
    start_rtp();
    ESP_LOGI(TAG, "Answered incoming call from %s", s_dlg.peer_display);
}

static void send_outgoing_invite(const char *target_ext, const char *auth_hdr, bool is_proxy_auth)
{
    rand_hex(s_dlg.invite_branch, 8);
    char uri[128];
    snprintf(uri, sizeof(uri), "sip:%s@%s:%u", target_ext, s_cfg.sip_server, s_cfg.sip_port);

    uint8_t pref_pt = (strcmp(s_cfg.sip_codec, "PCMU") == 0) ? 0 : 8;
    int sdp_len = build_local_sdp(s_sdp_buf, sizeof(s_sdp_buf), pref_pt);

    s_auth_line[0] = '\0';
    if (auth_hdr && auth_hdr[0]) {
        build_digest_auth(auth_hdr, "INVITE", uri, s_digest_buf, sizeof(s_digest_buf));
        snprintf(s_auth_line, sizeof(s_auth_line), "%s: %s\r\n",
                 is_proxy_auth ? "Proxy-Authorization" : "Authorization", s_digest_buf);
    }

    snprintf(s_sip_tx, sizeof(s_sip_tx),
        "INVITE %s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;rport;branch=z9hG4bK%s\r\n"
        "Max-Forwards: 70\r\n"
        "From: \"%s\" <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %lu INVITE\r\n"
        "Contact: <sip:%s@%s:%d>\r\n"
        "User-Agent: AiPBX-ESP32S3/1.0\r\n"
        "%s"
        "Content-Type: application/sdp\r\n"
        "Content-Length: %d\r\n\r\n"
        "%s",
        uri, s_local_ip, SIP_LOCAL_PORT, s_dlg.invite_branch,
        s_cfg.sip_display_name, s_cfg.sip_user, s_cfg.sip_server, s_dlg.local_tag,
        target_ext, s_cfg.sip_server,
        s_dlg.call_id, (unsigned long)s_dlg.cseq,
        s_cfg.sip_user, s_local_ip, SIP_LOCAL_PORT,
        s_auth_line, sdp_len, s_sdp_buf);

    sip_send(s_sip_tx);
}

static void send_ack(const char *to_hdr, uint32_t cseq)
{
    char branch[20];
    rand_hex(branch, 8);
    snprintf(s_sip_tx, sizeof(s_sip_tx),
        "ACK %s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;rport;branch=z9hG4bK%s\r\n"
        "Max-Forwards: 70\r\n"
        "From: \"%s\" <sip:%s@%s>;tag=%s\r\n"
        "To: %s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %lu ACK\r\n"
        "Content-Length: 0\r\n\r\n",
        s_dlg.remote_uri, s_local_ip, SIP_LOCAL_PORT, branch,
        s_cfg.sip_display_name, s_cfg.sip_user, s_cfg.sip_server, s_dlg.local_tag,
        to_hdr, s_dlg.call_id, (unsigned long)cseq);
    sip_send(s_sip_tx);
}

static void hangup_current_call(void)
{
    if (s_call_state == CALL_STATE_IDLE) return;

    char branch[20];
    rand_hex(branch, 8);

    if (s_call_state == CALL_STATE_IN_CALL) {
        const char *target = s_dlg.remote_uri[0] ? s_dlg.remote_uri : s_cfg.sip_server;
        char from_line[240], to_line[240];
        if (s_dlg.is_outgoing) {
            snprintf(from_line, sizeof(from_line), "<sip:%s@%s>;tag=%s",
                     s_cfg.sip_user, s_cfg.sip_server, s_dlg.local_tag);
            snprintf(to_line, sizeof(to_line), "%s", s_dlg.to_hdr);
        } else {
            snprintf(from_line, sizeof(from_line), "%s;tag=%s", s_dlg.to_hdr, s_dlg.local_tag);
            snprintf(to_line, sizeof(to_line), "%s", s_dlg.from_hdr);
        }
        snprintf(s_sip_tx, sizeof(s_sip_tx),
            "BYE %s SIP/2.0\r\n"
            "Via: SIP/2.0/UDP %s:%d;rport;branch=z9hG4bK%s\r\n"
            "Max-Forwards: 70\r\n"
            "From: %s\r\n"
            "To: %s\r\n"
            "Call-ID: %s\r\n"
            "CSeq: %lu BYE\r\n"
            "Content-Length: 0\r\n\r\n",
            target, s_local_ip, SIP_LOCAL_PORT, branch,
            from_line, to_line, s_dlg.call_id, (unsigned long)(s_dlg.cseq + 1));
        sip_send(s_sip_tx);
    } else if (s_call_state == CALL_STATE_CALLING_OUT) {
        // RFC 3261: CANCEL MUST reuse the exact Via branch of the INVITE being cancelled!
        snprintf(s_sip_tx, sizeof(s_sip_tx),
            "CANCEL %s SIP/2.0\r\n"
            "Via: SIP/2.0/UDP %s:%d;rport;branch=z9hG4bK%s\r\n"
            "Max-Forwards: 70\r\n"
            "From: \"%s\" <sip:%s@%s>;tag=%s\r\n"
            "To: <sip:%s@%s>\r\n"
            "Call-ID: %s\r\n"
            "CSeq: %lu CANCEL\r\n"
            "Content-Length: 0\r\n\r\n",
            s_dlg.remote_uri, s_local_ip, SIP_LOCAL_PORT, s_dlg.invite_branch,
            s_cfg.sip_display_name, s_cfg.sip_user, s_cfg.sip_server, s_dlg.local_tag,
            s_dlg.peer_display, s_cfg.sip_server, s_dlg.call_id, (unsigned long)s_dlg.cseq);
        sip_send(s_sip_tx);
    }

    ESP_LOGI(TAG, "Hung up call");
    reset_call_idle();
}

// --- Incoming SIP Packet Handler ---

static void handle_sip_packet(const char *msg)
{
    char first_line[80] = {0};
    const char *eol = strstr(msg, "\r\n");
    size_t flen = eol ? (size_t)(eol - msg) : strlen(msg);
    if (flen >= sizeof(first_line)) flen = sizeof(first_line) - 1;
    memcpy(first_line, msg, flen);
    first_line[flen] = '\0';

    char cseq_hdr[64] = {0};
    find_header(msg, "CSeq", cseq_hdr, sizeof(cseq_hdr));
    if (strncmp(first_line, "OPTIONS ", 8) != 0) {
        ESP_LOGI(TAG, "SIP RX: %s [CSeq: %s]", first_line, cseq_hdr);
    }

    // 1. SIP Responses (SIP/2.0 XXX ...)
    if (strncmp(msg, "SIP/2.0 ", 8) == 0) {
        int code = atoi(msg + 8);
        bool is_reg = (strstr(cseq_hdr, "REGISTER") != NULL);
        bool is_inv = (strstr(cseq_hdr, "INVITE") != NULL);

        if (is_reg) {
            if (code == 200) {
                if (!s_registered) {
                    ESP_LOGI(TAG, "SIP REGISTERED as %s@%s", s_cfg.sip_user, s_cfg.sip_server);
                }
                s_registered = true;
                app_state_set_sip(SIP_STATE_REGISTERED, s_cfg.sip_user, s_cfg.sip_server);
            } else if (code == 401 || code == 407) {
                char auth[384] = {0};
                find_header(msg, (code == 401) ? "WWW-Authenticate" : "Proxy-Authenticate", auth, sizeof(auth));
                if (auth[0]) {
                    send_register(auth, code == 407);
                }
            } else if (code >= 400) {
                ESP_LOGW(TAG, "SIP REGISTER failed: HTTP/SIP %d", code);
                s_registered = false;
                app_state_set_sip(SIP_STATE_REG_FAILED, s_cfg.sip_user, "Auth Failed");
            }
        } else if (is_inv && (s_call_state == CALL_STATE_CALLING_OUT || s_call_state == CALL_STATE_IN_CALL)) {
            char to_hdr[192] = {0};
            find_header(msg, "To", to_hdr, sizeof(to_hdr));
            uint32_t cseq_num = (uint32_t)atoi(cseq_hdr);

            if (s_call_state == CALL_STATE_IN_CALL) {
                if (code == 200) {
                    // Retransmitted 200 OK -> resend ACK
                    send_ack(to_hdr, cseq_num);
                }
            } else if (code == 401 || code == 407) {
                send_ack(to_hdr, cseq_num);
                char auth[384] = {0};
                find_header(msg, (code == 401) ? "WWW-Authenticate" : "Proxy-Authenticate", auth, sizeof(auth));
                s_dlg.cseq++;
                send_outgoing_invite(s_dlg.peer_display, auth, code == 407);
            } else if (code == 200) {
                strncpy(s_dlg.to_hdr, to_hdr, sizeof(s_dlg.to_hdr) - 1);
                char contact[192] = {0};
                if (find_header(msg, "Contact", contact, sizeof(contact))) {
                    extract_uri(contact, s_dlg.remote_uri, sizeof(s_dlg.remote_uri));
                }
                if (parse_sdp(msg, s_dlg.remote_rtp_ip, sizeof(s_dlg.remote_rtp_ip),
                              &s_dlg.remote_rtp_port, &s_dlg.payload_type)) {
                    send_ack(to_hdr, cseq_num);
                    s_call_state = CALL_STATE_IN_CALL;
                    s_dlg.call_start_us = esp_timer_get_time();
                    app_state_set_call(CALL_STATE_IN_CALL, s_dlg.peer_display, 0);
                    start_rtp();
                    ESP_LOGI(TAG, "Outgoing call connected to %s (RTP %s:%u PT=%u, remote_uri=%s)",
                             s_dlg.peer_display, s_dlg.remote_rtp_ip, s_dlg.remote_rtp_port,
                             s_dlg.payload_type, s_dlg.remote_uri);
                }
            } else if (code >= 400) {
                send_ack(to_hdr, cseq_num);
                ESP_LOGW(TAG, "Outgoing call rejected (%d)", code);
                reset_call_idle();
            }
        }
        return;
    }

    // 2. SIP Requests
    if (strncmp(msg, "OPTIONS ", 8) == 0 || strncmp(msg, "NOTIFY ", 7) == 0) {
        send_simple_response("200 OK", msg, NULL);
        return;
    }

    if (strncmp(msg, "INVITE ", 7) == 0) {
        if (s_call_state != CALL_STATE_IDLE) {
            // Re-INVITE for same Call-ID? Ignore or 200 OK; if new call -> 486 Busy Here
            char cid[96] = {0};
            find_header(msg, "Call-ID", cid, sizeof(cid));
            if (strcmp(cid, s_dlg.call_id) != 0) {
                send_simple_response("486 Busy Here", msg, NULL);
            }
            return;
        }

        memset(&s_dlg, 0, sizeof(s_dlg));
        s_dlg.is_outgoing = false;
        rand_hex(s_dlg.local_tag, 6);
        find_header(msg, "Call-ID", s_dlg.call_id, sizeof(s_dlg.call_id));
        find_header(msg, "From", s_dlg.from_hdr, sizeof(s_dlg.from_hdr));
        find_header(msg, "To", s_dlg.to_hdr, sizeof(s_dlg.to_hdr));
        find_header(msg, "Via", s_dlg.via_hdr, sizeof(s_dlg.via_hdr));
        s_dlg.cseq = (uint32_t)atoi(cseq_hdr);

        char contact[192] = {0};
        if (find_header(msg, "Contact", contact, sizeof(contact))) {
            extract_uri(contact, s_dlg.remote_uri, sizeof(s_dlg.remote_uri));
        } else {
            extract_uri(s_dlg.from_hdr, s_dlg.remote_uri, sizeof(s_dlg.remote_uri));
        }
        extract_caller_id(s_dlg.from_hdr, s_dlg.peer_display, sizeof(s_dlg.peer_display));

        if (!parse_sdp(msg, s_dlg.remote_rtp_ip, sizeof(s_dlg.remote_rtp_ip),
                       &s_dlg.remote_rtp_port, &s_dlg.payload_type)) {
            ESP_LOGW(TAG, "INVITE without valid SDP");
            send_simple_response("488 Not Acceptable Here", msg, s_dlg.local_tag);
            return;
        }

        send_simple_response("100 Trying", msg, NULL);
        send_simple_response("180 Ringing", msg, s_dlg.local_tag);

        s_call_state = CALL_STATE_RINGING_IN;
        app_state_add_recent(s_dlg.peer_display, false);
        app_state_set_call(CALL_STATE_RINGING_IN, s_dlg.peer_display, 0);
        ESP_LOGI(TAG, "Incoming call from %s (RTP %s:%u PT=%u)",
                 s_dlg.peer_display, s_dlg.remote_rtp_ip, s_dlg.remote_rtp_port, s_dlg.payload_type);

        // Refresh auto-answer flag live from NVS config so Save Only / Settings screen work immediately
        static app_config_t s_inv_cfg;
        app_config_get(&s_inv_cfg);
        s_cfg.sip_auto_answer = s_inv_cfg.sip_auto_answer;

        if (s_cfg.sip_auto_answer) {
            answer_incoming_call();
        } else {
            audio_hal_ring_start();
        }
        return;
    }

    if (strncmp(msg, "CANCEL ", 7) == 0) {
        send_simple_response("200 OK", msg, s_dlg.local_tag);
        if (s_call_state == CALL_STATE_RINGING_IN) {
            ESP_LOGI(TAG, "Incoming call cancelled by caller (missed)");
            app_state_inc_missed();
            reset_call_idle();
        }
        return;
    }

    if (strncmp(msg, "BYE ", 4) == 0) {
        send_simple_response("200 OK", msg, s_dlg.local_tag);
        ESP_LOGI(TAG, "Call ended by remote party");
        reset_call_idle();
        return;
    }
}

static void sip_task(void *arg)
{
    // Wait until Wi-Fi STA is connected
    while (s_running) {
        app_state_t st;
        app_state_get(&st);
        if (st.net_state == NET_STATE_STA_CONNECTED && st.ip_addr[0]) {
            strncpy(s_local_ip, st.ip_addr, sizeof(s_local_ip) - 1);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    app_config_get(&s_cfg);
    if (!app_config_has_sip(&s_cfg)) {
        ESP_LOGI(TAG, "SIP not configured yet");
        app_state_set_sip(SIP_STATE_UNCONFIGURED, "", "");
        vTaskDelete(NULL);
        return;
    }

    // Resolve SIP server hostname/IP
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM };
    struct addrinfo *res = NULL;
    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", s_cfg.sip_port);

    while (s_running) {
        if (getaddrinfo(s_cfg.sip_server, port_str, &hints, &res) == 0 && res) {
            memcpy(&s_srv_addr, res->ai_addr, sizeof(s_srv_addr));
            freeaddrinfo(res);
            break;
        }
        ESP_LOGW(TAG, "DNS resolve failed for %s, retrying...", s_cfg.sip_server);
        app_state_set_sip(SIP_STATE_REG_FAILED, s_cfg.sip_user, "DNS Error");
        vTaskDelay(pdMS_TO_TICKS(5000));
    }

    s_sip_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int opt = 1;
    setsockopt(s_sip_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in local = {
        .sin_family = AF_INET,
        .sin_port = htons(SIP_LOCAL_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    bind(s_sip_sock, (struct sockaddr *)&local, sizeof(local));

    struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
    setsockopt(s_sip_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    rand_hex(s_reg_call_id, 12);
    rand_hex(s_reg_tag, 6);
    s_reg_cseq = 1;
    s_registered = false;

    app_state_set_sip(SIP_STATE_REGISTERING, s_cfg.sip_user, s_cfg.sip_server);
    send_register(NULL, false);

    char *rx_buf = malloc(2048);
    int64_t last_dur_update = 0;

    while (s_running) {
        int len = recvfrom(s_sip_sock, rx_buf, 2047, 0, NULL, NULL);
        if (len > 0) {
            rx_buf[len] = '\0';
            xSemaphoreTake(s_dlg_lock, portMAX_DELAY);
            handle_sip_packet(rx_buf);
            xSemaphoreGive(s_dlg_lock);
        }

        int64_t now = esp_timer_get_time();
        // Periodic re-registration every 60s (or retry every 10s if not registered)
        int64_t reg_interval_us = s_registered ? (60LL * 1000000LL) : (10LL * 1000000LL);
        if ((now - s_last_reg_us) >= reg_interval_us) {
            xSemaphoreTake(s_dlg_lock, portMAX_DELAY);
            send_register(NULL, false);
            xSemaphoreGive(s_dlg_lock);
        }

        // Update call duration timer every 1s during active call
        if (s_call_state == CALL_STATE_IN_CALL && (now - last_dur_update) >= 1000000LL) {
            last_dur_update = now;
            uint32_t sec = (uint32_t)((now - s_dlg.call_start_us) / 1000000LL);
            app_state_set_call(CALL_STATE_IN_CALL, s_dlg.peer_display, sec);
        }
    }

    free(rx_buf);
    if (s_sip_sock >= 0) {
        close(s_sip_sock);
        s_sip_sock = -1;
    }
    vTaskDelete(NULL);
}

esp_err_t sip_client_start(void)
{
    if (!s_dlg_lock) {
        s_dlg_lock = xSemaphoreCreateMutex();
    }
    if (s_running) return ESP_OK;
    s_running = true;
    xTaskCreate(sip_task, "sip_task", 8192, NULL, 6, NULL);
    return ESP_OK;
}

void sip_client_stop(void)
{
    s_running = false;
    reset_call_idle();
}

static esp_err_t dial_locked(const char *ext)
{
    if (s_call_state != CALL_STATE_IDLE || !s_registered || !ext || !ext[0]) {
        return ESP_ERR_INVALID_STATE;
    }

    memset(&s_dlg, 0, sizeof(s_dlg));
    s_dlg.is_outgoing = true;
    rand_hex(s_dlg.call_id, 12);
    rand_hex(s_dlg.local_tag, 6);
    s_dlg.cseq = 1;
    strncpy(s_dlg.peer_display, ext, sizeof(s_dlg.peer_display) - 1);
    snprintf(s_dlg.remote_uri, sizeof(s_dlg.remote_uri),
             "sip:%s@%s:%u", ext, s_cfg.sip_server, s_cfg.sip_port);

    s_call_state = CALL_STATE_CALLING_OUT;
    app_state_add_recent(ext, true);
    app_state_set_call(CALL_STATE_CALLING_OUT, s_dlg.peer_display, 0);
    send_outgoing_invite(ext, NULL, false);
    ESP_LOGI(TAG, "Dialing extension %s", ext);
    return ESP_OK;
}

esp_err_t sip_client_dial(const char *ext)
{
    if (!s_dlg_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_dlg_lock, portMAX_DELAY);
    esp_err_t res = dial_locked(ext);
    xSemaphoreGive(s_dlg_lock);
    return res;
}

void sip_client_reject_incoming(void)
{
    if (!s_dlg_lock) return;
    xSemaphoreTake(s_dlg_lock, portMAX_DELAY);
    if (s_call_state == CALL_STATE_RINGING_IN) {
        char to_final[240];
        if (strstr(s_dlg.to_hdr, ";tag=") == NULL) {
            snprintf(to_final, sizeof(to_final), "%s;tag=%s", s_dlg.to_hdr, s_dlg.local_tag);
        } else {
            snprintf(to_final, sizeof(to_final), "%s", s_dlg.to_hdr);
        }
        snprintf(s_sip_tx, sizeof(s_sip_tx),
            "SIP/2.0 486 Busy Here\r\n"
            "Via: %s\r\n"
            "From: %s\r\n"
            "To: %s\r\n"
            "Call-ID: %s\r\n"
            "CSeq: %lu INVITE\r\n"
            "User-Agent: AiPBX-ESP32S3/1.0\r\n"
            "Content-Length: 0\r\n\r\n",
            s_dlg.via_hdr, s_dlg.from_hdr, to_final, s_dlg.call_id, (unsigned long)s_dlg.cseq);
        sip_send(s_sip_tx);
        ESP_LOGI(TAG, "Rejected incoming call from %s", s_dlg.peer_display);
        reset_call_idle();
    }
    xSemaphoreGive(s_dlg_lock);
}

void sip_client_toggle_mute(void)
{
    if (!s_dlg_lock) return;
    xSemaphoreTake(s_dlg_lock, portMAX_DELAY);
    if (s_call_state == CALL_STATE_IN_CALL) {
        s_muted = !s_muted;
        ESP_LOGI(TAG, "Microphone %s", s_muted ? "MUTED" : "UNMUTED");
        app_state_set_muted(s_muted);
    }
    xSemaphoreGive(s_dlg_lock);
}

void sip_client_get_audio_levels(uint8_t *mic_lvl, uint8_t *spk_lvl)
{
    if (mic_lvl) *mic_lvl = s_mic_level;
    if (spk_lvl) *spk_lvl = s_spk_level;
}

void sip_client_button_action(void)
{
    if (!s_dlg_lock) return;
    xSemaphoreTake(s_dlg_lock, portMAX_DELAY);

    if (s_call_state == CALL_STATE_RINGING_IN) {
        answer_incoming_call();
    } else if (s_call_state == CALL_STATE_IN_CALL || s_call_state == CALL_STATE_CALLING_OUT) {
        hangup_current_call();
    } else if (s_call_state == CALL_STATE_IDLE && s_registered && s_cfg.sip_speed_dial[0]) {
        dial_locked(s_cfg.sip_speed_dial);
    }

    xSemaphoreGive(s_dlg_lock);
}
