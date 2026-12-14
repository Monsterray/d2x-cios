/* 
   This file implements libogc usb API, but with ehci direct call
   
   most of the file credit goes to libogc devs

   It is not compiled on its own: ehci.c includes it (the host tests include
   it in tests/host/ums/ums_unit.c). The calls take the struct ehci_device of
   the drive (not a device id, as in the IOS API of usb-module/usb2.h) and go
   straight to ehci_control_message() and ehci_bulk_message(). The USBS module
   has the other API, usb2.h, over IOS's own USB driver. The caller is
   tinyehci/usbstorage.c (USBStorage_Open and its error recovery). 
*/

/* libogc's __usb_control_message also takes a timeout and a callback with its data
   (h, i): the direct call has neither, so they are dropped. What is passed on:
   request type, request, wValue, wIndex, wLength, data buffer. */
#define __usb_control_message(fd, b, c,d, e, f, g, h, i) ehci_control_message(fd,b,c,d,e,f,g)

/* GET_DESCRIPTOR (USB 2.0 9.4.3): wValue is the descriptor type in the high
   byte and its index in the low byte. Request type 0x80 is device-to-host,
   standard, to the device (USB_ENDPOINT_IN has the same value). */
static  s32 __usb_getdesc(struct ehci_device * fd, u8 *buffer, u8 type, u8 index, u8 size)
{
        printk("usb_get desc %X %X %p\n",type,index,buffer);
	return __usb_control_message(fd, USB_ENDPOINT_IN ,USB_REQ_GETDESCRIPTOR, (type << 8) | index, 0, size, buffer, NULL, NULL);
}

/* Returns how many bytes of buffer come before the first endpoint or interface
   descriptor (bLength is the first byte of a descriptor, bDescriptorType the
   second): the class- or vendor-specific descriptors that sit between an
   interface and its endpoints. size is what is left of the configuration. */
static u32 __find_next_endpoint(u8 *buffer,u32 size)
{
	u8 *ptr = buffer;

	while(size>0) {
		if(buffer[1]==USB_DT_ENDPOINT || buffer[1]==USB_DT_INTERFACE) break;

		size -= buffer[0];
		buffer += buffer[0];
	}

	return (buffer - ptr);
}

/* Reads the device descriptor and every configuration of the device into udd,
   with the interfaces and endpoints of each hung off it by pointer (the tree
   of usb2.h: usb_devdesc -> configurations -> interfaces -> endpoints, plus
   the "extra" descriptors of an interface). All of it is allocated with
   USB_Alloc and is released by USB_FreeDescriptors(). On an error this
   function has already freed what it made. Returns 0 or a negative errno.
   The USB fields are little-endian, as the device sends them; cpu_to_le16
   converts them to the Starlet's big-endian order (it is a byte swap). */
s32 USB_GetDescriptors(struct ehci_device * fd, usb_devdesc *udd)
{
	u8 *buffer = NULL;
	u8 *ptr = NULL;
	usb_configurationdesc *ucd = NULL;
	usb_interfacedesc *uid = NULL;
	usb_endpointdesc *ued = NULL;
	s32 retval = 0;
	u32 size,i;
	u32 iConf, iInterface, iEndpoint;

	buffer = USB_Alloc(sizeof(*udd));
	if(buffer == NULL)
	{
		retval = -ENOMEM;
		goto free_and_error;
	}

	retval = __usb_getdesc(fd, buffer, USB_DT_DEVICE, 0, USB_DT_DEVICE_SIZE);
	if(retval < 0)
		goto free_and_error;
	memcpy(udd, buffer, USB_DT_DEVICE_SIZE);
	USB_Free(buffer);

	udd->bcdUSB = cpu_to_le16(udd->bcdUSB);
	udd->idVendor = cpu_to_le16(udd->idVendor);
	udd->idProduct = cpu_to_le16(udd->idProduct);
	udd->bcdDevice = cpu_to_le16(udd->bcdDevice);

	udd->configurations = USB_Alloc(udd->bNumConfigurations* sizeof(*udd->configurations));
	if(udd->configurations == NULL)
	{
		retval = -ENOMEM;
		goto free_and_error;
	}
        memset(udd->configurations,0,udd->bNumConfigurations* sizeof(*udd->configurations));
	for(iConf = 0; iConf < udd->bNumConfigurations; iConf++)
	{
		buffer = USB_Alloc( USB_DT_CONFIG_SIZE);
		if(buffer == NULL)
		{
			retval = -ENOMEM;
			goto free_and_error;
		}

		/* First the 9-byte configuration header, for its wTotalLength; then the
		   whole configuration (header, interfaces, endpoints) in one read */
		retval = __usb_getdesc(fd, buffer, USB_DT_CONFIG, iConf, USB_DT_CONFIG_SIZE);
		ucd = &udd->configurations[iConf];
		memcpy(ucd, buffer, USB_DT_CONFIG_SIZE);
		USB_Free( buffer);

		ucd->wTotalLength = cpu_to_le16(ucd->wTotalLength);
		size = ucd->wTotalLength;
		buffer = USB_Alloc( ucd->wTotalLength);
		if(buffer == NULL)
		{
			retval = -ENOMEM;
			goto free_and_error;
		}

		retval = __usb_getdesc(fd, buffer, USB_DT_CONFIG, iConf, ucd->wTotalLength);
		if(retval < 0)
			goto free_and_error;

		ptr = buffer;

		// FIX by digicroxx
		// Sometime OTG descritptor is present together with
		// configuration descriptor before interface descriptors,
		// and the following is not working...
		//
		//    ptr += ucd->bLength;
		//    size -= ucd->bLength;
		//
		// ...so we have to skip configutation descriptor (and other
		// descriptors if any) until we found interface descriptors 
		// identified by bDescriptorType==4.
		// (4 is USB_DT_INTERFACE, 9 is USB_DT_INTERFACE_SIZE)
		while (*(ptr+1) != 4 && size >= 9)
		{
			u8 bLength = *ptr;
			ptr += bLength;
			size -= bLength;
		}		
		
		retval = -ENOMEM;
		ucd->interfaces = USB_Alloc(ucd->bNumInterfaces* sizeof(*ucd->interfaces));
		if(ucd->interfaces == NULL)
			goto free_and_error;
		memset(ucd->interfaces,0,ucd->bNumInterfaces* sizeof(*ucd->interfaces));
		for(iInterface = 0; iInterface < ucd->bNumInterfaces; iInterface++)
		{
			uid = &ucd->interfaces[iInterface];
			memcpy(uid, ptr, USB_DT_INTERFACE_SIZE);
			ptr += uid->bLength;
			size -= uid->bLength;

			uid->endpoints = USB_Alloc(uid->bNumEndpoints* sizeof(*uid->endpoints));
			if(uid->endpoints == NULL)
				goto free_and_error;
			memset(uid->endpoints,0,uid->bNumEndpoints* sizeof(*uid->endpoints));
				
			// This skips vendor and class specific descriptors
			i = __find_next_endpoint(ptr, size);
			uid->extra_size = i;
			if(i>0)
			{
				uid->extra = USB_Alloc(i);
				if(uid->extra == NULL)
					goto free_and_error;
				memcpy(uid->extra, ptr, i);
				ptr += i;
				size -= i;
			}				
				
			for(iEndpoint = 0; iEndpoint < uid->bNumEndpoints; iEndpoint++)
			{
				ued = &uid->endpoints[iEndpoint];
				memcpy(ued, ptr, USB_DT_ENDPOINT_SIZE);
				ptr += ued->bLength;
				ued->wMaxPacketSize = cpu_to_le16(ued->wMaxPacketSize);
			}
		}
		USB_Free( buffer);
		buffer = NULL;
	}
	retval = 0;

free_and_error:
	if(buffer != NULL)
		USB_Free(buffer);
	if(retval < 0)
		USB_FreeDescriptors(udd);
	return retval;
}

/* Frees what USB_GetDescriptors allocated, from the leaves up. It works on a
   tree that is only partly built: each level is checked against NULL, and the
   arrays are zeroed when they are allocated. */
void USB_FreeDescriptors(usb_devdesc *udd)
{
	int iConf, iInterface;
	usb_configurationdesc *ucd;
	usb_interfacedesc *uid;
	if(udd->configurations != NULL)
	{
		for(iConf = 0; iConf < udd->bNumConfigurations; iConf++)
		{
			ucd = &udd->configurations[iConf];
			if(ucd->interfaces != NULL)
			{
				for(iInterface = 0; iInterface < ucd->bNumInterfaces; iInterface++)
				{
					uid = &ucd->interfaces[iInterface];
					if(uid->endpoints != NULL)
						USB_Free(uid->endpoints);
					if(uid->extra != NULL)
						USB_Free(uid->extra);
				}
				USB_Free(ucd->interfaces);
			}
		}
		USB_Free(udd->configurations);
	}
}


s32 USB_WriteBlkMsg(struct ehci_device *fd,u8 bEndpoint,u16 wLength,void *rpData)
{
	return ehci_bulk_message(fd,bEndpoint,wLength,rpData);
}

s32 USB_WriteCtrlMsg(struct ehci_device *fd,u8 bmRequestType,u8 bmRequest,u16 wValue,u16 wIndex,u16 wLength,void *rpData)
{
	return __usb_control_message(fd,bmRequestType,bmRequest,wValue,wIndex,wLength,rpData,NULL,NULL);
}

s32 USB_GetConfiguration(struct ehci_device *fd, u8 *configuration)
{
	u8 *_configuration;
	s32 retval;

	_configuration = USB_Alloc( 1);
	if(_configuration == NULL)
		return -ENOMEM;

	retval = __usb_control_message(fd, (USB_CTRLTYPE_DIR_DEVICE2HOST | USB_CTRLTYPE_TYPE_STANDARD | USB_CTRLTYPE_REC_DEVICE), USB_REQ_GETCONFIG, 0, 0, 1, _configuration, NULL, NULL);
	if(retval >= 0)
		*configuration = *_configuration;
	USB_Free( _configuration);

	return retval;
}
s32 USB_SetConfiguration(struct ehci_device *fd, u8 configuration)
{
	return __usb_control_message(fd, (USB_CTRLTYPE_DIR_HOST2DEVICE | USB_CTRLTYPE_TYPE_STANDARD | USB_CTRLTYPE_REC_DEVICE), USB_REQ_SETCONFIG, configuration, 0, 0, NULL, NULL, NULL);
}
s32 USB_SetAlternativeInterface(struct ehci_device *fd, u8 interface, u8 alternateSetting)
{
	if(alternateSetting == 0)
		return -EINVAL;
	return __usb_control_message(fd, (USB_CTRLTYPE_DIR_HOST2DEVICE | USB_CTRLTYPE_TYPE_STANDARD | USB_CTRLTYPE_REC_INTERFACE),
                                     USB_REQ_SETINTERFACE, alternateSetting, interface, 0, NULL, NULL, NULL);

}
#include "ums_quirks.h"

/* CLEAR_FEATURE(ENDPOINT_HALT) to the endpoint (USB 2.0 9.4.1): the way out of
   a STALL on a bulk endpoint. (In the IOS API of usb2.h, USB_ClearHalt is a
   macro for USB_CancelEndpoint, which is something else.) */
s32 USB_ClearHalt(struct ehci_device *fd, u8 endpoint)
{
	s32 retval;

	retval = __usb_control_message(fd, (USB_CTRLTYPE_DIR_HOST2DEVICE | USB_CTRLTYPE_TYPE_STANDARD | USB_CTRLTYPE_REC_ENDPOINT),
                                     USB_REQ_CLEARFEATURE, USB_FEATURE_ENDPOINT_HALT, endpoint, 0, NULL, NULL, NULL);

	// Clearing ENDPOINT_HALT sets the device's data toggle for the endpoint
	// to DATA0 (USB 2.0 9.4.5). Do the same here: bulk transfers start from
	// the toggle kept in fd->toggles, and with DATA1 the device would discard
	// the next packet as a retransmission.
	if(retval >= 0 && !(ums_quirks & UMS_QUIRK_KEEP_TOGGLE))
		set_toggle(fd, endpoint, 0);

	return retval;
}
