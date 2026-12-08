#include "mcp3464.h"
#include <stddef.h>

enum {
    REG_ADCDATA = 0x0,
    REG_CONFIG0 = 0x1,
    REG_CONFIG1 = 0x2,
    REG_CONFIG2 = 0x3,
    REG_CONFIG3 = 0x4,
    REG_IRQ = 0x5,
    REG_MUX = 0x6,
    CMD_STATIC_READ = 0x01,
    CMD_INCREMENTAL_WRITE = 0x02,
    CMD_START = 0x28,
    CMD_STANDBY = 0x2C,
    CMD_RESET = 0x38,
    IRQ_DATA_NOT_READY = 0x40,
    IRQ_CONFIG_OK = 0x20,
    IRQ_NO_POR = 0x10,
    SPI_TIMEOUT_MS = 10
};

/* Controleert de SPI- en CS-gegevens en het chipadres (0 t/m 3). */
static bool valid_device(const MCP3464 *adc)
{
    return adc != NULL && adc->spi != NULL && adc->cs_port != NULL
        && adc->cs_pin != 0 && adc->address <= 3;
}

/* Verstuurt en ontvangt size bytes via SPI. Voegt het chipadres toe aan tx[0]. */
static HAL_StatusTypeDef transfer(const MCP3464 *adc, uint8_t *tx,
                                  uint8_t *rx, uint16_t size)
{
    /* Het chipadres komt in de bovenste twee bits van de opdracht. */
    tx[0] |= (uint8_t)(adc->address << 6);
    /* CS laag selecteert de ADC voor deze overdracht. */
    HAL_GPIO_WritePin(adc->cs_port, adc->cs_pin, GPIO_PIN_RESET);
    HAL_StatusTypeDef status =
        HAL_SPI_TransmitReceive(adc->spi, tx, rx, size, SPI_TIMEOUT_MS);
    /* Sluit de overdracht af, ook bij een SPI-fout. */
    HAL_GPIO_WritePin(adc->cs_port, adc->cs_pin, GPIO_PIN_SET);
    return status;
}

/* Stuurt een opdracht van een byte, zoals reset, start of standby. */
static HAL_StatusTypeDef fast_command(const MCP3464 *adc, uint8_t command)
{
    /* De ontvangen statusbyte wordt hier niet verwerkt. */
    uint8_t response;
    return transfer(adc, &command, &response, 1);
}

/* Leest een 8-bits register en slaat de waarde bij succes op in *value. */
static HAL_StatusTypeDef read_register(const MCP3464 *adc, uint8_t reg,
                                       uint8_t *value)
{
    /* De dummybyte 0 levert de klokpulsen om het antwoord te ontvangen. */
    uint8_t tx[] = {(uint8_t)((reg << 2) | CMD_STATIC_READ), 0};
    uint8_t rx[sizeof tx];
    HAL_StatusTypeDef status = transfer(adc, tx, rx, sizeof tx);
    if (status == HAL_OK) {
        /* rx[0] is de statusbyte, rx[1] is de registerwaarde. */
        *value = rx[1];
    }
    return status;
}

/* Schrijft een 8-bits register en controleert de bits die in mask op 1 staan. */
static HAL_StatusTypeDef write_checked(const MCP3464 *adc, uint8_t reg,
                                       uint8_t value, uint8_t mask)
{
    uint8_t tx[] = {(uint8_t)((reg << 2) | CMD_INCREMENTAL_WRITE), value};
    uint8_t rx[sizeof tx];
    HAL_StatusTypeDef status = transfer(adc, tx, rx, sizeof tx);
    if (status != HAL_OK) {
        return status;
    }

    /* Lees terug en vergelijk alleen de geselecteerde bits. */
    uint8_t actual;
    status = read_register(adc, reg, &actual);
    if (status == HAL_OK && (actual & mask) != (value & mask)) {
        return HAL_ERROR;
    }
    return status;
}

/* Reset en configureert de ADC. Vereist ingestelde GPIO/SPI en een externe referentie. */
HAL_StatusTypeDef MCP3464_Init(const MCP3464 *adc)
{
    if (!valid_device(adc)) {
        return HAL_ERROR;
    }

    /* Begin met CS hoog en herstel de standaardinstellingen van de ADC. */
    HAL_GPIO_WritePin(adc->cs_port, adc->cs_pin, GPIO_PIN_SET);
    HAL_StatusTypeDef status = fast_command(adc, CMD_RESET);
    if (status != HAL_OK) {
        return status;
    }
    HAL_Delay(2); /* Geef de ADC tijd om de reset af te ronden. */

    const struct {
        uint8_t reg;
        uint8_t value;
        uint8_t mask;
    } config[] = {
        {REG_CONFIG0, 0xE2, 0xFF}, /* Interne klok, geen klokuitgang, standby. */
        {REG_CONFIG1, 0x0C, 0xFF}, /* Klokdeler 1, oversampling 256. */
        {REG_CONFIG2, 0x8B, 0xFF}, /* Versterking 1x. */
        {REG_CONFIG3, 0x80, 0xFF}, /* Een meting, 16 bits, daarna standby. */
        {REG_IRQ, 0x02, 0x0F},     /* Snelle opdrachten aan, startpuls uit. */
    };

    /* Schrijf en controleer iedere instelling. Stop bij de eerste fout. */
    for (size_t i = 0; i < sizeof config / sizeof config[0]; ++i) {
        status = write_checked(adc, config[i].reg, config[i].value, config[i].mask);
        if (status != HAL_OK) {
            return status;
        }
    }
    return HAL_OK;
}

/* Meet CH[positive] min CH[negative] en schrijft bij succes de ruwe code naar *sample. */
HAL_StatusTypeDef MCP3464_ReadDifferential(const MCP3464 *adc,
                                           uint8_t positive, uint8_t negative,
                                           int16_t *sample, uint32_t timeout_ms)
{
    if (!valid_device(adc) || positive > 7 || negative > 7 || sample == NULL) {
        return HAL_ERROR;
    }

    /* Stop een conversie die na een eerdere timeout nog kan lopen. */
    HAL_StatusTypeDef status = fast_command(adc, CMD_STANDBY);
    if (status != HAL_OK) {
        return status;
    }
    /* Kies het positieve kanaal in bits 7-4 en het negatieve in bits 3-0. */
    status = write_checked(adc, REG_MUX, (uint8_t)((positive << 4) | negative), 0xFF);
    if (status != HAL_OK) {
        return status;
    }

    uint8_t irq;
    /* Het lezen van IRQ wist een eventuele oude data-ready-vlag. */
    status = read_register(adc, REG_IRQ, &irq);
    if (status != HAL_OK) {
        return status;
    }
    /* Controleer op een configuratiefout of onverwachte reset. */
    if ((irq & (IRQ_CONFIG_OK | IRQ_NO_POR)) != (IRQ_CONFIG_OK | IRQ_NO_POR)) {
        return HAL_ERROR;
    }

    /* Start een nieuwe meting met de gekozen kanalen. */
    status = fast_command(adc, CMD_START);
    if (status != HAL_OK) {
        return status;
    }

    /* Wacht op data-ready. Iedere SPI-overdracht heeft een eigen timeout. */
    uint32_t start = HAL_GetTick();
    for (;;) {
        status = read_register(adc, REG_IRQ, &irq);
        if (status != HAL_OK) {
            return status;
        }
        if ((irq & (IRQ_CONFIG_OK | IRQ_NO_POR)) != (IRQ_CONFIG_OK | IRQ_NO_POR)) {
            return HAL_ERROR;
        }
        /* Een data-ready-bit van 0 betekent dat het resultaat klaarstaat. */
        if ((irq & IRQ_DATA_NOT_READY) == 0) {
            break;
        }
        /* Begrens de wachttijd zodat de hoofdloop weer verder kan. */
        if (HAL_GetTick() - start >= timeout_ms) {
            return HAL_TIMEOUT;
        }
        HAL_Delay(1); /* Controleer na ongeveer 1 ms opnieuw. */
    }

    /* Lees de statusbyte en de twee bytes van het meetresultaat. */
    uint8_t tx[] = {(REG_ADCDATA << 2) | CMD_STATIC_READ, 0, 0};
    uint8_t rx[sizeof tx];
    status = transfer(adc, tx, rx, sizeof tx);
    if (status == HAL_OK) {
        /* Voeg de hoge en lage byte samen tot een 16-bits code. */
        int32_t code = ((int32_t)rx[1] << 8) | rx[2];
        /* Bit 15 is het tekenbit. Zet negatieve codes om naar een getal. */
        if (code >= 0x8000) {
            code -= 0x10000;
        }
        *sample = (int16_t)code; /* De uitkomst wordt alleen bij succes bijgewerkt. */
    }
    return status;
}
