#include "usb_cdc.h"

#include <stdbool.h>
#include <stdint.h>

#define REG32(address) (*(volatile uint32_t *)(uintptr_t)(address))
#define REG8(address)  (*(volatile uint8_t *)(uintptr_t)(address))
#define BIT(n) (1U << (n))

#define RCC_APB1RSTR1 REG32(0x40021038U)
#define RCC_AHB2ENR   REG32(0x4002104CU)
#define RCC_APB1ENR1  REG32(0x40021058U)
#define SPI3_CLOCK    BIT(15)

#define GPIOA 0x48000000U
#define GPIOB 0x48000400U
#define MODER(port) REG32((port) + 0x00U)
#define PUPDR(port) REG32((port) + 0x0CU)
#define IDR(port)   REG32((port) + 0x10U)
#define BSRR(port)  REG32((port) + 0x18U)
#define AFR(port, pin) REG32((port) + 0x20U + 4U * ((pin) / 8U))

#define SPI3_CR1 REG32(0x40003C00U)
#define SPI3_CR2 REG32(0x40003C04U)
#define SPI3_SR  REG32(0x40003C08U)
#define SPI3_DR8 REG8(0x40003C0CU)
#define SPI_RXNE BIT(0)
#define SPI_TXE  BIT(1)
#define SPI_BSY  BIT(7)
#define SPI_ERRORS (BIT(6) | BIT(5)) /* OVR, MODF */


#define SYST_CSR REG32(0xE000E010U)
#define SYST_RVR REG32(0xE000E014U)
#define SYST_CVR REG32(0xE000E018U)
#define TICK_MASK 0xFFFFFFU
#define CLOCK_HZ 16000000U
#define IO_TIMEOUT_TICKS (CLOCK_HZ / 1000U)
#define METER_HOLD_TICKS (12U * CLOCK_HZ)

#define ADC_CS  BIT(15)
#define ADC_SCK BIT(3)
#define ADC_SDI BIT(5)
#define ADC_IRQ BIT(6)
#define ADC_ADDR 1U
#define ADC_STATUS_MASK 0xF8U
/* STAT[3] is the complement of DEV_ADDR[0]; see DS20006404C section 6.2.6. */
#define ADC_STATUS_ACK ((ADC_ADDR << 4) | (((ADC_ADDR ^ 1U) & 1U) << 3))

#define LED_ERROR   BIT(10)
#define LED_BAT_LOW BIT(11)
#define LED_ULD0    BIT(12)
#define LED_PULSE   BIT(13)
#define STATUS_LEDS (LED_ERROR | LED_BAT_LOW | LED_ULD0 | LED_PULSE)

typedef struct
{
    const char *name;
    uint8_t address;
    uint8_t bytes;
} adc_register_t;

typedef struct
{
    uint32_t cs;
    uint32_t sck_sdi;
    const char *message;
} meter_step_t;

/* Keep CS inactive while changing SCK or SDI, and SCK low during CS checks. */
static const meter_step_t meter_steps[] = {
    {ADC_CS, 0U, "CS  PA15 / ADC pin 13: HIGH\r\n"},
    {0U,     0U, "CS  PA15 / ADC pin 13: LOW\r\n"},
    {ADC_CS, ADC_SCK, "SCK PB3  / ADC pin 14: HIGH\r\n"},
    {ADC_CS, 0U, "SCK PB3  / ADC pin 14: LOW\r\n"},
    {ADC_CS, ADC_SDI, "SDI PB5  / ADC pin 15: HIGH\r\n"},
    {ADC_CS, 0U, "SDI PB5  / ADC pin 15: LOW\r\n"}
};

/* Called by Reset_Handler. Keep HSI16 and the reset AHB/APB divisors. */
void SystemInit(void)
{
}

static void gpio_field(volatile uint32_t *reg, unsigned shift,
                       uint32_t mask, uint32_t value)
{
    *reg = (*reg & ~(mask << shift)) | (value << shift);
}

static void gpio_af(uint32_t port, unsigned pin, unsigned af)
{
    gpio_field(&AFR(port, pin), (pin % 8U) * 4U, 15U, af);
    gpio_field(&MODER(port), pin * 2U, 3U, 2U);
}

static uint32_t elapsed(uint32_t start)
{
    return (start - SYST_CVR) & TICK_MASK;
}

static void show_leds(uint32_t leds)
{
    BSRR(GPIOB) = leds | ((STATUS_LEDS & ~leds) << 16);
}

static void debug_hex(uint32_t value, unsigned digits)
{
    char output[9];
    output[digits] = '\0';
    while (digits != 0U)
    {
        output[--digits] = "0123456789ABCDEF"[value & 15U];
        value >>= 4;
    }
    usb_cdc_puts(output);
}

static void spi3_reset(void)
{
    RCC_APB1RSTR1 |= SPI3_CLOCK;
    RCC_APB1RSTR1 &= ~SPI3_CLOCK;
}

static void spi3_init(void)
{
    RCC_APB1ENR1 |= SPI3_CLOCK;
    (void)RCC_APB1ENR1;
    spi3_reset();

    BSRR(GPIOA) = ADC_CS;
    gpio_field(&MODER(GPIOA), 15U * 2U, 3U, 1U);
    gpio_field(&PUPDR(GPIOB), 4U * 2U, 3U, 2U); /* SDO high-Z reads low */
    gpio_field(&PUPDR(GPIOB), 6U * 2U, 3U, 1U); /* IRQ may be open drain */
    gpio_field(&MODER(GPIOB), 6U * 2U, 3U, 0U);

    SPI3_CR2 = BIT(12) | (7U << 8); /* FRXTH = 8 bits, DS = 8 bits */
    SPI3_CR1 = BIT(9) | BIT(8) | (4U << 3) | BIT(2); /* SSM, SSI, /32, master */
    SPI3_CR1 |= BIT(6); /* SPE, SPI mode 0, MSB first, full duplex */
    gpio_af(GPIOB, 3U, 6U);
    gpio_af(GPIOB, 4U, 6U);
    gpio_af(GPIOB, 5U, 6U);
}

static void adc_pins_release(void)
{
    BSRR(GPIOA) = ADC_CS;
    gpio_field(&MODER(GPIOA), 15U * 2U, 3U, 3U);
    gpio_field(&MODER(GPIOB), 3U * 2U, 0xFFU, 0xFFU);
    gpio_field(&PUPDR(GPIOB), 3U * 2U, 0xFFU, 0U);
}

static void spi3_release(void)
{
    adc_pins_release();
    spi3_reset();
    RCC_APB1ENR1 &= ~SPI3_CLOCK;
}

static void meter_apply_step(unsigned step)
{
    const meter_step_t *level = &meter_steps[step];
    BSRR(GPIOA) = ADC_CS;
    BSRR(GPIOB) = level->sck_sdi | (((ADC_SCK | ADC_SDI) & ~level->sck_sdi) << 16);
    BSRR(GPIOA) = level->cs | ((ADC_CS & ~level->cs) << 16);
    usb_cdc_puts(level->message);
}

static void meter_start(void)
{
    /* Preload idle levels before enabling the three GPIO outputs. */
    BSRR(GPIOA) = ADC_CS;
    BSRR(GPIOB) = (ADC_SCK | ADC_SDI) << 16;
    gpio_field(&MODER(GPIOA), 15U * 2U, 3U, 1U);
    gpio_field(&MODER(GPIOB), 3U * 2U, 3U, 1U);
    gpio_field(&MODER(GPIOB), 5U * 2U, 3U, 1U);
    usb_cdc_puts("\r\nMeter mode: 12 seconds per level. X exits.\r\n");
    meter_apply_step(0U);
}

static bool spi3_wait(uint32_t mask, uint32_t expected)
{
    const uint32_t start = SYST_CVR;
    uint32_t sr;
    do
    {
        sr = SPI3_SR;
        if ((sr & SPI_ERRORS) != 0U)
        {
            return false;
        }
        if ((sr & mask) == expected)
        {
            return true;
        }
    } while (elapsed(start) < IO_TIMEOUT_TICKS);

    return false;
}

static bool spi3_byte(uint8_t tx, uint8_t *rx)
{
    if (!spi3_wait(SPI_TXE, SPI_TXE))
    {
        return false;
    }
    SPI3_DR8 = tx;
    if (!spi3_wait(SPI_RXNE, SPI_RXNE))
    {
        return false;
    }
    *rx = SPI3_DR8;
    return true;
}

static bool adc_read(const adc_register_t *reg, uint8_t *status, uint32_t *value)
{
    const uint8_t command = (ADC_ADDR << 6) | (reg->address << 2) | 1U;
    uint8_t byte;

    *value = 0U;
    BSRR(GPIOA) = ADC_CS << 16;
    bool ok = spi3_byte(command, status);
    for (unsigned i = 0; ok && i < reg->bytes; ++i)
    {
        ok = spi3_byte(0U, &byte);
        if (ok)
        {
            *value = (*value << 8) | byte;
        }
    }
    ok = ok && spi3_wait(SPI_TXE | SPI_BSY, SPI_TXE);
    BSRR(GPIOA) = ADC_CS;
    return ok;
}

static bool adc_test(void)
{
    static const adc_register_t registers[] = {
        {"CONFIG0", 0x1, 1}, {"CONFIG1", 0x2, 1}, {"CONFIG2", 0x3, 1},
        {"CONFIG3", 0x4, 1}, {"IRQ", 0x5, 1}, {"MUX", 0x6, 1},
        {"SCAN", 0x7, 3}, {"TIMER", 0x8, 3}, {"LOCK", 0xD, 1},
        {"RESERVED_0E", 0xE, 2}
    };
    bool ack_ok = true;
    uint32_t value = 0U;

    usb_cdc_puts("\r\nMCP3464R SPI3 mode 0, 500 kHz, address 01b\r\n");
    spi3_init();
    usb_cdc_puts((IDR(GPIOB) & ADC_IRQ) ? "IRQ PB6 before reads: high\r\n"
                                     : "IRQ PB6 before reads: low\r\n");

    for (unsigned i = 0; i < sizeof registers / sizeof registers[0]; ++i)
    {
        uint8_t status;
        const adc_register_t *reg = &registers[i];
        if (!adc_read(reg, &status, &value))
        {
            const uint32_t sr = SPI3_SR;
            spi3_release();
            usb_cdc_puts("SPI3 timeout or peripheral error at ");
            usb_cdc_puts(reg->name);
            usb_cdc_puts(", SR=0x");
            debug_hex(sr, 4);
            usb_cdc_puts("\r\n");
            return false;
        }
        usb_cdc_puts(reg->name);
        usb_cdc_puts(" STATUS=0x");
        debug_hex(status, 2);
        usb_cdc_puts(" DATA=0x");
        debug_hex(value, 2U * reg->bytes);
        if ((status & ADC_STATUS_MASK) != ADC_STATUS_ACK)
        {
            ack_ok = false;
            usb_cdc_puts(" (address ACK mismatch)");
        }
        usb_cdc_puts("\r\n");
    }

    const bool irq_high = (IDR(GPIOB) & ADC_IRQ) != 0U;
    spi3_release();
    usb_cdc_puts(irq_high ? "IRQ PB6 after reads: high\r\n"
                       : "IRQ PB6 after reads: low\r\n");

    if (!ack_ok)
    {
        usb_cdc_puts("FAIL: check ADC power, CS/SCK/SDI/SDO and address.\r\n");
        return false;
    }
    /* Section 8.15 specifies 0x000B for the MCP3464R. */
    if (value != 0x000BU)
    {
        usb_cdc_puts("FAIL: register 0xE expected 0x000B for MCP3464R.\r\n");
        return false;
    }
    usb_cdc_puts("PASS: address ACK and MCP3464R register signature match.\r\n");
    return true;
}

int main(void)
{
    static const uint32_t led_pattern[] = {
        LED_BAT_LOW, LED_PULSE, LED_ULD0, LED_ERROR, STATUS_LEDS,
        0U, LED_ERROR | LED_BAT_LOW, LED_ULD0, 0U
    };
    unsigned led_step = 0U;
    bool show_pattern = true;
    bool meter_active = false;
    unsigned meter_step = 0U;
    uint32_t meter_ticks = 0U;
    uint32_t meter_tick = 0U;

    RCC_AHB2ENR |= BIT(0) | BIT(1);
    (void)RCC_AHB2ENR;
    gpio_field(&MODER(GPIOA), 15U * 2U, 3U, 3U);
    gpio_field(&MODER(GPIOB), 3U * 2U, 0xFFU, 0xFFU);
    show_leds(0U);
    gpio_field(&MODER(GPIOB), 10U * 2U, 0xFFU, 0x55U);

    SYST_RVR = TICK_MASK;
    SYST_CVR = 0U;
    SYST_CSR = BIT(2) | BIT(0); /* Core clock, free-running, no interrupt */
    const bool usb_ready = usb_cdc_init();
    if (!usb_ready)
    {
        show_pattern = false;
        show_leds(LED_ERROR);
    }
    uint32_t led_tick = SYST_CVR;

    for (;;)
    {
        usb_cdc_poll();
        const int command = usb_cdc_getchar();
        if (command >= 0)
        {
            if (meter_active &&
                (command == 'x' || command == 'X' ||
                 command == 't' || command == 'T' ||
                 command == 'l' || command == 'L'))
            {
                adc_pins_release();
                meter_active = false;
                usb_cdc_puts("Meter mode stopped. ADC outputs released.\r\n");
            }

            if (command == 't' || command == 'T')
            {
                show_pattern = false;
                show_leds(0U);
                show_leds(adc_test() ? LED_ULD0 : LED_ERROR);
                usb_cdc_puts("Press T to repeat or L for the LED pattern.\r\n");
            }
            else if (command == 'l' || command == 'L')
            {
                show_pattern = true;
                usb_cdc_puts("LED pattern enabled.\r\n");
                led_step = 0U;
                led_tick = SYST_CVR;
            }
            else if (command == '?')
            {
                usb_cdc_puts("Transceiver USB CDC. T: test ADC after wiring and power checks. L: LED pattern.\r\n"
                             "M: meter mode (CS, SCK, SDI). X: stop meter mode.\r\n");
            }
            else if ((command == 'm' || command == 'M') && !meter_active)
            {
                meter_start();
                meter_active = true;
                meter_step = 0U;
                meter_ticks = 0U;
                meter_tick = SYST_CVR;
            }
        }

        if (meter_active)
        {
            /* Sample between wraps of the 24-bit SysTick counter. */
            const uint32_t now = SYST_CVR;
            meter_ticks += (meter_tick - now) & TICK_MASK;
            meter_tick = now;
            if (meter_ticks >= METER_HOLD_TICKS)
            {
                ++meter_step;
                if (meter_step == sizeof meter_steps / sizeof meter_steps[0])
                {
                    adc_pins_release();
                    meter_active = false;
                    usb_cdc_puts("Meter mode complete. ADC outputs released.\r\n");
                }
                else
                {
                    meter_apply_step(meter_step);
                    meter_ticks = 0U;
                    meter_tick = SYST_CVR;
                }
            }
        }

        if (show_pattern && elapsed(led_tick) >= CLOCK_HZ / 5U)
        {
            show_leds(led_pattern[led_step]);
            led_step = (led_step + 1U) % (sizeof led_pattern / sizeof led_pattern[0]);
            led_tick = SYST_CVR;
        }
    }
}
