#ifndef BALANCA_H
#define BALANCA_H

#include <stdint.h>
#include <stdbool.h>
#include "driver/gpio.h"
#include "esp_err.h"

typedef struct {
    gpio_num_t pin_dt;
    gpio_num_t pin_sck;

    int32_t tara;
    float fator_calibracao;
    bool tarada;
} balanca_t;

// Inicializa o HX711
esp_err_t balanca_init(balanca_t *dev,
                      gpio_num_t dt,
                      gpio_num_t sck,
                      float fator_calibracao);

// Realiza uma leitura bruta não bloqueante
bool balanca_ler_bruto(balanca_t *dev, int32_t *resultado);

// Calcula a média das leituras
bool balanca_media(balanca_t *dev, int amostras, int32_t *media);

// Zera a balança
bool balanca_tara(balanca_t *dev, int amostras);

// Realiza uma leitura do peso em gramas
bool balanca_ler_peso(balanca_t *dev, float *peso);

// Calcula o peso médio em gramas
bool balanca_ler_peso_medio(balanca_t *dev, int amostras, float *peso);

#endif