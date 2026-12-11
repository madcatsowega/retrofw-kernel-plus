/*
 * f_ncm.c -- USB CDC Network Control Model (NCM 1.0) function driver
 * for Linux 2.6.31 composite gadget (RS-97 Plus / JZ4760B).
 *
 * Native zero-driver inbox support on:
 *   - Windows 10 (1903+) & Windows 11 (x64 & ARM64) via Microsoft usbncm.sys
 *   - Linux via cdc_ncm.ko
 *   - macOS & Android via built-in CDC-NCM drivers
 *
 * Eliminates Microsoft's deprecated RNDIS (usb80236.sys) bulk-IN stalls under
 * high-bandwidth 60 FPS video + audio streaming!
 */

#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/crc32.h>
#include <asm/unaligned.h>

#include "u_ether.h"

#define USB_CDC_SUBCLASS_NCM		0x0d
#define USB_CDC_PROTO_NTB		0x01
#define USB_CDC_NCM_TYPE		0x1a

#define USB_CDC_GET_NTB_PARAMETERS	0x80
#define USB_CDC_GET_NET_ADDRESS		0x81
#define USB_CDC_SET_NET_ADDRESS		0x82
#define USB_CDC_GET_NTB_FORMAT		0x83
#define USB_CDC_SET_NTB_FORMAT		0x84
#define USB_CDC_GET_NTB_INPUT_SIZE	0x85
#define USB_CDC_SET_NTB_INPUT_SIZE	0x86
#define USB_CDC_GET_MAX_DATAGRAM_SIZE	0x87
#define USB_CDC_SET_MAX_DATAGRAM_SIZE	0x88
#define USB_CDC_GET_CRC_MODE		0x89
#define USB_CDC_SET_CRC_MODE		0x8a

#define NCM_NTH16_SIGN			0x484d434eU /* "NCMH" */
#define NCM_NDP16_NOCRC_SIGN		0x304d434eU /* "NCM0" */
#define NCM_NDP16_CRC_SIGN		0x314d434eU /* "NCM1" */

#define NCM_NTB_MAX_SIZE		4096U
#define NCM_NTB_MIN_SIZE		2048U
#define NCM_NOTIFY_MAXPACKET		16
#define NCM_LOG2_STATUS_INTERVAL_MSEC	5 /* 32 ms */

struct usb_cdc_ncm_desc {
	__u8	bLength;
	__u8	bDescriptorType;
	__u8	bDescriptorSubType;
	__le16	bcdNcmVersion;
	__u8	bmNetworkCapabilities;
} __attribute__((packed));

struct usb_cdc_ncm_ntb_parameters {
	__le16	wLength;
	__le16	bmNtbFormatsSupported;
	__le32	dwNtbInMaxSize;
	__le16	wNdpInDivisor;
	__le16	wNdpInPayloadRemainder;
	__le16	wNdpInAlignment;
	__le16	wPadding1;
	__le32	dwNtbOutMaxSize;
	__le16	wNdpOutDivisor;
	__le16	wNdpOutPayloadRemainder;
	__le16	wNdpOutAlignment;
	__le16	wNtbOutMaxDatagrams;
} __attribute__((packed));

struct usb_cdc_ncm_nth16 {
	__le32	dwSignature;
	__le16	wHeaderLength;
	__le16	wSequence;
	__le16	wBlockLength;
	__le16	wNdpIndex;
} __attribute__((packed));

struct usb_cdc_ncm_dpe16 {
	__le16	wDatagramIndex;
	__le16	wDatagramLength;
} __attribute__((packed));

struct usb_cdc_ncm_ndp16 {
	__le32	dwSignature;
	__le16	wLength;
	__le16	wNextNdpIndex;
	struct usb_cdc_ncm_dpe16 dpe16[2]; /* 1 datagram + 1 null terminator */
} __attribute__((packed));

enum ncm_notify_state {
	NCM_NOTIFY_NONE = 0,
	NCM_NOTIFY_CONNECT,
	NCM_NOTIFY_SPEED,
};

struct f_ncm {
	struct gether			port;
	u8				ctrl_id, data_id;
	char				ethaddr[14];

	struct usb_ep			*notify;
	struct usb_endpoint_descriptor	*notify_desc;
	struct usb_request		*notify_req;
	u8				notify_state;
	bool				is_open;

	struct usb_endpoint_descriptor	*fs_in, *fs_out, *fs_notify;
	struct usb_endpoint_descriptor	*hs_in, *hs_out, *hs_notify;

	u16				tx_seq;
	u32				ntb_input_size;
	u16				max_datagram_size;
	struct net_device		*net;
};

static inline struct f_ncm *func_to_ncm(struct usb_function *f)
{
	return container_of(f, struct f_ncm, port.func);
}

static struct f_ncm *g_active_ncm;

static unsigned ncm_bitrate(struct usb_gadget *g)
{
	if (gadget_is_dualspeed(g) && g->speed == USB_SPEED_HIGH)
		return 480000000U;
	return 12000000U;
}

/*-------------------------------------------------------------------------*/
/* Descriptors (USB-IF CDC-NCM 1.0 + Windows 11 usbncm.sys compliant)      */

static struct usb_interface_assoc_descriptor ncm_iad_desc __initdata = {
	.bLength		= sizeof ncm_iad_desc,
	.bDescriptorType	= USB_DT_INTERFACE_ASSOCIATION,
	.bInterfaceCount	= 2,
	.bFunctionClass		= USB_CLASS_COMM,
	.bFunctionSubClass	= USB_CDC_SUBCLASS_NCM,
	.bFunctionProtocol	= USB_CDC_PROTO_NONE,
};

static struct usb_interface_descriptor ncm_control_intf __initdata = {
	.bLength		= sizeof ncm_control_intf,
	.bDescriptorType	= USB_DT_INTERFACE,
	.bNumEndpoints		= 1,
	.bInterfaceClass	= USB_CLASS_COMM,
	.bInterfaceSubClass	= USB_CDC_SUBCLASS_NCM,
	.bInterfaceProtocol	= USB_CDC_PROTO_NONE,
};

static struct usb_cdc_header_desc ncm_header_desc __initdata = {
	.bLength		= sizeof ncm_header_desc,
	.bDescriptorType	= USB_DT_CS_INTERFACE,
	.bDescriptorSubType	= USB_CDC_HEADER_TYPE,
	.bcdCDC			= cpu_to_le16(0x0110),
};

static struct usb_cdc_union_desc ncm_union_desc __initdata = {
	.bLength		= sizeof ncm_union_desc,
	.bDescriptorType	= USB_DT_CS_INTERFACE,
	.bDescriptorSubType	= USB_CDC_UNION_TYPE,
};

static struct usb_cdc_ether_desc ncm_ether_desc __initdata = {
	.bLength		= sizeof ncm_ether_desc,
	.bDescriptorType	= USB_DT_CS_INTERFACE,
	.bDescriptorSubType	= USB_CDC_ETHERNET_TYPE,
	.bmEthernetStatistics	= cpu_to_le32(0),
	.wMaxSegmentSize	= cpu_to_le16(ETH_FRAME_LEN),
	.wNumberMCFilters	= cpu_to_le16(0),
	.bNumberPowerFilters	= 0,
};

static struct usb_cdc_ncm_desc ncm_func_desc __initdata = {
	.bLength		= sizeof ncm_func_desc,
	.bDescriptorType	= USB_DT_CS_INTERFACE,
	.bDescriptorSubType	= USB_CDC_NCM_TYPE,
	.bcdNcmVersion		= cpu_to_le16(0x0100),
	.bmNetworkCapabilities	= 0x00,
};

/* Alt 0: zero-bandwidth operational-idle data interface (REQUIRED by usbncm.sys & cdc_ncm) */
static struct usb_interface_descriptor ncm_data_nop_intf __initdata = {
	.bLength		= sizeof ncm_data_nop_intf,
	.bDescriptorType	= USB_DT_INTERFACE,
	.bAlternateSetting	= 0,
	.bNumEndpoints		= 0,
	.bInterfaceClass	= USB_CLASS_CDC_DATA,
	.bInterfaceSubClass	= 0,
	.bInterfaceProtocol	= USB_CDC_PROTO_NTB,
};

/* Alt 1: active bulk data interface */
static struct usb_interface_descriptor ncm_data_intf __initdata = {
	.bLength		= sizeof ncm_data_intf,
	.bDescriptorType	= USB_DT_INTERFACE,
	.bAlternateSetting	= 1,
	.bNumEndpoints		= 2,
	.bInterfaceClass	= USB_CLASS_CDC_DATA,
	.bInterfaceSubClass	= 0,
	.bInterfaceProtocol	= USB_CDC_PROTO_NTB,
};

static struct usb_endpoint_descriptor ncm_fs_notify_desc __initdata = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize		= cpu_to_le16(NCM_NOTIFY_MAXPACKET),
	.bInterval		= 1 << NCM_LOG2_STATUS_INTERVAL_MSEC,
};

static struct usb_endpoint_descriptor ncm_fs_in_desc __initdata = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
};

static struct usb_endpoint_descriptor ncm_fs_out_desc __initdata = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_OUT,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
};

static struct usb_descriptor_header *ncm_fs_function[] __initdata = {
	(struct usb_descriptor_header *) &ncm_iad_desc,
	(struct usb_descriptor_header *) &ncm_control_intf,
	(struct usb_descriptor_header *) &ncm_header_desc,
	(struct usb_descriptor_header *) &ncm_union_desc,
	(struct usb_descriptor_header *) &ncm_ether_desc,
	(struct usb_descriptor_header *) &ncm_func_desc,
	(struct usb_descriptor_header *) &ncm_fs_notify_desc,
	(struct usb_descriptor_header *) &ncm_data_nop_intf,
	(struct usb_descriptor_header *) &ncm_data_intf,
	(struct usb_descriptor_header *) &ncm_fs_in_desc,
	(struct usb_descriptor_header *) &ncm_fs_out_desc,
	NULL,
};

static struct usb_endpoint_descriptor ncm_hs_notify_desc __initdata = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize		= cpu_to_le16(NCM_NOTIFY_MAXPACKET),
	.bInterval		= NCM_LOG2_STATUS_INTERVAL_MSEC + 4,
};

static struct usb_endpoint_descriptor ncm_hs_in_desc __initdata = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize		= cpu_to_le16(512),
};

static struct usb_endpoint_descriptor ncm_hs_out_desc __initdata = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_OUT,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize		= cpu_to_le16(512),
};

static struct usb_descriptor_header *ncm_hs_function[] __initdata = {
	(struct usb_descriptor_header *) &ncm_iad_desc,
	(struct usb_descriptor_header *) &ncm_control_intf,
	(struct usb_descriptor_header *) &ncm_header_desc,
	(struct usb_descriptor_header *) &ncm_union_desc,
	(struct usb_descriptor_header *) &ncm_ether_desc,
	(struct usb_descriptor_header *) &ncm_func_desc,
	(struct usb_descriptor_header *) &ncm_hs_notify_desc,
	(struct usb_descriptor_header *) &ncm_data_nop_intf,
	(struct usb_descriptor_header *) &ncm_data_intf,
	(struct usb_descriptor_header *) &ncm_hs_in_desc,
	(struct usb_descriptor_header *) &ncm_hs_out_desc,
	NULL,
};

static struct usb_string ncm_string_defs[] = {
	[0].s = "CDC Network Control Model (NCM)",
	[1].s = NULL, /* MAC address filled in ncm_bind */
	[2].s = "CDC NCM Data",
	{ }
};

static struct usb_gadget_strings ncm_string_table = {
	.language = 0x0409,
	.strings  = ncm_string_defs,
};

static struct usb_gadget_strings *ncm_strings[] = {
	&ncm_string_table,
	NULL,
};

/* Windows 11 usbncm.sys strictly requires power-of-2 divisors >= 4 */
static const struct usb_cdc_ncm_ntb_parameters ncm_ntb_params = {
	.wLength		= cpu_to_le16(sizeof(struct usb_cdc_ncm_ntb_parameters)),
	.bmNtbFormatsSupported	= cpu_to_le16(0x0001), /* NTB16 */
	.dwNtbInMaxSize		= cpu_to_le32(NCM_NTB_MAX_SIZE),
	.wNdpInDivisor		= cpu_to_le16(4),
	.wNdpInPayloadRemainder	= cpu_to_le16(0),
	.wNdpInAlignment	= cpu_to_le16(4),
	.wPadding1		= cpu_to_le16(0),
	.dwNtbOutMaxSize	= cpu_to_le32(NCM_NTB_MAX_SIZE),
	.wNdpOutDivisor		= cpu_to_le16(4),
	.wNdpOutPayloadRemainder = cpu_to_le16(0),
	.wNdpOutAlignment	= cpu_to_le16(4),
	.wNtbOutMaxDatagrams	= cpu_to_le16(16),
};

/*-------------------------------------------------------------------------*/
/* Interrupt IN Notifications (NETWORK_CONNECTION + SPEED_CHANGE)          */

static void ncm_do_notify(struct f_ncm *ncm)
{
	struct usb_request *req = ncm->notify_req;
	struct usb_cdc_notification *event;
	struct usb_composite_dev *cdev = ncm->port.func.config->cdev;
	__le32 *data;
	int status;

	if (!req || !ncm->notify->driver_data)
		return;

	event = req->buf;
	switch (ncm->notify_state) {
	case NCM_NOTIFY_NONE:
		return;
	case NCM_NOTIFY_CONNECT:
		event->bNotificationType = USB_CDC_NOTIFY_NETWORK_CONNECTION;
		event->wValue = cpu_to_le16(ncm->is_open ? 1 : 0);
		event->wLength = cpu_to_le16(0);
		req->length = sizeof(*event);
		ncm->notify_state = ncm->is_open ? NCM_NOTIFY_SPEED : NCM_NOTIFY_NONE;
		break;
	case NCM_NOTIFY_SPEED:
		event->bNotificationType = USB_CDC_NOTIFY_SPEED_CHANGE;
		event->wValue = cpu_to_le16(0);
		event->wLength = cpu_to_le16(8);
		req->length = sizeof(*event) + 8;
		data = (void *)(event + 1);
		data[0] = cpu_to_le32(ncm_bitrate(cdev->gadget));
		data[1] = data[0];
		ncm->notify_state = NCM_NOTIFY_NONE;
		break;
	}
	event->bmRequestType = 0xA1;
	event->wIndex = cpu_to_le16(ncm->ctrl_id);

	ncm->notify_req = NULL;
	status = usb_ep_queue(ncm->notify, req, GFP_ATOMIC);
	if (status < 0) {
		ncm->notify_req = req;
		DBG(cdev, "ncm notify err %d\n", status);
	}
}

static void ncm_notify(struct f_ncm *ncm)
{
	ncm->notify_state = NCM_NOTIFY_CONNECT;
	ncm_do_notify(ncm);
}

static void ncm_notify_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_ncm *ncm = req->context;

	ncm->notify_req = req;
	if (req->status == 0)
		ncm_do_notify(ncm);
	else
		ncm->notify_state = NCM_NOTIFY_NONE;
}

/*-------------------------------------------------------------------------*/
/* NTB16 TX Wrap & Multi-Datagram RX Unwrap                                */

static struct sk_buff *ncm_wrap_ntb(struct sk_buff *skb)
{
	struct f_ncm *ncm = g_active_ncm;
	struct sk_buff *skb2;
	struct usb_cdc_ncm_nth16 *nth;
	struct usb_cdc_ncm_ndp16 *ndp;
	unsigned int hdr_len = sizeof(*nth) + sizeof(*ndp); /* 12 + 16 = 28 B (4B aligned!) */
	unsigned int frame_len = skb->len;
	unsigned int total_len = hdr_len + frame_len;
	unsigned int pad = 0;

	/* Never land on an exact 512-byte multiple: append 4 zero bytes inside wBlockLength
	 * (100% legal per USB-IF NCM 1.0 Section 3.3 and avoids all ZLP edge cases!) */
	if ((total_len % 512) == 0 && (total_len + 4) <= NCM_NTB_MAX_SIZE) {
		pad = 4;
		total_len += pad;
	}

	skb2 = alloc_skb(total_len, GFP_ATOMIC);
	if (!skb2)
		return NULL;

	nth = (struct usb_cdc_ncm_nth16 *)skb_put(skb2, sizeof(*nth));
	nth->dwSignature   = cpu_to_le32(NCM_NTH16_SIGN);
	nth->wHeaderLength = cpu_to_le16(sizeof(*nth));
	nth->wSequence     = cpu_to_le16(ncm ? ncm->tx_seq++ : 0);
	nth->wBlockLength  = cpu_to_le16((u16)total_len);
	nth->wNdpIndex     = cpu_to_le16(sizeof(*nth));

	ndp = (struct usb_cdc_ncm_ndp16 *)skb_put(skb2, sizeof(*ndp));
	ndp->dwSignature              = cpu_to_le32(NCM_NDP16_NOCRC_SIGN);
	ndp->wLength                  = cpu_to_le16(sizeof(*ndp));
	ndp->wNextNdpIndex            = cpu_to_le16(0);
	ndp->dpe16[0].wDatagramIndex  = cpu_to_le16((u16)hdr_len);
	ndp->dpe16[0].wDatagramLength = cpu_to_le16((u16)frame_len);
	ndp->dpe16[1].wDatagramIndex  = cpu_to_le16(0);
	ndp->dpe16[1].wDatagramLength = cpu_to_le16(0);

	memcpy(skb_put(skb2, frame_len), skb->data, frame_len);
	if (pad)
		memset(skb_put(skb2, pad), 0, pad);

	return skb2;
}

static int ncm_unwrap_ntb(struct sk_buff *skb)
{
	struct f_ncm *ncm = g_active_ncm;
	const u8 *data = skb->data;
	unsigned int skb_len = skb->len;
	unsigned int blk_len, ndp_off;
	u16 last_idx = 0, last_len = 0;
	int found = 0;

	if (skb_len < sizeof(struct usb_cdc_ncm_nth16))
		return -EINVAL;
	if (get_unaligned_le32(data) != NCM_NTH16_SIGN)
		return -EINVAL;
	if (get_unaligned_le16(data + 4) != sizeof(struct usb_cdc_ncm_nth16))
		return -EINVAL;

	blk_len = get_unaligned_le16(data + 8);
	if (blk_len == 0 || blk_len > skb_len)
		blk_len = skb_len;
	ndp_off = get_unaligned_le16(data + 10);

	while (ndp_off >= sizeof(struct usb_cdc_ncm_nth16) && ndp_off + 12 <= blk_len) {
		u32 sig = get_unaligned_le32(data + ndp_off);
		u16 ndp_len = get_unaligned_le16(data + ndp_off + 4);
		u16 next_ndp = get_unaligned_le16(data + ndp_off + 6);
		unsigned int pos;

		if ((sig != NCM_NDP16_NOCRC_SIGN && sig != NCM_NDP16_CRC_SIGN) ||
		    ndp_len < 12 || ndp_off + ndp_len > blk_len)
			break;

		for (pos = ndp_off + 8; pos + 4 <= ndp_off + ndp_len; pos += 4) {
			u16 d_idx = get_unaligned_le16(data + pos);
			u16 d_len = get_unaligned_le16(data + pos + 2);
			if (d_idx == 0 && d_len == 0)
				break;
			if (d_len < ETH_HLEN || d_len > ETH_FRAME_LEN ||
			    (unsigned int)d_idx + d_len > blk_len)
				continue;

			/* Deliver previous datagram directly to netif_rx if multiple in one NTB */
			if (found && ncm && ncm->net) {
				struct sk_buff *extra = dev_alloc_skb(last_len + NET_IP_ALIGN);
				if (extra) {
					skb_reserve(extra, NET_IP_ALIGN);
					memcpy(skb_put(extra, last_len), data + last_idx, last_len);
					extra->protocol = eth_type_trans(extra, ncm->net);
					ncm->net->stats.rx_packets++;
					ncm->net->stats.rx_bytes += extra->len;
					netif_rx(extra);
				}
			}
			last_idx = d_idx;
			last_len = d_len;
			found = 1;
		}
		if (next_ndp == 0 || next_ndp <= ndp_off)
			break;
		ndp_off = next_ndp;
	}

	if (!found)
		return -EINVAL;

	/* Leave final datagram in skb for u_ether.c rx_complete() */
	skb_pull(skb, last_idx);
	skb_trim(skb, last_len);
	return 0;
}

/*-------------------------------------------------------------------------*/
/* EP0 Class Control Requests                                              */

static void ncm_set_ntb_input_size_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_ncm *ncm = req->context;
	if (req->status == 0 && req->actual == 4 && ncm) {
		u32 sz = get_unaligned_le32(req->buf);
		if (sz < NCM_NTB_MIN_SIZE) sz = NCM_NTB_MIN_SIZE;
		if (sz > NCM_NTB_MAX_SIZE) sz = NCM_NTB_MAX_SIZE;
		ncm->ntb_input_size = sz;
	}
}

static void ncm_set_max_datagram_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_ncm *ncm = req->context;
	if (req->status == 0 && req->actual == 2 && ncm) {
		u16 sz = get_unaligned_le16(req->buf);
		if (sz >= 512 && sz <= ETH_FRAME_LEN)
			ncm->max_datagram_size = sz;
	}
}

static int ncm_setup(struct usb_function *f, const struct usb_ctrlrequest *ctrl)
{
	struct f_ncm *ncm = func_to_ncm(f);
	struct usb_composite_dev *cdev = f->config->cdev;
	struct usb_request *req = cdev->req;
	int value = -EOPNOTSUPP;
	u16 w_index = le16_to_cpu(ctrl->wIndex);
	u16 w_value = le16_to_cpu(ctrl->wValue);
	u16 w_length = le16_to_cpu(ctrl->wLength);

	if (w_index != ncm->ctrl_id)
		return -EOPNOTSUPP;

	switch ((ctrl->bRequestType << 8) | ctrl->bRequest) {
	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) | USB_CDC_GET_NTB_PARAMETERS:
		value = min_t(u16, w_length, sizeof(ncm_ntb_params));
		memcpy(req->buf, &ncm_ntb_params, value);
		break;

	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) | USB_CDC_GET_NTB_FORMAT:
		put_unaligned_le16(0, req->buf); /* NTB16 */
		value = min_t(u16, w_length, 2);
		break;

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) | USB_CDC_SET_NTB_FORMAT:
		if (w_value == 0 && w_length == 0)
			value = 0;
		break;

	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) | USB_CDC_GET_NTB_INPUT_SIZE:
		put_unaligned_le32(ncm->ntb_input_size, req->buf);
		value = min_t(u16, w_length, 4);
		break;

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) | USB_CDC_SET_NTB_INPUT_SIZE:
		if (w_length == 4) {
			req->complete = ncm_set_ntb_input_size_complete;
			req->context = ncm;
			value = 4;
		}
		break;

	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) | USB_CDC_GET_MAX_DATAGRAM_SIZE:
		put_unaligned_le16(ncm->max_datagram_size, req->buf);
		value = min_t(u16, w_length, 2);
		break;

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) | USB_CDC_SET_MAX_DATAGRAM_SIZE:
		if (w_length == 2) {
			req->complete = ncm_set_max_datagram_complete;
			req->context = ncm;
			value = 2;
		}
		break;

	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) | USB_CDC_GET_CRC_MODE:
		put_unaligned_le16(0, req->buf); /* No CRC appended */
		value = min_t(u16, w_length, 2);
		break;

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) | USB_CDC_SET_CRC_MODE:
		if (w_value == 0 && w_length == 0)
			value = 0;
		break;

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) | USB_CDC_SET_ETHERNET_PACKET_FILTER:
		if (w_length == 0) {
			ncm->port.cdc_filter = w_value;
			value = 0;
		}
		break;
	}

	if (value >= 0) {
		req->zero = (value < w_length);
		req->length = value;
		value = usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
	}
	return value;
}

static int ncm_set_alt(struct usb_function *f, unsigned intf, unsigned alt)
{
	struct f_ncm *ncm = func_to_ncm(f);
	struct usb_composite_dev *cdev = f->config->cdev;

	if (intf == ncm->ctrl_id) {
		if (alt != 0) return -EINVAL;
		if (ncm->notify->driver_data)
			usb_ep_disable(ncm->notify);
		ncm->notify_desc = ep_choose(cdev->gadget, ncm->hs_notify, ncm->fs_notify);
		usb_ep_enable(ncm->notify, ncm->notify_desc);
		ncm->notify->driver_data = ncm;
		return 0;
	}

	if (intf == ncm->data_id) {
		if (alt > 1) return -EINVAL;
		if (ncm->port.in_ep->driver_data) {
			gether_disconnect(&ncm->port);
			ncm->net = NULL;
		}
		if (alt == 1) {
			struct net_device *net;
			ncm->port.in  = ep_choose(cdev->gadget, ncm->hs_in,  ncm->fs_in);
			ncm->port.out = ep_choose(cdev->gadget, ncm->hs_out, ncm->fs_out);
			ncm->port.cdc_filter = DEFAULT_FILTER;
			ncm->port.is_zlp_ok = true;
			ncm->tx_seq = 0;
			g_active_ncm = ncm;
			net = gether_connect(&ncm->port);
			if (IS_ERR(net))
				return PTR_ERR(net);
			ncm->net = net;
			ncm->is_open = true;
			ncm_notify(ncm);
		}
		return 0;
	}
	return -EINVAL;
}

static int ncm_get_alt(struct usb_function *f, unsigned intf)
{
	struct f_ncm *ncm = func_to_ncm(f);
	if (intf == ncm->ctrl_id)
		return 0;
	return ncm->port.in_ep->driver_data ? 1 : 0;
}

static void ncm_disable(struct usb_function *f)
{
	struct f_ncm *ncm = func_to_ncm(f);

	if (ncm->port.in_ep->driver_data) {
		gether_disconnect(&ncm->port);
		ncm->net = NULL;
	}
	if (ncm->notify->driver_data) {
		usb_ep_disable(ncm->notify);
		ncm->notify->driver_data = NULL;
	}
	ncm->is_open = false;
	ncm->notify_state = NCM_NOTIFY_NONE;
}

static void ncm_open(struct gether *geth)
{
	struct f_ncm *ncm = func_to_ncm(&geth->func);
	ncm->is_open = true;
	ncm_notify(ncm);
}

static void ncm_close(struct gether *geth)
{
	struct f_ncm *ncm = func_to_ncm(&geth->func);
	ncm->is_open = false;
	ncm_notify(ncm);
}

static int __init ncm_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct usb_composite_dev *cdev = c->cdev;
	struct f_ncm *ncm = func_to_ncm(f);
	struct usb_ep *ep;
	int status;

	if (ncm_string_defs[0].id == 0) {
		status = usb_string_id(cdev);
		if (status < 0) return status;
		ncm_string_defs[0].id = status;
		ncm_control_intf.iInterface = status;

		status = usb_string_id(cdev);
		if (status < 0) return status;
		ncm_string_defs[1].id = status;
		ncm_ether_desc.iMACAddress = status;

		status = usb_string_id(cdev);
		if (status < 0) return status;
		ncm_string_defs[2].id = status;
		ncm_data_intf.iInterface = status;
	}

	status = usb_interface_id(c, f);
	if (status < 0) return status;
	ncm->ctrl_id = status;
	ncm_iad_desc.bFirstInterface = status;
	ncm_control_intf.bInterfaceNumber = status;
	ncm_union_desc.bMasterInterface0 = status;

	status = usb_interface_id(c, f);
	if (status < 0) return status;
	ncm->data_id = status;
	ncm_data_nop_intf.bInterfaceNumber = status;
	ncm_data_intf.bInterfaceNumber = status;
	ncm_union_desc.bSlaveInterface0 = status;

	ep = usb_ep_autoconfig(cdev->gadget, &ncm_fs_in_desc);
	if (!ep) return -ENODEV;
	ncm->port.in_ep = ep;
	ep->driver_data = cdev;

	ep = usb_ep_autoconfig(cdev->gadget, &ncm_fs_out_desc);
	if (!ep) return -ENODEV;
	ncm->port.out_ep = ep;
	ep->driver_data = cdev;

	ep = usb_ep_autoconfig(cdev->gadget, &ncm_fs_notify_desc);
	if (!ep) return -ENODEV;
	ncm->notify = ep;
	ep->driver_data = cdev;

	ncm->notify_req = usb_ep_alloc_request(ep, GFP_KERNEL);
	if (!ncm->notify_req) return -ENOMEM;
	ncm->notify_req->buf = kmalloc(NCM_NOTIFY_MAXPACKET, GFP_KERNEL);
	if (!ncm->notify_req->buf) return -ENOMEM;
	ncm->notify_req->context = ncm;
	ncm->notify_req->complete = ncm_notify_complete;

	f->descriptors = usb_copy_descriptors(ncm_fs_function);
	if (!f->descriptors) return -ENOMEM;
	ncm->fs_in     = usb_find_endpoint(ncm_fs_function, f->descriptors, &ncm_fs_in_desc);
	ncm->fs_out    = usb_find_endpoint(ncm_fs_function, f->descriptors, &ncm_fs_out_desc);
	ncm->fs_notify = usb_find_endpoint(ncm_fs_function, f->descriptors, &ncm_fs_notify_desc);

	if (gadget_is_dualspeed(cdev->gadget)) {
		ncm_hs_in_desc.bEndpointAddress     = ncm_fs_in_desc.bEndpointAddress;
		ncm_hs_out_desc.bEndpointAddress    = ncm_fs_out_desc.bEndpointAddress;
		ncm_hs_notify_desc.bEndpointAddress = ncm_fs_notify_desc.bEndpointAddress;
		f->hs_descriptors = usb_copy_descriptors(ncm_hs_function);
		if (!f->hs_descriptors) return -ENOMEM;
		ncm->hs_in     = usb_find_endpoint(ncm_hs_function, f->hs_descriptors, &ncm_hs_in_desc);
		ncm->hs_out    = usb_find_endpoint(ncm_hs_function, f->hs_descriptors, &ncm_hs_out_desc);
		ncm->hs_notify = usb_find_endpoint(ncm_hs_function, f->hs_descriptors, &ncm_hs_notify_desc);
	}

	ncm->port.open = ncm_open;
	ncm->port.close = ncm_close;
	ncm->ntb_input_size = NCM_NTB_MAX_SIZE;
	ncm->max_datagram_size = ETH_FRAME_LEN;
	g_active_ncm = ncm;

	dev_info(&cdev->gadget->dev, "CDC-NCM bound: IN/%s OUT/%s NOTIFY/%s (NTB16 %uB)\n",
	         ncm->port.in_ep->name, ncm->port.out_ep->name, ncm->notify->name, NCM_NTB_MAX_SIZE);
	return 0;
}

static void ncm_unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct f_ncm *ncm = func_to_ncm(f);

	if (g_active_ncm == ncm)
		g_active_ncm = NULL;
	if (f->hs_descriptors) usb_free_descriptors(f->hs_descriptors);
	if (f->descriptors) usb_free_descriptors(f->descriptors);
	if (ncm->notify_req) {
		kfree(ncm->notify_req->buf);
		usb_ep_free_request(ncm->notify, ncm->notify_req);
	}
	kfree(ncm);
}

static int __init ncm_bind_config(struct usb_configuration *c, u8 ethaddr[ETH_ALEN])
{
	struct f_ncm *ncm;
	int status;

	ncm = kzalloc(sizeof(*ncm), GFP_KERNEL);
	if (!ncm) return -ENOMEM;

	snprintf(ncm->ethaddr, sizeof(ncm->ethaddr), "%02X%02X%02X%02X%02X%02X",
	         ethaddr[0], ethaddr[1], ethaddr[2], ethaddr[3], ethaddr[4], ethaddr[5]);
	ncm_string_defs[1].s = ncm->ethaddr;

	ncm->port.func.name    = "cdc_ncm";
	ncm->port.func.strings = ncm_strings;
	ncm->port.func.bind    = ncm_bind;
	ncm->port.func.unbind  = ncm_unbind;
	ncm->port.func.set_alt = ncm_set_alt;
	ncm->port.func.get_alt = ncm_get_alt;
	ncm->port.func.setup   = ncm_setup;
	ncm->port.func.disable = ncm_disable;

	ncm->port.wrap   = ncm_wrap_ntb;
	ncm->port.unwrap = ncm_unwrap_ntb;
	/* Ensure u_ether.c rx_submit() allocates full NCM_NTB_MAX_SIZE (4096 B) RX buffers */
	ncm->port.header_len = NCM_NTB_MAX_SIZE - (sizeof(struct ethhdr) + 1500 + RX_EXTRA);

	status = usb_add_function(c, &ncm->port.func);
	if (status)
		kfree(ncm);
	return status;
}
