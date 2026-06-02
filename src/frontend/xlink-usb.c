#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/usb.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/kfifo.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <linux/completion.h>
#include <linux/mutex.h>

#define XLINK_VID 0x1d6b
#define XLINK_PID 0x0104
#define XLINK_BUF_SIZE (64 * 1024)

struct xlink_virtio_dev;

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
    struct mutex xmit_lock;
    struct xlink_virtio_dev *xvdev_rng;
    struct xlink_virtio_dev *xvdev_blk;
};

/* Forward declarations for virtio transport (compiled in same module) */
struct xlink_virtio_dev *xlink_virtio_init(struct xlink_dev *dev, u16 device_id);
void xlink_virtio_cleanup(struct xlink_virtio_dev *xvdev);

#define VIRTIO_ID_RNG 4
#define VIRTIO_ID_BLK 2

static struct usb_device_id xlink_id_table[] = {
    { USB_DEVICE(XLINK_VID, XLINK_PID) },
    { }
};
MODULE_DEVICE_TABLE(usb, xlink_id_table);

void xlink_read_cb(struct urb *urb)
{
    struct xlink_dev *dev = urb->context;
    int status = urb->status;

    if (!dev)
        return;

    if (status == -ENOENT || status == -ECONNRESET || status == -ESHUTDOWN)
        return;

    if (status == 0 && urb->actual_length > 0) {
        unsigned long flags;
        spin_lock_irqsave(&dev->fifo_lock, flags);
        if (kfifo_avail(&dev->fifo) >= urb->actual_length)
            kfifo_in(&dev->fifo, urb->transfer_buffer, urb->actual_length);
        spin_unlock_irqrestore(&dev->fifo_lock, flags);
        wake_up_interruptible(&dev->wq);
    }

    usb_fill_bulk_urb(urb, dev->udev,
                      usb_rcvbulkpipe(dev->udev, dev->ep_in),
                      urb->transfer_buffer, XLINK_BUF_SIZE,
                      xlink_read_cb, dev);
    usb_submit_urb(urb, GFP_ATOMIC);
}

struct xfer_state {
    struct completion done;
    int status;
};

static void xfer_cb(struct urb *urb)
{
    struct xfer_state *xs = urb->context;
    xs->status = urb->status;
    complete(&xs->done);
}

int xlink_transaction(struct xlink_dev *dev,
                       const void *req, size_t req_len,
                       void *resp, size_t *resp_len)
{
    struct xfer_state xs;
    struct urb *write_urb, *read_urb;
    void *kbuf;
    int ret;

    mutex_lock(&dev->xmit_lock);
    usb_kill_urb(dev->read_urb);

    kbuf = kmemdup(req, req_len, GFP_KERNEL);
    if (!kbuf) {
        ret = -ENOMEM;
        goto restart;
    }

    write_urb = usb_alloc_urb(0, GFP_KERNEL);
    if (!write_urb) {
        kfree(kbuf);
        ret = -ENOMEM;
        goto restart;
    }

    init_completion(&xs.done);
    usb_fill_bulk_urb(write_urb, dev->udev,
                      usb_sndbulkpipe(dev->udev, dev->ep_out),
                      kbuf, req_len, xfer_cb, &xs);
    write_urb->transfer_flags |= URB_FREE_BUFFER;

    ret = usb_submit_urb(write_urb, GFP_KERNEL);
    usb_free_urb(write_urb);
    if (ret)
        goto restart;

    wait_for_completion(&xs.done);
    if (xs.status < 0) {
        ret = xs.status;
        goto restart;
    }

    read_urb = usb_alloc_urb(0, GFP_KERNEL);
    if (!read_urb) {
        ret = -ENOMEM;
        goto restart;
    }

    init_completion(&xs.done);
    usb_fill_bulk_urb(read_urb, dev->udev,
                      usb_rcvbulkpipe(dev->udev, dev->ep_in),
                      resp, *resp_len, xfer_cb, &xs);

    ret = usb_submit_urb(read_urb, GFP_KERNEL);
    if (ret) {
        usb_free_urb(read_urb);
        goto restart;
    }

    wait_for_completion(&xs.done);
    if (xs.status == 0)
        *resp_len = read_urb->actual_length;
    else
        ret = xs.status;
    usb_free_urb(read_urb);

restart:
    usb_fill_bulk_urb(dev->read_urb, dev->udev,
                      usb_rcvbulkpipe(dev->udev, dev->ep_in),
                      dev->read_buf, XLINK_BUF_SIZE,
                      xlink_read_cb, dev);
    usb_submit_urb(dev->read_urb, GFP_KERNEL);
    mutex_unlock(&dev->xmit_lock);
    return ret;
}

static int xlink_open(struct inode *inode, struct file *file)
{
    struct xlink_dev *dev = container_of(file->private_data, struct xlink_dev, misc);

    if (dev->open_count)
        return -EBUSY;

    dev->open_count = 1;
    file->private_data = dev;
    return 0;
}

static int xlink_release(struct inode *inode, struct file *file)
{
    struct xlink_dev *dev = file->private_data;
    dev->open_count = 0;
    return 0;
}

static ssize_t xlink_read(struct file *file, char __user *buf,
                           size_t count, loff_t *ppos)
{
    struct xlink_dev *dev = file->private_data;
    unsigned int copied;
    int ret;

    ret = wait_event_interruptible(dev->wq, kfifo_len(&dev->fifo) > 0);
    if (ret)
        return ret;

    spin_lock_irq(&dev->fifo_lock);
    ret = kfifo_to_user(&dev->fifo, buf, count, &copied);
    spin_unlock_irq(&dev->fifo_lock);

    if (ret)
        return ret;

    return (ssize_t)copied;
}

static ssize_t xlink_write(struct file *file, const char __user *buf,
                            size_t count, loff_t *ppos)
{
    struct xlink_dev *dev = file->private_data;
    struct urb *urb;
    char *kbuf;
    int ret;

    count = min(count, (size_t)XLINK_BUF_SIZE);

    kbuf = kmalloc(count, GFP_KERNEL);
    if (!kbuf)
        return -ENOMEM;

    if (copy_from_user(kbuf, buf, count)) {
        kfree(kbuf);
        return -EFAULT;
    }

    urb = usb_alloc_urb(0, GFP_KERNEL);
    if (!urb) {
        kfree(kbuf);
        return -ENOMEM;
    }

    usb_fill_bulk_urb(urb, dev->udev,
                      usb_sndbulkpipe(dev->udev, dev->ep_out),
                      kbuf, count, NULL, NULL);
    urb->transfer_flags |= URB_FREE_BUFFER;

    ret = usb_submit_urb(urb, GFP_KERNEL);
    if (ret) {
        usb_free_urb(urb);
        return ret;
    }

    usb_free_urb(urb);
    return (ssize_t)count;
}

static const struct file_operations xlink_fops = {
    .owner   = THIS_MODULE,
    .open    = xlink_open,
    .release = xlink_release,
    .read    = xlink_read,
    .write   = xlink_write,
};

static int xlink_probe(struct usb_interface *intf,
                        const struct usb_device_id *id)
{
    struct usb_device *udev = interface_to_usbdev(intf);
    struct usb_host_interface *alt = intf->cur_altsetting;
    struct xlink_dev *dev;
    int i, ret;

    dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;

    dev->udev = usb_get_dev(udev);

    for (i = 0; i < alt->desc.bNumEndpoints; i++) {
        struct usb_endpoint_descriptor *ep = &alt->endpoint[i].desc;
        if (usb_endpoint_is_bulk_in(ep))
            dev->ep_in = usb_endpoint_num(ep) | USB_DIR_IN;
        else if (usb_endpoint_is_bulk_out(ep))
            dev->ep_out = usb_endpoint_num(ep);
    }

    if (!dev->ep_in || !dev->ep_out) {
        dev_err(&intf->dev, "missing bulk endpoints (in=%d out=%d)\n",
                dev->ep_in, dev->ep_out);
        goto err_put;
    }

    spin_lock_init(&dev->fifo_lock);
    init_waitqueue_head(&dev->wq);
    mutex_init(&dev->xmit_lock);

    ret = kfifo_alloc(&dev->fifo, PAGE_SIZE, GFP_KERNEL);
    if (ret)
        goto err_put;

    dev->misc.minor = MISC_DYNAMIC_MINOR;
    dev->misc.name = "xlink-usb";
    dev->misc.fops = &xlink_fops;
    ret = misc_register(&dev->misc);
    if (ret) {
        dev_err(&intf->dev, "misc_register failed: %d\n", ret);
        goto err_fifo;
    }

    dev->read_buf = kmalloc(XLINK_BUF_SIZE, GFP_KERNEL);
    if (!dev->read_buf) {
        ret = -ENOMEM;
        goto err_misc;
    }

    dev->read_urb = usb_alloc_urb(0, GFP_KERNEL);
    if (!dev->read_urb) {
        ret = -ENOMEM;
        goto err_buf;
    }

    usb_fill_bulk_urb(dev->read_urb, dev->udev,
                      usb_rcvbulkpipe(dev->udev, dev->ep_in),
                      dev->read_buf, XLINK_BUF_SIZE,
                      xlink_read_cb, dev);

    ret = usb_submit_urb(dev->read_urb, GFP_KERNEL);
    if (ret) {
        dev_err(&intf->dev, "read urb submit failed: %d\n", ret);
        goto err_urb;
    }

    usb_set_intfdata(intf, dev);
    dev_info(&intf->dev, "xlink-usb: attached (ep_in=0x%02x ep_out=0x%02x)\n",
             dev->ep_in, dev->ep_out);

    dev->xvdev_rng = xlink_virtio_init(dev, VIRTIO_ID_RNG);
    if (IS_ERR(dev->xvdev_rng))
        dev_warn(&intf->dev, "xlink-virtio rng init failed: %ld\n",
                 PTR_ERR(dev->xvdev_rng));

    dev->xvdev_blk = xlink_virtio_init(dev, VIRTIO_ID_BLK);
    if (IS_ERR(dev->xvdev_blk))
        dev_warn(&intf->dev, "xlink-virtio blk init failed: %ld\n",
                 PTR_ERR(dev->xvdev_blk));

    return 0;

err_urb:
    usb_free_urb(dev->read_urb);
err_buf:
    kfree(dev->read_buf);
err_misc:
    misc_deregister(&dev->misc);
err_fifo:
    kfifo_free(&dev->fifo);
err_put:
    usb_put_dev(dev->udev);
    kfree(dev);
    return ret;
}

static void xlink_disconnect(struct usb_interface *intf)
{
    struct xlink_dev *dev = usb_get_intfdata(intf);

    usb_set_intfdata(intf, NULL);

    if (dev) {
        if (!IS_ERR_OR_NULL(dev->xvdev_blk))
            xlink_virtio_cleanup(dev->xvdev_blk);
        if (!IS_ERR_OR_NULL(dev->xvdev_rng))
            xlink_virtio_cleanup(dev->xvdev_rng);
        usb_kill_urb(dev->read_urb);
        usb_free_urb(dev->read_urb);
        kfree(dev->read_buf);
        misc_deregister(&dev->misc);
        kfifo_free(&dev->fifo);
        usb_put_dev(dev->udev);
        kfree(dev);
        dev_info(&intf->dev, "xlink-usb: detached\n");
    }
}

static struct usb_driver xlink_driver = {
    .name       = "xlink-usb",
    .id_table   = xlink_id_table,
    .probe      = xlink_probe,
    .disconnect = xlink_disconnect,
};

module_usb_driver(xlink_driver);

MODULE_AUTHOR("xlink-bus");
MODULE_DESCRIPTION("xlink-bus USB host driver (async URBs)");
MODULE_LICENSE("GPL");
