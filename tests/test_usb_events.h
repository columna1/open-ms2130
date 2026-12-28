/* SPDX-License-Identifier: MIT */
#ifndef TEST_USB_EVENTS_H
#define TEST_USB_EVENTS_H

/* The simulated event buffer of the USB controller, for the tests of src/usb_hid.c, which include that before this: 64
 * entries, the controller writes at wr, `waiting` are not acknowledged. It fails the test when an event that isn't
 * there is read or acknowledged */
#define RING (DWC3_DMA_EVT_SIZE / 4u)
static uint32_t ring[RING];
static unsigned wr, waiting, pushed, acked;
static void push(uint32_t ev) {
    CHECK(waiting < RING);              /* an overflow kills USB */
    ring[wr] = ev; wr = (wr + 1u) % RING; waiting++; pushed++;
}
uint32_t dwc3_reg_read(uint16_t addr) { CHECK(addr == DWC3_GEVNTCOUNT0); return waiting * 4u; }
void dwc3_reg_write(uint16_t addr, uint32_t val) {
    CHECK(addr == DWC3_GEVNTCOUNT0 && val == 4u);
    CHECK(waiting);                     /* acknowledged an event that isn't there */
    waiting--; acked++;
}
uint32_t dwc3_mem_read32(uint16_t addr) {
    CHECK(addr >= DWC3_DMA_EVT_BUF && addr < DWC3_DMA_EVT_BUF + DWC3_DMA_EVT_SIZE && !(addr & 3u));
    CHECK(waiting);                     /* read an event that isn't there */
    CHECK((addr - DWC3_DMA_EVT_BUF) / 4u == (wr + RING - waiting) % RING);      /* the oldest */
    return ring[(addr - DWC3_DMA_EVT_BUF) / 4u];
}

#endif /* TEST_USB_EVENTS_H */
