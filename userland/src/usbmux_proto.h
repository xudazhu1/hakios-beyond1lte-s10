#ifndef _HAKIOS_USBMUX_PROTO_H_
#define _HAKIOS_USBMUX_PROTO_H_

#include <stdint.h>
#include <stdbool.h>

/* Starts the /dev/hakios-usbmux <-> 127.0.0.1 TCP multiplexer threads. */
void usbmux_bridge_start(void);

/* AFC server: serves root_dir (e.g. "/private/var/mobile/Media" or "/") on an accepted TCP fd. */
void afc_serve_client(int fd, const char *root_dir);

/* Starts an ephemeral TCP listener on 127.0.0.1 and returns the bound port (0 on error). */
uint16_t start_afc_listener(const char *root_dir);

#endif
