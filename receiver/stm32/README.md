# MCP3464 uitlezen met STM32 HAL

Kopieer `mcp3464.c` naar `Core/Src` en `mcp3464.h` naar `Core/Inc` van je
STM32CubeIDE-project. De driver gebruikt de HAL-definities uit het
gegenereerde `main.h`.

## Aansluiting op TRXM-1 P1A

Het transceiverschema gebruikt een STM32G474RBT3. SPI1 op PA4–PA7 is
aangesloten op de nRF24L01. De MCP3464 staat niet op het transceiverschema.
Voor een externe ADC-module is dit een mogelijke aansluiting via J3, op
basis van blad 5 van het schema en de pinfuncties in de STM32G474-datasheet.

| MCP3464-signaal | STM32-pin | J3-pin | CubeMX-functie |
| --- | --- | --- | --- |
| SCK | PC10 | 15 (D11) | SPI3_SCK |
| SDO | PC11 | 16 (D12) | SPI3_MISO |
| SDI | PC12 | 13 (D9) | SPI3_MOSI |
| CS | PD2 | 14 (D10) | GPIO-uitgang `ADC_CS` |
| GND | GND | 2, 9 of 19 | Gemeenschappelijke massa |

Controleer op het ADC-schema welke voeding, referentie en
meetingangen de ADC-module gebruikt. J3-pin 1 voert de geschakelde
voedingsrail `+VPER`. Gebruik die alleen als de ADC-module voor die
voedingsrail is ontworpen.

## CubeMX

- Configureer SPI als master, full duplex, 8 bits, MSB first en mode 0
  (`CPOL Low`, `CPHA 1 Edge`). Gebruik software-NSS en kies voor de
  eerste test een SPI-klok rond 1 MHz.
- Sluit SCK aan op SCK, MOSI op SDI en MISO op SDO. Configureer CS als
  aparte GPIO-uitgang, push-pull, met een hoge beginstand. Verbind de
  digitale massa's en controleer de logicaniveaus aan de hand van DVDD.
- De driver leest de data-ready-vlag via SPI. Voor deze uitleesmethode
  hoeft de IRQ-pin niet op een STM32-ingang te worden aangesloten.
- De MCP3464 gebruikt een externe spanningsreferentie. Sluit deze aan
  volgens het schema van de ADC-module.

## Eerste meting

Geef de CS-pin in CubeMX het label `ADC_CS` of vervang de namen hieronder.
Voeg `#include "mcp3464.h"` toe aan `main.c`. Plaats de initialisatie
na de gegenereerde GPIO- en SPI3-initialisatie. Het voorbeeld gebruikt
de voorgestelde J3-aansluiting en fabrieksadres `01` binair. Controleer
het adres van je component.

```c
const MCP3464 adc = {
    .spi = &hspi3,
    .cs_port = ADC_CS_GPIO_Port,
    .cs_pin = ADC_CS_Pin,
    .address = 0x01
};

if (MCP3464_Init(&adc) != HAL_OK) {
    Error_Handler();
}
```

Plaats dit in de hoofdloop om CH0 ten opzichte van CH1 te meten. Gebruik
een breakpoint op de verwerking van `raw` om de eerste meting te bekijken.

```c
int16_t raw;
HAL_StatusTypeDef result = MCP3464_ReadDifferential(&adc, 0, 1, &raw, 20);
if (result == HAL_OK) {
    /* Verwerk raw hier, of bekijk de waarde in de debugger. */
    (void)raw;
} else {
    Error_Handler();
}
```

De driver gebruikt de interne ADC-klok, gain 1 en OSR 256. Iedere aanroep
start één conversie en geeft een getekende 16-bit code terug. De ideale
differentiaalspanning is `raw * Vref / 32768`, waarbij `Vref` het verschil
tussen de referentiespanningen is. Voor rek in µε is de kalibratie van de
meetbrug en eventuele externe versterker nodig.

Voor een eerste hardwaretest kun je beide ingangen op hetzelfde geldige
common-mode-niveau zetten. De code hoort dan rond nul te liggen. Gebruik
vervolgens een bekende differentiaalspanning binnen het ingangsbereik en
controleer of het teken wisselt wanneer je de kanalen omdraait.
