#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <poll.h>
#include <endian.h>
#include <stdint.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <linux/usb/functionfs.h>
#include <linux/usb/ch9.h>

#define MAX_DESC_SIZE 4096
#define MAX_STR_SIZE  4096
#define MAX_MSG_SIZE  (64 * 1024)

/* virtio-blk constants (from Linux virtio_blk.h) */
#define VIRTIO_BLK_T_IN         0
#define VIRTIO_BLK_T_OUT        1
#define VIRTIO_BLK_T_FLUSH      4
#define VIRTIO_BLK_T_GET_ID     8
#define VIRTIO_BLK_T_DISCARD    11
#define VIRTIO_BLK_T_WRITE_ZEROES 13
#define VIRTIO_BLK_T_SECURE_ERASE 14

struct virtio_blk_outhdr {
    uint32_t type;
    uint32_t ioprio;
    uint64_t sector;
} __attribute__((packed));

#define VIRTIO_BLK_S_OK     0
#define VIRTIO_BLK_S_IOERR  1
#define VIRTIO_BLK_S_UNSUPP 2

enum device_mode { MODE_RNG, MODE_BLK };

/* virtio-blk config layout (offset/size only; host-side handles the values) */
#define BLK_CONFIG_SIZE 200

#define VIRTIO_ID_RNG  4
#define VIRTIO_ID_BLK  2

struct dev_state {
    int active;
    enum device_mode mode;
    uint64_t blk_capacity;
};

#define MAX_DEV_ID 16
static struct dev_state g_devs[MAX_DEV_ID];

static struct dev_state *get_dev(uint16_t dev_id)
{
    if (dev_id >= MAX_DEV_ID)
        return NULL;
    return &g_devs[dev_id];
}

static int g_verbose = 0;

static volatile sig_atomic_t keep_running = 1;

static void handle_signal(int sig)
{
    (void)sig;
    keep_running = 0;
}

/* ------------------------------------------------------------------ */
/* FunctionFS descriptor helpers                                       */
/* ------------------------------------------------------------------ */
static int build_descriptors(void *buf, size_t len)
{
    uint32_t flags = FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC;
    uint32_t fs_count = 3;
    uint32_t hs_count = 3;

    struct usb_interface_descriptor intf = {
        .bLength            = USB_DT_INTERFACE_SIZE,
        .bDescriptorType    = USB_DT_INTERFACE,
        .bInterfaceNumber   = 0,
        .bAlternateSetting  = 0,
        .bNumEndpoints      = 2,
        .bInterfaceClass    = 0xff,
        .bInterfaceSubClass = 0,
        .bInterfaceProtocol = 0,
        .iInterface         = 0,
    };

    struct usb_endpoint_descriptor_no_audio ep_in = {
        .bLength          = USB_DT_ENDPOINT_SIZE,
        .bDescriptorType  = USB_DT_ENDPOINT,
        .bEndpointAddress = 0x81,
        .bmAttributes     = USB_ENDPOINT_XFER_BULK,
        .bInterval        = 0,
    };

    struct usb_endpoint_descriptor_no_audio ep_out = {
        .bLength          = USB_DT_ENDPOINT_SIZE,
        .bDescriptorType  = USB_DT_ENDPOINT,
        .bEndpointAddress = 0x02,
        .bmAttributes     = USB_ENDPOINT_XFER_BULK,
        .bInterval        = 0,
    };

    size_t total = 12 + 4 + 4
        + sizeof(intf) * 2
        + sizeof(ep_in) * 2
        + sizeof(ep_out) * 2;

    if (total > len)
        return -1;

    uint32_t le_total = htole32(total);
    uint32_t le_flags = htole32(flags);
    uint32_t le_fs    = htole32(fs_count);
    uint32_t le_hs    = htole32(hs_count);

    size_t off = 0;
    memcpy(buf + off, &(uint32_t){ htole32(FUNCTIONFS_DESCRIPTORS_MAGIC_V2) }, 4); off += 4;
    memcpy(buf + off, &le_total, 4); off += 4;
    memcpy(buf + off, &le_flags, 4); off += 4;
    memcpy(buf + off, &le_fs,   4); off += 4;
    memcpy(buf + off, &le_hs,   4); off += 4;

    ep_in.wMaxPacketSize  = htole16(64);
    ep_out.wMaxPacketSize = htole16(64);
    memcpy(buf + off, &intf,  sizeof(intf));  off += sizeof(intf);
    memcpy(buf + off, &ep_in, sizeof(ep_in)); off += sizeof(ep_in);
    memcpy(buf + off, &ep_out,sizeof(ep_out));off += sizeof(ep_out);

    ep_in.wMaxPacketSize  = htole16(512);
    ep_out.wMaxPacketSize = htole16(512);
    memcpy(buf + off, &intf,  sizeof(intf));  off += sizeof(intf);
    memcpy(buf + off, &ep_in, sizeof(ep_in)); off += sizeof(ep_in);
    memcpy(buf + off, &ep_out,sizeof(ep_out));off += sizeof(ep_out);

    return (int)total;
}

static int build_strings(void *buf, size_t len)
{
    const char *manufacturer = "Linux";
    const char *product      = "xlink-bus";
    const char *serial       = "0123456789ABCDEF";

    size_t ml = strlen(manufacturer) + 1;
    size_t pl = strlen(product) + 1;
    size_t sl = strlen(serial) + 1;

    struct usb_functionfs_strings_head h = {
        .magic      = htole32(FUNCTIONFS_STRINGS_MAGIC),
        .str_count  = htole32(4),
        .lang_count = htole32(1),
    };

    size_t total = sizeof(h)
        + sizeof(uint16_t)
        + (size_t)1
        + ml + pl + sl;

    if (total > len)
        return -1;

    h.length = htole32(total);

    size_t off = 0;
    memcpy(buf + off, &h, sizeof(h)); off += sizeof(h);

    uint16_t lang = htole16(0x0409);
    memcpy(buf + off, &lang, sizeof(lang)); off += sizeof(lang);

    ((unsigned char *)buf)[off++] = '\0';
    memcpy(buf + off, manufacturer, ml); off += ml;
    memcpy(buf + off, product, pl);      off += pl;
    memcpy(buf + off, serial, sl);       off += sl;

    return (int)total;
}

static int write_udc(const char *udc_name)
{
    char path[256];
    snprintf(path, sizeof(path),
             "/sys/kernel/config/usb_gadget/g1/UDC");

    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        perror("open UDC");
        return -1;
    }

    ssize_t ret = write(fd, udc_name, strlen(udc_name));
    if (ret < 0) {
        perror("write UDC");
        close(fd);
        return -1;
    }

    close(fd);
    return 0;
}

static int open_endpoint(const char *mount_path, int ep_num, int flags)
{
    char path[64];
    int fd;

    snprintf(path, sizeof(path), "%s/ep%d", mount_path, ep_num);
    fd = open(path, flags);
    if (fd < 0)
        fprintf(stderr, "xlink-fabric: open %s: %s\n", path, strerror(errno));
    else
        fprintf(stderr, "xlink-fabric: opened %s (fd %d)\n", path, fd);
    return fd;
}

/* ------------------------------------------------------------------ */
/* Virtio protocol                                                     */
/* ------------------------------------------------------------------ */
struct xlink_virtio_msg {
    uint32_t msg_id;
    uint32_t opcode;
    uint16_t device_id;
    uint16_t status;
    uint16_t payload_len;
} __attribute__((packed));

struct xlink_init_req {
    uint32_t features;
} __attribute__((packed));

struct xlink_init_resp {
    uint32_t features;
    uint16_t device_id;
    uint16_t num_queues;
    uint16_t config_len;
} __attribute__((packed));

struct xlink_set_vq_req {
    uint16_t queue_idx;
    uint16_t queue_size;
    uint64_t desc_addr;
    uint64_t avail_addr;
    uint64_t used_addr;
} __attribute__((packed));

struct xlink_kick_req {
    uint16_t queue_idx;
    uint16_t desc_count;
} __attribute__((packed));

struct xlink_kick_desc {
    uint32_t len;
    uint16_t flags;
    uint16_t reserved;
} __attribute__((packed));

struct xlink_used_notify {
    uint16_t queue_idx;
    uint16_t used_count;
} __attribute__((packed));

struct xlink_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

#define XLINK_OP_INIT          0x0001
#define XLINK_OP_SET_VQ        0x0002
#define XLINK_OP_KICK          0x0003
#define XLINK_OP_CONFIG_READ   0x0004
#define XLINK_OP_CONFIG_WRITE  0x0005
#define XLINK_OP_SET_STATUS    0x0006

#define XLINK_OP_RESP_OK       0x8001
#define XLINK_OP_RESP_ERR      0x8002
#define XLINK_OP_CONFIG_DATA   0x8003
#define XLINK_OP_USED_NOTIFY   0x8004

#define VRING_DESC_F_WRITE 2
#define VRING_DESC_F_NEXT  1

static int send_response(int ep1_fd, uint32_t msg_id,
                          uint32_t opcode, uint16_t device_id,
                          const void *payload, uint16_t payload_len)
{
    struct xlink_virtio_msg resp;
    struct iovec iov[2];
    ssize_t ret;

    resp.msg_id = htole32(msg_id);
    resp.opcode = htole32(opcode);
    resp.device_id = htole16(device_id);
    resp.status = 0;
    resp.payload_len = htole16(payload_len);

    iov[0].iov_base = &resp;
    iov[0].iov_len = sizeof(resp);
    iov[1].iov_base = (void *)(uintptr_t)payload;
    iov[1].iov_len = payload_len;

    ret = writev(ep1_fd, iov, payload ? 2 : 1);
    if (ret < 0) {
        if (errno != EAGAIN && errno != EINTR)
            perror("send_response writev");
        return -1;
    }
    return 0;
}

static int handle_virtio_msg(int ep1_fd, const void *buf, size_t len)
{
    const struct xlink_virtio_msg *msg = buf;

    if (len < sizeof(*msg)) {
        fprintf(stderr, "xlink-fabric: short message (%zu bytes)\n", len);
        return -1;
    }

    uint32_t msg_id = le32toh(msg->msg_id);
    uint32_t opcode = le32toh(msg->opcode);
    uint16_t device_id = le16toh(msg->device_id);
    uint16_t payload_len = le16toh(msg->payload_len);
    const void *payload = buf + sizeof(*msg);

    if (payload_len > 0 && payload_len + sizeof(*msg) > len) {
        fprintf(stderr, "xlink-fabric: truncated payload (hdr %u vs %zu)\n",
                payload_len, len);
        return -1;
    }

    switch (opcode) {
    case XLINK_OP_INIT: {
        if (payload_len < sizeof(struct xlink_init_req)) {
            fprintf(stderr, "xlink-fabric: INIT short payload\n");
            return -1;
        }
        struct dev_state *ds = get_dev(device_id);
        if (!ds) {
            fprintf(stderr, "xlink-fabric: INIT unknown device %u\n", device_id);
            return send_response(ep1_fd, msg_id, XLINK_OP_RESP_ERR, device_id, NULL, 0);
        }
        ds->active = 1;
        ds->mode = (device_id == VIRTIO_ID_BLK) ? MODE_BLK : MODE_RNG;
        if (ds->mode == MODE_BLK)
            ds->blk_capacity = 131072;

        uint16_t cfg_len = (ds->mode == MODE_BLK) ? BLK_CONFIG_SIZE : 0;
        struct xlink_init_resp resp = {
            .features   = htole32(0),
            .device_id  = htole16(device_id),
            .num_queues = htole16(1),
            .config_len = htole16(cfg_len),
        };
        fprintf(stderr, "xlink-fabric: INIT dev=%u -> %s\n",
                device_id, ds->mode == MODE_RNG ? "virtio-rng" : "virtio-blk");
        return send_response(ep1_fd, msg_id, XLINK_OP_RESP_OK, device_id,
                             &resp, sizeof(resp));
    }

    case XLINK_OP_SET_VQ: {
        if (payload_len < sizeof(struct xlink_set_vq_req)) {
            fprintf(stderr, "xlink-fabric: SET_VQ short payload\n");
            return -1;
        }
        struct xlink_set_vq_req *vq = (void *)(uintptr_t)payload;
        fprintf(stderr, "xlink-fabric: SET_VQ dev=%u idx=%u size=%u\n",
                device_id, le16toh(vq->queue_idx), le16toh(vq->queue_size));
        return send_response(ep1_fd, msg_id, XLINK_OP_RESP_OK, device_id, NULL, 0);
    }

    case XLINK_OP_KICK: {
        if (payload_len < sizeof(struct xlink_kick_req)) {
            fprintf(stderr, "xlink-fabric: KICK short payload\n");
            return -1;
        }
        const struct xlink_kick_req *kick = payload;
        uint16_t desc_count = le16toh(kick->desc_count);
        const struct xlink_kick_desc *kdesc =
            (const void *)(kick + 1);

        if (payload_len < sizeof(*kick) + desc_count * sizeof(*kdesc)) {
            fprintf(stderr, "xlink-fabric: KICK desc truncated\n");
            return -1;
        }

        const uint8_t *out_data = (const uint8_t *)(kdesc + desc_count);
        size_t out_avail = payload_len - (sizeof(*kick) + desc_count * sizeof(*kdesc));

        /* Count descriptors and total IN length */
        unsigned out_count = 0, in_count = 0;
        size_t total_in = 0;
        for (uint16_t i = 0; i < desc_count; i++) {
            uint16_t flags = le16toh(kdesc[i].flags);
            uint32_t dlen = le32toh(kdesc[i].len);
            if (flags & VRING_DESC_F_WRITE) {
                in_count++;
                total_in += dlen;
            } else {
                out_count++;
            }
        }

        struct dev_state *ds = get_dev(device_id);

        if (g_verbose)
            fprintf(stderr, "xlink-fabric: KICK dev=%u %u descs (%u out, %u in)\n",
                    device_id, desc_count, out_count, in_count);

        if (total_in == 0) {
            return send_response(ep1_fd, msg_id, XLINK_OP_USED_NOTIFY, device_id, NULL, 0);
        }

        size_t in_max = 65536;
        if (total_in > in_max)
            total_in = in_max;

        /* Build response: header | used_notify | used_elem | in_data */
        size_t resp_size = sizeof(struct xlink_virtio_msg)
                         + sizeof(struct xlink_used_notify)
                         + sizeof(struct xlink_used_elem)
                         + total_in;
        uint8_t *resp_buf = malloc(resp_size);
        if (!resp_buf) {
            fprintf(stderr, "xlink-fabric: OOM for kick response\n");
            return -1;
        }

        struct xlink_virtio_msg *rhdr = (void *)resp_buf;
        rhdr->msg_id = htole32(msg_id);
        rhdr->opcode = htole32(XLINK_OP_USED_NOTIFY);
        rhdr->device_id = htole16(device_id);
        rhdr->status = 0;
        rhdr->payload_len = htole16(resp_size - sizeof(*rhdr));

        struct xlink_used_notify *un = (void *)(rhdr + 1);
        un->queue_idx = htole16(0);
        un->used_count = htole16(1);

        struct xlink_used_elem *ue = (void *)(un + 1);
        ue->id = htole32(0);
        ue->len = htole32(total_in);

        uint8_t *in_buf = (uint8_t *)(ue + 1);

        if (ds && ds->mode == MODE_RNG) {
            /* Fill all IN descriptors with random data */
            int urandom_fd = open("/dev/urandom", O_RDONLY);
            if (urandom_fd >= 0) {
                ssize_t n = read(urandom_fd, in_buf, total_in);
                (void)n;
                close(urandom_fd);
            }
        } else {
            /* virtio-blk: parse request header from OUT data */
            uint8_t status = VIRTIO_BLK_S_UNSUPP;

            if (out_avail >= sizeof(struct virtio_blk_outhdr)) {
                const struct virtio_blk_outhdr *hdr =
                    (const void *)out_data;
                uint32_t type = le32toh(hdr->type);

                switch (type) {
                case VIRTIO_BLK_T_IN:
                    /* Read: fill IN data with zeros, status = OK */
                    memset(in_buf, 0, total_in);
                    status = VIRTIO_BLK_S_OK;
                    break;

                case VIRTIO_BLK_T_OUT:
                case VIRTIO_BLK_T_DISCARD:
                case VIRTIO_BLK_T_WRITE_ZEROES:
                case VIRTIO_BLK_T_SECURE_ERASE:
                    /* Write/discard: data accepted, status = OK */
                    status = VIRTIO_BLK_S_OK;
                    break;

                case VIRTIO_BLK_T_FLUSH:
                    status = VIRTIO_BLK_S_OK;
                    break;

                case VIRTIO_BLK_T_GET_ID: {
                    /* Return a device ID string */
                    memset(in_buf, 0, total_in);
                    const char *id_str = "xlink-bus-ng";
                    size_t id_len = strlen(id_str);
                    if (id_len < total_in - 1) {
                        memcpy(in_buf, id_str, id_len);
                    }
                    status = VIRTIO_BLK_S_OK;
                    break;
                }

                default:
                    fprintf(stderr, "xlink-fabric: dev=%u unknown blk type %u\n", device_id, type);
                    status = VIRTIO_BLK_S_UNSUPP;
                    break;
                }

                /* Set status byte: the last IN descriptor is status */
                if (total_in > 0)
                    in_buf[total_in - 1] = status;
            } else {
                fprintf(stderr, "xlink-fabric: blk short out data (%zu)\n", out_avail);
                if (total_in > 0)
                    in_buf[total_in - 1] = VIRTIO_BLK_S_IOERR;
            }
        }

        ssize_t ret = write(ep1_fd, resp_buf, resp_size);
        if (ret < 0) {
            perror("KICK response write");
            free(resp_buf);
            return -1;
        }

        if (g_verbose)
            fprintf(stderr, "xlink-fabric: KICK response %zu bytes\n", resp_size);
        free(resp_buf);
        return 0;
    }

    case XLINK_OP_CONFIG_READ: {
        struct dev_state *ds = get_dev(device_id);
        if (ds && ds->mode == MODE_BLK) {
            struct {
                struct xlink_virtio_msg hdr;
                uint64_t capacity;
                uint32_t size_max;
                uint32_t seg_max;
            } __attribute__((packed)) resp;
            memset(&resp, 0, sizeof(resp));
            resp.hdr.msg_id = htole32(msg_id);
            resp.hdr.opcode = htole32(XLINK_OP_CONFIG_DATA);
            resp.hdr.device_id = htole16(device_id);
            resp.hdr.payload_len = htole16(sizeof(resp) - sizeof(resp.hdr));
            resp.capacity = htole64(ds->blk_capacity);
            resp.size_max = htole32(65536);
            resp.seg_max = htole32(128);
            if (write(ep1_fd, &resp, sizeof(resp)) < 0)
                perror("CONFIG_READ response write");
        } else {
            struct xlink_virtio_msg resp;
            resp.msg_id = htole32(msg_id);
            resp.opcode = htole32(XLINK_OP_CONFIG_DATA);
            resp.device_id = htole16(device_id);
            resp.status = 0;
            resp.payload_len = 0;
            if (write(ep1_fd, &resp, sizeof(resp)) < 0)
                perror("CONFIG_READ response write");
        }
        return 0;
    }

    case XLINK_OP_CONFIG_WRITE: {
        return send_response(ep1_fd, msg_id, XLINK_OP_RESP_OK, device_id, NULL, 0);
    }

    case XLINK_OP_SET_STATUS: {
        uint32_t status = 0;
        if (payload_len >= sizeof(uint32_t))
            status = le32toh(*(const uint32_t *)payload);
        fprintf(stderr, "xlink-fabric: SET_STATUS dev=%u 0x%02x\n", device_id, status);
        return send_response(ep1_fd, msg_id, XLINK_OP_RESP_OK, device_id, NULL, 0);
    }

    default:
        fprintf(stderr, "xlink-fabric: unknown opcode 0x%04x\n", opcode);
        return send_response(ep1_fd, msg_id, XLINK_OP_RESP_ERR, device_id, NULL, 0);
    }
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */
int main(int argc, char *argv[])
{
    int ret;
    int ep0_fd;
    int ep1_fd = -1;
    int ep2_fd = -1;
    unsigned char desc_buf[MAX_DESC_SIZE];
    unsigned char str_buf[MAX_STR_SIZE];

    if (argc < 2) {
        fprintf(stderr, "Usage: %s <ffs-mount-point> [udc-name] [--verbose|-v]\n", argv[0]);
        return 1;
    }

    const char *mount_path = argv[1];
    const char *udc_name   = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            g_verbose = 1;
        } else if (!udc_name) {
            udc_name = argv[i];
        }
    }

    signal(SIGINT,  handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGPIPE, SIG_IGN);

    char ep0_path[512];
    snprintf(ep0_path, sizeof(ep0_path), "%s/ep0", mount_path);
    ep0_fd = open(ep0_path, O_RDWR);
    if (ep0_fd < 0) {
        perror("open ffs mount");
        return 1;
    }

    int desc_len = build_descriptors(desc_buf, sizeof(desc_buf));
    if (desc_len < 0) {
        fprintf(stderr, "descriptor buffer too small (%zu)\n", sizeof(desc_buf));
        close(ep0_fd);
        return 1;
    }

    ret = (int)write(ep0_fd, desc_buf, (size_t)desc_len);
    if (ret < 0) {
        perror("write descriptors");
        close(ep0_fd);
        return 1;
    }
    fprintf(stderr, "xlink-fabric: wrote %d descriptor bytes\n", ret);

    int str_len = build_strings(str_buf, sizeof(str_buf));
    if (str_len < 0) {
        fprintf(stderr, "strings buffer too small (%zu)\n", sizeof(str_buf));
        close(ep0_fd);
        return 1;
    }

    ret = (int)write(ep0_fd, str_buf, (size_t)str_len);
    if (ret < 0) {
        perror("write strings");
        close(ep0_fd);
        return 1;
    }
    fprintf(stderr, "xlink-fabric: wrote %d string bytes\n", ret);

    if (udc_name) {
        ret = write_udc(udc_name);
        if (ret < 0) {
            close(ep0_fd);
            return 1;
        }
        fprintf(stderr, "xlink-fabric: bound to UDC '%s'\n", udc_name);
    }

    fprintf(stderr, "xlink-fabric: running (pid %d)\n", getpid());

    while (keep_running) {
        struct pollfd pfd[3];
        int npfd = 1;

        pfd[0].fd = ep0_fd;
        pfd[0].events = POLLIN;

        /* ep1 (IN, gadget→host) is opened after binding */
        if (ep1_fd >= 0) {
            pfd[npfd].fd = ep1_fd;
            pfd[npfd].events = 0; /* write-only, poll for error only */
            npfd++;
        }

        if (ep2_fd >= 0) {
            pfd[npfd].fd = ep2_fd;
            pfd[npfd].events = POLLIN;
            npfd++;
        }

        ret = poll(pfd, npfd, 200);

        if (ret < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            break;
        }

        if (pfd[0].revents & POLLIN) {
            char event[64];
            ret = (int)read(ep0_fd, event, sizeof(event));
            if (ret < 0) {
                if (errno == EINTR)
                    continue;
                perror("read ep0");
                break;
            }
        }

        /* Determine fd for ep2 by scanning pfds */
        int poll_ep2 = -1;
        for (int i = 0; i < npfd; i++) {
            if (pfd[i].fd == ep2_fd) {
                poll_ep2 = i;
                break;
            }
        }

        if (ep2_fd >= 0 && poll_ep2 >= 0 && (pfd[poll_ep2].revents & POLLIN)) {
            unsigned char msg_buf[MAX_MSG_SIZE];
            ret = (int)read(ep2_fd, msg_buf, sizeof(msg_buf));
            if (ret > 0) {
                if (g_verbose)
                    fprintf(stderr, "xlink-fabric: received %d bytes from host\n", ret);
                handle_virtio_msg(ep1_fd, msg_buf, (size_t)ret);
            } else if (ret < 0) {
                if (errno != EINTR && errno != EAGAIN) {
                    perror("read ep2");
                    close(ep2_fd);
                    ep2_fd = -1;
                }
            }
        }

        if (ep1_fd < 0)
            ep1_fd = open_endpoint(mount_path, 1, O_RDWR);
        if (ep2_fd < 0)
            ep2_fd = open_endpoint(mount_path, 2, O_RDWR);
    }

    if (ep1_fd >= 0)
        close(ep1_fd);
    if (ep2_fd >= 0)
        close(ep2_fd);
    close(ep0_fd);
    fprintf(stderr, "xlink-fabric: exiting\n");
    return 0;
}
