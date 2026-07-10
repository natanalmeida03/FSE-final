#pragma once
#include "esp_err.h"
#include <stdint.h>

// LCD 16x2 HD44780 ligado direto nos GPIOs, modo 4 bits.
// Pinos necessarios: RS, E, D4, D5, D6, D7. (RW vai direto no GND!)
esp_err_t lcd_init(int rs, int e, int d4, int d5, int d6, int d7);
void lcd_clear(void);
void lcd_set_cursor(uint8_t col, uint8_t row);
void lcd_print(const char *str);
void lcd_show(const char *text);   // limpa e mostra ate 32 chars nas 2 linhas
