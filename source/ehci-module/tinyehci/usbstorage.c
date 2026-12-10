/*-------------------------------------------------------------

usbstorage.c -- Bulk-only USB mass storage support

Copyright (C) 2008
Sven Peter (svpe) <svpe@gmx.net>

quick port to ehci/ios: Kwiirk

This software is provided 'as-is', without any express or implied
warranty.  In no event will the authors be held liable for any
damages arising from the use of this software.

Permission is granted to anyone to use this software for any
purpose, including commercial applications, and to alter it and
redistribute it freely, subject to the following restrictions:

1.	The origin of this software must not be misrepresented; you
must not claim that you wrote the original software. If you use
this software in a product, an acknowledgment in the product
documentation would be appreciated but is not required.

2.	Altered source versions must be plainly marked as such, and
must not be misrepresented as being the original software.

3.	This notice may not be removed or altered from any source
distribution.

-------------------------------------------------------------*/

#define ROUNDDOWN32(v)				(((u32)(v)-0x1f)&~0x1f)

//#define	HEAP_SIZE			(32*1024)
//#define	TAG_START			0x1//BADC0DE
#define	TAG_START			0x22112211

#define	CBW_SIZE			31
#define	CBW_SIGNATURE			0x43425355
#define	CBW_IN				(1 << 7)
#define	CBW_OUT				0


#define	CSW_SIZE			13
#define	CSW_SIGNATURE			0x53425355

#define	SCSI_TEST_UNIT_READY		0x00
#define	SCSI_INQUIRY			0x12
#define	SCSI_REQUEST_SENSE		0x03
#define	SCSI_START_STOP			0x1b
#define	SCSI_READ_CAPACITY		0x25
#define	SCSI_READ_10			0x28
#define	SCSI_WRITE_10			0x2A

#define	SCSI_SENSE_REPLY_SIZE		18
#define	SCSI_SENSE_NOT_READY		0x02
#define	SCSI_SENSE_MEDIUM_ERROR		0x03
#define	SCSI_SENSE_HARDWARE_ERROR	0x04

#define	USB_CLASS_MASS_STORAGE		0x08
#define USB_CLASS_HUB				0x09

#define	MASS_STORAGE_RBC_COMMANDS		0x01
#define	MASS_STORAGE_ATA_COMMANDS		0x02
#define	MASS_STORAGE_QIC_COMMANDS		0x03
#define	MASS_STORAGE_UFI_COMMANDS		0x04
#define	MASS_STORAGE_SFF8070_COMMANDS	0x05
#define	MASS_STORAGE_SCSI_COMMANDS		0x06

#define	MASS_STORAGE_BULK_ONLY		0x50

#define USBSTORAGE_GET_MAX_LUN		0xFE
#define USBSTORAGE_RESET		0xFF

#define	USB_ENDPOINT_BULK		0x02

#ifdef HOMEBREW
	#define USBSTORAGE_CYCLE_RETRIES	3
#else
	#define USBSTORAGE_CYCLE_RETRIES	10
#endif

#define MAX_TRANSFER_SIZE			4096

#define DEVLIST_MAXSIZE    8

/* How long one sector read or write may go on recovering a drive that answers
   but keeps failing, in ms. After that no new attempt or reset recovery
   starts, and the caller gets an error instead of a wait that looks like a
   hang. A drive that is gone (unplugged) is still waited for without limit
   (see __USBStorage_Sectors), so a game survives a replug. */
#define USBSTORAGE_REQUEST_MS		8000

/* The deadline of the sector request in progress, in Hollywood timer ticks
   (get_timer(), about 1898 per ms; it wraps after about 37 minutes, which
   the signed difference below allows for). Off outside a sector request, so
   mounting and set-up keep their own limits. */
#define UMS_TICKS_PER_MS		1898
static u32 ums_deadline;
static int ums_deadline_on;

/* The recovery ladder's state for the request in progress (see
   unplug_procedure): port resets already done, and whether the port was
   power cycled. */
static int ums_port_resets_req;
static int ums_power_tried;
static int ums_in_remount;	/* set while a remount's commands run */

static void ums_deadline_start(void)
{
	ums_deadline = get_timer() + USBSTORAGE_REQUEST_MS * UMS_TICKS_PER_MS;
	ums_deadline_on = 1;
	ums_port_resets_req = 0;
	ums_power_tried = 0;
}

static void ums_deadline_stop(void)
{
	ums_deadline_on = 0;
}

static int ums_deadline_passed(void)
{
	return ums_deadline_on && (s32)(get_timer() - ums_deadline) >= 0;
}

/* The timeout for sector reads and writes, in usb_timeout units (handshake()
   doubles it and counts Hollywood timer ticks of about 0.53 us, so 1000*1000
   is about 1.05 s). */
static u32 ums_io_timeout = 1000*1000;

#ifdef D2X_DEBUG
#include "d2xdbg.h"
#else
#define D2XDBG_EV(mod, ev, x, a, b)	do {} while (0)
#endif

#ifdef EHCI_DEBUG_LOG
/* A ring of the last Bulk-Only steps, read with USB_IOCTL_UMS_DEBUG_LOG:
   'C' CBW (len = SCSI opcode), 'D' data, 'S' CSW (ep = status), 'H' clear
   halt, 'R' reset recovery (len = retries left), 'P' port re-init,
   'W'/'r' write/read start (ret = sector, len = sectors), 'E' end (len = tries),
   'K' sense data (ep = key, len = ASC << 8 | ASCQ). */
struct ums_event {
	u32 ticks;
	u8  what;
	u8  ep;
	u16 len;
	s32 ret;
};
#define UMS_LOG_SIZE 256
static struct ums_event ums_log[UMS_LOG_SIZE];
static u32 ums_log_count;

static void ums_log_event(u8 what, u8 ep, u32 len, s32 ret)
{
	struct ums_event *e = &ums_log[ums_log_count % UMS_LOG_SIZE];
	e->ticks = get_timer();
	e->what  = what;
	e->ep    = ep;
	e->len   = len;
	e->ret   = ret;
	ums_log_count++;
}
#define UMS_LOG(what, ep, len, ret) ums_log_event(what, ep, len, ret)

/* out: u32 count of events ever logged, then up to UMS_LOG_SIZE events, oldest first */
s32 USBStorage_CopyLog(void *out, u32 outlen)
{
	u32 n = ums_log_count < UMS_LOG_SIZE ? ums_log_count : UMS_LOG_SIZE;
	u32 first = ums_log_count - n, i;
	u8 *p = out;
	if (outlen < 4)
		return -1;
	memcpy(p, &ums_log_count, 4);
	for (i = 0; i < n && 4 + (i + 1) * sizeof(struct ums_event) <= outlen; i++)
		memcpy(p + 4 + i * sizeof(struct ums_event), &ums_log[(first + i) % UMS_LOG_SIZE],
		       sizeof(struct ums_event));
	return 4 + i * sizeof(struct ums_event);
}

s32 USBStorage_SetTimeout(u32 timeout)
{
	if (timeout < 100*1000 || timeout > 60*1000*1000)
		return -1;
	ums_io_timeout = timeout;
	return 0;
}

/* ums_quirks and the UMS_QUIRK_* bits are in usb.c */
s32 USBStorage_SetQuirks(u32 quirks)
{
	ums_quirks = quirks;
	return 0;
}
#elif defined(D2X_DEBUG)
/* Debug builds: each Bulk-Only step goes to the d2x trace ring (d2xdbg.h)
   as event 'u', x = the letter above << 8 | ep, a = len, b = ret. ehci.c's
   own steps (above this file in the unit) stay out: the ring is short. */
#undef UMS_LOG
#define UMS_LOG(what, ep, len, ret) D2XDBG_EV(D2XDBG_M_EHCI, 'u', ((what) << 8) | (ep), len, ret)
#else
#define UMS_LOG(what, ep, len, ret) do {} while (0)
#endif

#ifdef D2X_DEBUG
/* A fault set through /dev/d2xdbg for this point (d2xdbg.h): the transfer's
   result in its place, or 1 to run the transfer. A STALL moves nothing (a
   short transfer, as tinyehci reports one); a timeout or a lost CSW is
   -ETIMEDOUT; an error is -ENODEV, the device gone. Delays and hangs happen
   in Dbg_Point() itself. */
static s32 __ums_fault(u32 point, u32 arg)
{
	u32 f = D2XDBG_POINT(D2XDBG_M_EHCI, point, arg);

	switch (D2XDBG_FAULT_ACTION(f)) {
	case 0:			return 1;
	case D2XDBG_F_STALL:	return 0;
	case D2XDBG_F_ERROR:	return -ENODEV;
	default:		return USBSTORAGE_ETIMEDOUT;
	}
}
#endif

static int ums_init_done = 0;

extern int handshake_mode; // 0->timeout force -ENODEV 1->timeout return -ETIMEDOUT

static bool first_access=true;

static usbstorage_handle __usbfd;
static u8 __lun = 16;
static u8 __mounted = 0;
static u16 __vid = 0;
static u16 __pid = 0;

/*
 * Two drives (docs/usb-ports.md): logical port 0 and 1, each a drive on an EHCI
 * root port of its own. The statics above and below are the state of the drive
 * that is selected, the live one; USBStorage_Select() parks it in ums_park[] and
 * loads the other's. The module serves one request at a time, so nothing else
 * touches them in between. A loader that never sends SET_PORT gets logical
 * port 0, on root port 0 as before, unless only the second socket had a drive
 * at module start (ums_default_port, fdport.h).
 *
 * The EHCI root port of each logical port. The bottom rear socket is root
 * port 0 and the top one root port 1 (measured on two Wiis, wii-bench fact
 * storage-usb.hollywood.rear-ports-ehci), as d2x v9 used. ehci_release_ports()
 * keeps root port 1 for a high-speed drive; otherwise UMS_INIT takes it back
 * from OHCI on demand (ehci_acquire_port).
 */
static const u8 ums_root_port[UMS_PORTS] = { 0, 1 };
static u8 ums_cur;			/* the logical port whose state is live */
#define UMS_ROOT()	ums_root_port[ums_cur]

/* How long a request to the second drive waits for it to be plugged in again,
   in ms. Port 0 waits without limit (a game survives a replug, rule 1 of
   __USBStorage_Sectors); the one thread of the module must not stay blocked
   by a gone drive on port 1, so it gives up after this and fails at once
   until the drive is back. */
#define UMS_GONE_MS		3000

//0x1377E000

//#define MEM_PRINT 1

#ifdef MEM_PRINT

// this dump from 0x13750000 to 0x13770000 log messages 

char mem_cad[32];

char *mem_log=(char *) 0x13750000;

#include <stdarg.h>    // for the s_printf function

void int_char(int num)
{
int sign=num<0;
int n,m;

	if(num==0)
		{
		mem_cad[0]='0';mem_cad[1]=0;
		return;
		}

	for(n=0;n<10;n++)
		{
		m=num % 10;num/=10;if(m<0) m=-m;
		mem_cad[25-n]=48+m;
		}

	mem_cad[26]=0;

	n=0;m=16;
	if(sign) {mem_cad[n]='-';n++;}

	while(mem_cad[m]=='0') m++;

	if(mem_cad[m]==0) m--;

	while(mem_cad[m]) 
	 {
	 mem_cad[n]=mem_cad[m];
	 n++;m++;
	 }
	mem_cad[n]=0;

}

void hex_char(u32 num)
{
int n,m;

	if(num==0)
		{
		mem_cad[0]='0';mem_cad[1]=0;
		return;
		}

	for(n=0;n<8;n++)
		{
		m=num & 15;num>>=4;
		if(m>=10) m+=7;
		mem_cad[23-n]=48+m;
		}

	mem_cad[24]=0;

	n=0;m=16;
    
	mem_cad[n]='0';n++;
	mem_cad[n]='x';n++;

	while(mem_cad[m]=='0') m++;

	if(mem_cad[m]==0) m--;

	while(mem_cad[m]) 
	 {
	 mem_cad[n]=mem_cad[m];
	 n++;m++;
	 }
	mem_cad[n]=0;

}


void s_printf(char *format,...)
{
 va_list	opt;
 char *t;
 int pos=0;

 int val,n;

 char *s;

 if(mem_log>(char *) 0x13770000) return;

 t=mem_log;
 va_start(opt, format);

 while(format[0])
	{
	if(format[0]!='%') {*mem_log++=*format++;pos++;}
	else
		{
		format++;
		switch(format[0])
			{
			case 'd':
			case 'i':
				val=va_arg(opt,int);
				int_char(val);
				n=strlen(mem_cad);
				memcpy(mem_log,mem_cad,n);
				mem_log+=n;pos+=n;
				break;

			case 'x':
				val=va_arg(opt,int);
                hex_char((u32) val);
				n=strlen(mem_cad);
				memcpy(mem_log,mem_cad,n);
				mem_log+=n;pos+=n;
				break;

			case 's':
				s=va_arg(opt,char *);
			    n=strlen(s);
				memcpy(mem_log,s,n);
				mem_log+=n;pos+=n;
				break;

			}
		 format++;
		}
	
	}
   
	va_end(opt);

	os_sync_after_write((void *) t, pos);
	
	
}

void log_status(char *s)
{
u32 status=ehci_readl( &ehci->regs->status);
u32 statusp=ehci_readl(&ehci->regs->port_status[0]);

s_printf("    log_status  (%s)\n",s);
s_printf("    status: %x %s%s%s%s%s%s%s%s%s%s\n",
		status,
		(status & STS_ASS) ? " Async" : "",
		(status & STS_PSS) ? " Periodic" : "",
		(status & STS_RECL) ? " Recl" : "",
		(status & STS_HALT) ? " Halt" : "",
		(status & STS_IAA) ? " IAA" : "",
		(status & STS_FATAL) ? " FATAL" : "",
		(status & STS_FLR) ? " FLR" : "",
		(status & STS_PCD) ? " PCD" : "",
		(status & STS_ERR) ? " ERR" : "",
		(status & STS_INT) ? " INT" : ""
		);

 s_printf("    status port: %x\n", statusp);
}
			
#endif


static s32 __usbstorage_reset(usbstorage_handle *dev,int hard_reset);
static s32 __usbstorage_clearerrors(usbstorage_handle *dev, u8 lun);
static s32 __usbstorage_start_stop(usbstorage_handle *dev, u8 lun, u8 start_stop);

// ehci driver has its own timeout.
static s32 __USB_BlkMsgTimeout(usbstorage_handle *dev, u8 bEndpoint, u16 wLength, void *rpData)
{
	return USB_WriteBlkMsg(dev->usb_fd, bEndpoint, wLength, rpData);
}

static s32 __USB_CtrlMsgTimeout(usbstorage_handle *dev, u8 bmRequestType, u8 bmRequest, u16 wValue, u16 wIndex, u16 wLength, void *rpData)
{
	return USB_WriteCtrlMsg(dev->usb_fd, bmRequestType, bmRequest, wValue, wIndex, wLength, rpData);
}

static s32 __send_cbw(usbstorage_handle *dev, u8 lun, u32 len, u8 flags, const u8 *cb, u8 cbLen)
{
	s32 retval = USBSTORAGE_OK;

	if(cbLen == 0 || cbLen > 16 || !dev->buffer)
		return -EINVAL;
	memset(dev->buffer, 0, CBW_SIZE);

	((u32*)dev->buffer)[0]=cpu_to_le32(CBW_SIGNATURE);
	((u32*)dev->buffer)[1]=cpu_to_le32(dev->tag);
	((u32*)dev->buffer)[2]=cpu_to_le32(len);
	dev->buffer[12] = flags;
	dev->buffer[13] = lun;
	// linux usb/storage/protocol.c seems to say only difference is padding
        // and fixed cw size
        if(dev->ata_protocol || (ums_quirks & UMS_QUIRK_CBW12))
                dev->buffer[14] = 12;
        else
                dev->buffer[14] = cbLen; // the valid command length (BOT 5.1)
        //debug_printf("send cb of size %d\n",dev->buffer[14]);
	memcpy(dev->buffer + 15, cb, cbLen);
        //hexdump(dev->buffer,CBW_SIZE);
#ifdef D2X_DEBUG
	retval = __ums_fault(D2XDBG_P_CMD, cb[0]);
	if(retval == 1)
#endif
	retval = __USB_BlkMsgTimeout(dev, dev->ep_out, CBW_SIZE, (void *)dev->buffer);

	UMS_LOG('C', dev->ep_out, cb[0], retval);
	if(retval == CBW_SIZE) return USBSTORAGE_OK;
	else if(retval >= 0) return USBSTORAGE_ESHORTWRITE;

	return retval;
}

static s32 __read_csw(usbstorage_handle *dev, u8 *status, u32 *dataResidue)
{
	s32 retval = USBSTORAGE_OK;
	u32 signature, tag, _dataResidue, _status;

	memset(dev->buffer, 0xff, CSW_SIZE);

#ifdef D2X_DEBUG
	retval = __ums_fault(D2XDBG_P_CSW, 0);
	if(retval == 1)
#endif
	retval = __USB_BlkMsgTimeout(dev, dev->ep_in, CSW_SIZE, dev->buffer);
        //print_hex_dump_bytes("csv resp:",DUMP_PREFIX_OFFSET,dev->buffer,CSW_SIZE);

	if(retval >= 0 && retval != CSW_SIZE) return USBSTORAGE_ESHORTREAD;
	else if(retval < 0) return retval;

	signature = le32_to_cpu(((u32*)dev->buffer)[0]);
	tag = le32_to_cpu(((u32*)dev->buffer)[1]);
	_dataResidue = le32_to_cpu(((u32*)dev->buffer)[2]);
	_status = dev->buffer[12];
        //debug_printf("csv status: %d\n",_status);
	if(signature != CSW_SIGNATURE) {
               // BUG();
                return USBSTORAGE_ESIGNATURE;
        }

	if(dataResidue != NULL)
		*dataResidue = _dataResidue;
	if(status != NULL)
		*status = _status;

	if(tag != dev->tag) return USBSTORAGE_ETAG;
	dev->tag++;

	return USBSTORAGE_OK;
}

extern u32 usb_timeout;


static s32 __cycle(usbstorage_handle *dev, u8 lun, u8 *buffer, u32 len, u8 *cb, u8 cbLen, u8 write, u8 *_status, u32 *_dataResidue)
{
	s32 retval = USBSTORAGE_OK;

	u8 status = 0;
	u32 dataResidue = 0;
	u32 thisLen;

	u8 *buffer2=buffer;
	u32 len2=len;

	s8 retries = USBSTORAGE_CYCLE_RETRIES + 1;

	do
	{

	if(retval==-ENODEV) {unplug_device=1;return -ENODEV;}
	
	

    // The sector request's time is used up: no more reset recoveries, the
    // caller gives up (__USBStorage_Sectors, rule 2)
    if(retval < 0 && ums_deadline_passed())
          break;

    // A remount (unplug_procedure) that starts, or goes on, after the
    // deadline sends nothing more: each command would cost a transfer timeout
    if(ums_in_remount && ums_deadline_passed())
          return USBSTORAGE_ETIMEDOUT;

    // The same for UMS_INIT's mount, whose time is limited as a whole
    // (USBStorage_Init)
    if(ehci_enum_expired())
          return USBSTORAGE_ETIMEDOUT;

    // reset recovery (BOT 5.3.4) before the command is sent again
    if(retval < 0)
    {
          D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_RESET, 'b', retval, retries);
          retval=__usbstorage_reset(dev,retries < USBSTORAGE_CYCLE_RETRIES);
    }
    if(retval != USBSTORAGE_OK || retries <= USBSTORAGE_CYCLE_RETRIES)
          UMS_LOG('R', 0, retries, retval);
	
	retries--;
	if(retval<0) continue; // nuevo

	buffer=buffer2;
	len=len2;

		retval = __send_cbw(dev, lun, len, write ? CBW_OUT : CBW_IN, cb, cbLen);
		if(retval < 0)
			continue;//reset+retry

		// Data phase. tinyehci reports a STALL as a short transfer, and a
		// device may end a read early with a short packet. Either way the
		// data phase is over and the CSW says what happened (BOT 6.7.2,
		// 6.7.3). Only a transfer error needs a reset recovery.
		if(write && len > 0 && (ums_quirks & UMS_QUIRK_FLIP_DATA))
			set_toggle(dev->usb_fd, dev->ep_out, !get_toggle(dev->usb_fd, dev->ep_out));
		while(len > 0)
		{
			thisLen=len;
#ifdef D2X_DEBUG
			retval = __ums_fault(D2XDBG_P_DATA, thisLen);
			if(retval == 1)
#endif
			retval = __USB_BlkMsgTimeout(dev, write ? dev->ep_out : dev->ep_in, thisLen, buffer);
			UMS_LOG('D', write ? dev->ep_out : dev->ep_in, thisLen, retval);
			if(retval < 0)
				break;

			len -= retval;
			buffer += retval;

			if(retval != thisLen)
			{
				// a short bulk-out transfer: the device halted the endpoint
				if(write) {
					USB_ClearHalt(dev->usb_fd, dev->ep_out);
					UMS_LOG('H', dev->ep_out, 0, 0);
				}
				break;
			}
		}

		if(retval < 0)
			continue;//reset+retry

		retval = __read_csw(dev, &status, &dataResidue);

		if(retval == USBSTORAGE_ESHORTREAD)
		{
			// The CSW read STALLed: clear the halt and read the CSW once
			// more (BOT 5.3.3 and its figure 2)
			USB_ClearHalt(dev->usb_fd, dev->ep_in);
			UMS_LOG('H', dev->ep_in, 0, 0);
			// A device that still sends no CSW needs a reset recovery
			// (BOT 5.3.4), not a remount: time out with -ETIMEDOUT, not
			// the unplug that handshake_mode 0 reports.
			{
				int f = handshake_mode;
				handshake_mode = 1;
				retval = __read_csw(dev, &status, &dataResidue);
				handshake_mode = f;
			}
		}
		UMS_LOG('S', status, 0, retval);

		if(retval < 0)
			continue;//reset+retry

		// Phase error: the device needs a reset recovery (BOT 5.3.3.1)
		if(status == 2)
		{
			retval = USBSTORAGE_ESTATUS;
			continue;
		}

		retval = USBSTORAGE_OK;
	} while(retval < 0 && retries > 0);

    // force unplug
	if(retval < 0 && retries <= 0 && handshake_mode==0) {unplug_device=1;return -ENODEV;}

	if(retval < 0 && retval != USBSTORAGE_ETIMEDOUT)
	{
		if(__usbstorage_reset(dev,0) == USBSTORAGE_ETIMEDOUT)
			retval = USBSTORAGE_ETIMEDOUT;
	}


	if(_status != NULL)
		*_status = status;
	if(_dataResidue != NULL)
		*_dataResidue = dataResidue;

	return retval;
}

static s32 __usbstorage_start_stop(usbstorage_handle *dev, u8 lun, u8 start_stop)
{
	#if 0
	s32 retval;
	u8 cmd[16];
	
	u8 status = 0;

	memset(cmd, 0, sizeof(cmd));
	cmd[0] = SCSI_START_STOP;
	cmd[1] = (lun << 5) | 1;
	cmd[4] = start_stop & 3;
	cmd[5] = 0;
	//memset(sense, 0, SCSI_SENSE_REPLY_SIZE);
	retval = __cycle(dev, lun, NULL, 0, cmd, 6, 0, &status, NULL);
//	if(retval < 0) goto error;

/*	
	if(status == SCSI_SENSE_NOT_READY || status == SCSI_SENSE_MEDIUM_ERROR || status == SCSI_SENSE_HARDWARE_ERROR) 
					retval = USBSTORAGE_ESENSE;*/
//error:
	return retval;
	#else
	return 0;
	#endif
}


static s32 __usbstorage_clearerrors(usbstorage_handle *dev, u8 lun)
{
	s32 retval;
	u8 cmd[16];
	u8 *sense= USB_Alloc(SCSI_SENSE_REPLY_SIZE);
	u8 status = 0;
	memset(cmd, 0, sizeof(cmd));
	cmd[0] = SCSI_TEST_UNIT_READY;
	int n;

	if(!sense) return -ENOMEM;
    


		for(n=0;n<5;n++)
			{
			
			retval = __cycle(dev, lun, NULL, 0, cmd, 6, 1, &status, NULL);

			#ifdef MEM_PRINT
			s_printf("    SCSI_TEST_UNIT_READY %i# ret %i\n", n, retval);
			#endif
		
			if(retval==-ENODEV) goto error;

			
			if(retval==0) break;
			}
		if(retval<0) goto error;
		

	if(status != 0)
	{
		cmd[0] = SCSI_REQUEST_SENSE;
		cmd[1] = lun << 5;
		cmd[4] = SCSI_SENSE_REPLY_SIZE;
		cmd[5] = 0;
		memset(sense, 0, SCSI_SENSE_REPLY_SIZE);
		retval = __cycle(dev, lun, sense, SCSI_SENSE_REPLY_SIZE, cmd, 6, 0, NULL, NULL);
		UMS_LOG('K', sense[2] & 0x0F, (sense[12] << 8) | sense[13], retval);

		#ifdef MEM_PRINT
		s_printf("    SCSI_REQUEST_SENSE ret %i\n", retval);
		#endif

		if(retval < 0) goto error;
		
		status = sense[2] & 0x0F;

		#ifdef MEM_PRINT
		s_printf("    SCSI_REQUEST_SENSE status %x\n", status);
		#endif

		
		if(status == SCSI_SENSE_NOT_READY || status == SCSI_SENSE_MEDIUM_ERROR || status == SCSI_SENSE_HARDWARE_ERROR) 
                        retval = USBSTORAGE_ESENSE;
	}
error:
        USB_Free(sense);
	return retval;
}



static s32 __usbstorage_reset(usbstorage_handle *dev,int hard_reset)
{
	s32 retval;
	u32 old_usb_timeout=usb_timeout; 
	usb_timeout=1000*1000;
    //int retry = hard_reset;
    int retry = 0;  //first try soft reset
 retry:
        if (retry >= 1){
                u8 conf;
                debug_printf("reset device..\n");
                retval = ehci_reset_device(dev->usb_fd);
				ehci_msleep(10);
				if(retval==-ENODEV) return retval;

                if(retval < 0 && retval != -7004)
                        goto end;
                // reset configuration
                if(USB_GetConfiguration(dev->usb_fd, &conf) < 0)
                        goto end;
                if(/*conf != dev->configuration &&*/ USB_SetConfiguration(dev->usb_fd, dev->configuration) < 0)
                        goto end;
                if(dev->altInterface != 0 && USB_SetAlternativeInterface(dev->usb_fd, dev->interface, dev->altInterface) < 0)
                        goto end;
				if(__lun != 16)
					{
					if(USBStorage_MountLUN(&__usbfd, __lun) < 0)
                        goto end;
					}
        }
        debug_printf("usbstorage reset..\n");
	retval = __USB_CtrlMsgTimeout(dev, (USB_CTRLTYPE_DIR_HOST2DEVICE | USB_CTRLTYPE_TYPE_CLASS | USB_CTRLTYPE_REC_INTERFACE), USBSTORAGE_RESET, 0, dev->interface, 0, NULL);

	#ifdef MEM_PRINT
	s_printf("usbstorage reset: Reset ret %i\n",retval);
	
	#endif

	/* FIXME?: some devices return -7004 here which definitely violates the usb ms protocol but they still seem to be working... */
        if(retval < 0 && retval != -7004)
                goto end;


	/* gives device enough time to process the reset */
	ehci_msleep(10);
	

        debug_printf("clear halt on bulk ep..\n");
	retval = USB_ClearHalt(dev->usb_fd, dev->ep_in);

	#ifdef MEM_PRINT
	s_printf("usbstorage reset: clearhalt in ret %i\n",retval);
	
	#endif
	if(retval < 0)
		goto end;
			ehci_msleep(10);
	retval = USB_ClearHalt(dev->usb_fd, dev->ep_out);

	#ifdef MEM_PRINT
	s_printf("usbstorage reset: clearhalt in ret %i\n",retval);
	
	#endif
	if(retval < 0)
		goto end;
    ehci_msleep(50);
    usb_timeout=old_usb_timeout; 
	return retval;

end:
	if(retval==-ENODEV) return retval;
#ifdef HOMEBREW
	if(disable_hardreset) return retval;
        if(retry < 1){ //only 1 hard reset
                ehci_msleep(100);
                debug_printf("retry with hard reset..\n");
                retry ++;
                goto retry;
        }        
#else
        if(retry < 5){
                ehci_msleep(100);
                debug_printf("retry with hard reset..\n");
                
                retry ++;
                goto retry;
        }        
#endif      
	usb_timeout=old_usb_timeout;  
	return retval;
}



int my_memcmp(char *a, char *b, int size_b)
{
int n;

for(n=0;n<size_b;n++) 
	{
	if(*a!=*b) return 1;
	a++;b++;
	}
return 0;
}

static usb_devdesc _old_udd; // used for device change protection

s32 try_status=0;

s32 USBStorage_Open(usbstorage_handle *dev, struct ehci_device *fd)
{
	s32 retval = -1;
	u8 conf,*max_lun = NULL;
	u32 iConf, iInterface, iEp;
	static usb_devdesc udd;
	usb_configurationdesc *ucd;
	usb_interfacedesc *uid;
	usb_endpointdesc *ued;
	
	__lun= 16; // select bad LUN

	max_lun = USB_Alloc(1);
	if(max_lun==NULL) return -ENOMEM;

	memset(dev, 0, sizeof(*dev));

	dev->tag = TAG_START;
        dev->usb_fd = fd;

    
	retval = USB_GetDescriptors(dev->usb_fd, &udd);

	#ifdef MEM_PRINT
	s_printf("USBStorage_Open(): USB_GetDescriptors %i\n",retval);
	#ifdef MEM_PRINT
	log_status("after USB_GetDescriptors");
	#endif
	
	#endif

	if(retval < 0)
		goto free_and_return;

	// test device changed without unmount (prevent device write corruption)
	if(ums_init_done)
		{
		if(my_memcmp((void *) &_old_udd, (void *) &udd, sizeof(usb_devdesc)-4)) 
			{
			USB_Free(max_lun);
			USB_FreeDescriptors(&udd);
			#ifdef MEM_PRINT
			s_printf("USBStorage_Open(): device changed!!!\n");
			
			#endif
			return -ENODEV;
			}
		}
	
	_old_udd= udd;
	try_status=-128;
	for(iConf = 0; iConf < udd.bNumConfigurations; iConf++)
	{
		ucd = &udd.configurations[iConf];		
		for(iInterface = 0; iInterface < ucd->bNumInterfaces; iInterface++)
		{
			uid = &ucd->interfaces[iInterface];
                  //      debug_printf("interface %d, class:%x subclass %x protocol %x\n",iInterface,uid->bInterfaceClass,uid->bInterfaceSubClass, uid->bInterfaceProtocol);
			if(uid->bInterfaceClass    == USB_CLASS_MASS_STORAGE &&
			   (uid->bInterfaceSubClass == MASS_STORAGE_SCSI_COMMANDS
				|| uid->bInterfaceSubClass == MASS_STORAGE_RBC_COMMANDS
                || uid->bInterfaceSubClass == MASS_STORAGE_ATA_COMMANDS
                || uid->bInterfaceSubClass == MASS_STORAGE_QIC_COMMANDS
				|| uid->bInterfaceSubClass == MASS_STORAGE_UFI_COMMANDS
				|| uid->bInterfaceSubClass == MASS_STORAGE_SFF8070_COMMANDS) &&
			   uid->bInterfaceProtocol == MASS_STORAGE_BULK_ONLY && uid->bNumEndpoints>=2)
			{
				
				dev->ata_protocol = 0;
                if(uid->bInterfaceSubClass != MASS_STORAGE_SCSI_COMMANDS && uid->bInterfaceSubClass != MASS_STORAGE_RBC_COMMANDS)
                                        dev->ata_protocol = 1;

				#ifdef MEM_PRINT
				s_printf("USBStorage_Open(): interface subclass %i ata_prot %i \n",uid->bInterfaceSubClass, dev->ata_protocol);
				
				#endif
				dev->ep_in = dev->ep_out = 0;
				for(iEp = 0; iEp < uid->bNumEndpoints; iEp++)
				{
					ued = &uid->endpoints[iEp];
					if(ued->bmAttributes != USB_ENDPOINT_BULK)
						continue;

					if(ued->bEndpointAddress & USB_ENDPOINT_IN)
						dev->ep_in = ued->bEndpointAddress;
					else
						dev->ep_out = ued->bEndpointAddress;
				}
				if(dev->ep_in != 0 && dev->ep_out != 0)
				{
					dev->configuration = ucd->bConfigurationValue;
					dev->interface = uid->bInterfaceNumber;
					dev->altInterface = uid->bAlternateSetting;
					
					goto found;
				}
			}
		else
			{


			if(uid->endpoints != NULL)
				USB_Free(uid->endpoints);
			uid->endpoints=NULL;

			if(uid->extra != NULL)
				USB_Free(uid->extra);
			uid->extra=NULL;

			if(uid->bInterfaceClass == USB_CLASS_HUB)
				{
				retval = USBSTORAGE_ENOINTERFACE;
				try_status= -20000;

				USB_FreeDescriptors(&udd);
        
				goto free_and_return;
				}

			if(uid->bInterfaceClass    == USB_CLASS_MASS_STORAGE &&
			   uid->bInterfaceProtocol == MASS_STORAGE_BULK_ONLY && uid->bNumEndpoints>=2)
					{
					try_status= -(10000+uid->bInterfaceSubClass);
					}
			}
		}
	}
    
	#ifdef MEM_PRINT
	s_printf("USBStorage_Open(): cannot find any interface!!!\n");
	
	#endif
	USB_FreeDescriptors(&udd);
	retval = USBSTORAGE_ENOINTERFACE;
        debug_printf("cannot find any interface\n");
	goto free_and_return;

found:
	USB_FreeDescriptors(&udd);

	retval = USBSTORAGE_EINIT;
	try_status=-1201;

	#ifdef MEM_PRINT
	s_printf("USBStorage_Open(): conf: %x altInterface: %x\n", dev->configuration, dev->altInterface);
	
	#endif

	if(USB_GetConfiguration(dev->usb_fd, &conf) < 0)
		goto free_and_return;
	try_status=-1202;

	#ifdef MEM_PRINT
	log_status("after USB_GetConfiguration");
	#endif

	#ifdef MEM_PRINT
	if(conf != dev->configuration)
		s_printf("USBStorage_Open(): changing conf from %x\n", conf);
	
	#endif
	if(/*conf != dev->configuration &&*/ USB_SetConfiguration(dev->usb_fd, dev->configuration) < 0)
		goto free_and_return;

	try_status=-1203;
	if(dev->altInterface != 0 && USB_SetAlternativeInterface(dev->usb_fd, dev->interface, dev->altInterface) < 0)
		goto free_and_return;

	try_status=-1204;
	
	#ifdef MEM_PRINT
	log_status("Before USBStorage_Reset");
	#endif
	retval = USBStorage_Reset(dev);
	#ifdef MEM_PRINT
	log_status("After USBStorage_Reset");
	#endif
	if(retval < 0)
		goto free_and_return;

   

/*	retval = __USB_CtrlMsgTimeout(dev, (USB_CTRLTYPE_DIR_DEVICE2HOST | USB_CTRLTYPE_TYPE_CLASS | USB_CTRLTYPE_REC_INTERFACE), USBSTORAGE_GET_MAX_LUN, 0, dev->interface, 1, max_lun);
	if(retval < 0 )
		dev->max_lun = 1;
	else
		dev->max_lun = (*max_lun+1);
	

	if(retval == USBSTORAGE_ETIMEDOUT)*/

	/* NOTE: from usbmassbulk_10.pdf "Devices that do not support multiple LUNs may STALL this command." */
		dev->max_lun = 8; // max_lun can be from 1 to 16, but some devices do not support lun 
	
	retval = USBSTORAGE_OK;

	/*if(dev->max_lun == 0)
		dev->max_lun++;*/

	/* taken from linux usbstorage module (drivers/usb/storage/transport.c) */
	/*
	 * Some devices (i.e. Iomega Zip100) need this -- apparently
	 * the bulk pipes get STALLed when the GetMaxLUN request is
	 * processed.   This is, in theory, harmless to all other devices
	 * (regardless of if they stall or not).
	 */
	//USB_ClearHalt(dev->usb_fd, dev->ep_in);
	//USB_ClearHalt(dev->usb_fd, dev->ep_out);

	dev->buffer = USB_Alloc(MAX_TRANSFER_SIZE+16);
	
	if(dev->buffer == NULL) {retval = -ENOMEM;try_status=-1205;}
	else retval = USBSTORAGE_OK;

free_and_return:

	if(max_lun!=NULL) USB_Free(max_lun);

	if(retval < 0)
	{
		if(dev->buffer != NULL)
			USB_Free(dev->buffer);
		memset(dev, 0, sizeof(*dev));

		#ifdef MEM_PRINT
		s_printf("USBStorage_Open(): try_status %i\n",try_status);
		
		#endif
		return retval;
	}

	#ifdef MEM_PRINT
	s_printf("USBStorage_Open(): return 0\n");
	
	#endif

	return 0;
}

s32 USBStorage_Close(usbstorage_handle *dev)
{
        if(dev->buffer != NULL)
                USB_Free(dev->buffer);
	memset(dev, 0, sizeof(*dev));

	return 0;
}

s32 USBStorage_Reset(usbstorage_handle *dev)
{
	s32 retval;

	retval = __usbstorage_reset(dev,0);

	return retval;
}

s32 USBStorage_GetMaxLUN(usbstorage_handle *dev)
{

	return dev->max_lun;
}


s32 USBStorage_MountLUN(usbstorage_handle *dev, u8 lun)
{
	s32 retval;
    int f=handshake_mode;

	if(lun >= dev->max_lun)
		return -EINVAL;
	usb_timeout=1000*1000;
	handshake_mode=1;

	retval= __usbstorage_start_stop(dev, lun, 1);

	#ifdef MEM_PRINT
	   s_printf("    start_stop cmd ret %i\n",retval);
	#endif
    if(retval < 0)
		goto ret;
	
	retval = __usbstorage_clearerrors(dev, lun);
	if(retval < 0)
		goto ret;
	usb_timeout=1000*1000;
	retval = USBStorage_Inquiry(dev, lun);
	#ifdef MEM_PRINT
	   s_printf("    Inquiry ret %i\n",retval);
	#endif
	if(retval < 0)
		goto ret;
	retval = USBStorage_ReadCapacity(dev, lun, &dev->sector_size[lun], &dev->n_sector[lun]);
	#ifdef MEM_PRINT
	   s_printf("    ReadCapacity ret %i\n",retval);
	#endif
ret:
	handshake_mode=f;
	return retval;
}

s32 USBStorage_Inquiry(usbstorage_handle *dev, u8 lun)
{
	s32 retval;
	u8 cmd[] = {SCSI_INQUIRY, lun << 5,0,0,36,0};
	u8 *response = USB_Alloc(36);

	if(!response) return -ENOMEM;

	retval = __cycle(dev, lun, response, 36, cmd, 6, 0, NULL, NULL);
        //print_hex_dump_bytes("inquiry result:",DUMP_PREFIX_OFFSET,response,36);
#ifdef EHCI_DEBUG_LOG
	// 'I': peripheral type and RMB bit, then vendor and product, 4 bytes each
	{
		int i;
		UMS_LOG('I', response[0], response[1], retval);
		for (i = 8; i < 32; i += 4)
			UMS_LOG('I', i, 0, (response[i] << 24) | (response[i+1] << 16) | (response[i+2] << 8) | response[i+3]);
	}
#endif
        USB_Free(response);
	return retval;
}
s32 USBStorage_ReadCapacity(usbstorage_handle *dev, u8 lun, u32 *sector_size, u32 *n_sectors)
{
	s32 retval;

	// FIX by digicroxx
	// Specifications state that SCSI_READ_CAPACITY has a 10 byte long Command Descriptor Block.
	// See page 32 at http://www.usb.org/developers/devclass_docs/usbmass-ufi10.pdf 
	// and http://en.wikipedia.org/wiki/SCSI_Read_Capacity_Command
	// Certain devices strictly require this command lenght.
	u8 cmd[] = {SCSI_READ_CAPACITY, lun << 5, 0, 0, 0, 0, 0, 0, 0, 0}; 
	u8 *response = USB_Alloc(8);
        u32 val;
	if(!response) return -ENOMEM;

	retval = __cycle(dev, lun, response, 8, cmd, sizeof(cmd), 0, NULL, NULL);
	if(retval >= 0)
	{
                
                memcpy(&val, response, 4);
		if(n_sectors != NULL)
                        *n_sectors = be32_to_cpu(val);
                memcpy(&val, response + 4, 4);
		if(sector_size != NULL)
			*sector_size = be32_to_cpu(val);
		retval = USBSTORAGE_OK;
	}
        USB_Free(response);
	return retval;
}



// REQUEST SENSE after a failed command: it also clears the condition on
// devices that keep reporting it until the sense data is read.
static s32 __usbstorage_sense(usbstorage_handle *dev, u8 lun)
{
	s32 retval;
	u8 cmd[] = {SCSI_REQUEST_SENSE, lun << 5, 0, 0, SCSI_SENSE_REPLY_SIZE, 0};
	u8 *sense = USB_Alloc(SCSI_SENSE_REPLY_SIZE);

	if(!sense)
		return -ENOMEM;
	memset(sense, 0, SCSI_SENSE_REPLY_SIZE);
	retval = __cycle(dev, lun, sense, SCSI_SENSE_REPLY_SIZE, cmd, sizeof(cmd), 0, NULL, NULL);
	// 'K': ep = sense key, len = ASC << 8 | ASCQ
	UMS_LOG('K', sense[2] & 0x0F, (sense[12] << 8) | sense[13], retval);
	if(retval >= 0)
		retval = sense[2] & 0x0F;
	USB_Free(sense);
	return retval;
}

static s32 __USBStorage_Read(usbstorage_handle *dev, u8 lun, u32 sector, u16 n_sectors, u8 *buffer)
{
	u8 status = 0;
	s32 retval;
	u8 cmd[] = {
		SCSI_READ_10,
		lun << 5,
		sector >> 24,
		sector >> 16,
		sector >>  8,
		sector,
		0,
		n_sectors >> 8,
		n_sectors,
		0
		};
	if(lun >= dev->max_lun || dev->sector_size[lun] == 0 || !dev)
		return -EINVAL;
    
	retval = __cycle(dev, lun, buffer, ((u32) n_sectors) * dev->sector_size[lun], cmd, sizeof(cmd), 0, &status, NULL);
	// CSW status 1, command failed (__cycle() returns 0 on success)
	if(retval >= 0 && status != 0)
	{
		__usbstorage_sense(dev, lun);
		retval = USBSTORAGE_ESTATUS;
	}
#ifdef EHCI_DEBUG_LOG
	// Why the drive refused: its sense data, into the event log ('K')
	else if(retval < 0 && retval != -ENODEV)
		__usbstorage_sense(dev, lun);
#endif
	return retval;
}

static s32 __USBStorage_Write(usbstorage_handle *dev, u8 lun, u32 sector, u16 n_sectors, const u8 *buffer)
{
	u8 status = 0;
	s32 retval;
	u8 cmd[] = {
		SCSI_WRITE_10,
		lun << 5,
		sector >> 24,
		sector >> 16,
		sector >> 8,
		sector,
		0,
		n_sectors >> 8,
		n_sectors,
		0
		};
	if(lun >= dev->max_lun || dev->sector_size[lun] == 0)
		return -EINVAL;
	retval = __cycle(dev, lun, (u8 *)buffer, ((u32) n_sectors ) * dev->sector_size[lun], cmd, sizeof(cmd), 1, &status, NULL);
	// CSW status 1, command failed (__cycle() returns 0 on success)
	if(retval >= 0 && status != 0)
	{
		__usbstorage_sense(dev, lun);
		retval = USBSTORAGE_ESTATUS;
	}
#ifdef EHCI_DEBUG_LOG
	// Why the drive refused: its sense data, into the event log ('K')
	else if(retval < 0 && retval != -ENODEV)
		__usbstorage_sense(dev, lun);
#endif
	return retval;
}

s32 USBStorage_Read(usbstorage_handle *dev, u8 lun, u32 sector, u16 n_sectors, u8 *buffer)
{
	u32 max_sectors=n_sectors;
	u32 sectors;
	s32 ret=-1;

	// FIX d2x v6 final
	// This line has been replaced with the old one from d2x v3
	// since it breaks libfat/libntfs compatibility.
	//if(((u32) n_sectors) * dev->sector_size[lun]>64*1024) max_sectors= 64*1024/dev->sector_size[lun]; // Hermes: surely it fix a problem with some devices...
	if(n_sectors * dev->sector_size[lun]>32768) max_sectors= 32768/dev->sector_size[lun];

	while(n_sectors>0)
	{
		sectors=n_sectors>max_sectors ? max_sectors: n_sectors;
		ret=__USBStorage_Read(dev, lun, sector, sectors, buffer);
		if(ret<0) return ret;
		
		n_sectors-=sectors;
		sector+=sectors;
		buffer+=sectors * dev->sector_size[lun];
	}

	return ret;
}

s32 USBStorage_Write(usbstorage_handle *dev, u8 lun, u32 sector, u16 n_sectors, const u8 *buffer)
{
u32 max_sectors=n_sectors;
u32 sectors;
s32 ret=-1;

	// FIX d2x v6 final
	// This line has been replaced with the old one from d2x v3
	// since it breaks libfat/libntfs compatibility.
	//if(((u32) n_sectors) * dev->sector_size[lun]>64*1024) max_sectors=64*1024/dev->sector_size[lun]; // Hermes: surely it fix a problem with some devices...
	if((n_sectors * dev->sector_size[lun])>32768) max_sectors=32768/dev->sector_size[lun];

	while(n_sectors>0)
		{
		sectors=n_sectors>max_sectors ? max_sectors: n_sectors;
		ret=__USBStorage_Write(dev, lun, sector, sectors, buffer);
		if(ret<0) return ret;
		
		n_sectors-=sectors;
		sector+=sectors;
		buffer+=sectors * dev->sector_size[lun];
		}

return ret;
}
/*
The following is for implementing the ioctl interface inpired by the disc_io.h
as used by libfat

This opens the first lun of the first usbstorage device found.
*/



/* perform 512 time the same read */
s32 USBStorage_Read_Stress(u32 sector, u32 numSectors, void *buffer)
{
   s32 retval;
   int i;
   if(__mounted != 1)
       return false;
   
   for(i=0;i<512;i++){
           retval = USBStorage_Read(&__usbfd, __lun, sector, numSectors, buffer);
           sector+=numSectors;
           if(retval == USBSTORAGE_ETIMEDOUT)
           {
                   __mounted = 0;
                   USBStorage_Close(&__usbfd);
           }
           if(retval < 0)
                   return false;
   }
   return true;

}



// temp function before libfat is available */
s32 USBStorage_Try_Device(struct ehci_device *fd)
{
        int maxLun,j,retval;
		int test_max_lun=1;

		try_status=-120;
		if(USBStorage_Open(&__usbfd, fd) < 0)
			return -EINVAL;
	  
	/*
       maxLun = USBStorage_GetMaxLUN(&__usbfd);
       if(maxLun == USBSTORAGE_ETIMEDOUT)
			{
		    __mounted = 0;
		    USBStorage_Close(&__usbfd);
			return -EINVAL;
			}
*/
	 
	maxLun= 1;
    __usbfd.max_lun = 1;  

	j=0; 
      //for(j = 0; j < maxLun; j++)
	while(1)
       {

		   #ifdef MEM_PRINT
		   s_printf("USBStorage_MountLUN %i#\n", j);
		   #endif
           retval = USBStorage_MountLUN(&__usbfd, j);
		   #ifdef MEM_PRINT
		   s_printf("USBStorage_MountLUN: ret %i\n", retval);
		   #endif

		  
           if(retval == USBSTORAGE_ETIMEDOUT /*&& test_max_lun==0*/)
           { 
               //USBStorage_Reset(&__usbfd);
			   try_status=-121;
			   __mounted = 0;
               USBStorage_Close(&__usbfd); 
			   return -EINVAL;
             //  break;
           }

           if(retval < 0)
				{
				if(test_max_lun)
					{
					__usbfd.max_lun = 0;
					retval = __USB_CtrlMsgTimeout(&__usbfd, 
						(USB_CTRLTYPE_DIR_DEVICE2HOST | USB_CTRLTYPE_TYPE_CLASS | USB_CTRLTYPE_REC_INTERFACE), 
						USBSTORAGE_GET_MAX_LUN, 0, __usbfd.interface, 1, &__usbfd.max_lun);
					if(retval < 0 )
						__usbfd.max_lun = 1;
					else __usbfd.max_lun++;
					maxLun = __usbfd.max_lun;

					 #ifdef MEM_PRINT
					 s_printf("USBSTORAGE_GET_MAX_LUN ret %i maxlun %i\n", retval,maxLun);
					 #endif
					test_max_lun=0;
					}
				else j++;

				if(j>=maxLun) break;
				continue;
				}

           __vid=fd->desc.idVendor;
           __pid=fd->desc.idProduct;
           __mounted = 1;
           __lun = j;
		   usb_timeout=1000*1000;
		   try_status=0;
           return 0;
       }
	   try_status=-122;
	   __mounted = 0;
	   USBStorage_Close(&__usbfd);

	   #ifdef MEM_PRINT
	   s_printf("USBStorage_MountLUN fail!!!\n");
	   #endif
	  
       return -EINVAL;
}

static void ums_dead_clear(void);

void USBStorage_Umount(void)
{
	if(!ums_init_done) return;
	
	if(__mounted && !unplug_device)
	{
		if(__usbstorage_start_stop(&__usbfd, __lun, 0x0)==0) // stop
		ehci_msleep(1000);
	}

	USBStorage_Close(&__usbfd);__lun= 16;
	__mounted=0;
	ums_init_done=0;
	unplug_device=0;
	ums_dead_clear();
	// The second socket goes back to OHCI, so that what is plugged in next
	// (a keyboard, a LAN adapter) reaches IOS. The next UMS_INIT takes it again.
	if(ums_cur != 0)
		ehci_release_port(UMS_ROOT());
}


static s32 ums_init_dead(void);

static s32 __USBStorage_Init(void);

/*
 * UMS_INIT. With a drive that never answers (one left stuck by a console reset
 * in the middle of a transfer) every enumeration step costs a transfer
 * timeout, so the whole call has a time budget (EHCI_ENUM_INIT_MS, ehci_enum.h):
 * it returns an error instead of retrying for ever. The drive is then not
 * mounted, so sector requests fail at once with no USB traffic, until the
 * next UMS_INIT or a replug (the loader asks again; nothing retries on a timer).
 */
static int ums_port_present(void);

s32 USBStorage_Init(void)
{
	s32 ret;

	debug_printf("usbstorage init %d\n", ums_init_done);
	if(ums_init_done)
	{
		// The second drive, gone (a request gave up waiting for it): this call
		// starts afresh, and takes the port back from OHCI if it went there.
		if(ums_cur == 0 || !unplug_device || ums_port_present())
			return ums_init_dead();
		USBStorage_Umount();
	}

	ehci_enum_arm(EHCI_ENUM_INIT_MS);
	ret = __USBStorage_Init();
	ehci_enum_disarm();
	return ret;
}

static s32 __USBStorage_Init(void)
{
	int p = UMS_ROOT();
	struct ehci_device *dev = &ehci->devices[p];
	int present = dev->id != 0;
	u32 status;

	try_status=-1;
	dev->port = p;

#ifdef MEM_PRINT
s_printf("\n***************************************************\nUSBStorage_Init()\n***************************************************\n\n");

#endif

	// The second socket: EHCI kept it at boot only for a high-speed drive
	// (ehci_keep_storage_port), and gives it back to OHCI when no drive is
	// mounted. Take it back if OHCI has it, and see what is plugged in now: a
	// drive plugged in since the last call is reset and enumerated here, so
	// this one call mounts it (port 0 needs a second call, as before).
	if(ums_cur != 0)
	{
		if(ehci_readl(&ehci->regs->port_status[p]) & PORT_OWNER)
			ehci_acquire_port(p);
		present = ehci_readl(&ehci->regs->port_status[p]) & PORT_CONNECT;
	}

	if(present)
	{
		handshake_mode=1;
		if(ehci_reset_port(p)>=0 && USBStorage_Try_Device(dev)==0)
		{
			first_access=true;handshake_mode=0;ums_init_done = 1;unplug_device=0;
			#ifdef MEM_PRINT
			s_printf("USBStorage_Init() Ok\n");

			#endif

			return 0;
		}
	}

	handshake_mode=1;
	status = ehci_readl(&ehci->regs->port_status[p]);

	#ifdef MEM_PRINT
	s_printf("USBStorage_Init() status %x\n",status);

	#endif

	// The second socket without a mountable drive (empty, or a device that is
	// not storage: a LAN adapter, a keyboard): back to OHCI, where IOS can use
	// it. The next UMS_INIT takes it again.
	if(ums_cur != 0)
	{
		ehci_release_port(p);
		return (status & 1) ? -101 : -100;
	}

	if(status & 1)
	{
		if(ehci_reset_port2(p)<0)
		{
			ehci_msleep(100);
			ehci_reset_port(p);
		}
		return -101;
	}
	return -100;
}

// FIX d2x v4beta1
// Now it returns an unsigned int to support HDD greater than 1TB.
u32 USBStorage_Get_Capacity(u32*sector_size)
{
	if(__mounted == 1)
	{
		if(sector_size){
			*sector_size = __usbfd.sector_size[__lun];
		}
		return __usbfd.n_sector[__lun];
	}
	return 0;
}

/* USBStorage_Try_Device() wipes __usbfd (usb_fd, the capacity) and clears
   __mounted when it fails. A failed remount must not forget the drive: the
   next attempt needs usb_fd, and a loader that asks for the capacity must
   still get it. unplug_procedure() puts them back. */
static usbstorage_handle ums_saved;

/* Mount the drive again after its port was reset and enumerated. 0 on success;
   on failure the old state is back (see ums_saved). */
static int ums_remount(int budget_ms)
{
	u8 lun = __lun;
	u32 deadline = ums_deadline;
	int ok;

	if(__usbfd.buffer != NULL)
		USB_Free(__usbfd.buffer);
	__usbfd.buffer= NULL;
	ums_saved = __usbfd;
	// A mount that cannot finish ends at the request's deadline, which would
	// leave no time for the next rung: give it its own, earlier deadline.
	if(budget_ms > 0 && ums_deadline_on &&
	   (s32)(get_timer() + budget_ms * UMS_TICKS_PER_MS - ums_deadline) < 0)
		ums_deadline = get_timer() + budget_ms * UMS_TICKS_PER_MS;
	handshake_mode=1;
	ums_in_remount = 1;
	ok = USBStorage_Try_Device(__usbfd.usb_fd)==0;
	ums_in_remount = 0;
	ums_deadline = deadline;
	if(!ok) {
		__usbfd = ums_saved;
		__lun = lun;
		__mounted = 1;
	}
	handshake_mode=0;
	return ok ? 0 : 1;
}

/* A power cycle needs PPC, at most one per request, and time left in the
   request's deadline: it takes about 0.6 s and the enumeration after it. */
#define UMS_POWER_CYCLE_MIN_MS	2500

static int ums_power_ok(void)
{
	if(ums_power_tried || !ehci_ports_have_ppc())
		return 0;
	if(ums_deadline_on &&
	   (s32)(ums_deadline - get_timer()) < UMS_POWER_CYCLE_MIN_MS * UMS_TICKS_PER_MS)
		return 0;
	return 1;
}

/* How long rung 3's mount may take when a power cycle could follow: what is
   left of the deadline minus the time the power cycle needs, but at least
   1.5 s (a healthy mount takes well under one). 0: no limit of its own. */
static int ums_rung3_budget_ms(void)
{
	int left;

	if(!ums_deadline_on || !ums_power_ok())
		return 0;
	left = (s32)(ums_deadline - get_timer()) / UMS_TICKS_PER_MS - UMS_POWER_CYCLE_MIN_MS
	       - 1200;	// a transfer that times out as the budget ends
	return left < 1500 ? 1500 : left;
}

/*
 * The recovery ladder. A command that fails is first handled in __cycle():
 * clear-halt (rung 1) and Bulk-Only reset recovery (rung 2), each between two
 * transfers. When that gives up (a timeout is an unplug here), this is
 * rung 3: a port reset, enumerate again, mount again. A command that fails
 * again after a port reset within the same request goes to rung 4, if the
 * ports switch power (HCSPARAMS.PPC): power cycle the port, enumerate, mount.
 * The same goes for a drive that does not mount after the port reset. Without
 * PPC, or with less than UMS_POWER_CYCLE_MIN_MS left, the request fails at its
 * deadline (__USBStorage_Sectors, rule 2).
 */
int unplug_procedure(void)
{
	int retval=1;

	if(unplug_device!=0 )
	{
		if(!ums_deadline_on) {		/* keepalive, UMS_INIT: rung 3 first */
			ums_port_resets_req = 0;
			ums_power_tried = 0;
		}

		if(__usbfd.usb_fd) {
			// rung 3, unless a port reset did not help this request already
			if(!(ums_port_resets_req > 0 && ums_power_ok())) {
				ums_port_resets_req++;
				if(ehci_reset_port2(UMS_ROOT())>=0 && ehci_reset_port(UMS_ROOT())>=0)
					retval = ums_remount(ums_rung3_budget_ms());
				D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_RESET, '3', retval, 0);
			}
			// rung 4
			if(retval != 0 && ums_power_ok()) {
				ums_power_tried = 1;
				if(ehci_port_power_cycle(UMS_ROOT())>=0 && ehci_reset_port(UMS_ROOT())>=0)
					retval = ums_remount(0);
				D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_RESET, '4', retval, 0);
			}
			if(retval == 0)
				unplug_device=0;
		}
		ehci_msleep(100);
	}

	return retval;
}

/*
 * A drive that is present but cannot be mounted again ("dead"). The first
 * remount failure of an episode starts a clock (at the start of its request);
 * after UMS_DEAD_FAILS failed remounts with the port connected AND
 * UMS_DEAD_MIN_MS since that start, the
 * drive is dead: sector requests fail at once, with no USB traffic. A request
 * alone never takes that long (USBSTORAGE_REQUEST_MS), so a slow USB-SATA
 * bridge that needs more than a few seconds to spin up gets its chances.
 * A dead drive comes back on a replug (PORTSC CCS 0, or CSC set after it
 * died) or on UMS_INIT; nothing retries it on a timer. While the port
 * shows no drive (CCS 0 or PORT_OWNER) the request waits, as before.
 */
#define UMS_DEAD_FAILS		2
#define UMS_DEAD_MIN_MS		15000

static int ums_dead;
static int ums_fail_n;		/* failed remounts with the drive present */
static u32 ums_fail_t0;		/* timer at the start of the request of the first */
static int ums_gone_failed;	/* a request to a drive on port 1 gave up waiting for it */

/* The parked state of the drive that is not selected (see ums_root_port). */
struct ums_ctx {
	usbstorage_handle usbfd;
	usb_devdesc old_udd;
	u32 fail_t0;
	int init_done, dead, fail_n, unplug, gone_failed;
	u16 vid, pid;
	u8 lun, mounted;
};
static struct ums_ctx ums_park[UMS_PORTS];

s32 USBStorage_Select(u32 port)
{
	struct ums_ctx *c;

	if(port >= UMS_PORTS)
		return -1;
	if(port == ums_cur)
		return 0;

	c = &ums_park[ums_cur];
	c->usbfd = __usbfd; c->old_udd = _old_udd; c->fail_t0 = ums_fail_t0;
	c->init_done = ums_init_done; c->dead = ums_dead; c->fail_n = ums_fail_n;
	c->unplug = unplug_device; c->gone_failed = ums_gone_failed;
	c->vid = __vid; c->pid = __pid; c->lun = __lun; c->mounted = __mounted;

	ums_cur = port;
	c = &ums_park[port];
	if(c->lun == 0 && c->usbfd.usb_fd == NULL)	// never used: no drive, "no LUN"
		c->lun = 16;
	__usbfd = c->usbfd; _old_udd = c->old_udd; ums_fail_t0 = c->fail_t0;
	ums_init_done = c->init_done; ums_dead = c->dead; ums_fail_n = c->fail_n;
	unplug_device = c->unplug; ums_gone_failed = c->gone_failed;
	__vid = c->vid; __pid = c->pid; __lun = c->lun; __mounted = c->mounted;
	return 0;
}

static u32 ums_portsc(void)
{
	return ehci_readl(&ehci->regs->port_status[UMS_ROOT()]);
}

/* A drive on the port, owned by EHCI. Reads PORTSC only; CSC is
   write-1-to-clear, so nothing here writes it back. */
static int ums_port_present(void)
{
	u32 s = ums_portsc();
	return (s & PORT_CONNECT) && !(s & PORT_OWNER);
}

static void ums_dead_clear(void)
{
	ums_dead = 0;
	ums_fail_n = 0;
}

static void ums_dead_enter(void)
{
	u32 s = ums_portsc();
	/* Forget an old CSC so that a later one means a replug: clear it the
	   way Linux does (write 1 to CSC, the other change bits as 0). */
	ehci_writel((s & ~PORT_RWC_BITS) | PORT_CSC, &ehci->regs->port_status[UMS_ROOT()]);
	ums_dead = 1;
	D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_RESET, 'd', ums_fail_n, 0);
}

/* 1 while the drive is dead. A replug ends it. */
static int ums_dead_still(void)
{
	u32 s = ums_portsc();
	if (!(s & PORT_CONNECT) || (s & (PORT_OWNER | PORT_CSC))) {
		ums_dead_clear();
		return 0;
	}
	return 1;
}

/* UMS_INIT on a drive that is already set up: an explicit request ends the
   dead state. If the drive is present and still will not mount, it stays
   dead and the call fails (loaders that ignore the result see the same
   capacity as before). */
static s32 ums_init_dead(void)
{
	if (!ums_dead)
		return 0;
	ums_dead_clear();
	if (unplug_device && ums_port_present() && unplug_procedure() != 0) {
		ums_dead_enter();
		return -ENODEV;
	}
	return 0;
}

/* For the keepalive: 1 when it may read a sector. It does not touch a dead
   drive at all (no timed retry: a remount can take seconds, and it would stall
   the module's one thread, and the SD card with it, at random moments; only a
   replug or the loader's UMS_INIT ends the dead state), and it does not start
   the wait for a drive that is unplugged, for the same reason. */
int USBStorage_Keepalive_Ready(void)
{
	if (ums_dead && ums_dead_still())
		return 0;
	return !(unplug_device && !ums_port_present());
}

// How many times a read or write is tried while the device answers. A device
// that has gone away (PORTSC shows no drive) is still waited for without a
// limit, so a game survives the drive being plugged in again.
#define USBSTORAGE_SECTOR_TRIES	4

/*
 * One sector read or write gives up on a failing drive after
 * USBSTORAGE_SECTOR_TRIES attempts or USBSTORAGE_REQUEST_MS, whichever comes
 * first. The rules, in order:
 *
 *  0. The drive is dead (see UMS_DEAD_FAILS): fail at once, no USB traffic.
 *  1. The port shows no drive (CCS 0 or PORT_OWNER): wait for it without
 *     limit, polling PORTSC every 100 ms and resetting nothing. Once it is
 *     back the request starts afresh: new tries, new deadline.
 *  2. The drive is present but this request has failed and its time is used
 *     up: no new attempt and no new reset recovery (__cycle() checks the
 *     same deadline), return false. This includes a drive that is present
 *     and cannot be mounted again: its remounts also end at the deadline.
 *  3. Otherwise try again.
 */
static s32 __USBStorage_Sectors(u8 write, u32 sector, u32 numSectors, void *buffer)
{
	s32 retval;
	int tries=0;
	int gone=0;     // unplug_procedure() found no drive during this request
	u32 gone_t0=0;

	if(__mounted != 1)
		return false;

	if(ums_dead && ums_dead_still()) {      // rule 0
		UMS_LOG('E', 0, 0, -2);
		D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_END, 0, -2, 0);
		return false;
	}

	UMS_LOG(write ? 'W' : 'r', 0, numSectors, sector);
	D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_BEGIN, write ? 0x2A : 0x28, sector, numSectors);
	ums_deadline_start();

	for(;;)
	{
		// The device went away: unplug_procedure() resets the port and
		// sets it up again once it answers.
		if(unplug_device!=0)
		{
			int replugged;
			if(!ums_port_present()) {
				if(ums_cur != 0) {      // port 1: the wait has a limit, and
					if(!gone)       // once it ran out, requests fail at
						gone_t0 = get_timer();   // once until it is back
					if(ums_gone_failed ||
					   (s32)(get_timer() - gone_t0) >= UMS_GONE_MS * UMS_TICKS_PER_MS) {
						ums_gone_failed = 1;
						UMS_LOG('E', 0, tries, -3);
						D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_END, 0, -3, tries);
						ums_deadline_stop();
						return false;
					}
				}
				gone = 1;               // rule 1: no drive, keep waiting
				ums_fail_n = 0;
				ehci_msleep(100);
				continue;
			}
			ums_gone_failed = 0;
			if(gone) {
				// It was really gone and is back: this request starts afresh
				gone = 0;
				tries = 0;
				ums_deadline_start();
			}
			replugged = unplug_procedure();
			UMS_LOG('P', 0, 0, replugged);
			D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_RESET, 'p', replugged, tries);
			if(replugged != 0) {
				if(!ums_port_present())
					continue;       // it went away again: rule 1
				// Present but not mountable: count it (rule 0), else the
				// deadline (rule 2)
				if(ums_fail_n++ == 0)
					ums_fail_t0 = ums_deadline - USBSTORAGE_REQUEST_MS * UMS_TICKS_PER_MS;	// this request's start
				if(ums_fail_n >= UMS_DEAD_FAILS &&
				   (s32)(get_timer() - ums_fail_t0) >= UMS_DEAD_MIN_MS * UMS_TICKS_PER_MS)
					ums_dead_enter();
				if(ums_dead || ums_deadline_passed()) {
					UMS_LOG('E', 0, tries, -1);
					D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_END, 0, -1, tries);
					ums_deadline_stop();
					return false;
				}
				continue;
			}
			ums_fail_n = 0;
			if(tries && ums_deadline_passed()) {
				UMS_LOG('E', 0, tries, -1);
				D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_END, 0, -1, tries);
				ums_deadline_stop();
				return false;           // rule 2
			}
			continue;
		}

		usb_timeout=ums_io_timeout;
		if(write)
			retval = USBStorage_Write(&__usbfd, __lun, sector, numSectors, buffer);
		else
			retval = USBStorage_Read(&__usbfd, __lun, sector, numSectors, buffer);
		usb_timeout=1000*1000;

		if(retval >= 0) {
			ums_fail_n = 0;
			UMS_LOG('E', 0, tries, retval);
			D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_END, 0, 0, tries);
			ums_deadline_stop();
			return true;
		}

		// a timeout is handled as an unplug, as before
		if(retval == USBSTORAGE_ETIMEDOUT)
		{
			D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_TIMEOUT, 0, sector, tries);
			unplug_device=1;
		}

		// The device answers but the command fails (a write-protected or
		// failing drive): give up, so the caller sees an error (rule 2).
		if(++tries >= USBSTORAGE_SECTOR_TRIES || ums_deadline_passed()) {
			UMS_LOG('E', 0, tries, retval);
			D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_END, 0, retval, tries);
			ums_deadline_stop();
			return false;
		}
		D2XDBG_EV(D2XDBG_M_EHCI, D2XDBG_E_RETRY, 0, tries, retval);
	}
}

s32 USBStorage_Read_Sectors(u32 sector, u32 numSectors, void *buffer)
{
	return __USBStorage_Sectors(0, sector, numSectors, buffer);
}

s32 USBStorage_Write_Sectors(u32 sector, u32 numSectors, const void *buffer)
{
	return __USBStorage_Sectors(1, sector, numSectors, (void *)buffer);
}
