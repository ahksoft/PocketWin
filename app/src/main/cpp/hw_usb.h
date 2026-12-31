/* USB passthrough over shared RAM (ring mode) — PocketNT adaptation of WinDroid's hw_usb.h
 * Region layout: 64 MiB total, 8 slots, each with 4 KiB control + 32 KiB submit ring + 32 KiB completion ring + ~7.9 MiB arena */
#pragma once
#include <stdint.h>
#include <stddef.h>

#define HW_USB_MAGIC        "HWUSB100"
#define HW_USB_VERSION      1
#define HW_USB_SIZE         (64 * 1024 * 1024)
#define HW_USB_SLOTS        8
#define HW_USB_RING_ENTRIES 256
#define HW_USB_ENTRY_SIZE   128
#define HW_USB_DESC_MAX     4096
#define HW_USB_CTRL_SIZE    4096
#define HW_USB_RING_SIZE    (HW_USB_RING_ENTRIES * HW_USB_ENTRY_SIZE)
#define HW_USB_SLOT_STRIDE  (HW_USB_CTRL_SIZE + 2 * HW_USB_RING_SIZE + (HW_USB_SIZE - HW_USB_CTRL_SIZE - 2 * HW_USB_RING_SIZE * HW_USB_SLOTS) / HW_USB_SLOTS)

enum hw_usb_speed { HW_USB_LOW = 1, HW_USB_FULL = 2, HW_USB_HIGH = 3, HW_USB_SUPER = 5, HW_USB_SUPER_PLUS = 6 };
enum hw_usb_state { HW_USB_FREE = 0, HW_USB_OFFERED = 1, HW_USB_ATTACHED = 2, HW_USB_DETACHING = 3 };
enum hw_usb_op { HW_USB_OP_CTRL = 1, HW_USB_OP_BULK = 2, HW_USB_OP_INT = 3, HW_USB_OP_ISO = 4, HW_USB_OP_UNLINK = 5, HW_USB_OP_SET_INTERFACE = 6, HW_USB_OP_SET_CONFIG = 7, HW_USB_OP_CLEAR_HALT = 8, HW_USB_OP_RESET = 9 };
enum hw_usb_dir { HW_USB_DIR_OUT = 0, HW_USB_DIR_IN = 1 };

struct hw_usb_dev_entry {
    uint32_t state;
    uint32_t generation;
    uint32_t bus_id;
    uint16_t vendor;
    uint16_t product;
    uint32_t speed;
    uint32_t desc_len;
    uint32_t guest_port;
    uint32_t reserved[9];
    uint8_t desc[HW_USB_DESC_MAX];
};

struct hw_usb_global {
    char magic[8];
    uint32_t version;
    uint32_t slots;
    uint32_t slot_stride;
    uint32_t host_state;
    uint32_t guest_state;
    uint64_t table_gen;
    struct hw_usb_dev_entry dev[HW_USB_SLOTS];
};

struct hw_usb_ctrl {
    uint64_t sub_head;
    uint64_t sub_tail;
    uint64_t cmp_head;
    uint64_t cmp_tail;
    uint32_t guest_sleep;
    uint32_t host_sleep;
    uint32_t slot_generation;
    uint32_t reserved;
    uint64_t submits;
    uint64_t completions;
    uint64_t bytes_out;
    uint64_t bytes_in;
};

struct hw_usb_sub {
    uint64_t seqnum;
    uint8_t op;
    uint8_t dir;
    uint8_t ep;
    uint8_t flags;
    uint32_t length;
    uint32_t arena_off;
    uint32_t iso_off;
    uint32_t nr_packets;
    uint32_t unlink_seq;
    uint8_t setup[8];
    uint32_t stream_id;
    uint32_t reserved[14];
};

struct hw_usb_cmp {
    uint64_t seqnum;
    uint8_t op;
    int32_t status;
    uint32_t actual_length;
    uint32_t start_frame;
    uint32_t nr_packets;
    uint32_t error_count;
    uint32_t reserved[25];
};

struct hw_usb_iso {
    uint32_t offset;
    uint32_t length;
    uint32_t actual_length;
    int32_t status;
};

struct hw_usb_slot {
    struct hw_usb_ctrl *ctrl;
    struct hw_usb_sub *sub;
    struct hw_usb_cmp *cmp;
    uint8_t *arena;
};

static inline struct hw_usb_slot hw_usb_slot_at(void *region, unsigned slot) {
    struct hw_usb_global *g = (struct hw_usb_global *)region;
    uint8_t *base = (uint8_t *)region + HW_USB_CTRL_SIZE + slot * HW_USB_SLOT_STRIDE;
    struct hw_usb_slot s;
    s.ctrl = (struct hw_usb_ctrl *)base;
    s.sub = (struct hw_usb_sub *)(base + HW_USB_CTRL_SIZE);
    s.cmp = (struct hw_usb_cmp *)(base + HW_USB_CTRL_SIZE + HW_USB_RING_SIZE);
    s.arena = (uint8_t *)(base + HW_USB_CTRL_SIZE + 2 * HW_USB_RING_SIZE);
    return s;
}

static inline int hw_usb_sub_pop(struct hw_usb_slot *s, struct hw_usb_sub *out) {
    uint64_t tail = __atomic_load_n(&s->ctrl->sub_tail, __ATOMIC_ACQUIRE);
    uint64_t head = __atomic_load_n(&s->ctrl->sub_head, __ATOMIC_ACQUIRE);
    if (tail == head) return -1;
    *out = s->sub[tail % HW_USB_RING_ENTRIES];
    __atomic_store_n(&s->ctrl->sub_tail, tail + 1, __ATOMIC_RELEASE);
    return 0;
}

static inline int hw_usb_cmp_push(struct hw_usb_slot *s, const struct hw_usb_cmp *in) {
    uint64_t head = __atomic_load_n(&s->ctrl->cmp_head, __ATOMIC_ACQUIRE);
    uint64_t tail = __atomic_load_n(&s->ctrl->cmp_tail, __ATOMIC_ACQUIRE);
    if (head - tail >= HW_USB_RING_ENTRIES) return -1;
    s->cmp[head % HW_USB_RING_ENTRIES] = *in;
    __atomic_store_n(&s->ctrl->cmp_head, head + 1, __ATOMIC_RELEASE);
    return 0;
}

static inline int hw_usb_cmp_pop(struct hw_usb_slot *s, struct hw_usb_cmp *out) {
    uint64_t tail = __atomic_load_n(&s->ctrl->cmp_tail, __ATOMIC_ACQUIRE);
    uint64_t head = __atomic_load_n(&s->ctrl->cmp_head, __ATOMIC_ACQUIRE);
    if (tail == head) return -1;
    *out = s->cmp[tail % HW_USB_RING_ENTRIES];
    __atomic_store_n(&s->ctrl->cmp_tail, tail + 1, __ATOMIC_RELEASE);
    return 0;
}