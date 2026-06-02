#ifndef XLINK_VIRTIO_PROTOCOL_H
#define XLINK_VIRTIO_PROTOCOL_H

#include <linux/types.h>

struct xlink_virtio_msg {
    __le32 msg_id;
    __le32 opcode;
    __le16 device_id;
    __le16 status;
    __le16 payload_len;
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

struct xlink_init_req {
    __le32 features;
} __attribute__((packed));

struct xlink_init_resp {
    __le32 features;
    __le16 device_id;
    __le16 num_queues;
    __le16 config_len;
} __attribute__((packed));

struct xlink_set_vq_req {
    __le16 queue_idx;
    __le16 queue_size;
    __le64 desc_addr;
    __le64 avail_addr;
    __le64 used_addr;
} __attribute__((packed));

struct xlink_kick_req {
    __le16 queue_idx;
    __le16 desc_count;
} __attribute__((packed));

struct xlink_kick_desc {
    __le32 len;
    __le16 flags;
    __le16 reserved;
} __attribute__((packed));

struct xlink_used_notify {
    __le16 queue_idx;
    __le16 used_count;
} __attribute__((packed));

struct xlink_used_elem {
    __le32 id;
    __le32 len;
} __attribute__((packed));

#endif
