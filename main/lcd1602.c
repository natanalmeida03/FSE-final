// Driver minimo HD44780 16x2 em modo 4 bits, GPIO direto (sem backpack I2C).
// Ligacao: RS, E, D4..D7 -> GPIOs | RW -> GND | VO -> pot 10k | D0..D3 soltos
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "esp_log.h"
#include "lcd1602.h"

static const char *TAG = "lcd";
static int s_rs, s_e, s_d[4];   // s_d[0]=D4 ... s_d[3]=D7
static bool s_ok = false;

static void lcd_write4(uint8_t nibble, bool is_data)
{
    gpio_set_level(s_rs, is_data);
    for (int i = 0; i < 4; i++)
        gpio_set_level(s_d[i], (nibble >> i) & 1);
    esp_rom_delay_us(1);
    gpio_set_level(s_e, 1);          // pulso de Enable >= 450 ns
    esp_rom_delay_us(2);
    gpio_set_level(s_e, 0);
    esp_rom_delay_us(50);            // tempo de execucao tipico
}

static void lcd_send(uint8_t byte, bool is_data)
{
    if (!s_ok) return;
    lcd_write4(byte >> 4, is_data);
    lcd_write4(byte & 0x0F, is_data);
}

static void lcd_cmd(uint8_t cmd)
{
    lcd_send(cmd, false);
    if (cmd <= 0x03) vTaskDelay(pdMS_TO_TICKS(2));   // clear/home sao lentos
}

static void lcd_data(uint8_t d) { lcd_send(d, true); }

esp_err_t lcd_init(int rs, int e, int d4, int d5, int d6, int d7)
{
    s_rs = rs; s_e = e;
    s_d[0] = d4; s_d[1] = d5; s_d[2] = d6; s_d[3] = d7;

    uint64_t mask = (1ULL << rs) | (1ULL << e) |
                    (1ULL << d4) | (1ULL << d5) | (1ULL << d6) | (1ULL << d7);
    gpio_config_t io = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_OUTPUT,
    };
    if (gpio_config(&io) != ESP_OK) return ESP_FAIL;
    gpio_set_level(e, 0);
    s_ok = true;

    // Sequencia de init 4 bits (datasheet HD44780)
    vTaskDelay(pdMS_TO_TICKS(50));                   // >40 ms apos VDD
    lcd_write4(0x03, false); vTaskDelay(pdMS_TO_TICKS(5));
    lcd_write4(0x03, false); esp_rom_delay_us(150);
    lcd_write4(0x03, false); esp_rom_delay_us(150);
    lcd_write4(0x02, false); esp_rom_delay_us(150);  // entra em modo 4 bits

    lcd_cmd(0x28);   // 4 bits, 2 linhas, fonte 5x8
    lcd_cmd(0x08);   // display off
    lcd_cmd(0x01);   // clear
    lcd_cmd(0x06);   // entry mode: incrementa cursor
    lcd_cmd(0x0C);   // display on, cursor off
    ESP_LOGI(TAG, "LCD 4-bit ok (RS=%d E=%d D4-7=%d,%d,%d,%d)", rs, e, d4, d5, d6, d7);
    return ESP_OK;
}

void lcd_clear(void) { lcd_cmd(0x01); }

void lcd_set_cursor(uint8_t col, uint8_t row)
{
    static const uint8_t off[] = {0x00, 0x40};
    lcd_cmd(0x80 | (off[row & 1] + (col & 0x0F)));
}

void lcd_print(const char *str)
{
    while (*str) lcd_data((uint8_t)*str++);
}

// Remove acentos comuns pt-BR (charset padrao do HD44780 nao tem latino)
static char ascii_fold(unsigned char c1, unsigned char c2, int *consumed)
{
    *consumed = 1;
    if (c1 < 0x80) return (char)c1;
    if (c1 == 0xC3) {                 // UTF-8: U+00C0..U+00FF
        *consumed = 2;
        unsigned u = 0xC0 + (c2 & 0x3F);
        if (u >= 0xE0 && u <= 0xE5) return 'a';
        if (u == 0xE7) return 'c';
        if (u >= 0xE8 && u <= 0xEB) return 'e';
        if (u >= 0xEC && u <= 0xEF) return 'i';
        if (u >= 0xF2 && u <= 0xF6) return 'o';
        if (u >= 0xF9 && u <= 0xFC) return 'u';
        if (u >= 0xC0 && u <= 0xC5) return 'A';
        if (u == 0xC7) return 'C';
        if (u >= 0xC8 && u <= 0xCB) return 'E';
        if (u >= 0xCC && u <= 0xCF) return 'I';
        if (u >= 0xD2 && u <= 0xD6) return 'O';
        if (u >= 0xD9 && u <= 0xDC) return 'U';
        if (u == 0xF1) return 'n';
        if (u == 0xD1) return 'N';
        return '?';
    }
    if ((c1 & 0xE0) == 0xC0) *consumed = 2;
    else if ((c1 & 0xF0) == 0xE0) *consumed = 3;
    else *consumed = 4;
    return '?';
}

void lcd_show(const char *text)
{
    char buf[33] = {0};
    int n = 0;
    const unsigned char *p = (const unsigned char *)text;
    while (*p && n < 32) {
        int consumed;
        char c = ascii_fold(p[0], p[1], &consumed);
        p += consumed;
        if (c == '\n' || c == '\r') c = ' ';
        buf[n++] = c;
    }
    lcd_clear();
    lcd_set_cursor(0, 0);
    for (int i = 0; i < 16 && buf[i]; i++) lcd_data((uint8_t)buf[i]);
    lcd_set_cursor(0, 1);
    for (int i = 16; i < 32 && buf[i]; i++) lcd_data((uint8_t)buf[i]);
}
