/*
 * f_ro_msc.c — Minimal Read-Only Composite USB Mass Storage (Bulk-Only Transport)
 *
 * Serves an in-RAM read-only FAT16 virtual drive (e.g. /tmp/rs97_dock.img)
 * alongside RNDIS/CDC-ECM inside g_ether.ko on Ingenic JZ4760B (Linux 2.6.31).
 * Zero kernel threads, zero writable SD exposure, 100% corruption-proof.
 */

#include <linux/fs.h>
#include <linux/vmalloc.h>
#include <asm/uaccess.h>
#include <asm/unaligned.h>

#define RO_MSC_MAX_IMG_BYTES   (4 * 1024 * 1024)
#define RO_MSC_BUF_SIZE        16384
#define RO_MSC_SECTOR_SIZE     512

#define USB_BULK_CB_SIG        0x43425355U /* "USBC" */
#define USB_BULK_CS_SIG        0x53425355U /* "USBS" */
#define USB_BULK_RESET_REQUEST 0xFF
#define USB_BULK_GET_MAX_LUN   0xFE

static char *dock_img = "/tmp/rs97_dock.img";
module_param(dock_img, charp, S_IRUGO);
MODULE_PARM_DESC(dock_img, "Optional read-only FAT image for RS97-DOCK composite drive");

static u8 *ro_msc_img_buf;
static u32 ro_msc_img_size;
static u32 ro_msc_num_sectors;

struct ro_msc_cbw {
	__le32 sig;
	__le32 tag;
	__le32 data_len;
	u8     flags;
	u8     lun;
	u8     cb_len;
	u8     cb[16];
} __attribute__((packed));

struct ro_msc_csw {
	__le32 sig;
	__le32 tag;
	__le32 residue;
	u8     status;
} __attribute__((packed));

enum ro_msc_state {
	RO_MSC_IDLE = 0,
	RO_MSC_DATA_IN,
	RO_MSC_DATA_OUT,
	RO_MSC_CSW,
};

struct f_ro_msc {
	struct usb_function func;
	struct usb_ep *in_ep;
	struct usb_ep *out_ep;
	struct usb_endpoint_descriptor *fs_in_desc;
	struct usb_endpoint_descriptor *fs_out_desc;
	struct usb_endpoint_descriptor *hs_in_desc;
	struct usb_endpoint_descriptor *hs_out_desc;

	struct usb_request *in_req;
	struct usb_request *out_req;

	enum ro_msc_state state;
	u32 tag;
	u32 data_rem;
	u32 data_off;      /* byte offset inside ro_msc_img_buf for READ_10 */
	u32 residue;
	u8  csw_status;
	u8  is_img_read;
	u8  sense_key;
	u8  sense_asc;
	u8  sense_ascq;
	u8  reply_buf[64];
	u32 reply_len;
};

static inline struct f_ro_msc *func_to_ro_msc(struct usb_function *f)
{
	return container_of(f, struct f_ro_msc, func);
}

/* Descriptors */
static struct usb_interface_descriptor ro_msc_intf_desc __initdata = {
	.bLength            = sizeof ro_msc_intf_desc,
	.bDescriptorType    = USB_DT_INTERFACE,
	.bNumEndpoints      = 2,
	.bInterfaceClass    = USB_CLASS_MASS_STORAGE,
	.bInterfaceSubClass = 0x06, /* Transparent SCSI */
	.bInterfaceProtocol = 0x50, /* Bulk-Only Transport */
};

static struct usb_endpoint_descriptor ro_msc_fs_in_desc __initdata = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
};

static struct usb_endpoint_descriptor ro_msc_fs_out_desc __initdata = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_OUT,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
};

static struct usb_descriptor_header *ro_msc_fs_function[] __initdata = {
	(struct usb_descriptor_header *) &ro_msc_intf_desc,
	(struct usb_descriptor_header *) &ro_msc_fs_in_desc,
	(struct usb_descriptor_header *) &ro_msc_fs_out_desc,
	NULL,
};

static struct usb_endpoint_descriptor ro_msc_hs_in_desc __initdata = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor ro_msc_hs_out_desc __initdata = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_OUT,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = cpu_to_le16(512),
};

static struct usb_descriptor_header *ro_msc_hs_function[] __initdata = {
	(struct usb_descriptor_header *) &ro_msc_intf_desc,
	(struct usb_descriptor_header *) &ro_msc_hs_in_desc,
	(struct usb_descriptor_header *) &ro_msc_hs_out_desc,
	NULL,
};

static struct usb_string ro_msc_string_defs[] = {
	[0].s = "RS-97 Plus Dock Drive",
	{ }
};

static struct usb_gadget_strings ro_msc_string_table = {
	.language = 0x0409,
	.strings  = ro_msc_string_defs,
};

static struct usb_gadget_strings *ro_msc_strings[] = {
	&ro_msc_string_table,
	NULL,
};

static int ro_msc_queue_cbw(struct f_ro_msc *msc)
{
	msc->state = RO_MSC_IDLE;
	msc->out_req->length = 512;
	return usb_ep_queue(msc->out_ep, msc->out_req, GFP_ATOMIC);
}

static int ro_msc_send_csw(struct f_ro_msc *msc)
{
	struct ro_msc_csw *csw = (struct ro_msc_csw *)msc->in_req->buf;

	csw->sig     = cpu_to_le32(USB_BULK_CS_SIG);
	csw->tag     = cpu_to_le32(msc->tag);
	csw->residue = cpu_to_le32(msc->residue);
	csw->status  = msc->csw_status;

	msc->state = RO_MSC_CSW;
	msc->in_req->length = sizeof(*csw);
	msc->in_req->zero = 0;
	return usb_ep_queue(msc->in_ep, msc->in_req, GFP_ATOMIC);
}

static int ro_msc_send_next_in(struct f_ro_msc *msc)
{
	u32 chunk;

	if (msc->data_rem == 0)
		return ro_msc_send_csw(msc);

	chunk = msc->data_rem;
	if (chunk > RO_MSC_BUF_SIZE)
		chunk = RO_MSC_BUF_SIZE;

	if (msc->is_img_read) {
		memcpy(msc->in_req->buf, ro_msc_img_buf + msc->data_off, chunk);
		msc->data_off += chunk;
	} else {
		memcpy(msc->in_req->buf, msc->reply_buf + msc->data_off, chunk);
		msc->data_off += chunk;
	}
	msc->data_rem -= chunk;
	msc->in_req->length = chunk;
	/* Send short/zero packet if actual data < host expected and this is final chunk */
	msc->in_req->zero = (msc->data_rem == 0 && msc->residue > 0 &&
	                     (chunk % msc->in_ep->maxpacket) == 0);
	msc->state = RO_MSC_DATA_IN;
	return usb_ep_queue(msc->in_ep, msc->in_req, GFP_ATOMIC);
}

static void ro_msc_set_sense(struct f_ro_msc *msc, u8 key, u8 asc, u8 ascq)
{
	msc->sense_key  = key;
	msc->sense_asc  = asc;
	msc->sense_ascq = ascq;
	msc->csw_status = 1;
}

static void ro_msc_handle_cbw(struct f_ro_msc *msc, const struct ro_msc_cbw *cbw)
{
	u32 dlen = le32_to_cpu(cbw->data_len);
	u8 cmd   = cbw->cb[0];
	u32 send_len = 0;

	msc->tag         = le32_to_cpu(cbw->tag);
	msc->csw_status  = 0;
	msc->residue     = dlen;
	msc->data_rem    = 0;
	msc->data_off    = 0;
	msc->is_img_read = 0;
	memset(msc->reply_buf, 0, sizeof(msc->reply_buf));

	switch (cmd) {
	case 0x00: /* TEST UNIT READY */
	case 0x1E: /* PREVENT ALLOW MEDIUM REMOVAL */
	case 0x1B: /* START STOP UNIT */
	case 0x35: /* SYNCHRONIZE CACHE */
	case 0x2F: /* VERIFY(10) */
		if (!ro_msc_img_buf)
			ro_msc_set_sense(msc, 0x02, 0x3A, 0x00); /* NOT READY */
		break;

	case 0x03: /* REQUEST SENSE */
		msc->reply_buf[0]  = 0x70;
		msc->reply_buf[2]  = msc->sense_key;
		msc->reply_buf[7]  = 10;
		msc->reply_buf[12] = msc->sense_asc;
		msc->reply_buf[13] = msc->sense_ascq;
		send_len = min_t(u32, dlen, 18);
		msc->sense_key = msc->sense_asc = msc->sense_ascq = 0;
		break;

	case 0x12: /* INQUIRY */
		if (cbw->cb[1] & 0x01) {
			/* EVPD */
			u8 page = cbw->cb[2];
			if (page == 0x00) {
				msc->reply_buf[1] = 0x00;
				msc->reply_buf[3] = 3;
				msc->reply_buf[4] = 0x00;
				msc->reply_buf[5] = 0x80;
				msc->reply_buf[6] = 0x83;
				send_len = min_t(u32, dlen, 7);
			} else if (page == 0x80) {
				msc->reply_buf[1] = 0x80;
				msc->reply_buf[3] = 11;
				memcpy(msc->reply_buf + 4, "RS97PLUS-03", 11);
				send_len = min_t(u32, dlen, 15);
			} else if (page == 0x83) {
				/* Device Identification VPD (T10 Vendor ID, Windows 11 partmgr/disk) */
				msc->reply_buf[1] = 0x83;
				msc->reply_buf[3] = 24;
				msc->reply_buf[4] = 0x02; /* ASCII */
				msc->reply_buf[5] = 0x01; /* T10 Vendor ID based */
				msc->reply_buf[7] = 20;
				memcpy(msc->reply_buf + 8, "RetroFW RS97PLUS-03 ", 20);
				send_len = min_t(u32, dlen, 28);
			} else {
				ro_msc_set_sense(msc, 0x05, 0x24, 0x00);
			}
		} else {
			msc->reply_buf[0] = 0x00; /* Direct-access disk */
			msc->reply_buf[1] = 0x80; /* Removable media */
			msc->reply_buf[2] = 0x02; /* SCSI-2 */
			msc->reply_buf[3] = 0x02; /* Response format 2 */
			msc->reply_buf[4] = 31;   /* Additional length */
			memcpy(msc->reply_buf + 8,  "RetroFW ", 8);
			memcpy(msc->reply_buf + 16, "RS-97 Plus Dock ", 16);
			memcpy(msc->reply_buf + 32, "0100", 4);
			send_len = min_t(u32, dlen, 36);
		}
		break;

	case 0x1A: /* MODE SENSE (6) */
		msc->reply_buf[0] = 3;
		msc->reply_buf[1] = 0;
		msc->reply_buf[2] = 0x80; /* Hardware Write-Protected! */
		msc->reply_buf[3] = 0;
		send_len = min_t(u32, dlen, 4);
		break;

	case 0x5A: /* MODE SENSE (10) */
		msc->reply_buf[1] = 6;
		msc->reply_buf[3] = 0x80; /* Hardware Write-Protected! */
		send_len = min_t(u32, dlen, 8);
		break;

	case 0x23: /* READ FORMAT CAPACITIES */
		msc->reply_buf[3] = 8;
		put_unaligned_be32(ro_msc_num_sectors, msc->reply_buf + 4);
		msc->reply_buf[8] = 0x02; /* Formatted media */
		msc->reply_buf[9]  = 0;
		msc->reply_buf[10] = (RO_MSC_SECTOR_SIZE >> 8) & 0xFF;
		msc->reply_buf[11] = RO_MSC_SECTOR_SIZE & 0xFF;
		send_len = min_t(u32, dlen, 12);
		break;

	case 0x25: /* READ CAPACITY (10) */
		put_unaligned_be32(ro_msc_num_sectors ? ro_msc_num_sectors - 1 : 0,
		                   msc->reply_buf + 0);
		put_unaligned_be32(RO_MSC_SECTOR_SIZE, msc->reply_buf + 4);
		send_len = min_t(u32, dlen, 8);
		break;

	case 0xA0: /* REPORT LUNS (Windows 10/11 USBSTOR queries this right after INQUIRY) */
		put_unaligned_be32(8, msc->reply_buf + 0); /* 1 LUN entry = 8 bytes */
		/* Bytes 8..15 = LUN 0 (all zeros) */
		send_len = min_t(u32, dlen, 16);
		break;

	case 0x9E: /* SERVICE ACTION IN (16): READ CAPACITY (16) */
		if ((cbw->cb[1] & 0x1F) == 0x10) {
			put_unaligned_be32(0, msc->reply_buf + 0);
			put_unaligned_be32(ro_msc_num_sectors ? ro_msc_num_sectors - 1 : 0,
			                   msc->reply_buf + 4);
			put_unaligned_be32(RO_MSC_SECTOR_SIZE, msc->reply_buf + 8);
			send_len = min_t(u32, dlen, 32);
		} else {
			ro_msc_set_sense(msc, 0x05, 0x24, 0x00);
		}
		break;

	case 0x28: /* READ (10) */
	case 0x08: /* READ (6) */
	{
		u32 lba, blocks;
		if (cmd == 0x28) {
			lba    = get_unaligned_be32(cbw->cb + 2);
			blocks = get_unaligned_be16(cbw->cb + 7);
		} else {
			lba    = ((u32)(cbw->cb[1] & 0x1F) << 16) |
			         ((u32)cbw->cb[2] << 8) | cbw->cb[3];
			blocks = cbw->cb[4] ? cbw->cb[4] : 256;
		}
		if (!ro_msc_img_buf || lba >= ro_msc_num_sectors ||
		    blocks > ro_msc_num_sectors - lba) {
			ro_msc_set_sense(msc, 0x05, 0x21, 0x00); /* LBA OUT OF RANGE */
		} else {
			u32 nbytes = blocks * RO_MSC_SECTOR_SIZE;
			if (nbytes > dlen) nbytes = dlen;
			msc->is_img_read = 1;
			msc->data_off    = lba * RO_MSC_SECTOR_SIZE;
			msc->data_rem    = nbytes;
			msc->residue     = dlen - nbytes;
			ro_msc_send_next_in(msc);
			return;
		}
		break;
	}

	case 0x2A: /* WRITE (10) */
	case 0x0A: /* WRITE (6) */
		ro_msc_set_sense(msc, 0x07, 0x27, 0x00); /* DATA PROTECT (read-only) */
		break;

	default:
		ro_msc_set_sense(msc, 0x05, 0x20, 0x00); /* INVALID COMMAND */
		break;
	}

	if (send_len > 0) {
		msc->data_rem = send_len;
		msc->data_off = 0;
		msc->residue  = (dlen > send_len) ? (dlen - send_len) : 0;
		ro_msc_send_next_in(msc);
		return;
	}

	/* If host expects Data-OUT (e.g. rejected write), drain OUT before CSW */
	if (dlen > 0 && !(cbw->flags & 0x80)) {
		msc->state = RO_MSC_DATA_OUT;
		msc->data_rem = dlen;
		msc->out_req->length = min_t(u32, dlen, RO_MSC_BUF_SIZE);
		usb_ep_queue(msc->out_ep, msc->out_req, GFP_ATOMIC);
		return;
	}

	/* If host expects Data-IN on an error command, send zero-padded or ZLP then CSW */
	if (dlen > 0 && (cbw->flags & 0x80)) {
		msc->data_rem = 0;
		msc->in_req->length = 0;
		msc->in_req->zero = 1;
		msc->state = RO_MSC_DATA_IN;
		usb_ep_queue(msc->in_ep, msc->in_req, GFP_ATOMIC);
		return;
	}

	ro_msc_send_csw(msc);
}

static void ro_msc_in_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_ro_msc *msc = req->context;

	if (req->status != 0)
		return;

	if (msc->state == RO_MSC_DATA_IN) {
		ro_msc_send_next_in(msc);
	} else if (msc->state == RO_MSC_CSW) {
		ro_msc_queue_cbw(msc);
	}
}

static void ro_msc_out_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_ro_msc *msc = req->context;
	struct ro_msc_cbw *cbw;

	if (req->status != 0)
		return;

	if (msc->state == RO_MSC_IDLE) {
		cbw = (struct ro_msc_cbw *)req->buf;
		if (req->actual == sizeof(*cbw) &&
		    le32_to_cpu(cbw->sig) == USB_BULK_CB_SIG) {
			ro_msc_handle_cbw(msc, cbw);
		} else {
			ro_msc_queue_cbw(msc);
		}
	} else if (msc->state == RO_MSC_DATA_OUT) {
		if (req->actual >= msc->data_rem) {
			msc->data_rem = 0;
			ro_msc_send_csw(msc);
		} else {
			msc->data_rem -= req->actual;
			msc->out_req->length = min_t(u32, msc->data_rem, RO_MSC_BUF_SIZE);
			usb_ep_queue(msc->out_ep, msc->out_req, GFP_ATOMIC);
		}
	}
}

static int ro_msc_setup(struct usb_function *f, const struct usb_ctrlrequest *ctrl)
{
	struct usb_composite_dev *cdev = f->config->cdev;
	struct usb_request *req = cdev->req;
	int value = -EOPNOTSUPP;

	if (ctrl->bRequestType == (USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) &&
	    ctrl->bRequest == USB_BULK_GET_MAX_LUN) {
		*(u8 *)req->buf = 0; /* 1 LUN (index 0) */
		value = min_t(u16, le16_to_cpu(ctrl->wLength), 1);
	} else if (ctrl->bRequestType == (USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) &&
	           ctrl->bRequest == USB_BULK_RESET_REQUEST) {
		struct f_ro_msc *msc = func_to_ro_msc(f);
		msc->state = RO_MSC_IDLE;
		msc->data_rem = 0;
		msc->residue = 0;
		value = 0;
	}

	if (value >= 0) {
		req->zero = 0;
		req->length = value;
		value = usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
	}
	return value;
}

static int ro_msc_set_alt(struct usb_function *f, unsigned intf, unsigned alt)
{
	struct f_ro_msc *msc = func_to_ro_msc(f);
	struct usb_composite_dev *cdev = f->config->cdev;
	const struct usb_endpoint_descriptor *d_in, *d_out;
	int rc;

	d_in  = ep_choose(cdev->gadget, msc->hs_in_desc, msc->fs_in_desc);
	d_out = ep_choose(cdev->gadget, msc->hs_out_desc, msc->fs_out_desc);

	usb_ep_disable(msc->in_ep);
	usb_ep_disable(msc->out_ep);

	rc = usb_ep_enable(msc->in_ep, d_in);
	if (rc < 0) return rc;
	rc = usb_ep_enable(msc->out_ep, d_out);
	if (rc < 0) {
		usb_ep_disable(msc->in_ep);
		return rc;
	}

	return ro_msc_queue_cbw(msc);
}

static void ro_msc_disable(struct usb_function *f)
{
	struct f_ro_msc *msc = func_to_ro_msc(f);

	usb_ep_disable(msc->in_ep);
	usb_ep_disable(msc->out_ep);
	msc->state = RO_MSC_IDLE;
}

static int __init ro_msc_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct f_ro_msc *msc = func_to_ro_msc(f);
	struct usb_composite_dev *cdev = c->cdev;
	struct usb_ep *ep;
	int status;

	if (ro_msc_string_defs[0].id == 0) {
		status = usb_string_id(cdev);
		if (status < 0) return status;
		ro_msc_string_defs[0].id = status;
		ro_msc_intf_desc.iInterface = status;
	}

	status = usb_interface_id(c, f);
	if (status < 0) return status;
	ro_msc_intf_desc.bInterfaceNumber = status;

	ep = usb_ep_autoconfig(cdev->gadget, &ro_msc_fs_in_desc);
	if (!ep) return -ENODEV;
	msc->in_ep = ep;
	ep->driver_data = cdev;

	ep = usb_ep_autoconfig(cdev->gadget, &ro_msc_fs_out_desc);
	if (!ep) return -ENODEV;
	msc->out_ep = ep;
	ep->driver_data = cdev;

	f->descriptors = usb_copy_descriptors(ro_msc_fs_function);
	if (!f->descriptors) return -ENOMEM;
	msc->fs_in_desc  = usb_find_endpoint(ro_msc_fs_function, f->descriptors, &ro_msc_fs_in_desc);
	msc->fs_out_desc = usb_find_endpoint(ro_msc_fs_function, f->descriptors, &ro_msc_fs_out_desc);

	if (gadget_is_dualspeed(cdev->gadget)) {
		ro_msc_hs_in_desc.bEndpointAddress  = ro_msc_fs_in_desc.bEndpointAddress;
		ro_msc_hs_out_desc.bEndpointAddress = ro_msc_fs_out_desc.bEndpointAddress;
		f->hs_descriptors = usb_copy_descriptors(ro_msc_hs_function);
		if (!f->hs_descriptors) return -ENOMEM;
		msc->hs_in_desc  = usb_find_endpoint(ro_msc_hs_function, f->hs_descriptors, &ro_msc_hs_in_desc);
		msc->hs_out_desc = usb_find_endpoint(ro_msc_hs_function, f->hs_descriptors, &ro_msc_hs_out_desc);
	}

	msc->in_req = usb_ep_alloc_request(msc->in_ep, GFP_KERNEL);
	msc->out_req = usb_ep_alloc_request(msc->out_ep, GFP_KERNEL);
	if (!msc->in_req || !msc->out_req) return -ENOMEM;

	msc->in_req->buf  = kmalloc(RO_MSC_BUF_SIZE, GFP_KERNEL);
	msc->out_req->buf = kmalloc(RO_MSC_BUF_SIZE, GFP_KERNEL);
	if (!msc->in_req->buf || !msc->out_req->buf) return -ENOMEM;

	msc->in_req->complete  = ro_msc_in_complete;
	msc->in_req->context   = msc;
	msc->out_req->complete = ro_msc_out_complete;
	msc->out_req->context  = msc;

	dev_info(&cdev->gadget->dev, "RS97-DOCK RO-MSC bound: IN/%s OUT/%s (%u KB)\n",
	         msc->in_ep->name, msc->out_ep->name, ro_msc_img_size / 1024);
	return 0;
}

static void ro_msc_unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct f_ro_msc *msc = func_to_ro_msc(f);

	if (msc->in_req) {
		kfree(msc->in_req->buf);
		usb_ep_free_request(msc->in_ep, msc->in_req);
	}
	if (msc->out_req) {
		kfree(msc->out_req->buf);
		usb_ep_free_request(msc->out_ep, msc->out_req);
	}
	if (f->hs_descriptors) usb_free_descriptors(f->hs_descriptors);
	if (f->descriptors) usb_free_descriptors(f->descriptors);
	kfree(msc);
}

static int __init ro_msc_load_image(void)
{
	struct file *filp;
	mm_segment_t oldfs;
	loff_t size, pos = 0;
	ssize_t n;

	ro_msc_img_buf = NULL;
	ro_msc_img_size = 0;
	ro_msc_num_sectors = 0;

	if (!dock_img || !dock_img[0])
		return 0;

	filp = filp_open(dock_img, O_RDONLY, 0);
	if (IS_ERR(filp))
		return 0; /* Optional: missing image falls back cleanly to network-only */

	size = i_size_read(filp->f_path.dentry->d_inode);
	if (size < RO_MSC_SECTOR_SIZE || size > RO_MSC_MAX_IMG_BYTES) {
		filp_close(filp, NULL);
		return 0;
	}

	ro_msc_img_buf = vmalloc((size_t)size);
	if (!ro_msc_img_buf) {
		filp_close(filp, NULL);
		return -ENOMEM;
	}

	oldfs = get_fs();
	set_fs(KERNEL_DS);
	while (pos < size) {
		n = vfs_read(filp, (char __user *)(ro_msc_img_buf + pos),
		             (size_t)(size - pos), &pos);
		if (n <= 0) break;
	}
	set_fs(oldfs);
	filp_close(filp, NULL);

	if (pos < RO_MSC_SECTOR_SIZE) {
		vfree(ro_msc_img_buf);
		ro_msc_img_buf = NULL;
		return 0;
	}

	ro_msc_img_size = (u32)pos;
	ro_msc_num_sectors = ro_msc_img_size / RO_MSC_SECTOR_SIZE;
	printk(KERN_INFO "g_ether: loaded read-only RS97-DOCK image %s (%u bytes, %u sectors)\n",
	       dock_img, ro_msc_img_size, ro_msc_num_sectors);
	return 0;
}

static void ro_msc_free_image(void)
{
	if (ro_msc_img_buf) {
		vfree(ro_msc_img_buf);
		ro_msc_img_buf = NULL;
	}
	ro_msc_img_size = 0;
	ro_msc_num_sectors = 0;
}

static int __init ro_msc_bind_config(struct usb_configuration *c)
{
	struct f_ro_msc *msc;
	int status;

	if (!ro_msc_img_buf)
		return 0; /* No image loaded -> network-only gadget */

	msc = kzalloc(sizeof(*msc), GFP_KERNEL);
	if (!msc) return -ENOMEM;

	msc->func.name    = "ro_msc";
	msc->func.strings = ro_msc_strings;
	msc->func.bind    = ro_msc_bind;
	msc->func.unbind  = ro_msc_unbind;
	msc->func.set_alt = ro_msc_set_alt;
	msc->func.disable = ro_msc_disable;
	msc->func.setup   = ro_msc_setup;

	status = usb_add_function(c, &msc->func);
	if (status)
		kfree(msc);
	return status;
}
