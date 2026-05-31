#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <poll.h>
#include <endian.h>

#include <sys/types.h>
#include <sys/stat.h>

#include <linux/usb/functionfs.h>
#include <linux/usb/ch9.h>

#define MAX_DESC_SIZE 4096
#define MAX_STR_SIZE  4096

static volatile sig_atomic_t keep_running = 1;

static void handle_signal(int sig)
{
    (void)sig;
    keep_running = 0;
}

struct __attribute__((packed)) descs_head_v2 {
    __le32 magic;
    __le32 length;
    __le32 flags;
    __le32 fs_count;
    __le32 hs_count;
    __le32 ss_count;
};

static int build_descriptors(void *buf, size_t len)
{
    struct descs_head_v2 h = {
        .magic    = htole32(FUNCTIONFS_DESCRIPTORS_MAGIC_V2),
        .flags    = htole32(FUNCTIONFS_HAS_FS_DESC |
                            FUNCTIONFS_HAS_HS_DESC |
                            FUNCTIONFS_HAS_SS_DESC),
        .fs_count = htole32(3),
        .hs_count = htole32(3),
        .ss_count = htole32(5),
    };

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

    struct usb_ss_ep_comp_descriptor comp = {
        .bLength          = USB_DT_SS_EP_COMP_SIZE,
        .bDescriptorType  = USB_DT_SS_ENDPOINT_COMP,
        .bMaxBurst        = 0,
        .bmAttributes     = 0,
        .wBytesPerInterval = 0,
    };

    size_t total = sizeof(h)
        + sizeof(intf) * 3
        + sizeof(ep_in) * 3
        + sizeof(ep_out) * 3
        + sizeof(comp) * 2;

    if (total > len)
        return -1;

    h.length = htole32(total);

    size_t off = 0;
    memcpy(buf + off, &h, sizeof(h)); off += sizeof(h);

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

    ep_in.wMaxPacketSize  = htole16(1024);
    ep_out.wMaxPacketSize = htole16(1024);
    memcpy(buf + off, &intf,  sizeof(intf));  off += sizeof(intf);
    memcpy(buf + off, &ep_in, sizeof(ep_in)); off += sizeof(ep_in);
    memcpy(buf + off, &ep_out,sizeof(ep_out));off += sizeof(ep_out);
    memcpy(buf + off, &comp,  sizeof(comp));  off += sizeof(comp);
    memcpy(buf + off, &comp,  sizeof(comp));  off += sizeof(comp);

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
        + sizeof(__le16)
        + (size_t)1
        + ml + pl + sl;

    if (total > len)
        return -1;

    h.length = htole32(total);

    size_t off = 0;
    memcpy(buf + off, &h, sizeof(h)); off += sizeof(h);

    __le16 lang = htole16(0x0409);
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

int main(int argc, char *argv[])
{
    int ret;
    int ep0_fd;
    unsigned char desc_buf[MAX_DESC_SIZE];
    unsigned char str_buf[MAX_STR_SIZE];

    if (argc < 2) {
        fprintf(stderr, "Usage: %s <ffs-mount-point> [udc-name]\n", argv[0]);
        return 1;
    }

    const char *mount_path = argv[1];
    const char *udc_name   = argc > 2 ? argv[2] : NULL;

    signal(SIGINT,  handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGPIPE, SIG_IGN);

    ep0_fd = open(mount_path, O_RDWR);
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
        struct pollfd pfd = { .fd = ep0_fd, .events = POLLIN };
        ret = poll(&pfd, 1, 1000);

        if (ret < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            break;
        }

        if (ret == 0)
            continue;

        if (pfd.revents & POLLIN) {
            char event[64];
            ret = (int)read(ep0_fd, event, sizeof(event));
            if (ret < 0) {
                if (errno == EINTR)
                    continue;
                perror("read ep0");
                break;
            }
        }
    }

    close(ep0_fd);
    fprintf(stderr, "xlink-fabric: exiting\n");
    return 0;
}
