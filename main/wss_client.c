#include "wss_client.h"
#include "app_config.h"
#include "app_state.h"
#include "audio_hal.h"

#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_transport.h"
#include "esp_transport_ssl.h"
#include "esp_transport_ws.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define TAG "wss_client"

static esp_websocket_client_handle_t s_ws = NULL;
static esp_transport_handle_t s_ssl_transport = NULL;
static esp_transport_handle_t s_ws_transport = NULL;
static SemaphoreHandle_t s_lock = NULL;
static const char *s_alpn_protos[] = {"http/1.1", NULL};
static TaskHandle_t s_housekeeping_task = NULL;
static TaskHandle_t s_audio_tx_task = NULL;
static TaskHandle_t s_audio_rx_task = NULL;
static QueueHandle_t s_rx_queue = NULL;

static app_config_t s_cfg;
static volatile bool s_running = false;
static volatile bool s_connected = false;
static volatile bool s_registered = false;
static volatile call_state_t s_call_state = CALL_STATE_IDLE;
static volatile bool s_muted = false;
static volatile uint8_t s_mic_level = 0;
static volatile uint8_t s_spk_level = 0;

static char s_peer[48] = {0};
static char s_auth_header[96] = {0};
static char s_ext_label[32] = {0};
static int64_t s_call_start_us = 0;

// Static audio buffers to keep task stacks tiny
static int16_t s_rx_pcm[AUDIO_FRAME_SAMPLES];
static uint8_t s_rx_pcma[AUDIO_FRAME_SAMPLES];
static int16_t s_tx_pcm[AUDIO_FRAME_SAMPLES];
static uint8_t s_tx_pcma[AUDIO_FRAME_SAMPLES];

static void send_json(const char *json)
{
    if (!s_ws || !esp_websocket_client_is_connected(s_ws) || !json) return;
    esp_websocket_client_send_text(s_ws, json, (int)strlen(json), pdMS_TO_TICKS(500));
}

static void wss_audio_tx_task(void *arg)
{
    ESP_LOGI(TAG, "WSS audio TX task started (PCMA 160B/20ms)");
    audio_hal_set_pa_enabled(true);
    vTaskDelay(pdMS_TO_TICKS(150)); // Let NS4150B Class-D amp wake cleanly

    while (s_running && s_call_state == CALL_STATE_IN_CALL) {
        int n = audio_hal_read_pcm(s_tx_pcm, AUDIO_FRAME_SAMPLES, 50);
        if (n <= 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        if (s_muted) {
            s_mic_level = 0;
            memset(s_tx_pcma, 0xD5, AUDIO_FRAME_SAMPLES); // G.711 A-law silence
        } else {
            int peak = 0;
            for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
                int v = abs(s_tx_pcm[i]);
                if (v > peak) peak = v;
                s_tx_pcma[i] = g711_linear_to_alaw(s_tx_pcm[i]);
            }
            int lvl = (peak * 100) / 14000;
            if (lvl > 100) lvl = 100;
            s_mic_level = (uint8_t)lvl;
        }
        if (s_ws && esp_websocket_client_is_connected(s_ws)) {
            // Use a generous 2000 ms timeout: esp_websocket_client aborts the entire
            // WebSocket connection on ANY write timeout (wlen == 0)!
            esp_websocket_client_send_bin(s_ws, (const char *)s_tx_pcma,
                                          AUDIO_FRAME_SAMPLES, pdMS_TO_TICKS(2000));
        }
    }

    s_mic_level = 0;
    s_spk_level = 0;
    audio_hal_set_pa_enabled(false);
    s_audio_tx_task = NULL;
    ESP_LOGI(TAG, "WSS audio TX task stopped");
    vTaskDelete(NULL);
}

static void wss_audio_rx_task(void *arg)
{
    ESP_LOGI(TAG, "WSS audio RX task started");
    while (s_running && s_call_state == CALL_STATE_IN_CALL) {
        if (s_rx_queue && xQueueReceive(s_rx_queue, s_rx_pcma, pdMS_TO_TICKS(50)) == pdTRUE) {
            int peak = 0;
            for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
                int16_t s = g711_alaw_to_linear(s_rx_pcma[i]);
                s_rx_pcm[i] = s;
                int v = abs(s);
                if (v > peak) peak = v;
            }
            int lvl = (peak * 100) / 14000;
            if (lvl > 100) lvl = 100;
            s_spk_level = (uint8_t)lvl;
            audio_hal_write_pcm(s_rx_pcm, AUDIO_FRAME_SAMPLES, 50);
        }
    }
    s_spk_level = 0;
    s_audio_rx_task = NULL;
    ESP_LOGI(TAG, "WSS audio RX task stopped");
    vTaskDelete(NULL);
}

static void enter_in_call(const char *peer)
{
    audio_hal_ring_stop();
    char peer_copy[48];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (peer && peer[0]) {
        strncpy(s_peer, peer, sizeof(s_peer) - 1);
        s_peer[sizeof(s_peer) - 1] = '\0';
    }
    strncpy(peer_copy, s_peer, sizeof(peer_copy) - 1);
    peer_copy[sizeof(peer_copy) - 1] = '\0';
    if (s_rx_queue) xQueueReset(s_rx_queue);
    s_call_state = CALL_STATE_IN_CALL;
    s_muted = false;
    s_call_start_us = esp_timer_get_time();
    bool need_rx = (s_audio_rx_task == NULL);
    bool need_tx = (s_audio_tx_task == NULL);
    xSemaphoreGive(s_lock);

    app_state_set_muted(false);
    app_state_set_call(CALL_STATE_IN_CALL, peer_copy, 0);

    if (need_rx) {
        xTaskCreate(wss_audio_rx_task, "wss_aud_rx", 3072, NULL, 5, &s_audio_rx_task);
    }
    if (need_tx) {
        xTaskCreate(wss_audio_tx_task, "wss_aud_tx", 4096, NULL, 5, &s_audio_tx_task);
    }
}

static void end_call_local(bool count_missed)
{
    audio_hal_ring_stop();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool was_ringing = (s_call_state == CALL_STATE_RINGING_IN);
    s_call_state = CALL_STATE_IDLE;
    s_muted = false;
    s_mic_level = 0;
    s_spk_level = 0;
    s_peer[0] = '\0';
    xSemaphoreGive(s_lock);

    if (count_missed && was_ringing) {
        app_state_inc_missed();
    }
    app_state_set_muted(false);
    app_state_set_call(CALL_STATE_IDLE, "", 0);
}

static void handle_text_message(const char *data, int len)
{
    if (!data || len <= 0) return;
    cJSON *root = cJSON_ParseWithLength(data, (size_t)len);
    if (!root) {
        ESP_LOGW(TAG, "Malformed JSON from bridge (%d bytes)", len);
        return;
    }

    const cJSON *jtype = cJSON_GetObjectItem(root, "type");
    const char *type = cJSON_IsString(jtype) ? jtype->valuestring : "";

    if (strcmp(type, "registered") == 0) {
        const cJSON *jext = cJSON_GetObjectItem(root, "ext");
        if (cJSON_IsString(jext) && jext->valuestring[0]) {
            strncpy(s_ext_label, jext->valuestring, sizeof(s_ext_label) - 1);
        }
        s_registered = true;
        ESP_LOGI(TAG, "Cloud WSS REGISTERED as ext '%s'", s_ext_label);
        app_state_set_sip(SIP_STATE_REGISTERED, s_ext_label, "Cloud WSS");
    } else if (strcmp(type, "error") == 0) {
        const cJSON *jmsg = cJSON_GetObjectItem(root, "message");
        const cJSON *jcode = cJSON_GetObjectItem(root, "code");
        const char *msg = cJSON_IsString(jmsg) ? jmsg->valuestring : "Bridge error";
        const char *code = cJSON_IsString(jcode) ? jcode->valuestring : "";
        ESP_LOGE(TAG, "Cloud WSS error [%s]: %s", code, msg);
        if (strcmp(code, "auth_failed") == 0 || strcmp(code, "sip_reg_failed") == 0) {
            s_registered = false;
            app_state_set_sip(SIP_STATE_REG_FAILED, s_ext_label, msg);
        } else if (s_call_state != CALL_STATE_IDLE) {
            end_call_local(false);
        }
    } else if (strcmp(type, "incoming") == 0) {
        const cJSON *jfrom = cJSON_GetObjectItem(root, "from");
        const char *from = (cJSON_IsString(jfrom) && jfrom->valuestring[0])
            ? jfrom->valuestring : "UNKNOWN";
        if (s_call_state != CALL_STATE_IDLE) {
            send_json("{\"type\":\"hangup\",\"reason\":\"busy\"}");
        } else {
            strncpy(s_peer, from, sizeof(s_peer) - 1);
            s_peer[sizeof(s_peer) - 1] = '\0';
            app_state_add_recent(s_peer, false);

            // Refresh live auto-answer setting
            static app_config_t s_live_cfg;
            app_config_get(&s_live_cfg);
            if (s_live_cfg.sip_auto_answer) {
                ESP_LOGI(TAG, "Incoming WSS call from %s -> Auto-Answering", s_peer);
                send_json("{\"type\":\"answer\"}");
                enter_in_call(s_peer);
            } else {
                ESP_LOGI(TAG, "Incoming WSS call from %s", s_peer);
                s_call_state = CALL_STATE_RINGING_IN;
                app_state_set_call(CALL_STATE_RINGING_IN, s_peer, 0);
                audio_hal_ring_start();
            }
        }
    } else if (strcmp(type, "ringing") == 0) {
        if (s_call_state == CALL_STATE_CALLING_OUT) {
            ESP_LOGI(TAG, "Remote ringing (%s)", s_peer);
        }
    } else if (strcmp(type, "connected") == 0) {
        const cJSON *jpeer = cJSON_GetObjectItem(root, "peer");
        const char *peer = cJSON_IsString(jpeer) ? jpeer->valuestring : s_peer;
        ESP_LOGI(TAG, "WSS call connected with %s", peer);
        enter_in_call(peer);
    } else if (strcmp(type, "hangup") == 0) {
        ESP_LOGI(TAG, "Remote hangup received");
        end_call_local(true);
    } else if (strcmp(type, "pong") == 0) {
        // Keepalive acknowledged
    }

    cJSON_Delete(root);
}

static void handle_binary_audio(const uint8_t *data, int len)
{
    // NEVER block inside ws_event_handler (holds esp_websocket_client internal lock)!
    // Enqueue 160-byte PCMA frames non-blockingly for wss_audio_rx_task.
    if (s_call_state != CALL_STATE_IN_CALL || !data || len <= 0 || !s_rx_queue) return;
    int off = 0;
    while (off + AUDIO_FRAME_SAMPLES <= len) {
        if (xQueueSend(s_rx_queue, data + off, 0) != pdTRUE) {
            uint8_t drop[AUDIO_FRAME_SAMPLES];
            xQueueReceive(s_rx_queue, drop, 0);
            xQueueSend(s_rx_queue, data + off, 0);
        }
        off += AUDIO_FRAME_SAMPLES;
    }
}

static void ws_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *ev = (esp_websocket_event_data_t *)event_data;
    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED: {
        s_connected = true;
        s_registered = false;
        ESP_LOGI(TAG, "Connected to Cloud WSS bridge, authenticating...");
        app_state_set_sip(SIP_STATE_REGISTERING, s_ext_label, "WSS Auth...");

        cJSON *auth = cJSON_CreateObject();
        cJSON_AddStringToObject(auth, "type", "auth");
        cJSON_AddStringToObject(auth, "token", s_cfg.wss_token);
        cJSON_AddStringToObject(auth, "ext", s_cfg.sip_user);
        cJSON_AddStringToObject(auth, "codec", "pcma");
        cJSON_AddNumberToObject(auth, "rate", AUDIO_SAMPLE_RATE);
        cJSON_AddNumberToObject(auth, "ptime", AUDIO_FRAME_MS);
        cJSON_AddStringToObject(auth, "fw", "esp-sip-client");
        char *txt = cJSON_PrintUnformatted(auth);
        cJSON_Delete(auth);
        if (txt) {
            send_json(txt);
            free(txt);
        }
        break;
    }
    case WEBSOCKET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Disconnected from Cloud WSS bridge");
        s_connected = false;
        s_registered = false;
        if (s_call_state != CALL_STATE_IDLE) {
            end_call_local(false);
        }
        if (s_running) {
            app_state_set_sip(SIP_STATE_REGISTERING, s_ext_label, "Reconnecting...");
        }
        break;
    case WEBSOCKET_EVENT_DATA:
        if (ev->op_code == WS_TRANSPORT_OPCODES_TEXT) {
            handle_text_message(ev->data_ptr, ev->data_len);
        } else if (ev->op_code == WS_TRANSPORT_OPCODES_BINARY) {
            handle_binary_audio((const uint8_t *)ev->data_ptr, ev->data_len);
        }
        break;
    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGE(TAG, "Cloud WSS transport error");
        break;
    default:
        break;
    }
}

static void wss_housekeeping_task(void *arg)
{
    int64_t last_ping_us = esp_timer_get_time();
    while (s_running) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        int64_t now = esp_timer_get_time();

        if (s_call_state == CALL_STATE_IN_CALL) {
            uint32_t dur = (uint32_t)((now - s_call_start_us) / 1000000LL);
            app_state_set_call(CALL_STATE_IN_CALL, s_peer, dur);
        }

        if (s_connected && (now - last_ping_us) >= 25000000LL) {
            last_ping_us = now;
            send_json("{\"type\":\"ping\"}");
        }
    }
    s_housekeeping_task = NULL;
    vTaskDelete(NULL);
}

static void cleanup_transports(void)
{
    if (s_ws_transport) {
        esp_transport_destroy(s_ws_transport);
        s_ws_transport = NULL;
    }
    if (s_ssl_transport) {
        esp_transport_destroy(s_ssl_transport);
        s_ssl_transport = NULL;
    }
}

esp_err_t wss_client_start(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_rx_queue) s_rx_queue = xQueueCreate(8, AUDIO_FRAME_SAMPLES);
    if (s_running) wss_client_stop();

    app_config_get(&s_cfg);
    if (!app_config_has_wss(&s_cfg)) {
        ESP_LOGW(TAG, "Cloud WSS not configured (URL or token missing)");
        app_state_set_sip(SIP_STATE_UNCONFIGURED, "", "WSS Not Set");
        return ESP_OK;
    }

    strncpy(s_ext_label, s_cfg.sip_user[0] ? s_cfg.sip_user : "CLOUD", sizeof(s_ext_label) - 1);
    s_ext_label[sizeof(s_ext_label) - 1] = '\0';
    snprintf(s_auth_header, sizeof(s_auth_header), "Authorization: Bearer %s\r\n", s_cfg.wss_token);

    esp_websocket_client_config_t ws_cfg = {
        .uri = s_cfg.wss_url,
        .headers = s_auth_header,
        .buffer_size = 2048,
        .task_stack = 6144,
        .reconnect_timeout_ms = 5000,
        .network_timeout_ms = 10000,
        .ping_interval_sec = 20,
        .pingpong_timeout_sec = 30,
        .disable_pingpong_discon = true,
        .keep_alive_enable = true,
        .keep_alive_idle = 15,
        .keep_alive_interval = 5,
        .keep_alive_count = 3,
    };

    if (strncmp(s_cfg.wss_url, "wss://", 6) == 0) {
        // Build custom SSL+WS transport so we advertise TLS ALPN "http/1.1"
        // (required by Nginx stream multiplexers sharing port 443 with TURNS/coturn)
        s_ssl_transport = esp_transport_ssl_init();
        if (!s_ssl_transport) {
            ESP_LOGE(TAG, "Failed to init SSL transport");
            app_state_set_sip(SIP_STATE_REG_FAILED, s_ext_label, "SSL Init Fail");
            return ESP_FAIL;
        }
        esp_transport_set_default_port(s_ssl_transport, 443);
        esp_transport_ssl_set_alpn_protocol(s_ssl_transport, s_alpn_protos);
        esp_transport_keep_alive_t ka = {
            .keep_alive_enable = true,
            .keep_alive_idle = 15,
            .keep_alive_interval = 5,
            .keep_alive_count = 3,
        };
        esp_transport_ssl_set_keep_alive(s_ssl_transport, &ka);
        if (s_cfg.wss_insecure) {
            esp_transport_ssl_skip_common_name_check(s_ssl_transport);
        } else {
            esp_transport_ssl_crt_bundle_attach(s_ssl_transport, esp_crt_bundle_attach);
        }

        s_ws_transport = esp_transport_ws_init(s_ssl_transport);
        if (!s_ws_transport) {
            esp_transport_destroy(s_ssl_transport);
            s_ssl_transport = NULL;
            ESP_LOGE(TAG, "Failed to init WS transport");
            app_state_set_sip(SIP_STATE_REG_FAILED, s_ext_label, "WS Init Fail");
            return ESP_FAIL;
        }
        esp_transport_set_default_port(s_ws_transport, 443);

        // Extract path from wss://host[:port]/path
        const char *path = strchr(s_cfg.wss_url + 6, '/');
        if (!path || !path[0]) path = "/";
        esp_transport_ws_config_t ws_tcfg = {
            .ws_path = path,
            .headers = s_auth_header,
            .propagate_control_frames = true,
        };
        esp_transport_ws_set_config(s_ws_transport, &ws_tcfg);
        ws_cfg.ext_transport = s_ws_transport;
    }

    s_ws = esp_websocket_client_init(&ws_cfg);
    if (!s_ws) {
        cleanup_transports();
        ESP_LOGE(TAG, "Failed to init WebSocket client");
        app_state_set_sip(SIP_STATE_REG_FAILED, s_ext_label, "WS Init Fail");
        return ESP_FAIL;
    }

    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);

    s_running = true;
    s_connected = false;
    s_registered = false;
    s_call_state = CALL_STATE_IDLE;
    app_state_set_sip(SIP_STATE_REGISTERING, s_ext_label, "Connecting WSS");

    esp_err_t err = esp_websocket_client_start(s_ws);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start WebSocket client: %s", esp_err_to_name(err));
        esp_websocket_client_destroy(s_ws);
        s_ws = NULL;
        cleanup_transports();
        s_running = false;
        app_state_set_sip(SIP_STATE_REG_FAILED, s_ext_label, "WS Start Fail");
        return err;
    }

    xTaskCreate(wss_housekeeping_task, "wss_keepalive", 3072, NULL, 4, &s_housekeeping_task);
    ESP_LOGI(TAG, "Cloud WSS client started -> %s", s_cfg.wss_url);
    return ESP_OK;
}

void wss_client_stop(void)
{
    s_running = false;
    end_call_local(false);
    if (s_ws) {
        esp_websocket_client_stop(s_ws);
        esp_websocket_client_destroy(s_ws);
        s_ws = NULL;
    }
    cleanup_transports();
    s_connected = false;
    s_registered = false;
    for (int i = 0; i < 30 && (s_housekeeping_task || s_audio_tx_task || s_audio_rx_task); i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void wss_client_dial(const char *number)
{
    if (!s_registered || !number || !number[0] || !s_lock) return;
    char peer_copy[48];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_call_state != CALL_STATE_IDLE) {
        xSemaphoreGive(s_lock);
        return;
    }
    strncpy(s_peer, number, sizeof(s_peer) - 1);
    s_peer[sizeof(s_peer) - 1] = '\0';
    strncpy(peer_copy, s_peer, sizeof(peer_copy) - 1);
    peer_copy[sizeof(peer_copy) - 1] = '\0';
    s_call_state = CALL_STATE_CALLING_OUT;
    xSemaphoreGive(s_lock);

    app_state_add_recent(peer_copy, true);
    app_state_set_call(CALL_STATE_CALLING_OUT, peer_copy, 0);

    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "type", "dial");
    cJSON_AddStringToObject(msg, "to", peer_copy);
    char *txt = cJSON_PrintUnformatted(msg);
    cJSON_Delete(msg);
    if (txt) {
        send_json(txt);
        free(txt);
    }
    ESP_LOGI(TAG, "Dialing '%s' via Cloud WSS", peer_copy);
}

void wss_client_answer(void)
{
    if (!s_lock) return;
    char peer_copy[48];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_call_state != CALL_STATE_RINGING_IN) {
        xSemaphoreGive(s_lock);
        return;
    }
    strncpy(peer_copy, s_peer, sizeof(peer_copy) - 1);
    peer_copy[sizeof(peer_copy) - 1] = '\0';
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Answering incoming Cloud WSS call from %s", peer_copy);
    send_json("{\"type\":\"answer\"}");
    enter_in_call(peer_copy);
}

void wss_client_hangup(void)
{
    if (s_call_state == CALL_STATE_IDLE) return;
    ESP_LOGI(TAG, "Hanging up Cloud WSS call");
    send_json("{\"type\":\"hangup\",\"reason\":\"user\"}");
    end_call_local(false);
}

void wss_client_toggle_mute(void)
{
    if (s_call_state != CALL_STATE_IN_CALL) return;
    s_muted = !s_muted;
    app_state_set_muted(s_muted);
    ESP_LOGI(TAG, "WSS call %s", s_muted ? "MUTED" : "UNMUTED");
}

void wss_client_get_audio_levels(uint8_t *mic_level, uint8_t *spk_level)
{
    if (mic_level) *mic_level = s_mic_level;
    if (spk_level) *spk_level = s_spk_level;
}
