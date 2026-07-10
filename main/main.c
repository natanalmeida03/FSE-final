/*
 * Assistente de voz ESP32-S3 — mic do celular via WebSocket
 * Versao HTTP (sem TLS) + AUTOMACAO POR VOZ controlando o LED RGB da placa
 * (WS2812 enderecavel, via componente led_strip/RMT)
 *
 * Dependencia (rodar UMA vez na pasta do projeto):
 *   idf.py add-dependency "espressif/led_strip^2.5.5"
 *
 * Fluxo:
 *   [botao fisico OU botao na pagina] -> celular grava (MediaRecorder)
 *   -> audio chega em chunks binarios via WS -> buffer em PSRAM
 *   -> Whisper (multipart/form-data) -> DeepSeek (JSON estruturado)
 *   -> ESP32 executa a acao (ex: led_on/led_off) e mostra a resposta no LCD
 *
 * LED: apagado = ocioso | aceso = ouvindo | piscando = processando
 *      Em repouso (ocioso), o LED obedece ao ultimo comando de voz.
 *
 * IMPORTANTE (IDF v5.3): o limite de headers e via Kconfig, nao via struct.
 * No sdkconfig (ou menuconfig -> Component config -> HTTP Server):
 *   CONFIG_HTTPD_MAX_REQ_HDR_LEN=2048
 *   CONFIG_HTTPD_MAX_URI_LEN=512
 */
#include <string.h>
#include <stdlib.h>
#include <sys/param.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "cJSON.h"
#include "led_strip.h"
#include "lcd1602.h"

/* ============================ CONFIGURACAO ============================ */
#define WIFI_SSID           "XXXXXXXXXXXXXXXXX"
#define WIFI_PASS           "XXXXXXXXXXXXXXXX"

#define WHISPER_URL         "https://api.openai.com/v1/audio/transcriptions"
#define WHISPER_API_KEY     "XX
#define WHISPER_MODEL       "whisper-1"

#define DEEPSEEK_URL        "https://api.deepseek.com/chat/completions"
#define DEEPSEEK_API_KEY    "sXXX"
#define DEEPSEEK_MODEL      "deepseek-chat"


#define DEEPSEEK_SYSTEM \
    "Voce e um assistente de voz util que tambem controla dispositivos. " \
    "Responda SOMENTE com JSON valido, sem markdown, no formato: " \
    "{\"action\":\"<acao>\",\"reply\":\"<resposta>\",\"r\":0,\"g\":0,\"b\":0}. " \
    "Acoes: \"led_on\" (ligar o LED/luz, branco), \"led_off\" (desligar), " \
    "\"led_color\" (mudar a cor: preencha r,g,b de 0 a 255), " \
    "\"none\" (qualquer outra pergunta). " \
    "REGRA IMPORTANTE: quando a acao for \"none\", responda a pergunta de " \
    "forma correta, direta e completa no campo reply, como um assistente " \
    "normal — nunca diga que nao sabe se a pergunta tem resposta. " \
    "O reply deve ser curto (ate 60 caracteres), em portugues, sem acentos. " \
    "Exemplos: " \
    "'acende a luz' -> {\"action\":\"led_on\",\"reply\":\"LED ligado\",\"r\":0,\"g\":0,\"b\":0} ; " \
    "'deixa o led vermelho' -> {\"action\":\"led_color\",\"reply\":\"LED vermelho\",\"r\":255,\"g\":0,\"b\":0} ; " \
    "'quanto e 50 vezes 7' -> {\"action\":\"none\",\"reply\":\"350\",\"r\":0,\"g\":0,\"b\":0} ; " \
    "'qual a capital da Franca' -> {\"action\":\"none\",\"reply\":\"Paris\",\"r\":0,\"g\":0,\"b\":0}"

#define PIN_LED             GPIO_NUM_4      /* LED de STATUS (externo, comum) */
#define PIN_LED_RGB         GPIO_NUM_48     /* LED RGB da placa: 48 no DevKitC-1 v1.0; 38 na v1.1 */
#define RGB_BRIGHT          40              /* brilho do "ligado" por voz (0-255) */
#define PIN_BUTTON          GPIO_NUM_0      /* botao BOOT do devkit; troque se usar botao externo */
/* LCD HD44780 em modo 4 bits (RW do LCD vai direto no GND) */
#define PIN_LCD_RS          GPIO_NUM_15
#define PIN_LCD_E           GPIO_NUM_16
#define PIN_LCD_D4          GPIO_NUM_17
#define PIN_LCD_D5          GPIO_NUM_18
#define PIN_LCD_D6          GPIO_NUM_8
#define PIN_LCD_D7          GPIO_NUM_9

#define AUDIO_BUF_MAX       (1024 * 1024)   /* 1 MB em PSRAM: ~5 min de opus 24 kbps */
#define MAX_WS_CLIENTS      4
#define API_RESP_MAX        (16 * 1024)
/* ====================================================================== */

static const char *TAG = "voz";

typedef enum { ST_IDLE, ST_LISTENING, ST_PROCESSING } app_state_t;

static volatile app_state_t s_state = ST_IDLE;
static led_strip_handle_t s_rgb = NULL;     /* LED RGB da placa (WS2812) */
static httpd_handle_t s_server = NULL;
static int s_ws_fds[MAX_WS_CLIENTS];
static SemaphoreHandle_t s_ws_fds_mux;
static SemaphoreHandle_t s_process_sem;
static QueueHandle_t s_btn_queue;

static uint8_t *s_audio_buf = NULL;         /* PSRAM */
static size_t   s_audio_len = 0;
static char     s_audio_mime[64] = "audio/webm";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");

/* ----------------------------- Estado/LED ----------------------------- */

static void set_state(app_state_t st)
{
    s_state = st;
    ESP_LOGI(TAG, "estado -> %s",
             st == ST_IDLE ? "OCIOSO" : st == ST_LISTENING ? "OUVINDO" : "PROCESSANDO");
}

static void led_task(void *arg)
{
    bool on = false;
    while (true) {
        switch (s_state) {
        case ST_IDLE:       gpio_set_level(PIN_LED, 0); on = false; break;
        case ST_LISTENING:  gpio_set_level(PIN_LED, 1); on = true;  break;
        case ST_PROCESSING: on = !on; gpio_set_level(PIN_LED, on);  break;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

/* ------------------------- LED RGB da placa --------------------------- */

static void rgb_init(void)
{
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = PIN_LED_RGB,
        .max_leds = 1,
    };
    led_strip_rmt_config_t rmt_cfg = {
        .resolution_hz = 10 * 1000 * 1000,   /* 10 MHz */
    };
    if (led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_rgb) == ESP_OK) {
        led_strip_clear(s_rgb);
        ESP_LOGI(TAG, "LED RGB ok (GPIO %d)", PIN_LED_RGB);
    } else {
        ESP_LOGE(TAG, "falha ao iniciar LED RGB");
    }
}

static void rgb_set(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_rgb) return;
    if (r == 0 && g == 0 && b == 0) {
        led_strip_clear(s_rgb);
    } else {
        led_strip_set_pixel(s_rgb, 0, r, g, b);
        led_strip_refresh(s_rgb);
    }
}

/* --------------------------- WebSocket utils -------------------------- */

static void ws_track_fd(int fd)
{
    xSemaphoreTake(s_ws_fds_mux, portMAX_DELAY);
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] == fd) goto out;
    }
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] < 0) { s_ws_fds[i] = fd; break; }
    }
out:
    xSemaphoreGive(s_ws_fds_mux);
}

static void ws_untrack_fd(int fd)
{
    xSemaphoreTake(s_ws_fds_mux, portMAX_DELAY);
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] == fd) s_ws_fds[i] = -1;
    }
    xSemaphoreGive(s_ws_fds_mux);
}

typedef struct {
    int fd;
    char *msg;      /* heap; liberado no callback */
} ws_async_t;

static void ws_async_send_cb(void *arg)
{
    ws_async_t *a = (ws_async_t *)arg;
    httpd_ws_frame_t frame = {
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)a->msg,
        .len = strlen(a->msg),
    };
    if (httpd_ws_send_frame_async(s_server, a->fd, &frame) != ESP_OK) {
        ws_untrack_fd(a->fd);
    }
    free(a->msg);
    free(a);
}

/* Envia um JSON de texto para todos os clientes WS conectados */
static void ws_broadcast(const char *json)
{
    if (!s_server) return;
    xSemaphoreTake(s_ws_fds_mux, portMAX_DELAY);
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        int fd = s_ws_fds[i];
        if (fd < 0) continue;
        ws_async_t *a = malloc(sizeof(ws_async_t));
        if (!a) continue;
        a->fd = fd;
        a->msg = strdup(json);
        if (!a->msg || httpd_queue_work(s_server, ws_async_send_cb, a) != ESP_OK) {
            free(a->msg);
            free(a);
        }
    }
    xSemaphoreGive(s_ws_fds_mux);
}

static void ws_broadcast_event(const char *type, const char *text)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "type", type);
    if (text) cJSON_AddStringToObject(j, "text", text);
    char *s = cJSON_PrintUnformatted(j);
    if (s) { ws_broadcast(s); free(s); }
    cJSON_Delete(j);
}

/* ------------------------ Handlers HTTP e WS -------------------------- */

static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

static void handle_ws_text(const char *payload)
{
    cJSON *j = cJSON_Parse(payload);
    if (!j) return;
    const cJSON *type = cJSON_GetObjectItem(j, "type");
    if (!cJSON_IsString(type)) { cJSON_Delete(j); return; }

    if (strcmp(type->valuestring, "recording_started") == 0) {
        /* usuario iniciou pela pagina web: so atualiza LED/LCD */
        set_state(ST_LISTENING);
        lcd_show("Ouvindo...");
    } else if (strcmp(type->valuestring, "audio_start") == 0) {
        const cJSON *mime = cJSON_GetObjectItem(j, "mime");
        if (cJSON_IsString(mime)) {
            strlcpy(s_audio_mime, mime->valuestring, sizeof(s_audio_mime));
        }
        s_audio_len = 0;
    } else if (strcmp(type->valuestring, "audio_end") == 0) {
        ESP_LOGI(TAG, "audio recebido: %u bytes (%s)", (unsigned)s_audio_len, s_audio_mime);
        if (s_audio_len > 0) {
            set_state(ST_PROCESSING);
            lcd_show("Processando...");
            xSemaphoreGive(s_process_sem);
        } else {
            set_state(ST_IDLE);
        }
    } else if (strcmp(type->valuestring, "recording_cancelled") == 0) {
        s_audio_len = 0;
        set_state(ST_IDLE);
        lcd_show("Pronto");
    }
    cJSON_Delete(j);
}

static esp_err_t ws_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {          /* handshake concluido */
        int fd = httpd_req_to_sockfd(req);
        ws_track_fd(fd);
        ESP_LOGI(TAG, "cliente WS conectado (fd=%d)", fd);
        return ESP_OK;
    }

    /* 1a chamada com max_len=0 descobre o tamanho do frame */
    httpd_ws_frame_t frame = { 0 };
    esp_err_t ret = httpd_ws_recv_frame(req, &frame, 0);
    if (ret != ESP_OK) return ret;

    if (frame.type == HTTPD_WS_TYPE_CLOSE) {
        ws_untrack_fd(httpd_req_to_sockfd(req));
        return ESP_OK;
    }

    if (frame.type == HTTPD_WS_TYPE_BINARY) {
        /* recebe direto no buffer de audio em PSRAM (sem copia intermediaria) */
        if (s_audio_len + frame.len > AUDIO_BUF_MAX) {
            ESP_LOGE(TAG, "buffer de audio estourou, descartando gravacao");
            s_audio_len = 0;
            return ESP_FAIL;
        }
        frame.payload = s_audio_buf + s_audio_len;
        ret = httpd_ws_recv_frame(req, &frame, frame.len);
        if (ret == ESP_OK) s_audio_len += frame.len;
        return ret;
    }

    if (frame.type == HTTPD_WS_TYPE_TEXT && frame.len < 512) {
        char buf[512] = { 0 };
        frame.payload = (uint8_t *)buf;
        ret = httpd_ws_recv_frame(req, &frame, frame.len);
        if (ret == ESP_OK) handle_ws_text(buf);
        return ret;
    }
    return ESP_OK;
}

static httpd_handle_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.max_open_sockets = MAX_WS_CLIENTS + 2;
    config.lru_purge_enable = true;
    /* limites de header/URI: no IDF 5.3 sao Kconfig, ver comentario no topo */

    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &config));

    httpd_uri_t root = { .uri = "/",   .method = HTTP_GET, .handler = root_get_handler };
    httpd_uri_t ws   = { .uri = "/ws", .method = HTTP_GET, .handler = ws_handler,
                         .is_websocket = true };
    httpd_register_uri_handler(server, &root);
    httpd_register_uri_handler(server, &ws);
    return server;
}

/* ---------------------- Cliente HTTP: helpers ------------------------- */

/* Le o corpo da resposta para um buffer heap (caller libera). */
static char *http_read_response(esp_http_client_handle_t client, int64_t content_len)
{
    size_t cap = (content_len > 0 && content_len < API_RESP_MAX) ? content_len + 1
                                                                 : API_RESP_MAX;
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return NULL;
    size_t total = 0;
    while (total < cap - 1) {
        int r = esp_http_client_read(client, buf + total, cap - 1 - total);
        if (r <= 0) break;
        total += r;
    }
    buf[total] = '\0';
    return buf;
}

/* ------------------------- Whisper (multipart) ------------------------ */

#define MP_BOUNDARY "----esp32voiceboundary7423"

static esp_err_t whisper_transcribe(const uint8_t *audio, size_t audio_len,
                                    const char *mime, char *text_out, size_t text_max)
{
    /* extensao do arquivo conforme o codec que o navegador usou */
    const char *ext = strstr(mime, "mp4") ? "mp4" :
                      strstr(mime, "ogg") ? "ogg" : "webm";

    char head[512];
    int head_len = snprintf(head, sizeof(head),
        "--" MP_BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"model\"\r\n\r\n"
        WHISPER_MODEL "\r\n"
        "--" MP_BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"language\"\r\n\r\n"
        "pt\r\n"
        "--" MP_BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"audio.%s\"\r\n"
        "Content-Type: %s\r\n\r\n", ext, mime);
    const char *tail = "\r\n--" MP_BOUNDARY "--\r\n";
    int tail_len = strlen(tail);

    esp_http_client_config_t cfg = {
        .url = WHISPER_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 30000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_FAIL;

    esp_err_t err = ESP_FAIL;
    char *resp = NULL;

    esp_http_client_set_header(client, "Authorization", "Bearer " WHISPER_API_KEY);
    esp_http_client_set_header(client, "Content-Type",
                               "multipart/form-data; boundary=" MP_BOUNDARY);

    size_t total = head_len + audio_len + tail_len;
    if (esp_http_client_open(client, total) != ESP_OK) goto cleanup;

    if (esp_http_client_write(client, head, head_len) < 0) goto cleanup;
    /* envia o audio em fatias para nao segurar a task */
    for (size_t off = 0; off < audio_len; ) {
        size_t chunk = MIN(audio_len - off, (size_t)4096);
        int w = esp_http_client_write(client, (const char *)audio + off, chunk);
        if (w < 0) goto cleanup;
        off += w;
    }
    if (esp_http_client_write(client, tail, tail_len) < 0) goto cleanup;

    int64_t clen = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    resp = http_read_response(client, clen);
    ESP_LOGI(TAG, "whisper status=%d", status);
    if (!resp) goto cleanup;
    if (status != 200) {
        ESP_LOGE(TAG, "whisper erro: %s", resp);
        goto cleanup;
    }

    cJSON *j = cJSON_Parse(resp);
    if (j) {
        const cJSON *text = cJSON_GetObjectItem(j, "text");
        if (cJSON_IsString(text)) {
            strlcpy(text_out, text->valuestring, text_max);
            err = ESP_OK;
        }
        cJSON_Delete(j);
    }

cleanup:
    free(resp);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return err;
}

/* ----------------------------- DeepSeek ------------------------------- */

static esp_err_t deepseek_ask(const char *prompt, char *reply_out, size_t reply_max)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", DEEPSEEK_MODEL);
    cJSON_AddBoolToObject(root, "stream", false);
    cJSON *msgs = cJSON_AddArrayToObject(root, "messages");
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content", DEEPSEEK_SYSTEM);
    cJSON *usr = cJSON_CreateObject();
    cJSON_AddStringToObject(usr, "role", "user");
    cJSON_AddStringToObject(usr, "content", prompt);
    cJSON_AddItemToArray(msgs, sys);
    cJSON_AddItemToArray(msgs, usr);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return ESP_FAIL;

    esp_http_client_config_t cfg = {
        .url = DEEPSEEK_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 30000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    esp_err_t err = ESP_FAIL;
    char *resp = NULL;
    if (!client) { free(body); return ESP_FAIL; }

    esp_http_client_set_header(client, "Authorization", "Bearer " DEEPSEEK_API_KEY);
    esp_http_client_set_header(client, "Content-Type", "application/json");

    if (esp_http_client_open(client, strlen(body)) != ESP_OK) goto cleanup;
    if (esp_http_client_write(client, body, strlen(body)) < 0) goto cleanup;

    int64_t clen = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    resp = http_read_response(client, clen);
    ESP_LOGI(TAG, "deepseek status=%d", status);
    if (!resp || status != 200) {
        if (resp) ESP_LOGE(TAG, "deepseek erro: %s", resp);
        goto cleanup;
    }

    cJSON *j = cJSON_Parse(resp);
    if (j) {
        const cJSON *choices = cJSON_GetObjectItem(j, "choices");
        const cJSON *c0 = cJSON_GetArrayItem(choices, 0);
        const cJSON *msg = c0 ? cJSON_GetObjectItem(c0, "message") : NULL;
        const cJSON *content = msg ? cJSON_GetObjectItem(msg, "content") : NULL;
        if (cJSON_IsString(content)) {
            strlcpy(reply_out, content->valuestring, reply_max);
            err = ESP_OK;
        }
        cJSON_Delete(j);
    }

cleanup:
    free(body);
    free(resp);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return err;
}

/* --------------------- Automacao: executa a acao ---------------------- */
/* Recebe a resposta bruta do DeepSeek, extrai {"action","reply"}, executa
 * a acao e devolve o texto a exibir. Se nao vier JSON valido, mostra cru. */
static const char *execute_command(char *raw)
{
    ESP_LOGI(TAG, "resposta bruta: %s", raw);

    /* modelo as vezes embrulha em ```json ... ``` — pega so o {...} */
    char *json_start = strchr(raw, '{');
    char *json_end   = strrchr(raw, '}');
    if (!json_start || !json_end || json_end <= json_start) return raw;

    json_end[1] = '\0';
    cJSON *j = cJSON_Parse(json_start);
    if (!j) return raw;

    static char shown[256];
    strlcpy(shown, raw, sizeof(shown));      /* fallback */

    const cJSON *action = cJSON_GetObjectItem(j, "action");
    const cJSON *rtext  = cJSON_GetObjectItem(j, "reply");

    if (cJSON_IsString(action)) {
        if (strcmp(action->valuestring, "led_on") == 0) {
            rgb_set(RGB_BRIGHT, RGB_BRIGHT, RGB_BRIGHT);        /* branco */
            ESP_LOGI(TAG, "acao: LED RGB ligado por voz");
        } else if (strcmp(action->valuestring, "led_off") == 0) {
            rgb_set(0, 0, 0);
            ESP_LOGI(TAG, "acao: LED RGB desligado por voz");
        } else if (strcmp(action->valuestring, "led_color") == 0) {
            const cJSON *r = cJSON_GetObjectItem(j, "r");
            const cJSON *g = cJSON_GetObjectItem(j, "g");
            const cJSON *b = cJSON_GetObjectItem(j, "b");
            uint8_t rv = cJSON_IsNumber(r) ? (uint8_t)r->valueint : 0;
            uint8_t gv = cJSON_IsNumber(g) ? (uint8_t)g->valueint : 0;
            uint8_t bv = cJSON_IsNumber(b) ? (uint8_t)b->valueint : 0;
            rgb_set(rv, gv, bv);
            ESP_LOGI(TAG, "acao: LED RGB cor (%u,%u,%u)", rv, gv, bv);
        }
        /* para novos dispositivos: adicione mais else-if aqui
         * (ex: "rele_on" -> gpio_set_level(PIN_RELE, 1)) e ensine a
         * acao nova no DEEPSEEK_SYSTEM */
    }
    if (cJSON_IsString(rtext)) {
        strlcpy(shown, rtext->valuestring, sizeof(shown));
    }
    cJSON_Delete(j);
    return shown;
}

/* ----------------------- Task de processamento ------------------------ */

static void process_task(void *arg)
{
    static char transcript[1024];
    static char reply[1024];

    while (true) {
        xSemaphoreTake(s_process_sem, portMAX_DELAY);

        if (whisper_transcribe(s_audio_buf, s_audio_len, s_audio_mime,
                               transcript, sizeof(transcript)) != ESP_OK) {
            lcd_show("Erro: Whisper");
            ws_broadcast_event("error", "Falha na transcricao");
            set_state(ST_IDLE);
            continue;
        }
        ESP_LOGI(TAG, "transcricao: %s", transcript);
        ws_broadcast_event("transcript", transcript);

        if (deepseek_ask(transcript, reply, sizeof(reply)) != ESP_OK) {
            lcd_show("Erro: DeepSeek");
            ws_broadcast_event("error", "Falha no DeepSeek");
            set_state(ST_IDLE);
            continue;
        }

        const char *shown = execute_command(reply);   /* executa acao + texto */
        lcd_show(shown);
        ws_broadcast_event("reply", shown);
        set_state(ST_IDLE);
    }
}

/* --------------------------- Botao fisico ----------------------------- */

static void IRAM_ATTR button_isr(void *arg)
{
    uint32_t evt = 1;
    xQueueSendFromISR(s_btn_queue, &evt, NULL);
}

static void button_task(void *arg)
{
    uint32_t evt;
    TickType_t last = 0;
    while (true) {
        if (xQueueReceive(s_btn_queue, &evt, portMAX_DELAY)) {
            TickType_t now = xTaskGetTickCount();
            if (now - last < pdMS_TO_TICKS(400)) continue;   /* debounce */
            last = now;
            if (s_state != ST_IDLE) continue;                /* ignora se ocupado */
            ESP_LOGI(TAG, "botao fisico: pedindo gravacao ao celular");
            set_state(ST_LISTENING);
            lcd_show("Ouvindo...");
            ws_broadcast_event("start_recording", NULL);
        }
    }
}

/* ------------------------------ Wi-Fi --------------------------------- */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi caiu, reconectando...");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        char line[32];
        snprintf(line, sizeof(line), IPSTR, IP2STR(&e->ip_info.ip));
        ESP_LOGI(TAG, "IP: %s — abra http://%s no celular", line, line);
        char msg[40];
        snprintf(msg, sizeof(msg), "%s Pronto", line);
        lcd_show(msg);
        if (!s_server) s_server = start_webserver();
    }
}

static void wifi_init_sta(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL);

    wifi_config_t wc = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
}

/* ------------------------------- main --------------------------------- */

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    /* buffer de audio em PSRAM */
    s_audio_buf = heap_caps_malloc(AUDIO_BUF_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    assert(s_audio_buf);

    s_ws_fds_mux = xSemaphoreCreateMutex();
    s_process_sem = xSemaphoreCreateBinary();
    s_btn_queue = xQueueCreate(4, sizeof(uint32_t));
    for (int i = 0; i < MAX_WS_CLIENTS; i++) s_ws_fds[i] = -1;

    /* GPIOs */
    gpio_config_t led_cfg = {
        .pin_bit_mask = 1ULL << PIN_LED,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&led_cfg);
    gpio_config_t btn_cfg = {
        .pin_bit_mask = 1ULL << PIN_BUTTON,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    gpio_config(&btn_cfg);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(PIN_BUTTON, button_isr, NULL);

    /* LED RGB da placa (WS2812 via RMT) */
    rgb_init();

    /* LCD */
    if (lcd_init(PIN_LCD_RS, PIN_LCD_E, PIN_LCD_D4,
                 PIN_LCD_D5, PIN_LCD_D6, PIN_LCD_D7) == ESP_OK) {
        lcd_show("Conectando WiFi");
    }

    /* Tasks */
    xTaskCreate(led_task, "led", 2048, NULL, 3, NULL);
    xTaskCreate(button_task, "button", 4096, NULL, 5, NULL);
    /* HTTPS para 2 APIs: stack folgada. Task roda com dados em PSRAM. */
    xTaskCreate(process_task, "process", 10240, NULL, 4, NULL);

    wifi_init_sta();
}
