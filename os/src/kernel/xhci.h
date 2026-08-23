#ifndef XHCI_H
#define XHCI_H

#include "types.h"

/* MSI-X delivery vector + kernel IRQ for the xHCI controller.
 * 0x49 (irq 41) is free: PIC 0x20-0x2F, IPIs 0x41-0x44, syscall 0x80,
 * e1000 MSI-X 0x48/40. IDT stubs 72-79 already exist (isr.S). */
#define XHCI_MSIX_VECTOR  0x49
#define XHCI_MSIX_IRQ     (XHCI_MSIX_VECTOR - 32)

/* xHCI host controller state, exported for the kernel self-test */
#define XHCI_ST_READY        (1u << 0)  /* controller reset + init complete  */
#define XHCI_ST_MSIX         (1u << 1)  /* MSI-X enabled                     */
#define XHCI_ST_EVENT        (1u << 2)  /* event ring is live (event seen)   */
#define XHCI_ST_PORT         (1u << 3)  /* port with a connected device      */
#define XHCI_ST_ADDRESSED    (1u << 4)  /* device addressed (slot assigned)  */
#define XHCI_ST_CONFIGURED   (1u << 5)  /* EP1 IN configured                 */
#define XHCI_ST_KEYS         (1u << 6)  /* HID key report received           */

void    xhci_init(void);
int     xhci_present(void);
uint32_t xhci_test_status(void);

#endif