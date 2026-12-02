#include "hx711.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

#define TIMEOUT_LEITURA_US 1000000

static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

// Inicialização do HX711
esp_err_t balanca_init(balanca_t *dev,
                      gpio_num_t dt,
                      gpio_num_t sck,
                      float fator_calibracao)
{
    if (dev == NULL || fator_calibracao == 0.0f || dt == sck) {
        return ESP_ERR_INVALID_ARG;
    }

    dev->pin_dt = dt;
    dev->pin_sck = sck;
    dev->fator_calibracao = fator_calibracao;
    dev->tara = 0;
    dev->tarada = false;

    esp_err_t erro;

    erro = gpio_reset_pin(dev->pin_dt);
    if (erro != ESP_OK) return erro;

    erro = gpio_reset_pin(dev->pin_sck);
    if (erro != ESP_OK) return erro;

    erro = gpio_set_direction(dev->pin_dt, GPIO_MODE_INPUT);
    if (erro != ESP_OK) return erro;

    erro = gpio_set_direction(dev->pin_sck, GPIO_MODE_OUTPUT);
    if (erro != ESP_OK) return erro;

    return gpio_set_level(dev->pin_sck, 0);
}


// Leitura dos 24 bits do HX711
bool balanca_ler_bruto(balanca_t *dev, int32_t *resultado)
{
    if (dev == NULL || resultado == NULL) {
        return false;
    }

    // Verifica se existem novos dados disponíveis
    if (gpio_get_level(dev->pin_dt) == 1) {
        return false;
    }

    uint32_t valor = 0;

    portENTER_CRITICAL(&mux);

    // Leitura dos 24 bits
    for (int i = 0; i < 24; i++) {

        gpio_set_level(dev->pin_sck, 1);
        esp_rom_delay_us(1);

        valor = (valor << 1) | gpio_get_level(dev->pin_dt);

        gpio_set_level(dev->pin_sck, 0);
        esp_rom_delay_us(1);
    }

    // 25º pulso: canal A, ganho 128
    gpio_set_level(dev->pin_sck, 1);
    esp_rom_delay_us(1);
    gpio_set_level(dev->pin_sck, 0);

    portEXIT_CRITICAL(&mux);

    // Conversão de 24 bits com sinal
    if (valor & 0x800000) {
        *resultado = (int32_t)valor - 0x1000000;
    } else {
        *resultado = (int32_t)valor;
    }

    return true;
}


// Calcula a média das leituras
bool balanca_media(balanca_t *dev,
                   int amostras,
                   int32_t *media)
{
    if (dev == NULL || media == NULL || amostras <= 0) {
        return false;
    }

    int64_t soma = 0;
    int32_t leitura;

    for (int i = 0; i < amostras; i++) {

        int64_t inicio = esp_timer_get_time();

        // Aguarda uma nova leitura
        while (!balanca_ler_bruto(dev, &leitura)) {

            if (esp_timer_get_time() - inicio >
                TIMEOUT_LEITURA_US) {

                return false;
            }

            vTaskDelay(1);
        }

        soma += leitura;
    }

    *media = soma / amostras;

    return true;
}


// Zera a balança
bool balanca_tara(balanca_t *dev, int amostras)
{
    int32_t media;

    if (!balanca_media(dev, amostras, &media)) {
        return false;
    }

    dev->tara = media;
    dev->tarada = true;

    return true;
}


// Realiza uma leitura do peso em gramas
bool balanca_ler_peso(balanca_t *dev, float *peso)
{
    if (dev == NULL || peso == NULL || !dev->tarada) {
        return false;
    }

    int32_t leitura;

    if (!balanca_ler_bruto(dev, &leitura)) {
        return false;
    }

    int32_t valor_liquido = leitura - dev->tara;

    *peso = valor_liquido / dev->fator_calibracao;

    return true;
}


// Calcula a média do peso em gramas
bool balanca_ler_peso_medio(balanca_t *dev,
                           int amostras,
                           float *peso)
{
    if (dev == NULL || peso == NULL || !dev->tarada) {
        return false;
    }

    int32_t leitura;

    if (!balanca_media(dev, amostras, &leitura)) {
        return false;
    }

    int32_t valor_liquido = leitura - dev->tara;

    *peso = valor_liquido / dev->fator_calibracao;

    return true;
}