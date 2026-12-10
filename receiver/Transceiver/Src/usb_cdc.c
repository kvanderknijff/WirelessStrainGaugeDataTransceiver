#include "usb_cdc.h"

#include <stddef.h>
#include <stdint.h>

#define REG32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define REG16(addr) (*(volatile uint16_t *)(uintptr_t)(addr))
#define BIT(n) (1U << (n))

#define RCC_APB1RSTR1 REG32(0x40021038U)
#define RCC_APB1ENR1  REG32(0x40021058U)
#define RCC_CCIPR     REG32(0x40021088U)
#define RCC_CRRCR     REG32(0x40021098U)
#define CRS_CR        REG32(0x40002000U)
#define CRS_CFGR      REG32(0x40002004U)
#define SYST_CVR      REG32(0xE000E018U)

#define USB_EP(n)   REG16(0x40005C00U + 4U * (n))
#define USB_CNTR    REG16(0x40005C40U)
#define USB_ISTR    REG16(0x40005C44U)
#define USB_DADDR   REG16(0x40005C4CU)
#define USB_BTABLE  REG16(0x40005C50U)
#define USB_BCDR    REG16(0x40005C58U)
#define PMA(offset) REG16(0x40006000U + (offset))

#define CTR_RX BIT(15)
#define SETUP  BIT(11)
#define CTR_TX BIT(7)
#define DTOG_RX BIT(14)
#define DTOG_TX BIT(6)
#define STAT_RX (3U << 12)
#define STAT_TX (3U << 4)
#define EP_RW   0x070FU /* EP_TYPE, EP_KIND and address */
#define EP_CONTROL (1U << 9)
#define EP_INTERRUPT (3U << 9)

enum { DISABLED, STALL, NAK, VALID };
enum { CONTROL_EP, NOTIFY_EP, DATA_EP, ENDPOINTS };
enum { PACKET = 64, NOTIFY_PACKET = 16 };
enum {
    CONTROL_TX = 0x20, CONTROL_RX = 0x60, NOTIFY_TX = 0xA0,
    DATA_TX = 0xB0, DATA_RX = 0xF0
};

#define TX_ADDRESS(ep) PMA(8U * (ep))
#define TX_COUNT(ep)   PMA(8U * (ep) + 2U)
#define RX_ADDRESS(ep) PMA(8U * (ep) + 4U)
#define RX_COUNT(ep)   PMA(8U * (ep) + 6U)
#define RX_64_BYTES    0x8400U /* Two 32-byte blocks */

/* 1209:0001 is shared and reserved for private bench testing. */
static const uint8_t device_descriptor[] = {
    18, 1, 0x00, 0x02, 0x02, 0x02, 0x00, PACKET,
    0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 0, 1, 0, 1
};
static const uint8_t config_descriptor[] = {
    9, 2, 67, 0, 2, 1, 0, 0x80, 250,
    9, 4, 0, 0, 1, 0x02, 0x02, 0x01, 0,    /* ACM control */
    5, 0x24, 0, 0x10, 0x01,                 /* CDC header */
    5, 0x24, 1, 0, 1,                       /* Call management */
    4, 0x24, 2, 0x02,                       /* ACM line coding/control */
    5, 0x24, 6, 0, 1,                       /* Union */
    7, 5, 0x81, 3, NOTIFY_PACKET, 0, 16,    /* Notifications */
    9, 4, 1, 0, 2, 0x0A, 0, 0, 0,           /* CDC data */
    7, 5, 0x02, 2, PACKET, 0, 0,
    7, 5, 0x82, 2, PACKET, 0, 0
};
_Static_assert(sizeof config_descriptor == 67, "CDC descriptor length");
static const uint8_t language_descriptor[] = {4, 3, 0x09, 0x04};
static const uint8_t product_descriptor[] = {
    24, 3, 'T', 0, 'r', 0, 'a', 0, 'n', 0, 's', 0, 'c', 0,
    'e', 0, 'i', 0, 'v', 0, 'e', 0, 'r', 0
};
static const uint8_t default_coding[] = {0x00, 0xC2, 0x01, 0, 0, 0, 8};

static enum { IDLE, IN_DATA, OUT_CODING, IN_STATUS, OUT_STATUS } control_stage;
static const uint8_t *control_data;
static uint16_t control_remaining;
static bool control_zlp;
static uint8_t pending_address;
static bool address_pending;
static uint8_t configuration;
static uint8_t line_coding[sizeof default_coding];
static uint8_t reply[2];
static uint8_t received[PACKET];
static unsigned receive_pos;
static unsigned receive_count;
static bool active;

static uint32_t ticks_since(uint32_t start)
{
    /* SysTick runs continuously at the existing 16 MHz core clock. */
    return (start - SYST_CVR) & 0xFFFFFFU;
}

/* EPR status/toggle bits invert on writes of 1. CTR flags clear on 0. */
static void endpoint_status(unsigned ep, uint16_t mask, uint16_t value)
{
    uint16_t current = USB_EP(ep);
    USB_EP(ep) = (current & EP_RW) | CTR_RX | CTR_TX |
                 ((current ^ value) & mask);
}

static void clear_transfer(unsigned ep, uint16_t flag)
{
    USB_EP(ep) = (USB_EP(ep) & EP_RW) | ((CTR_RX | CTR_TX) & ~flag);
}

static void configure_endpoint(unsigned ep, uint16_t type,
                               unsigned rx, unsigned tx)
{
    uint16_t current = USB_EP(ep);
    USB_EP(ep) = type | ep |
                 ((current ^ ((rx << 12) | (tx << 4))) & (STAT_RX | STAT_TX)) |
                 (current & (DTOG_RX | DTOG_TX));
}

static void pma_write(unsigned offset, const uint8_t *data, unsigned count)
{
    for (unsigned i = 0; i < count; i += 2)
    {
        uint16_t word = data[i];
        if (i + 1U < count)
        {
            word |= (uint16_t)data[i + 1U] << 8;
        }
        PMA(offset + i) = word;
    }
}

static void pma_read(unsigned offset, uint8_t *data, unsigned count)
{
    for (unsigned i = 0; i < count; i += 2)
    {
        const uint16_t word = PMA(offset + i);
        data[i] = (uint8_t)word;
        if (i + 1U < count)
        {
            data[i + 1U] = (uint8_t)(word >> 8);
        }
    }
}

static void send_packet(unsigned ep, const uint8_t *data, unsigned count)
{
    pma_write(TX_ADDRESS(ep), data, count);
    TX_COUNT(ep) = count;
    endpoint_status(ep, STAT_TX, VALID << 4);
}

static void configure_data(uint8_t requested)
{
    configuration = requested;
    receive_pos = 0;
    receive_count = 0;

    TX_ADDRESS(NOTIFY_EP) = NOTIFY_TX;
    TX_ADDRESS(DATA_EP) = DATA_TX;
    RX_ADDRESS(DATA_EP) = DATA_RX;
    RX_COUNT(DATA_EP) = RX_64_BYTES;
    configure_endpoint(NOTIFY_EP, EP_INTERRUPT, DISABLED, requested ? NAK : DISABLED);
    configure_endpoint(DATA_EP, 0, requested ? VALID : DISABLED,
                       requested ? NAK : DISABLED);
}

static void bus_reset(void)
{
    USB_BTABLE = 0;
    TX_ADDRESS(CONTROL_EP) = CONTROL_TX;
    RX_ADDRESS(CONTROL_EP) = CONTROL_RX;
    RX_COUNT(CONTROL_EP) = RX_64_BYTES;
    configure_endpoint(CONTROL_EP, EP_CONTROL, VALID, NAK);
    configure_data(0);
    control_stage = IDLE;
    address_pending = false;
    for (unsigned i = 0; i < sizeof line_coding; ++i)
    {
        line_coding[i] = default_coding[i];
    }
    USB_DADDR = BIT(7);
}

static void control_stall(void)
{
    control_stage = IDLE;
    endpoint_status(CONTROL_EP, STAT_RX | STAT_TX, (STALL << 12) | (STALL << 4));
}

static void control_ack(void)
{
    control_stage = IN_STATUS;
    send_packet(CONTROL_EP, NULL, 0);
}

static void control_send_next(void)
{
    if (control_remaining != 0U)
    {
        unsigned count = control_remaining > PACKET ? PACKET : control_remaining;
        send_packet(CONTROL_EP, control_data, count);
        control_data += count;
        control_remaining -= count;
    }
    else if (control_zlp)
    {
        control_zlp = false;
        send_packet(CONTROL_EP, NULL, 0);
    }
    else
    {
        control_stage = OUT_STATUS;
    }
}

static void control_send(const uint8_t *data, unsigned size, uint16_t requested)
{
    control_data = data;
    control_remaining = size < requested ? size : requested;
    control_zlp = size < requested && (size % PACKET) == 0U;
    control_stage = IN_DATA;
    control_send_next();
}

static bool control_descriptor(uint16_t value, uint16_t length)
{
    switch (value)
    {
        case 0x0100:
            control_send(device_descriptor, sizeof device_descriptor, length);
            return true;
        case 0x0200:
            control_send(config_descriptor, sizeof config_descriptor, length);
            return true;
        case 0x0300:
            control_send(language_descriptor, sizeof language_descriptor, length);
            return true;
        case 0x0301:
            control_send(product_descriptor, sizeof product_descriptor, length);
            return true;
        default:
            return false;
    }
}

static bool endpoint_exists(uint16_t address)
{
    return address == 0 || address == 0x80 ||
           (configuration != 0 && (address == 0x81 || address == 0x02 || address == 0x82));
}

static bool control_endpoint_request(uint16_t request, uint16_t value,
                                     uint16_t address, uint16_t length)
{
    if (!endpoint_exists(address))
    {
        return false;
    }

    const unsigned ep = address & 0x0FU;
    const bool in = (address & 0x80U) != 0U;
    const unsigned shift = in ? 4U : 12U;
    if (request == 0x0082 && value == 0 && length == 2)
    {
        reply[0] = ((USB_EP(ep) >> shift) & 3U) == STALL;
        reply[1] = 0;
        control_send(reply, 2, length);
        return true;
    }
    if ((request == 0x0102 || request == 0x0302) && ep != CONTROL_EP &&
        value == 0 && length == 0)
    {
        const unsigned status = request == 0x0302 ? STALL :
                                (in || receive_count != 0U ? NAK : VALID);
        uint16_t mask = 3U << shift;
        if (request == 0x0102)
        {
            mask |= in ? DTOG_TX : DTOG_RX; /* Restart at DATA0. */
        }
        endpoint_status(ep, mask, status << shift);
        control_ack();
        return true;
    }
    return false;
}

static void control_setup(const uint8_t setup[8])
{
    const uint16_t request = setup[0] | ((uint16_t)setup[1] << 8);
    const uint16_t value = setup[2] | ((uint16_t)setup[3] << 8);
    const uint16_t index = setup[4] | ((uint16_t)setup[5] << 8);
    const uint16_t length = setup[6] | ((uint16_t)setup[7] << 8);

    address_pending = false;
    control_stage = IDLE;
    switch (request)
    {
        case 0x0680: /* GET_DESCRIPTOR */
            if (control_descriptor(value, length)) { return; }
            break;
        case 0x0500: /* SET_ADDRESS, applied after IN status completion */
            if (value < 128 && index == 0 && length == 0 && configuration == 0)
            {
                pending_address = value;
                address_pending = true;
                control_ack();
                return;
            }
            break;
        case 0x0880:
            if (value == 0 && index == 0 && length == 1)
            {
                control_send(&configuration, 1, length);
                return;
            }
            break;
        case 0x0900: /* SET_CONFIGURATION */
            if (value <= 1 && index == 0 && length == 0)
            {
                configure_data(value);
                control_ack();
                return;
            }
            break;
        case 0x0080: /* GET_STATUS, device */
        case 0x0081: /* GET_STATUS, interface */
            if (value == 0 && length == 2 &&
                (request == 0x0080 ? index == 0 : configuration != 0 && index < 2))
            {
                reply[0] = 0;
                reply[1] = 0;
                control_send(reply, 2, length);
                return;
            }
            break;
        case 0x0082:
        case 0x0102:
        case 0x0302:
            if (control_endpoint_request(request, value, index, length)) { return; }
            break;
        case 0x0A81: /* GET_INTERFACE */
            if (configuration != 0 && value == 0 && index < 2 && length == 1)
            {
                reply[0] = 0;
                control_send(reply, 1, length);
                return;
            }
            break;
        case 0x0B01: /* SET_INTERFACE, only alternate setting zero */
            if (configuration != 0 && value == 0 && index < 2 && length == 0)
            {
                control_ack();
                return;
            }
            break;
        case 0x2021: /* SET_LINE_CODING */
            if (configuration != 0 && index == 0 && length == sizeof line_coding)
            {
                control_stage = OUT_CODING;
                return;
            }
            break;
        case 0x21A1: /* GET_LINE_CODING */
            if (configuration != 0 && index == 0 && length == sizeof line_coding)
            {
                control_send(line_coding, sizeof line_coding, length);
                return;
            }
            break;
        case 0x2221: /* SET_CONTROL_LINE_STATE (DTR/RTS) */
            if (configuration != 0 && index == 0 && length == 0)
            {
                control_ack();
                return;
            }
            break;
        default:
            break;
    }
    control_stall();
}

static void control_receive(uint16_t endpoint)
{
    const uint16_t count = RX_COUNT(CONTROL_EP) & 0x3FFU;
    if ((endpoint & SETUP) != 0U)
    {
        uint8_t setup[8];
        if (count != sizeof setup)
        {
            clear_transfer(CONTROL_EP, CTR_RX);
            control_stall();
            return;
        }
        pma_read(CONTROL_RX, setup, sizeof setup);
        clear_transfer(CONTROL_EP, CTR_RX | CTR_TX);
        endpoint_status(CONTROL_EP, STAT_TX, NAK << 4);
        control_setup(setup);
    }
    else
    {
        if (control_stage == OUT_CODING && count == sizeof line_coding)
        {
            pma_read(CONTROL_RX, line_coding, count);
            clear_transfer(CONTROL_EP, CTR_RX);
            control_ack();
        }
        else if (control_stage == OUT_STATUS && count == 0)
        {
            clear_transfer(CONTROL_EP, CTR_RX);
            control_stage = IDLE;
        }
        else
        {
            clear_transfer(CONTROL_EP, CTR_RX);
            control_stall();
        }
    }

    if ((USB_EP(CONTROL_EP) & STAT_RX) != (STALL << 12))
    {
        RX_COUNT(CONTROL_EP) = RX_64_BYTES;
        endpoint_status(CONTROL_EP, STAT_RX, VALID << 12);
    }
}

static void control_transmitted(void)
{
    clear_transfer(CONTROL_EP, CTR_TX);
    if (control_stage == IN_DATA)
    {
        control_send_next();
    }
    else if (control_stage == IN_STATUS)
    {
        if (address_pending)
        {
            USB_DADDR = BIT(7) | pending_address;
            address_pending = false;
        }
        control_stage = IDLE;
    }
}

bool usb_cdc_init(void)
{
    RCC_CRRCR |= BIT(0); /* HSI48ON */
    const uint32_t start = SYST_CVR;
    while ((RCC_CRRCR & BIT(1)) == 0U)
    {
        if (ticks_since(start) >= 160000U)
        {
            return false;
        }
    }
    RCC_CCIPR &= ~(3U << 26); /* CLK48SEL = HSI48 */
    RCC_APB1ENR1 |= BIT(23) | BIT(8); /* USBEN and CRSEN */
    (void)RCC_APB1ENR1;
    RCC_APB1RSTR1 |= BIT(23) | BIT(8);
    RCC_APB1RSTR1 &= ~(BIT(23) | BIT(8));

    CRS_CFGR = (2U << 28) | (34U << 16) | 47999U; /* USB SOF, 1 ms */
    CRS_CR |= BIT(6) | BIT(5); /* AUTOTRIMEN and CEN */

    /* Dedicated PA11/PA12 USB functions are selected by the PHY. */
    USB_CNTR = BIT(0); /* FRES, leave power-down */
    const uint32_t power_up = SYST_CVR;
    while (ticks_since(power_up) < 160U)
    {
    }
    USB_CNTR = 0; /* Poll events without unmasking USB interrupts. */
    USB_ISTR = 0;
    bus_reset();
    USB_BCDR = BIT(15); /* Internal D+ pull-up */
    active = true;
    return true;
}

void usb_cdc_poll(void)
{
    if (!active)
    {
        return;
    }

    const uint16_t events = USB_ISTR;
    if ((events & BIT(10)) != 0U) /* USB bus reset */
    {
        USB_ISTR = (uint16_t)~BIT(10);
        bus_reset();
    }

    const uint16_t control = USB_EP(CONTROL_EP);
    if ((control & (CTR_RX | SETUP)) == (CTR_RX | SETUP))
    {
        control_receive(control);
    }
    else
    {
        /* Last IN and its OUT status may both complete between polls. */
        if ((control & CTR_TX) != 0U)
        {
            control_transmitted();
        }
        if ((control & CTR_RX) != 0U)
        {
            control_receive(control);
        }
    }

    const uint16_t data = USB_EP(DATA_EP);
    if ((data & CTR_TX) != 0U)
    {
        clear_transfer(DATA_EP, CTR_TX);
    }
    if ((data & CTR_RX) != 0U)
    {
        receive_count = RX_COUNT(DATA_EP) & 0x3FFU;
        receive_pos = 0;
        if (receive_count > sizeof received)
        {
            receive_count = 0;
        }
        pma_read(DATA_RX, received, receive_count);
        clear_transfer(DATA_EP, CTR_RX);
        if (receive_count == 0U)
        {
            RX_COUNT(DATA_EP) = RX_64_BYTES;
            endpoint_status(DATA_EP, STAT_RX, VALID << 12);
        }
    }
}

int usb_cdc_getchar(void)
{
    if (receive_pos == receive_count)
    {
        return -1;
    }

    const int byte = received[receive_pos++];
    if (receive_pos == receive_count)
    {
        receive_pos = 0;
        receive_count = 0;
        RX_COUNT(DATA_EP) = RX_64_BYTES;
        if ((USB_EP(DATA_EP) & STAT_RX) != (STALL << 12))
        {
            endpoint_status(DATA_EP, STAT_RX, VALID << 12);
        }
    }
    return byte;
}

void usb_cdc_puts(const char *text)
{
    while (*text != '\0')
    {
        const uint32_t start = SYST_CVR;
        for (;;)
        {
            usb_cdc_poll();
            if (configuration == 0U || ticks_since(start) >= 800000U)
            {
                return;
            }
            if ((USB_EP(DATA_EP) & STAT_TX) == (NAK << 4))
            {
                break;
            }
        }

        unsigned count = 0;
        while (count < PACKET && text[count] != '\0')
        {
            ++count;
        }
        send_packet(DATA_EP, (const uint8_t *)text, count);
        text += count;
    }
}
