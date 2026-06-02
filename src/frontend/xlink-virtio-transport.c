#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/device.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <linux/mm.h>
#include <linux/workqueue.h>

#define VIRTIO_ID_RNG 4
#define VIRTIO_ID_BLK 2

struct xlink_dev;
extern int xlink_transaction(struct xlink_dev *dev,
                              const void *req, size_t req_len,
                              void *resp, size_t *resp_len);

#include "xlink-virtio-protocol.h"

#define XLINK_VQ_NUM 256

struct xlink_virtio_dev {
    struct xlink_dev *xldev;
    struct virtio_device vdev;
    struct virtqueue *vq;
    void *vring_mem;
    struct vring vring;
    u16 last_avail_idx;
    u32 next_msg_id;
    u32 features;
    u16 device_id;
    u16 config_len;
    u8 status;
    struct work_struct kick_work;
};

#define to_xvdev(vd) container_of(vd, struct xlink_virtio_dev, vdev)

static int vtransaction(struct xlink_virtio_dev *xvdev, u32 opcode,
                         const void *payload, size_t plen,
                         void *resp, size_t *rlen)
{
    struct xlink_virtio_msg *msg;
    size_t total = sizeof(*msg) + plen;
    int ret;

    msg = kmalloc(total, GFP_KERNEL);
    if (!msg)
        return -ENOMEM;

    msg->msg_id = cpu_to_le32(++xvdev->next_msg_id);
    msg->opcode = cpu_to_le32(opcode);
    msg->device_id = cpu_to_le16(xvdev->device_id);
    msg->status = 0;
    msg->payload_len = cpu_to_le16(plen);
    if (payload && plen)
        memcpy(msg + 1, payload, plen);

    ret = xlink_transaction(xvdev->xldev, msg, total, resp, rlen);
    kfree(msg);
    return ret;
}

static u64 xlget_features(struct virtio_device *vdev)
{
    return to_xvdev(vdev)->features;
}

static int xlfinalize_features(struct virtio_device *vdev)
{
    struct xlink_virtio_dev *xvdev = to_xvdev(vdev);
    struct {
        struct xlink_virtio_msg hdr;
        struct xlink_init_resp pl;
    } resp;
    size_t rlen = sizeof(resp);
    __le32 feats = cpu_to_le32((u32)vdev->features);
    int ret;

    ret = vtransaction(xvdev, XLINK_OP_INIT, &feats, sizeof(feats), &resp, &rlen);
    if (ret < 0 || rlen < sizeof(resp))
        return -EIO;
    return 0;
}

static void xlget_config(struct virtio_device *vdev, unsigned int offset,
                          void *buf, unsigned int len)
{
    struct xlink_virtio_dev *xvdev = to_xvdev(vdev);
    memset(buf, 0, len);

    if (xvdev->device_id == 2) {
        /* virtio-blk: send CONFIG_READ over USB and receive CONFIG_DATA */
        struct {
            struct xlink_virtio_msg hdr;
            uint8_t data[256];
        } resp;
        size_t rlen = sizeof(resp);
        int ret = vtransaction(xvdev, XLINK_OP_CONFIG_READ, NULL, 0, &resp, &rlen);
        if (ret == 0 && rlen > sizeof(struct xlink_virtio_msg)) {
            size_t payload = rlen - sizeof(struct xlink_virtio_msg);
            size_t cpy = min_t(size_t, len,
                               payload > offset ? payload - offset : 0);
            memcpy(buf, resp.data + offset, cpy);
        }
    }
}

static void xlset_config(struct virtio_device *vdev, unsigned int offset,
                          const void *buf, unsigned int len)
{
}

static u8 xlget_status(struct virtio_device *vdev)
{
    return to_xvdev(vdev)->status;
}

static void xlset_status(struct virtio_device *vdev, u8 status)
{
    struct xlink_virtio_dev *xvdev = to_xvdev(vdev);
    struct xlink_virtio_msg resp;
    size_t rlen = sizeof(resp);
    __le32 s = cpu_to_le32(status);

    xvdev->status = status;
    vtransaction(xvdev, XLINK_OP_SET_STATUS, &s, sizeof(s), &resp, &rlen);
}

static void xlreset(struct virtio_device *vdev)
{
    xlset_status(vdev, 0);
}

static const char *xlbus_name(struct virtio_device *vdev)
{
    return "xlink";
}

static void xlcopy_in_data(struct vring *vr, u16 desc_idx,
                            const u8 *in_data, size_t in_data_avail,
                            struct virtio_device *vdev)
{
    unsigned int off = 0;
    u16 cur = desc_idx;
    for (;;) {
        struct vring_desc *d = &vr->desc[cur];
        u16 flags = virtio16_to_cpu(vdev, d->flags);
        u32 dlen = virtio32_to_cpu(vdev, d->len);

        if ((flags & VRING_DESC_F_WRITE) && dlen && off < in_data_avail) {
            void *buf = phys_to_virt((phys_addr_t)virtio64_to_cpu(vdev, d->addr));
            size_t copy = min(dlen, in_data_avail - off);
            memcpy(buf, in_data + off, copy);
            off += copy;
        }

        if (!(flags & VRING_DESC_F_NEXT))
            break;
        cur = virtio16_to_cpu(vdev, d->next);
    }
}

static void kick_worker(struct work_struct *work)
{
    struct xlink_virtio_dev *xvdev = container_of(work, struct xlink_virtio_dev, kick_work);
    struct vring *vr = &xvdev->vring;
    struct virtio_device *vdev = &xvdev->vdev;
    struct virtqueue *vq = xvdev->vq;

    while (true) {
        u16 avail_idx = virtio16_to_cpu(vdev, READ_ONCE(vr->avail->idx));
        if (xvdev->last_avail_idx == avail_idx)
            break;

        u16 desc_idx = virtio16_to_cpu(vdev,
                        vr->avail->ring[xvdev->last_avail_idx % vr->num]);

        u16 num_descs = 0;
        u32 out_len = 0, in_len = 0;
        {
            u16 cur = desc_idx;
            do {
                struct vring_desc *d = &vr->desc[cur];
                u16 flags = virtio16_to_cpu(vdev, d->flags);
                u32 dlen = virtio32_to_cpu(vdev, d->len);
                num_descs++;
                if (flags & VRING_DESC_F_WRITE)
                    in_len += dlen;
                else
                    out_len += dlen;
                if (!(flags & VRING_DESC_F_NEXT))
                    break;
                cur = virtio16_to_cpu(vdev, d->next);
            } while (1);
        }

        size_t msg_len = sizeof(struct xlink_virtio_msg)
                       + sizeof(struct xlink_kick_req)
                       + num_descs * sizeof(struct xlink_kick_desc)
                       + out_len;
        struct xlink_virtio_msg *msg;
        struct xlink_kick_req *kreq;
        struct xlink_kick_desc *kdesc;
        u8 *out_ptr;

        msg = kzalloc(msg_len, GFP_KERNEL);
        if (!msg)
            break;
        msg->msg_id = cpu_to_le32(++xvdev->next_msg_id);
        msg->opcode = cpu_to_le32(XLINK_OP_KICK);
        msg->device_id = cpu_to_le16(xvdev->device_id);
        msg->payload_len = cpu_to_le16(msg_len - sizeof(*msg));

        kreq = (struct xlink_kick_req *)(msg + 1);
        kreq->queue_idx = 0;
        kreq->desc_count = cpu_to_le16(num_descs);

        kdesc = (struct xlink_kick_desc *)(kreq + 1);
        out_ptr = (u8 *)(kdesc + num_descs);

        {
            u16 cur = desc_idx;
            for (unsigned int i = 0; i < num_descs; i++) {
                struct vring_desc *d = &vr->desc[cur];
                u16 flags = virtio16_to_cpu(vdev, d->flags);
                u32 dlen = virtio32_to_cpu(vdev, d->len);

                kdesc[i].len = cpu_to_le32(dlen);
                kdesc[i].flags = cpu_to_le16(flags);
                kdesc[i].reserved = 0;

                if (!(flags & VRING_DESC_F_WRITE) && dlen) {
                    void *buf = phys_to_virt((phys_addr_t)virtio64_to_cpu(vdev, d->addr));
                    memcpy(out_ptr, buf, dlen);
                    out_ptr += dlen;
                }

                if (!(flags & VRING_DESC_F_NEXT))
                    break;
                cur = virtio16_to_cpu(vdev, d->next);
            }
        }

        size_t resp_buf_size = sizeof(struct xlink_virtio_msg)
                             + sizeof(struct xlink_used_notify)
                             + sizeof(struct xlink_used_elem)
                             + in_len + 4096;
        u8 *resp = kmalloc(resp_buf_size, GFP_KERNEL);
        if (!resp) {
            kfree(msg);
            break;
        }
        size_t rlen = resp_buf_size;

        int ret = xlink_transaction(xvdev->xldev, msg, msg_len, resp, &rlen);
        kfree(msg);
        if (ret < 0 || rlen < sizeof(struct xlink_virtio_msg)) {
            kfree(resp);
            break;
        }

        struct xlink_virtio_msg *rhdr = (struct xlink_virtio_msg *)resp;
        if (le32_to_cpu(rhdr->opcode) != XLINK_OP_USED_NOTIFY) {
            kfree(resp);
            break;
        }

        struct xlink_used_notify *un = (struct xlink_used_notify *)(rhdr + 1);
        struct xlink_used_elem *ue = (struct xlink_used_elem *)(un + 1);
        u32 used_len = le32_to_cpu(ue->len);
        u8 *in_data = (u8 *)(ue + 1);
        size_t in_data_avail = rlen - ((u8 *)in_data - resp);

        xlcopy_in_data(vr, desc_idx, in_data, in_data_avail, vdev);

        u16 used_idx = virtio16_to_cpu(vdev, READ_ONCE(vr->used->idx));
        struct vring_used_elem *ue_dst = &vr->used->ring[used_idx % vr->num];
        ue_dst->id = cpu_to_virtio32(vdev, desc_idx);
        ue_dst->len = cpu_to_virtio32(vdev, used_len);
        virtio_mb(false);
        WRITE_ONCE(vr->used->idx, cpu_to_virtio16(vdev, used_idx + 1));
        virtio_wmb(false);

        xvdev->last_avail_idx++;
        kfree(resp);
    }

    if (vq->callback)
        vq->callback(vq);
}

static bool xlkick(struct virtqueue *vq)
{
    struct xlink_virtio_dev *xvdev = to_xvdev(vq->vdev);
    schedule_work(&xvdev->kick_work);
    return true;
}

static int xlfind_vqs(struct virtio_device *vdev, unsigned int nvqs,
                       struct virtqueue *vqs[],
                       struct virtqueue_info vqs_info[],
                       struct irq_affinity *desc)
{
    struct xlink_virtio_dev *xvdev = to_xvdev(vdev);
    unsigned long align;

    if (nvqs != 1)
        return -ENOSPC;

    align = __alignof__(struct vring_desc);
    xvdev->vring_mem = alloc_pages_exact(vring_size(XLINK_VQ_NUM, align),
                                          GFP_KERNEL | __GFP_ZERO);
    if (!xvdev->vring_mem)
        return -ENOMEM;

    vring_init(&xvdev->vring, XLINK_VQ_NUM, xvdev->vring_mem, align);

    xvdev->vq = vring_new_virtqueue(0, XLINK_VQ_NUM, align, vdev,
                                     true, vqs_info[0].ctx,
                                     xvdev->vring_mem,
                                     xlkick, vqs_info[0].callback,
                                     vqs_info[0].name);
    if (!xvdev->vq) {
        free_pages_exact(xvdev->vring_mem, vring_size(XLINK_VQ_NUM, align));
        xvdev->vring_mem = NULL;
        return -ENOMEM;
    }

    vqs[0] = xvdev->vq;

    struct {
        struct xlink_virtio_msg hdr;
        struct xlink_set_vq_req pl;
    } resp;
    size_t rlen = sizeof(resp);
    struct xlink_set_vq_req vqreq = {
        .queue_idx = cpu_to_le16(0),
        .queue_size = cpu_to_le16(XLINK_VQ_NUM),
    };

    int ret = vtransaction(xvdev, XLINK_OP_SET_VQ,
                            &vqreq, sizeof(vqreq), &resp, &rlen);
    if (ret < 0) {
        vring_del_virtqueue(xvdev->vq);
        xvdev->vq = NULL;
        free_pages_exact(xvdev->vring_mem, vring_size(XLINK_VQ_NUM, align));
        xvdev->vring_mem = NULL;
        return ret;
    }
    return 0;
}

static void xldel_vqs(struct virtio_device *vdev)
{
    struct xlink_virtio_dev *xvdev = to_xvdev(vdev);
    if (xvdev->vq) {
        unsigned long align = __alignof__(struct vring_desc);
        vring_del_virtqueue(xvdev->vq);
        xvdev->vq = NULL;
        free_pages_exact(xvdev->vring_mem, vring_size(XLINK_VQ_NUM, align));
        xvdev->vring_mem = NULL;
    }
}

static const struct virtio_config_ops xlink_virtio_ops = {
    .get               = xlget_config,
    .set               = xlset_config,
    .generation        = NULL,
    .get_status        = xlget_status,
    .set_status        = xlset_status,
    .reset             = xlreset,
    .find_vqs          = xlfind_vqs,
    .del_vqs           = xldel_vqs,
    .get_features      = xlget_features,
    .finalize_features = xlfinalize_features,
    .bus_name          = xlbus_name,
};

static void xl_dev_release(struct device *dev) { }

struct xlink_virtio_dev *xlink_virtio_init(struct xlink_dev *xldev, u16 device_id)
{
    struct xlink_virtio_dev *xvdev;
    struct {
        struct xlink_virtio_msg hdr;
        struct xlink_init_resp pl;
    } resp;
    size_t rlen = sizeof(resp);
    int ret;

    xvdev = kzalloc(sizeof(*xvdev), GFP_KERNEL);
    if (!xvdev)
        return ERR_PTR(-ENOMEM);

    xvdev->xldev = xldev;
    xvdev->device_id = device_id;
    xvdev->next_msg_id = 1;
    INIT_WORK(&xvdev->kick_work, kick_worker);

    struct xlink_init_req ireq = { .features = 0 };
    ret = vtransaction(xvdev, XLINK_OP_INIT, &ireq, sizeof(ireq), &resp, &rlen);
    if (ret < 0 || rlen < sizeof(resp) ||
        le32_to_cpu(resp.hdr.opcode) != XLINK_OP_RESP_OK) {
        pr_err("xlink-virtio: INIT dev=%u failed (%d)\n", device_id, ret);
        goto err_free;
    }

    xvdev->features = le32_to_cpu(resp.pl.features);
    xvdev->config_len = le16_to_cpu(resp.pl.config_len);

    xvdev->vdev.id.device = device_id;
    xvdev->vdev.id.vendor = 0;
    xvdev->vdev.dev.parent = NULL;
    xvdev->vdev.dev.release = xl_dev_release;
    xvdev->vdev.config = &xlink_virtio_ops;
    xvdev->vdev.priv = xvdev;

    ret = register_virtio_device(&xvdev->vdev);
    if (ret) {
        pr_err("xlink-virtio: register dev=%u failed: %d\n", device_id, ret);
        goto err_free;
    }

    pr_info("xlink-virtio: device %d (0x%x) registered\n",
            device_id, xvdev->features);
    return xvdev;

err_free:
    kfree(xvdev);
    return ERR_PTR(ret);
}

void xlink_virtio_cleanup(struct xlink_virtio_dev *xvdev)
{
    if (!xvdev)
        return;
    cancel_work_sync(&xvdev->kick_work);
    unregister_virtio_device(&xvdev->vdev);
    kfree(xvdev);
    pr_info("xlink-virtio: dev %u cleaned up\n", xvdev->device_id);
}
