/*
 * PCIe QCA6490 (WCN6855-family) Wi-Fi bring-up and runtime interface (board/wifi_pcie.c).
 */
#ifndef _DARWIN_WIFI_PCIE_H
#define _DARWIN_WIFI_PCIE_H

#include <stdbool.h>
#include <stdint.h>

void		 darwin_wifi_pcie_init(void);
void		 darwin_wifi_pcie_stop(void);
void		 darwin_wifi_pcie_quiesce(void);

uint32_t	 darwin_wifi_pcie_option(const char *name);
bool		 darwin_wifi_pcie_ready(void);
void		*darwin_wifi_pcie_driver_memory(unsigned long size, unsigned long long *iova);
const uint8_t	*darwin_wifi_pcie_driver_file(const char *name, uint64_t *size);
void		*darwin_wifi_pcie_driver_bar(void);
uint32_t	 darwin_wifi_pcie_register_read(uint32_t offset);
void		 darwin_wifi_pcie_register_write(uint32_t offset, uint32_t value);

bool		 darwin_wifi_pcie_radio_supply_on(const char *name, unsigned millivolts);

bool		 darwin_wifi_pcie_qrtr_attach(int (*send)(const void *, unsigned));
void		 darwin_wifi_pcie_qrtr_deliver(const void *packet, unsigned length);
void		 darwin_wifi_pcie_qrtr_poll(void);
void		 darwin_wifi_pcie_qrtr_detach(void);

#endif
