#ifndef USB_CDC_H
#define USB_CDC_H

#include <stdbool.h>

bool usb_cdc_init(void);
void usb_cdc_poll(void);
int usb_cdc_getchar(void);
void usb_cdc_puts(const char *text);

#endif
