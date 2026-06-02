#ifndef XLINK_USB_H
#define XLINK_USB_H

#include <linux/usb.h>
#include <linux/miscdevice.h>
#include <linux/kfifo.h>
#include <linux/wait.h>

#define XLINK_BUF_SIZE (64 * 1024)

struct xlink_dev {
    struct usb_device *udev;
    int ep_in;
    int ep_out;
    struct urb *read_urb;
    char *read_buf;
    struct miscdevice misc;
    int open_count;
    struct kfifo fifo;
    spinlock_t fifo_lock;
    wait_queue_head_t wq;
};

void xlink_read_cb(struct urb *urb);

int xlink_transaction(struct xlink_dev *dev,
                       const void *req, size_t req_len,
                       void *resp, size_t *resp_len);

int xlink_virtio_init(struct xlink_dev *dev);
void xlink_virtio_cleanup(struct xlink_dev *dev);

#endif
