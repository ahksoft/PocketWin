/* Android USB host backend for ring mode — PocketNT adaptation of WinDroid's usb_host.c
 * Implements usb_backend using Android's usbfs ioctls. One worker thread per device. */
#define _GNU_SOURCE
#include "usb_engine.h"
#include <android/log.h>
#include <errno.h>
#include <jni.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define TAG "PocketNUSB"
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

/* usbfs ioctl definitions (from linux/usbdevice_fs.h) */
#define USBDEVFS_GET_SPEED          _IOR('U', 130, int)
#define USBDEVFS_SUBMITURB          _IOW('U', 10, struct usbdevfs_urb)
#define USBDEVFS_DISCARDURB         _IOW('U', 11, struct usbdevfs_urb)
#define USBDEVFS_REAPURB            _IOW('U', 12, struct usbdevfs_urb *)
#define USBDEVFS_REAPURBNDELAY      _IOW('U', 13, struct usbdevfs_urb *)
#define USBDEVFS_SETINTERFACE       _IOW('U', 14, struct usbdevfs_setinterface)
#define USBDEVFS_CLAIMINTERFACE     _IOW('U', 15, int)
#define USBDEVFS_RELEASEINTERFACE   _IOW('U', 16, int)

struct usbdevfs_urb {
    unsigned char type;
    unsigned char endpoint;
    int status;
    int flags;
    void *buffer;
    int buffer_length;
    int actual_length;
    int start_frame;
    int number_of_packets;
    int error_count;
    void *usercontext;
};

struct usbdevfs_setinterface {
    unsigned int interface;
    unsigned int altsetting;
};

#define USBDEVFS_URB_TYPE_CONTROL   0
#define USBDEVFS_URB_TYPE_ISOCHRONOUS 1
#define USBDEVFS_URB_TYPE_BULK      2
#define USBDEVFS_URB_TYPE_INTERRUPT 3
#define USBDEVFS_URB_SHORT_NOT_OK   1
#define USBDEVFS_URB_ZERO_PACKET    4

struct pending {
    struct usbdevfs_urb urb;
    int used;
    uint64_t seqnum;
    uint8_t dir;
    uint8_t *buf;
    uint32_t len;
};

struct dev {
    int fd;
    pthread_t worker;
    struct usb_engine engine;
    struct pending inflight[256];
    int inflight_count;
    volatile int running;
};

static int submit_urb(void *dev, const struct hw_usb_sub *s, uint8_t *arena, struct usb_done *out)
{
    struct dev *d = (struct dev *)dev;
    struct pending *q = NULL;
    for (int i = 0; i < 256; i++) if (!d->inflight[i].used) { q = &d->inflight[i]; break; }
    if (!q) return -ENOMEM;

    memset(q, 0, sizeof *q);
    q->used = 1;
    q->seqnum = s->seqnum;
    q->dir = s->dir;
    q->len = s->length;

    if (s->op == HW_USB_OP_CTRL) {
        q->buf = malloc(s->length + 8);
        if (!q->buf) return -ENOMEM;
        memcpy(q->buf, s->setup, 8);
        if (s->dir == HW_USB_DIR_OUT && s->length) memcpy(q->buf + 8, arena + s->arena_off, s->length);
        q->urb.type = USBDEVFS_URB_TYPE_CONTROL;
        q->urb.endpoint = 0;
        q->urb.buffer = q->buf;
        q->urb.buffer_length = 8 + s->length;
    } else {
        uint8_t addr = s->ep | (s->dir ? 0x80 : 0);
        q->urb.type = (s->op == HW_USB_OP_INT) ? USBDEVFS_URB_TYPE_INTERRUPT : USBDEVFS_URB_TYPE_BULK;
        q->urb.endpoint = addr;
        q->urb.buffer = arena + s->arena_off;
        q->urb.buffer_length = s->length;
        q->buf = NULL;
    }
    q->urb.usercontext = q;
    q->urb.flags = 0;
    if (s->flags & 0x1) q->urb.flags |= USBDEVFS_URB_SHORT_NOT_OK;
    if (s->flags & 0x40) q->urb.flags |= USBDEVFS_URB_ZERO_PACKET;

    int r = ioctl(d->fd, USBDEVFS_SUBMITURB, &q->urb);
    if (r) {
        free(q->buf);
        q->used = 0;
        return -errno;
    }
    return 1;  // queued
}

static int reap_urb(void *dev, struct usb_done *out)
{
    struct dev *d = (struct dev *)dev;
    struct usbdevfs_urb *u = NULL;
    int r = ioctl(d->fd, USBDEVFS_REAPURBNDELAY, &u);
    if (r < 0) return (errno == EAGAIN || errno == EINVAL) ? 0 : -errno;
    if (!u) return 0;

    struct pending *q = (struct pending *)u;
    int32_t st = u->status ? (u->status < 0 ? u->status : -u->status) : 0;
    int32_t st_abs = st > 0 ? -st : st;
    if (st && st_abs != -ENOENT && st_abs != -ECONNRESET) {
        static int told;
        if (told++ < 40)
            LOG("ep %02x done with %d (%s), %d bytes", u->endpoint, st, strerror((int)st_abs), u->actual_length);
    }
    uint32_t act = (uint32_t)u->actual_length;
    if (q->urb.type == USBDEVFS_URB_TYPE_CONTROL) {
        if (q->dir && act) memmove(q->buf, q->buf + 8, act);
    }
    out->seqnum = q->seqnum;
    out->op = (q->urb.type == USBDEVFS_URB_TYPE_CONTROL) ? HW_USB_OP_CTRL :
              (q->urb.type == USBDEVFS_URB_TYPE_INTERRUPT) ? HW_USB_OP_INT : HW_USB_OP_BULK;
    out->status = st;
    out->actual_length = act;
    out->start_frame = 0;
    out->nr_packets = 0;
    out->error_count = u->error_count;
    free(q->buf);
    q->used = 0;
    return 1;
}

static void cancel_urb(void *dev, uint64_t seqnum)
{
    struct dev *d = (struct dev *)dev;
    for (int i = 0; i < 256; i++) {
        if (d->inflight[i].used && d->inflight[i].seqnum == seqnum) {
            ioctl(d->fd, USBDEVFS_DISCARDURB, &d->inflight[i].urb);
            break;
        }
    }
}

static void cancel_all(void *dev)
{
    struct dev *d = (struct dev *)dev;
    for (int i = 0; i < 256; i++) {
        if (d->inflight[i].used) {
            ioctl(d->fd, USBDEVFS_DISCARDURB, &d->inflight[i].urb);
        }
    }
}

static const struct usb_backend usbfs_backend = {
    .submit = submit_urb,
    .reap = reap_urb,
    .cancel = cancel_urb,
    .cancel_all = cancel_all,
};

static void *worker_thread(void *arg)
{
    struct dev *d = (struct dev *)arg;
    int backoff = 0;
    while (d->running) {
        int did = usb_engine_poll(&d->engine, 64);
        if (did == 0) {
            if (backoff < 1000) backoff += 10;
            usleep(backoff);
        } else {
            backoff = 0;
        }
        int sp = ioctl(d->fd, USBDEVFS_GET_SPEED, 0);
        if (sp < 0 && errno == ENODEV) {
            d->running = 0;
            break;
        }
    }
    return NULL;
}

JNIEXPORT jlong JNICALL
Java_com_pocketnt_app_UsbBridge_nativeRingAttach(JNIEnv *env, jobject self, jint fd, jint busnum, jint devnum,
                                                  jint vid, jint pid, jint speed, jbyteArray desc)
{
    (void)env; (void)self;
    struct dev *d = calloc(1, sizeof *d);
    if (!d) return -ENOMEM;
    d->fd = fd;
    d->running = 1;
    usb_engine_init(&d->engine, NULL, 0, &usbfs_backend, d);
    jsize desc_len = (*env)->GetArrayLength(env, desc);
    uint8_t *desc_buf = malloc(desc_len);
    (*env)->GetByteArrayRegion(env, desc, 0, desc_len, (jbyte *)desc_buf);
    int slot = 0; // Will be set by Java side
    usb_engine_fail_all(&d->engine);
    // Offer device in shared region (to be set by Java)
    if (pthread_create(&d->worker, NULL, worker_thread, d)) {
        free(desc_buf);
        free(d);
        return -errno;
    }
    return (jlong)(intptr_t)d;
}

JNIEXPORT void JNICALL
Java_com_pocketnt_app_UsbBridge_nativeRingDetach(JNIEnv *env, jobject self, jlong handle)
{
    (void)env; (void)self;
    struct dev *d = (struct dev *)(intptr_t)handle;
    if (!d) return;
    d->running = 0;
    pthread_join(d->worker, NULL);
    usb_engine_fail_all(&d->engine);
    for (int i = 0; i < 256; i++) if (d->inflight[i].used) free(d->inflight[i].buf);
    free(d);
}