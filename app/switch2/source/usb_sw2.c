#include "usb_sw2.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    bool initialized;
    u8 intf_num;
    Service intf_srv;
    Event setup_event;
    Service ep_in_srv;
    Event ep_in_evt;
    bool ep_in_ok;
    Service ep_out_srv;
    Event ep_out_evt;
    bool ep_out_ok;
    u8* tx_page;
} UsbSw2State;

static UsbSw2State g_usb;

static Result sw2GetEvent(Service* srv, Event* out_event, u32 cmd_id) {
    Handle h = INVALID_HANDLE;
    serviceAssumeDomain(srv);
    Result rc = serviceDispatch(srv, cmd_id,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &h,
    );
    if (R_SUCCEEDED(rc))
        eventLoadRemote(out_event, h, false);
    return rc;
}

static Result sw2RegisterInterface(Service* ds_srv, u8 intf_num, Service* out_intf) {
    serviceAssumeDomain(ds_srv);
    return serviceDispatchIn(ds_srv, 1, intf_num,
        .out_num_objects = 1,
        .out_objects = out_intf,
    );
}

static Result sw2AppendConfigData(Service* intf_srv, UsbDeviceSpeed speed, const void* buf, size_t size) {
    u32 spd = (u32)speed;
    serviceAssumeDomain(intf_srv);
    return serviceDispatchIn(intf_srv, 6, spd,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
        .buffers = { { buf, size } },
    );
}

static Result sw2RegisterEndpoint(Service* intf_srv, u8 ep_addr, Service* out_ep, Event* out_evt) {
    serviceAssumeDomain(intf_srv);
    Result rc = serviceDispatchIn(intf_srv, 0, ep_addr,
        .out_num_objects = 1,
        .out_objects = out_ep,
    );
    if (R_SUCCEEDED(rc)) {
        rc = sw2GetEvent(out_ep, out_evt, 2);
        if (R_FAILED(rc)) {
            serviceAssumeDomain(out_ep);
            serviceClose(out_ep);
        }
    }
    return rc;
}

static Result sw2PostBufferAsync(Service* ep_srv, void* buffer, size_t size, u32* out_urb_id) {
    armDCacheFlush(buffer, size);
    const struct {
        u32 size;
        u32 padding;
        u64 buffer;
    } in = { (u32)size, 0, (u64)buffer };

    serviceAssumeDomain(ep_srv);
    return serviceDispatchInOut(ep_srv, 0, in, *out_urb_id);
}

static Result sw2EndpointCancel(Service* ep_srv) {
    serviceAssumeDomain(ep_srv);
    return serviceDispatch(ep_srv, 1);
}

static Result sw2EndpointGetReportData(Service* ep_srv, UsbDsReportData* out) {
    serviceAssumeDomain(ep_srv);
    return serviceDispatchOut(ep_srv, 3, *out);
}

#define FAIL_AT(step_name, expr) do { \
    rc = (expr); \
    if (R_FAILED(rc)) { \
        if (out_fail_step) *out_fail_step = (step_name); \
        usbSw2Exit(); \
        return rc; \
    } \
} while (0)

Result usbSw2Initialize(u16 idVendor, u16 idProduct, const char** out_fail_step) {
    if (g_usb.initialized)
        return 0;

    memset(&g_usb, 0, sizeof(g_usb));
    if (out_fail_step) *out_fail_step = "none";

    g_usb.tx_page = (u8*)aligned_alloc(0x1000, 0x1000);
    if (!g_usb.tx_page) {
        if (out_fail_step) *out_fail_step = "alloc_tx_page";
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    }
    memset(g_usb.tx_page, 0, 0x1000);

    Result rc = usbDsInitialize();
    if (R_FAILED(rc)) {
        usbDsExit();
        rc = usbDsInitialize();
    }
    if (R_FAILED(rc)) {
        if (out_fail_step) *out_fail_step = "usbDsInitialize";
        free(g_usb.tx_page);
        g_usb.tx_page = NULL;
        return rc;
    }

    u8 iManufacturer = 0, iProduct = 0, iSerial = 0;
    static const u16 langs[1] = { 0x0409 };
    FAIL_AT("AddLangDesc", usbDsAddUsbLanguageStringDescriptor(NULL, langs, 1));
    FAIL_AT("AddStrManuf", usbDsAddUsbStringDescriptor(&iManufacturer, "Nintendo"));
    FAIL_AT("AddStrProd",  usbDsAddUsbStringDescriptor(&iProduct, "Nintendo Switch"));
    FAIL_AT("AddStrSer",   usbDsAddUsbStringDescriptor(&iSerial, "SerialNumber"));

    struct usb_device_descriptor dev_desc = {
        .bLength = USB_DT_DEVICE_SIZE,
        .bDescriptorType = USB_DT_DEVICE,
        .bcdUSB = 0x0110,
        .bDeviceClass = 0x00,
        .bDeviceSubClass = 0x00,
        .bDeviceProtocol = 0x00,
        .bMaxPacketSize0 = 0x40,
        .idVendor = idVendor,
        .idProduct = idProduct,
        .bcdDevice = 0x0100,
        .iManufacturer = iManufacturer,
        .iProduct = iProduct,
        .iSerialNumber = iSerial,
        .bNumConfigurations = 0x01,
    };
    FAIL_AT("SetDevDesc(FS)", usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_Full, &dev_desc));
    dev_desc.bcdUSB = 0x0200;
    FAIL_AT("SetDevDesc(HS)", usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_High, &dev_desc));
    dev_desc.bcdUSB = 0x0300;
    dev_desc.bMaxPacketSize0 = 0x09;
    FAIL_AT("SetDevDesc(SS)", usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_Super, &dev_desc));

    u8 bos[0x16] = {
        0x05, USB_DT_BOS, 0x16, 0x00, 0x02,
        0x07, USB_DT_DEVICE_CAPABILITY, 0x02, 0x02, 0x00, 0x00, 0x00,
        0x0A, USB_DT_DEVICE_CAPABILITY, 0x03, 0x00, 0x0E, 0x00, 0x03, 0x00, 0x00, 0x00
    };
    FAIL_AT("SetBOS", usbDsSetBinaryObjectStore(bos, sizeof(bos)));

    Service* ds_srv = usbDsGetServiceSession();
    rc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    for (u8 idx = 0; idx < 4; idx++) {
        rc = sw2RegisterInterface(ds_srv, idx, &g_usb.intf_srv);
        if (R_SUCCEEDED(rc)) {
            g_usb.intf_num = idx;
            break;
        }
    }
    if (R_FAILED(rc)) {
        if (out_fail_step) *out_fail_step = "RegInterface";
        usbSw2Exit();
        return rc;
    }

    FAIL_AT("GetSetupEvent", sw2GetEvent(&g_usb.intf_srv, &g_usb.setup_event, 1));

    struct usb_interface_descriptor intf_desc = {
        .bLength = USB_DT_INTERFACE_SIZE,
        .bDescriptorType = USB_DT_INTERFACE,
        .bInterfaceNumber = g_usb.intf_num,
        .bAlternateSetting = 0,
        .bNumEndpoints = 2,
        .bInterfaceClass = USB_CLASS_VENDOR_SPEC,
        .bInterfaceSubClass = USB_CLASS_VENDOR_SPEC,
        .bInterfaceProtocol = USB_CLASS_VENDOR_SPEC,
        .iInterface = 0,
    };
    struct usb_endpoint_descriptor ep_in_desc = {
        .bLength = USB_DT_ENDPOINT_SIZE,
        .bDescriptorType = USB_DT_ENDPOINT,
        .bEndpointAddress = (u8)(USB_ENDPOINT_IN | (g_usb.intf_num + 1)),
        .bmAttributes = USB_TRANSFER_TYPE_BULK,
        .wMaxPacketSize = 0x40,
        .bInterval = 0,
    };
    struct usb_endpoint_descriptor ep_out_desc = {
        .bLength = USB_DT_ENDPOINT_SIZE,
        .bDescriptorType = USB_DT_ENDPOINT,
        .bEndpointAddress = (u8)(USB_ENDPOINT_OUT | (g_usb.intf_num + 1)),
        .bmAttributes = USB_TRANSFER_TYPE_BULK,
        .wMaxPacketSize = 0x40,
        .bInterval = 0,
    };
    struct usb_ss_endpoint_companion_descriptor ep_comp = {
        .bLength = USB_DT_SS_ENDPOINT_COMPANION_SIZE,
        .bDescriptorType = USB_DT_SS_ENDPOINT_COMPANION,
        .bMaxBurst = 0x0F,
        .bmAttributes = 0x00,
        .wBytesPerInterval = 0x00,
    };

    FAIL_AT("AppendCfg(FS-I)", sw2AppendConfigData(&g_usb.intf_srv, UsbDeviceSpeed_Full, &intf_desc, USB_DT_INTERFACE_SIZE));
    FAIL_AT("AppendCfg(FS-E1)", sw2AppendConfigData(&g_usb.intf_srv, UsbDeviceSpeed_Full, &ep_in_desc, USB_DT_ENDPOINT_SIZE));
    FAIL_AT("AppendCfg(FS-E2)", sw2AppendConfigData(&g_usb.intf_srv, UsbDeviceSpeed_Full, &ep_out_desc, USB_DT_ENDPOINT_SIZE));

    ep_in_desc.wMaxPacketSize = 0x200;
    ep_out_desc.wMaxPacketSize = 0x200;
    FAIL_AT("AppendCfg(HS-I)", sw2AppendConfigData(&g_usb.intf_srv, UsbDeviceSpeed_High, &intf_desc, USB_DT_INTERFACE_SIZE));
    FAIL_AT("AppendCfg(HS-E1)", sw2AppendConfigData(&g_usb.intf_srv, UsbDeviceSpeed_High, &ep_in_desc, USB_DT_ENDPOINT_SIZE));
    FAIL_AT("AppendCfg(HS-E2)", sw2AppendConfigData(&g_usb.intf_srv, UsbDeviceSpeed_High, &ep_out_desc, USB_DT_ENDPOINT_SIZE));

    ep_in_desc.wMaxPacketSize = 0x400;
    ep_out_desc.wMaxPacketSize = 0x400;
    FAIL_AT("AppendCfg(SS-I)", sw2AppendConfigData(&g_usb.intf_srv, UsbDeviceSpeed_Super, &intf_desc, USB_DT_INTERFACE_SIZE));
    FAIL_AT("AppendCfg(SS-E1)", sw2AppendConfigData(&g_usb.intf_srv, UsbDeviceSpeed_Super, &ep_in_desc, USB_DT_ENDPOINT_SIZE));
    FAIL_AT("AppendCfg(SS-C1)", sw2AppendConfigData(&g_usb.intf_srv, UsbDeviceSpeed_Super, &ep_comp, USB_DT_SS_ENDPOINT_COMPANION_SIZE));
    FAIL_AT("AppendCfg(SS-E2)", sw2AppendConfigData(&g_usb.intf_srv, UsbDeviceSpeed_Super, &ep_out_desc, USB_DT_ENDPOINT_SIZE));
    FAIL_AT("AppendCfg(SS-C2)", sw2AppendConfigData(&g_usb.intf_srv, UsbDeviceSpeed_Super, &ep_comp, USB_DT_SS_ENDPOINT_COMPANION_SIZE));

    FAIL_AT("RegEpIn", sw2RegisterEndpoint(&g_usb.intf_srv, ep_in_desc.bEndpointAddress, &g_usb.ep_in_srv, &g_usb.ep_in_evt));
    g_usb.ep_in_ok = true;
    FAIL_AT("RegEpOut", sw2RegisterEndpoint(&g_usb.intf_srv, ep_out_desc.bEndpointAddress, &g_usb.ep_out_srv, &g_usb.ep_out_evt));
    g_usb.ep_out_ok = true;

    FAIL_AT("usbDsEnable", usbDsEnable());

    g_usb.initialized = true;
    return 0;
}

void usbSw2Exit(void) {
    if (g_usb.ep_in_ok) {
        sw2EndpointCancel(&g_usb.ep_in_srv);
        eventClose(&g_usb.ep_in_evt);
        serviceAssumeDomain(&g_usb.ep_in_srv);
        serviceClose(&g_usb.ep_in_srv);
        g_usb.ep_in_ok = false;
    }
    if (g_usb.ep_out_ok) {
        sw2EndpointCancel(&g_usb.ep_out_srv);
        eventClose(&g_usb.ep_out_evt);
        serviceAssumeDomain(&g_usb.ep_out_srv);
        serviceClose(&g_usb.ep_out_srv);
        g_usb.ep_out_ok = false;
    }
    eventClose(&g_usb.setup_event);
    if (serviceIsActive(&g_usb.intf_srv)) {
        serviceAssumeDomain(&g_usb.intf_srv);
        serviceClose(&g_usb.intf_srv);
    }
    usbDsExit();
    free(g_usb.tx_page);
    g_usb.tx_page = NULL;
    g_usb.initialized = false;
}

bool usbSw2IsConfigured(void) {
    if (!g_usb.initialized)
        return false;
    UsbState st = UsbState_Detached;
    return R_SUCCEEDED(usbDsGetState(&st)) && st == UsbState_Configured;
}

Event* usbSw2GetReadCompletionEvent(void) {
    if (!g_usb.initialized || !g_usb.ep_out_ok)
        return NULL;
    return &g_usb.ep_out_evt;
}

Result usbSw2ReadAsync(void* buffer, size_t size, u32* out_urb_id) {
    if (!g_usb.initialized || !g_usb.ep_out_ok)
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    return sw2PostBufferAsync(&g_usb.ep_out_srv, buffer, size, out_urb_id);
}

Result usbSw2GetReadResult(u32 urb_id, u32* out_transferred) {
    if (!g_usb.initialized || !g_usb.ep_out_ok)
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    eventClear(&g_usb.ep_out_evt);
    UsbDsReportData rpt;
    Result rc = sw2EndpointGetReportData(&g_usb.ep_out_srv, &rpt);
    if (R_FAILED(rc))
        return rc;
    return usbDsParseReportData(&rpt, urb_id, NULL, out_transferred);
}

void usbSw2CancelRead(void) {
    if (g_usb.initialized && g_usb.ep_out_ok)
        sw2EndpointCancel(&g_usb.ep_out_srv);
}

size_t usbSw2Write(const void* buffer, size_t size) {
    if (!g_usb.initialized || !g_usb.ep_in_ok || !usbSw2IsConfigured())
        return 0;

    const u8* p = (const u8*)buffer;
    size_t total = 0;
    while (size > 0) {
        size_t chunk = (size > 0x1000u) ? 0x1000u : size;
        memcpy(g_usb.tx_page, p, chunk);
        u32 urb_id = 0;
        Result rc = sw2PostBufferAsync(&g_usb.ep_in_srv, g_usb.tx_page, chunk, &urb_id);
        if (R_FAILED(rc)) break;
        rc = eventWait(&g_usb.ep_in_evt, 1000000000ULL);
        if (R_FAILED(rc)) {
            sw2EndpointCancel(&g_usb.ep_in_srv);
            break;
        }
        eventClear(&g_usb.ep_in_evt);
        UsbDsReportData rpt;
        rc = sw2EndpointGetReportData(&g_usb.ep_in_srv, &rpt);
        if (R_FAILED(rc)) break;
        u32 xfer = 0;
        rc = usbDsParseReportData(&rpt, urb_id, NULL, &xfer);
        if (R_FAILED(rc)) break;
        total += xfer;
        p += xfer;
        size -= xfer;
        if (xfer < chunk) break;
    }
    return total;
}
