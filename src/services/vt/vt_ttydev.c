/* vt_ttydev.c - the vt's open /dev/tty descriptors (vt_ttydev.h). */
#include "vt_ttydev.h"

#include <stdlib.h>
#include <string.h>

vt_ttydev_t* vt_ttydev_open(vt_ttydevs_t* devs, int32_t sysfs_ep, uint32_t stream, uint32_t slot) {
    vt_ttydev_t* dev = (vt_ttydev_t*)malloc(sizeof(*dev));
    if (!dev) {
        return 0;
    }
    memset(dev, 0, sizeof(*dev));
    dev->sysfs_ep = sysfs_ep;
    dev->stream = stream;
    dev->slot = slot;
    dev->next = devs->head;
    devs->head = dev;
    return dev;
}

vt_ttydev_t* vt_ttydev_find(vt_ttydevs_t* devs, int32_t sysfs_ep, uint32_t stream) {
    for (vt_ttydev_t* dev = devs->head; dev; dev = dev->next) {
        if (dev->sysfs_ep == sysfs_ep && dev->stream == stream) {
            return dev;
        }
    }
    return 0;
}

void vt_ttydev_close(vt_ttydevs_t* devs, vt_ttydev_t* dev) {
    for (vt_ttydev_t** link = &devs->head; *link; link = &(*link)->next) {
        if (*link == dev) {
            *link = dev->next;
            free(dev);
            return;
        }
    }
}

uint32_t vt_ttydev_forget_others(vt_ttydevs_t* devs, int32_t keep_ep) {
    uint32_t forgotten = 0;
    vt_ttydev_t** link = &devs->head;
    while (*link) {
        vt_ttydev_t* dev = *link;
        if (keep_ep >= 0 && dev->sysfs_ep == keep_ep) {
            link = &dev->next;
            continue;
        }
        *link = dev->next;
        free(dev);
        forgotten++;
    }
    return forgotten;
}

void vt_ttydev_commit(vt_ttydevs_t* devs, uint32_t slot, uint8_t ch) {
    for (vt_ttydev_t* dev = devs->head; dev; dev = dev->next) {
        if (dev->slot != slot || dev->hung_up || dev->q_len >= VT_TTYDEV_QUEUE) {
            continue;
        }
        dev->q[(dev->q_head + dev->q_len) % VT_TTYDEV_QUEUE] = ch;
        dev->q_len++;
    }
}

void vt_ttydev_hangup_slot(vt_ttydevs_t* devs, uint32_t slot) {
    for (vt_ttydev_t* dev = devs->head; dev; dev = dev->next) {
        if (dev->slot == slot) {
            dev->hung_up = 1;
        }
    }
}

uint32_t vt_ttydev_peek(const vt_ttydev_t* dev, uint8_t* out, uint32_t cap) {
    uint32_t n = 0;
    while (n < cap && n < dev->q_len) {
        out[n] = dev->q[(dev->q_head + n) % VT_TTYDEV_QUEUE];
        n++;
    }
    return n;
}

void vt_ttydev_drop(vt_ttydev_t* dev, uint32_t n) {
    if (n > dev->q_len) {
        n = dev->q_len;
    }
    dev->q_head = (uint16_t)((dev->q_head + n) % VT_TTYDEV_QUEUE);
    dev->q_len = (uint16_t)(dev->q_len - n);
}

uint32_t vt_ttydev_take(vt_ttydev_t* dev, uint8_t* out, uint32_t cap) {
    uint32_t n = vt_ttydev_peek(dev, out, cap);
    vt_ttydev_drop(dev, n);
    return n;
}

int vt_ttydev_ready(const vt_ttydev_t* dev) {
    return dev->q_len > 0 || dev->hung_up;
}
