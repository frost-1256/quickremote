#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <arpa/inet.h>
#include <sys/ioctl.h>
#include <linux/usbdevice_fs.h>
#include <linux/usb/ch9.h>

#include "usb_usbfs.h"

#define USBIP_VERSION        0x0111
#define OP_REQ_DEVLIST       0x8005
#define OP_REP_DEVLIST       0x0005
#define OP_REQ_IMPORT        0x8003
#define OP_REP_IMPORT        0x0003
#define USBIP_CMD_SUBMIT     0x00000001u
#define USBIP_CMD_UNLINK     0x00000002u
#define USBIP_RET_SUBMIT     0x00000003u
#define USBIP_RET_UNLINK     0x00000004u

#define QR_USB_MAX_IFACES    32
#define QR_USB_MAX_URBS      32
#define QR_USB_BUF_CAP       (128 * 1024)

typedef struct {
    uint8_t iface_class;
    uint8_t iface_subclass;
    uint8_t iface_proto;
    uint8_t iface_num;
} UsbIfaceInfo;

typedef struct {
    bool               in_use;
    uint32_t           seqnum;
    uint32_t           dir_in;
    uint32_t           ep;
    uint32_t           is_ctrl;
    uint32_t           transfer_len;
    struct usbdevfs_urb urb;
    uint8_t           *buf;
    uint32_t           buf_cap;
} InFlightUrb;

typedef enum {
    STATE_OP_HEADER = 0,
    STATE_OP_IMPORT_BUSID,
    STATE_URB_HEADER,
    STATE_URB_OUT_DATA,
} ParserState;

struct QrUsbExporter {
    // Device descriptor metadata (read from sysfs)
    char         busid[32];
    char         syspath[256];
    char         devpath[64];
    char         product[128];
    uint32_t     busnum;
    uint32_t     devnum;
    uint32_t     speed;
    uint16_t     id_vendor;
    uint16_t     id_product;
    uint16_t     bcd_device;
    uint8_t      dev_class;
    uint8_t      dev_subclass;
    uint8_t      dev_proto;
    uint8_t      cfg_value;
    uint8_t      num_configs;
    uint8_t      num_ifaces;
    UsbIfaceInfo ifaces[QR_USB_MAX_IFACES];
    uint8_t      ep_type[32]; // 0=ctrl, 1=iso, 2=bulk, 3=intr indexed by (ep & 0x0F) | (in ? 16 : 0)

    // Active usbfs handle (opened on OP_REQ_IMPORT)
    int          fd;
    bool         claimed[QR_USB_MAX_IFACES];
    InFlightUrb  urbs[QR_USB_MAX_URBS];

    // USB/IP protocol parser state
    ParserState  state;
    uint8_t      rx_buf[QR_USB_BUF_CAP];
    uint32_t     rx_len;
    uint8_t      pending_cmd_hdr[48];
    uint32_t     pending_out_len;

    // Outbound USB/IP byte queue
    uint8_t      tx_buf[QR_USB_BUF_CAP];
    uint32_t     tx_head;
    uint32_t     tx_tail;
    uint32_t     tx_len;
};

// ---------------------------------------------------------------------------
// Sysfs helpers
// ---------------------------------------------------------------------------

static bool read_sysfs_str(const char *dir, const char *file, char *out, size_t cap) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, file);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    if (!fgets(out, (int)cap, f)) {
        fclose(f);
        return false;
    }
    fclose(f);
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return true;
}

static uint32_t read_sysfs_u32(const char *dir, const char *file, int base) {
    char tmp[64];
    if (!read_sysfs_str(dir, file, tmp, sizeof(tmp))) return 0;
    return (uint32_t)strtoul(tmp, NULL, base);
}

static uint32_t parse_usb_speed(const char *s) {
    if (strcmp(s, "1.5") == 0)   return 1; // USB_SPEED_LOW
    if (strcmp(s, "12") == 0)    return 2; // USB_SPEED_FULL
    if (strcmp(s, "480") == 0)   return 3; // USB_SPEED_HIGH
    if (strcmp(s, "5000") == 0)  return 5; // USB_SPEED_SUPER
    if (strcmp(s, "10000") == 0) return 6; // USB_SPEED_SUPER_PLUS
    return 2;
}

static void probe_endpoint_types(QrUsbExporter *exp, const char *dev_dir) {
    memset(exp->ep_type, USBDEVFS_URB_TYPE_BULK, sizeof(exp->ep_type));
    exp->ep_type[0] = USBDEVFS_URB_TYPE_CONTROL;
    exp->ep_type[16] = USBDEVFS_URB_TYPE_CONTROL;

    // Parse raw USB descriptors from sysfs `descriptors` file to learn exact Bulk/Interrupt/Iso type per endpoint
    char path[512];
    snprintf(path, sizeof(path), "%s/descriptors", dev_dir);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint8_t desc[4096];
    size_t n = fread(desc, 1, sizeof(desc), f);
    fclose(f);

    size_t off = 0;
    while (off + 2 <= n) {
        uint8_t dlen  = desc[off];
        uint8_t dtype = desc[off + 1];
        if (dlen < 2 || off + dlen > n) break;
        if (dtype == USB_DT_ENDPOINT && dlen >= 7) {
            uint8_t ep_addr = desc[off + 2];
            uint8_t bm_attr = desc[off + 3] & 0x03;
            uint8_t idx = (uint8_t)((ep_addr & 0x0F) | ((ep_addr & 0x80) ? 16 : 0));
            if (bm_attr == USB_ENDPOINT_XFER_ISOC)      exp->ep_type[idx] = USBDEVFS_URB_TYPE_ISO;
            else if (bm_attr == USB_ENDPOINT_XFER_INT)  exp->ep_type[idx] = USBDEVFS_URB_TYPE_INTERRUPT;
            else if (bm_attr == USB_ENDPOINT_XFER_BULK) exp->ep_type[idx] = USBDEVFS_URB_TYPE_BULK;
            else                                        exp->ep_type[idx] = USBDEVFS_URB_TYPE_CONTROL;
        }
        off += dlen;
    }
}

void qr_usb_list_devices(void) {
    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d) {
        fprintf(stderr, "[usb] Failed to open /sys/bus/usb/devices\n");
        return;
    }
    printf("Local Linux USB devices (pass --usb <VID:PID> or --usb <busid>):\n");
    printf("  %-10s %-9s %-7s %-20s %s\n", "BUSID", "VID:PID", "SPEED", "DEVNODE", "PRODUCT");
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.' || strchr(ent->d_name, ':') != NULL) continue;
        char dir[512];
        snprintf(dir, sizeof(dir), "/sys/bus/usb/devices/%s", ent->d_name);
        char vid[16], pid[16], spd[16], prod[128] = "";
        if (!read_sysfs_str(dir, "idVendor", vid, sizeof(vid))) continue;
        if (!read_sysfs_str(dir, "idProduct", pid, sizeof(pid))) continue;
        if (!read_sysfs_str(dir, "speed", spd, sizeof(spd))) strcpy(spd, "?");
        read_sysfs_str(dir, "product", prod, sizeof(prod));
        uint32_t busnum = read_sysfs_u32(dir, "busnum", 10);
        uint32_t devnum = read_sysfs_u32(dir, "devnum", 10);
        if (busnum == 0 || devnum == 0) continue;
        char node[64];
        snprintf(node, sizeof(node), "/dev/bus/usb/%03u/%03u", busnum, devnum);
        printf("  %-10s %s:%s %-7s %-20s %s\n", ent->d_name, vid, pid, spd, node, prod);
    }
    closedir(d);
}

// ---------------------------------------------------------------------------
// TX ring buffer helpers (big-endian USB/IP encoding)
// ---------------------------------------------------------------------------

static void tx_push(QrUsbExporter *exp, const uint8_t *data, uint32_t len) {
    if (len == 0 || len > QR_USB_BUF_CAP - exp->tx_len) return;
    uint32_t first = QR_USB_BUF_CAP - exp->tx_head;
    if (first > len) first = len;
    memcpy(exp->tx_buf + exp->tx_head, data, first);
    if (len > first) memcpy(exp->tx_buf, data + first, len - first);
    exp->tx_head = (exp->tx_head + len) % QR_USB_BUF_CAP;
    exp->tx_len += len;
}

static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static uint16_t get_be16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static uint32_t get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void write_usbip_device_desc(const QrUsbExporter *exp, uint8_t out[312]) {
    memset(out, 0, 312);
    strncpy((char *)out, exp->syspath, 255);
    strncpy((char *)(out + 256), exp->busid, 31);
    put_be32(out + 288, exp->busnum);
    put_be32(out + 292, exp->devnum);
    put_be32(out + 296, exp->speed);
    put_be16(out + 300, exp->id_vendor);
    put_be16(out + 302, exp->id_product);
    put_be16(out + 304, exp->bcd_device);
    out[306] = exp->dev_class;
    out[307] = exp->dev_subclass;
    out[308] = exp->dev_proto;
    out[309] = exp->cfg_value;
    out[310] = exp->num_configs;
    out[311] = exp->num_ifaces;
}

static void send_ret_submit(
    QrUsbExporter *exp,
    uint32_t seqnum,
    int32_t status,
    uint32_t actual_len,
    uint32_t dir_in,
    const uint8_t *in_data
) {
    uint8_t hdr[48];
    memset(hdr, 0, sizeof(hdr));
    put_be32(hdr + 0,  USBIP_RET_SUBMIT);
    put_be32(hdr + 4,  seqnum);
    put_be32(hdr + 20, (uint32_t)status);
    put_be32(hdr + 24, actual_len);
    tx_push(exp, hdr, 48);
    if (dir_in && actual_len > 0 && in_data) {
        tx_push(exp, in_data, actual_len);
    }
}

static void send_ret_unlink(QrUsbExporter *exp, uint32_t seqnum, int32_t status) {
    uint8_t hdr[48];
    memset(hdr, 0, sizeof(hdr));
    put_be32(hdr + 0,  USBIP_RET_UNLINK);
    put_be32(hdr + 4,  seqnum);
    put_be32(hdr + 20, (uint32_t)status);
    tx_push(exp, hdr, 48);
}

// ---------------------------------------------------------------------------
// usbfs open / claim / release / URB submission
// ---------------------------------------------------------------------------

static void release_usbfs(QrUsbExporter *exp) {
    if (exp->fd < 0) return;
    for (int i = 0; i < QR_USB_MAX_URBS; i++) {
        if (exp->urbs[i].in_use) {
            ioctl(exp->fd, USBDEVFS_DISCARDURB, &exp->urbs[i].urb);
            exp->urbs[i].in_use = false;
        }
    }
    // Drain discarded URBs
    struct usbdevfs_urb *reaped = NULL;
    while (ioctl(exp->fd, USBDEVFS_REAPURBNDELAY, &reaped) == 0) {}

    for (uint8_t i = 0; i < exp->num_ifaces && i < QR_USB_MAX_IFACES; i++) {
        if (exp->claimed[i]) {
            unsigned int ifn = exp->ifaces[i].iface_num;
            ioctl(exp->fd, USBDEVFS_RELEASEINTERFACE, &ifn);
            exp->claimed[i] = false;
        }
    }
    close(exp->fd);
    exp->fd = -1;
}

static bool open_and_claim_usbfs(QrUsbExporter *exp) {
    if (exp->fd >= 0) return true;
    exp->fd = open(exp->devpath, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (exp->fd < 0) {
        fprintf(stderr, "[usb] Failed to open %s (%s). Add a udev rule or check permissions!\n",
                exp->devpath, strerror(errno));
        return false;
    }
    for (uint8_t i = 0; i < exp->num_ifaces && i < QR_USB_MAX_IFACES; i++) {
        unsigned int ifn = exp->ifaces[i].iface_num;
        struct usbdevfs_ioctl dis = {
            .ifno       = (int)ifn,
            .ioctl_code = USBDEVFS_DISCONNECT,
            .data       = NULL,
        };
        ioctl(exp->fd, USBDEVFS_IOCTL, &dis); // Best-effort detach Linux kernel driver
        if (ioctl(exp->fd, USBDEVFS_CLAIMINTERFACE, &ifn) == 0) {
            exp->claimed[i] = true;
        }
    }
    fprintf(stderr, "[usb] Attached %s (%04x:%04x '%s') via usbfs fd=%d\n",
            exp->busid, exp->id_vendor, exp->id_product, exp->product, exp->fd);
    return true;
}

static void handle_urb_submit(QrUsbExporter *exp, const uint8_t hdr[48], const uint8_t *out_data, uint32_t out_len) {
    uint32_t seqnum   = get_be32(hdr + 4);
    uint32_t dir_in   = get_be32(hdr + 12);
    uint32_t ep       = get_be32(hdr + 16) & 0x0Fu;
    uint32_t tlen     = get_be32(hdr + 24);
    const uint8_t *setup = hdr + 40;

    if (exp->fd < 0) {
        send_ret_submit(exp, seqnum, -ENODEV, 0, dir_in, NULL);
        return;
    }

    // Intercept standard EP0 requests that Linux usbfs requires via dedicated ioctls
    if (ep == 0) {
        uint8_t bmReqType = setup[0];
        uint8_t bRequest  = setup[1];
        uint16_t wValue   = (uint16_t)(setup[2] | ((uint16_t)setup[3] << 8));
        uint16_t wIndex   = (uint16_t)(setup[4] | ((uint16_t)setup[5] << 8));

        if (bmReqType == 0x00 && bRequest == USB_REQ_SET_CONFIGURATION) {
            unsigned int cfg = wValue;
            int r = ioctl(exp->fd, USBDEVFS_SETCONFIGURATION, &cfg);
            send_ret_submit(exp, seqnum, r == 0 ? 0 : -errno, 0, 0, NULL);
            return;
        }
        if (bmReqType == 0x01 && bRequest == USB_REQ_SET_INTERFACE) {
            struct usbdevfs_setinterface si = { .interface = wIndex, .altsetting = wValue };
            int r = ioctl(exp->fd, USBDEVFS_SETINTERFACE, &si);
            send_ret_submit(exp, seqnum, r == 0 ? 0 : -errno, 0, 0, NULL);
            return;
        }
        if (bmReqType == 0x02 && bRequest == USB_REQ_CLEAR_FEATURE && wValue == 0 /* ENDPOINT_HALT */) {
            unsigned int ep_halt = wIndex;
            int r = ioctl(exp->fd, USBDEVFS_CLEAR_HALT, &ep_halt);
            send_ret_submit(exp, seqnum, r == 0 ? 0 : -errno, 0, 0, NULL);
            return;
        }
    }

    // Allocate free InFlightUrb slot
    InFlightUrb *slot = NULL;
    for (int i = 0; i < QR_USB_MAX_URBS; i++) {
        if (!exp->urbs[i].in_use) { slot = &exp->urbs[i]; break; }
    }
    if (!slot) {
        send_ret_submit(exp, seqnum, -ENOMEM, 0, dir_in, NULL);
        return;
    }

    uint32_t need_buf = (ep == 0) ? (8u + tlen) : tlen;
    if (need_buf > slot->buf_cap) {
        uint32_t new_cap = need_buf < 4096u ? 4096u : need_buf;
        uint8_t *nb = (uint8_t *)realloc(slot->buf, new_cap);
        if (!nb) {
            send_ret_submit(exp, seqnum, -ENOMEM, 0, dir_in, NULL);
            return;
        }
        slot->buf     = nb;
        slot->buf_cap = new_cap;
    }

    memset(&slot->urb, 0, sizeof(slot->urb));
    slot->seqnum       = seqnum;
    slot->dir_in       = dir_in;
    slot->ep           = ep;
    slot->is_ctrl      = (ep == 0) ? 1u : 0u;
    slot->transfer_len = tlen;

    if (ep == 0) {
        memcpy(slot->buf, setup, 8);
        if (!dir_in && out_len > 0 && out_data) {
            memcpy(slot->buf + 8, out_data, out_len < tlen ? out_len : tlen);
        }
        slot->urb.type          = USBDEVFS_URB_TYPE_CONTROL;
        slot->urb.endpoint      = 0;
        slot->urb.buffer        = slot->buf;
        slot->urb.buffer_length = (int)(8u + tlen);
    } else {
        uint8_t ep_idx = (uint8_t)(ep | (dir_in ? 16 : 0));
        if (!dir_in && out_len > 0 && out_data) {
            memcpy(slot->buf, out_data, out_len < tlen ? out_len : tlen);
        }
        slot->urb.type          = exp->ep_type[ep_idx];
        slot->urb.endpoint      = (unsigned char)(ep | (dir_in ? 0x80u : 0x00u));
        slot->urb.buffer        = slot->buf;
        slot->urb.buffer_length = (int)tlen;
    }
    slot->urb.usercontext = slot;
    slot->in_use          = true;

    if (ioctl(exp->fd, USBDEVFS_SUBMITURB, &slot->urb) < 0) {
        int err = -errno;
        slot->in_use = false;
        send_ret_submit(exp, seqnum, err, 0, dir_in, NULL);
    }
}

static void handle_urb_unlink(QrUsbExporter *exp, const uint8_t hdr[48]) {
    uint32_t seqnum        = get_be32(hdr + 4);
    uint32_t unlink_seqnum = get_be32(hdr + 20);
    if (exp->fd >= 0) {
        for (int i = 0; i < QR_USB_MAX_URBS; i++) {
            if (exp->urbs[i].in_use && exp->urbs[i].seqnum == unlink_seqnum) {
                ioctl(exp->fd, USBDEVFS_DISCARDURB, &exp->urbs[i].urb);
                send_ret_unlink(exp, seqnum, -ECONNRESET);
                return;
            }
        }
    }
    send_ret_unlink(exp, seqnum, 0);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

QrUsbExporter *qr_usb_create(const char *selector) {
    if (!selector || !selector[0]) return NULL;

    // Parse optional "VID:PID"
    uint32_t want_vid = 0, want_pid = 0;
    bool match_vidpid = (sscanf(selector, "%x:%x", &want_vid, &want_pid) == 2);

    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d) return NULL;

    QrUsbExporter *exp = NULL;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.' || strchr(ent->d_name, ':') != NULL) continue;
        char dir[512];
        snprintf(dir, sizeof(dir), "/sys/bus/usb/devices/%s", ent->d_name);

        uint32_t vid = read_sysfs_u32(dir, "idVendor", 16);
        uint32_t pid = read_sysfs_u32(dir, "idProduct", 16);
        if (vid == 0 && pid == 0) continue;

        bool matched = match_vidpid
            ? (vid == want_vid && pid == want_pid)
            : (strcmp(ent->d_name, selector) == 0);
        if (!matched) continue;

        exp = (QrUsbExporter *)calloc(1, sizeof(QrUsbExporter));
        if (!exp) break;
        exp->fd = -1;
        strncpy(exp->busid, ent->d_name, sizeof(exp->busid) - 1);
        strncpy(exp->syspath, dir, sizeof(exp->syspath) - 1);
        read_sysfs_str(dir, "product", exp->product, sizeof(exp->product));

        exp->busnum       = read_sysfs_u32(dir, "busnum", 10);
        exp->devnum       = read_sysfs_u32(dir, "devnum", 10);
        snprintf(exp->devpath, sizeof(exp->devpath), "/dev/bus/usb/%03u/%03u", exp->busnum, exp->devnum);

        char spd[32] = "12";
        read_sysfs_str(dir, "speed", spd, sizeof(spd));
        exp->speed        = parse_usb_speed(spd);
        exp->id_vendor    = (uint16_t)vid;
        exp->id_product   = (uint16_t)pid;
        exp->bcd_device   = (uint16_t)read_sysfs_u32(dir, "bcdDevice", 16);
        exp->dev_class    = (uint8_t)read_sysfs_u32(dir, "bDeviceClass", 16);
        exp->dev_subclass = (uint8_t)read_sysfs_u32(dir, "bDeviceSubClass", 16);
        exp->dev_proto    = (uint8_t)read_sysfs_u32(dir, "bDeviceProtocol", 16);
        exp->cfg_value    = (uint8_t)read_sysfs_u32(dir, "bConfigurationValue", 10);
        exp->num_configs  = (uint8_t)read_sysfs_u32(dir, "bNumConfigurations", 10);

        // Enumerate interfaces `<busid>:<cfg>.<iface>`
        uint8_t n_if = 0;
        for (uint8_t i = 0; i < QR_USB_MAX_IFACES; i++) {
            char ifdir[512];
            snprintf(ifdir, sizeof(ifdir), "/sys/bus/usb/devices/%s:%u.%u", exp->busid, exp->cfg_value ? exp->cfg_value : 1u, i);
            char tmp[16];
            if (!read_sysfs_str(ifdir, "bInterfaceClass", tmp, sizeof(tmp))) continue;
            exp->ifaces[n_if].iface_class    = (uint8_t)strtoul(tmp, NULL, 16);
            exp->ifaces[n_if].iface_subclass = (uint8_t)read_sysfs_u32(ifdir, "bInterfaceSubClass", 16);
            exp->ifaces[n_if].iface_proto    = (uint8_t)read_sysfs_u32(ifdir, "bInterfaceProtocol", 16);
            exp->ifaces[n_if].iface_num      = (uint8_t)read_sysfs_u32(ifdir, "bInterfaceNumber", 16);
            n_if++;
        }
        exp->num_ifaces = n_if;
        probe_endpoint_types(exp, dir);

        fprintf(stderr, "[usb] Ready to export %s (%04x:%04x '%s', %u ifaces, node=%s)\n",
                exp->busid, exp->id_vendor, exp->id_product, exp->product, exp->num_ifaces, exp->devpath);
        break;
    }
    closedir(d);
    return exp;
}

void qr_usb_destroy(QrUsbExporter *exp) {
    if (!exp) return;
    release_usbfs(exp);
    for (int i = 0; i < QR_USB_MAX_URBS; i++) {
        free(exp->urbs[i].buf);
    }
    free(exp);
}

int qr_usb_get_fd(const QrUsbExporter *exp) {
    return exp ? exp->fd : -1;
}

void qr_usb_on_reset(QrUsbExporter *exp) {
    if (!exp) return;
    release_usbfs(exp);
    exp->state           = STATE_OP_HEADER;
    exp->rx_len          = 0;
    exp->pending_out_len = 0;
    exp->tx_head         = 0;
    exp->tx_tail         = 0;
    exp->tx_len          = 0;
}

static void consume_rx(QrUsbExporter *exp, uint32_t n) {
    if (n >= exp->rx_len) {
        exp->rx_len = 0;
        return;
    }
    memmove(exp->rx_buf, exp->rx_buf + n, exp->rx_len - n);
    exp->rx_len -= n;
}

void qr_usb_feed_rx(QrUsbExporter *exp, const uint8_t *data, uint32_t len) {
    if (!exp || !data || len == 0) return;
    uint32_t space = QR_USB_BUF_CAP - exp->rx_len;
    if (len > space) len = space;
    memcpy(exp->rx_buf + exp->rx_len, data, len);
    exp->rx_len += len;

    while (true) {
        if (exp->state == STATE_OP_HEADER) {
            if (exp->rx_len < 8) break;
            uint16_t ver  = get_be16(exp->rx_buf + 0);
            uint16_t code = get_be16(exp->rx_buf + 2);
            consume_rx(exp, 8);
            (void)ver;

            if (code == OP_REQ_DEVLIST) {
                uint8_t rep[12];
                put_be16(rep + 0, USBIP_VERSION);
                put_be16(rep + 2, OP_REP_DEVLIST);
                put_be32(rep + 4, 0); // status OK
                put_be32(rep + 8, 1); // 1 exported device
                tx_push(exp, rep, 12);

                uint8_t dev_desc[312];
                write_usbip_device_desc(exp, dev_desc);
                tx_push(exp, dev_desc, 312);

                for (uint8_t i = 0; i < exp->num_ifaces; i++) {
                    uint8_t iface4[4] = {
                        exp->ifaces[i].iface_class,
                        exp->ifaces[i].iface_subclass,
                        exp->ifaces[i].iface_proto,
                        0,
                    };
                    tx_push(exp, iface4, 4);
                }
            } else if (code == OP_REQ_IMPORT) {
                exp->state = STATE_OP_IMPORT_BUSID;
            }
        } else if (exp->state == STATE_OP_IMPORT_BUSID) {
            if (exp->rx_len < 32) break;
            char req_busid[33];
            memcpy(req_busid, exp->rx_buf, 32);
            req_busid[32] = '\0';
            consume_rx(exp, 32);

            bool match = (strcmp(req_busid, exp->busid) == 0 || strcmp(req_busid, "1-1") == 0);
            if (match && open_and_claim_usbfs(exp)) {
                uint8_t rep[8];
                put_be16(rep + 0, USBIP_VERSION);
                put_be16(rep + 2, OP_REP_IMPORT);
                put_be32(rep + 4, 0); // status OK
                tx_push(exp, rep, 8);

                uint8_t dev_desc[312];
                write_usbip_device_desc(exp, dev_desc);
                tx_push(exp, dev_desc, 312);
                exp->state = STATE_URB_HEADER;
            } else {
                uint8_t rep[8];
                put_be16(rep + 0, USBIP_VERSION);
                put_be16(rep + 2, OP_REP_IMPORT);
                put_be32(rep + 4, 1); // status FAIL
                tx_push(exp, rep, 8);
                exp->state = STATE_OP_HEADER;
            }
        } else if (exp->state == STATE_URB_HEADER) {
            if (exp->rx_len < 48) break;
            memcpy(exp->pending_cmd_hdr, exp->rx_buf, 48);
            consume_rx(exp, 48);

            uint32_t cmd    = get_be32(exp->pending_cmd_hdr + 0);
            uint32_t dir_in = get_be32(exp->pending_cmd_hdr + 12);
            uint32_t tlen   = get_be32(exp->pending_cmd_hdr + 24);

            if (cmd == USBIP_CMD_SUBMIT) {
                if (!dir_in && tlen > 0) {
                    exp->pending_out_len = tlen;
                    exp->state = STATE_URB_OUT_DATA;
                } else {
                    handle_urb_submit(exp, exp->pending_cmd_hdr, NULL, 0);
                }
            } else if (cmd == USBIP_CMD_UNLINK) {
                handle_urb_unlink(exp, exp->pending_cmd_hdr);
            }
        } else if (exp->state == STATE_URB_OUT_DATA) {
            if (exp->rx_len < exp->pending_out_len) break;
            handle_urb_submit(exp, exp->pending_cmd_hdr, exp->rx_buf, exp->pending_out_len);
            consume_rx(exp, exp->pending_out_len);
            exp->pending_out_len = 0;
            exp->state = STATE_URB_HEADER;
        }
    }
}

void qr_usb_reap_urbs(QrUsbExporter *exp) {
    if (!exp || exp->fd < 0) return;
    struct usbdevfs_urb *u = NULL;
    while (ioctl(exp->fd, USBDEVFS_REAPURBNDELAY, &u) == 0 && u != NULL) {
        InFlightUrb *slot = (InFlightUrb *)u->usercontext;
        if (!slot || !slot->in_use) continue;
        uint32_t actual = (u->actual_length > 0) ? (uint32_t)u->actual_length : 0u;
        const uint8_t *payload = slot->is_ctrl ? (slot->buf + 8) : slot->buf;
        send_ret_submit(exp, slot->seqnum, u->status, actual, slot->dir_in, payload);
        slot->in_use = false;
    }
}

uint32_t qr_usb_pop_tx(QrUsbExporter *exp, uint8_t *dst, uint32_t cap) {
    if (!exp || !dst || cap == 0 || exp->tx_len == 0) return 0;
    uint32_t n = exp->tx_len < cap ? exp->tx_len : cap;
    uint32_t first = QR_USB_BUF_CAP - exp->tx_tail;
    if (first > n) first = n;
    memcpy(dst, exp->tx_buf + exp->tx_tail, first);
    if (n > first) memcpy(dst + first, exp->tx_buf, n - first);
    exp->tx_tail = (exp->tx_tail + n) % QR_USB_BUF_CAP;
    exp->tx_len -= n;
    return n;
}

uint32_t qr_usb_tx_pending(const QrUsbExporter *exp) {
    return exp ? exp->tx_len : 0;
}
