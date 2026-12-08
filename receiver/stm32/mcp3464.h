#ifndef MCP3464_H
#define MCP3464_H

#include "main.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    SPI_HandleTypeDef *spi;
    GPIO_TypeDef *cs_port;
    uint16_t cs_pin;
    uint8_t address;  /* Vast chipadres uit de fabriek (0 t/m 3). */
} MCP3464;

/* Configureert de ADC voor losse metingen met een externe referentie. */
HAL_StatusTypeDef MCP3464_Init(const MCP3464 *adc);

/* Meet positive min negative. Alleen bij HAL_OK wordt *sample bijgewerkt.
 * Wacht maximaal timeout_ms op data-ready, plus de tijd voor SPI-overdrachten.
 * Gebruik vanuit de hoofdloop of een taak met exclusieve toegang tot de SPI-bus. */
HAL_StatusTypeDef MCP3464_ReadDifferential(const MCP3464 *adc,
                                           uint8_t positive, uint8_t negative,
                                           int16_t *sample, uint32_t timeout_ms);

#endif
