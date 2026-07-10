# Assistente de voz ESP32-S3 — microfone do celular via WebSocket

Evolução do protótipo: o INMP441 sai, o microfone do celular entra (via página
web servida pelo próprio ESP32), e o buzzer vira um LED de estado.

```
[botão físico]──┐                        ┌──> Whisper API (transcrição)
                ├─> ESP32-S3 ── Wi-Fi ───┤
[botão na web]──┘   │  ▲                 └──> DeepSeek API (resposta)
                    │  │ áudio (WS binário)         │
   LED + LCD <──────┘  └──── celular (navegador) <──┘ (transcript/reply via WS)
```

## Estados do LED
| Estado      | LED       |
|-------------|-----------|
| Ocioso      | apagado   |
| Ouvindo     | aceso     |
| Processando | piscando  |

## Hardware (ajuste em `main.c`)
| Sinal        | GPIO padrão |
|--------------|-------------|
| LED          | 4           |
| Botão        | 0 (BOOT)    |
| LCD SDA      | 8           |
| LCD SCL      | 9           |
| LCD I2C addr | 0x27 (PCF8574; alguns backpacks usam 0x3F) |

## Build (Fedora, ESP-IDF v5.3)
```bash
# 1. edite WIFI_SSID/WIFI_PASS e as chaves de API no topo de main/main.c
idf.py set-target esp32s3
idf.py build flash monitor
```
O IP aparece no monitor serial **e no LCD**. Abra `http://<ip>` no celular
(mesma rede Wi-Fi).

## ⚠️ Gotcha nº 1: getUserMedia exige "contexto seguro"

Navegadores **bloqueiam o microfone em páginas HTTP** servidas por IP local
(só liberam em HTTPS ou `localhost`). Este é o maior risco real do projeto —
não é RAM nem flash. Opções, da mais simples à mais robusta:

1. **Chrome/Android (recomendado p/ começar):** abra
   `chrome://flags/#unsafely-treat-insecure-origin-as-secure`, adicione
   `http://<ip-do-esp32>`, reinicie o Chrome. Funciona 100% e é o caminho
   que este código assume.
2. **HTTPS no ESP32:** trocar `esp_http_server` por `esp_https_server` com
   certificado self-signed (o WS vira `wss://`). Funciona no iOS Safari
   também (que não tem a flag acima), mas o usuário precisa aceitar o aviso
   de certificado. Custa ~45 kB de RAM por conexão TLS — tranquilo com PSRAM.
3. Firefox Android pergunta a permissão mesmo em HTTP em algumas versões —
   não conte com isso.

A página detecta o bloqueio e mostra a instrução da flag na tela.

## Protocolo WebSocket (`/ws`)

| Direção        | Mensagem | Significado |
|----------------|----------|-------------|
| ESP → celular  | `{"type":"start_recording"}` | botão físico pressionado |
| ESP → celular  | `{"type":"transcript","text":...}` / `reply` / `error` | feedback na tela |
| celular → ESP  | `{"type":"recording_started"}` | gravação iniciada pela página (LED acende) |
| celular → ESP  | `{"type":"audio_start","mime":"audio/webm"}` | início do upload |
| celular → ESP  | *frames binários* (16 kB cada) | áudio |
| celular → ESP  | `{"type":"audio_end"}` | dispara Whisper → DeepSeek |

Os frames binários são gravados **direto no buffer de 1 MB em PSRAM**
(`heap_caps_malloc(MALLOC_CAP_SPIRAM)`), sem cópia intermediária.

## Formato de áudio: por que WebM/Opus

`MediaRecorder` no Chrome/Android produz `audio/webm;codecs=opus`. Com
mono + 24 kbps (configurado no JS), **5 s de fala ≈ 15 kB** — o container
inteiro cabe folgado no buffer e o upload pro Whisper é quase instantâneo.
O Whisper aceita webm nativamente, então o ESP32 só repassa bytes, sem
transcodificar nada (o que seria inviável no chip). No iOS Safari o
fallback é `audio/mp4` (AAC), também aceito pelo Whisper — o JS detecta e
informa o mime ao ESP32, que ajusta o nome/Content-Type do multipart.

Não use WAV/PCM cru: 5 s a 16 kHz/16-bit = 160 kB por nada — Opus a 24 kbps
é transparente para fala e 10× menor.

## Orçamento de memória (N16R8)
- Buffer de áudio: 1 MB de 8 MB de PSRAM (dá pra subir p/ 4 MB se quiser).
- 2 conexões TLS (Whisper + DeepSeek, sequenciais): ~45 kB cada, liberadas
  após cada chamada.
- httpd + WS: ~20 kB. Firmware inteiro < 1,5 MB dos 16 MB de flash.
- Sobra RAM interna de sobra; `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP` empurra
  buffers de rede pra PSRAM.

## Limitações conscientes (para a v1)
- Gravação com duração fixa de 5 s (`RECORD_MS` no `index.html`). Evoluções:
  parar no 2º toque, ou VAD por energia no JS.
- Áudio de um cliente por vez (sem multiplexação de uploads simultâneos —
  se dois celulares enviarem ao mesmo tempo, os bytes se misturam; para uso
  pessoal com 1 celular, ok).
- LCD mostra só 32 caracteres; o system prompt do DeepSeek já pede resposta
  curta, e a resposta completa aparece na tela do celular.
- HD44780 não tem acentos: `lcd_show()` translitera pt-BR para ASCII.
