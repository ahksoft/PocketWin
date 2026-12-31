/* USB ring engine backend interface — PocketNT adaptation of WinDroid's usb_engine.h */
#pragma once
#include "hw_usb.h"

struct usb_done {
    uint64_t seqnum;
    uint8_t op;
    int32_t status;
    uint32_t actual_length;
    uint32_t start_frame;
    uint32_t nr_packets;
    uint32_t error_count;
};

struct usb_backend {
    /* submit: return 0 = done synchronously, 1 = queued (will be reaped later), <0 = error */
    int (*submit)(void *dev, const struct hw_usb_sub *s, uint8_t *arena, struct usb_done *out);
    /* reap: return 1 if completion available (fills out), 0 if none, <0 error */
    int (*reap)(void *dev, struct usb_done *out);
    void (*cancel)(void *dev, uint64_t seqnum);
    void (*cancel_all)(void *dev);
};

struct usb_engine {
    struct hw_usb_slot slot;
    const struct usb_backend *be;
    void *dev;
    int inflight;
    uint64_t submits;
    uint64_t completions;
};

void usb_region_init(void *region);
int usb_table_offer(void *region, unsigned slot, uint32_t bus_id, uint16_t vid, uint16_t pid,
                    uint32_t speed, const uint8_t *desc, uint32_t desc_len);
void usb_table_retire(void *region, unsigned slot);
void usb_engine_init(struct usb_engine *e, void *region, unsigned slot,
                     const struct usb_backend *be, void *dev);
int usb_engine_poll(struct usb_engine *e, int max);
void usb_engine_fail_all(struct usb_engine *e);