#include "usb_host/usb_host.h"

#include <cstdint>
#include <optional>
#include <vector>

#include "FreeRTOS.h"
#include "handheld/handheld.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "host/hcd.h"
#include "log/log.h"
#include "net/net_relay.h"
#include "pico/time.h"
#include "pio_usb.h"
#include "priorities.h"
#include "queue.h"
#include "rust_api.h"
#include "task.h"
#include "tusb.h"
#include "usb_host/ecm.h"
#include "usb_host/guncon3.h"
#include "usb_host/hid.h"
#include "xinput_host.h"

namespace {
constexpr size_t kStackSize = 8 * 1024;
constexpr size_t kRxBufferMaxLen = 128;
constexpr size_t kXferBufferLen = 64;
constexpr size_t kMaxTransferFailures = 3;

/// USB state for a handheld device
struct HandheldDeviceState {
    uint8_t address = 0xFF;
    uint8_t cdc_index = 0xFF;

    uint8_t vendor_itf_num = 0xFF;
    uint8_t vendor_ep_out = 0xFF;
    uint8_t vendor_ep_in = 0xFF;

    uint8_t rx_buffer[kRxBufferMaxLen];
    size_t rx_buffer_len = 0;

    size_t transfer_failures = 0;
};

static std::optional<HandheldDeviceState> handheld_device{};

static uint8_t configDescriptorBuf[256];

static uint8_t handheldOutPacketBuf[64];
static bool handheldOutPacketBusy = false;

// The network (include/net/net_relay.h): frames from the Ethernet adapter
// wait here in pieces for the handheld (24 frames of the largest size: a
// TCP window's worth, which a sender puts on the wire at once);
// the handheld's frames come on its vendor bulk IN endpoint, which is read
// only while there is an adapter. The handheld is told of the adapter when
// that changes, and again every second (it forgets it when it docks),
// with what the dock knows of the adapter for the handheld to show.
static net::PacketQueue<624> netQueue;
static net::Reassembler netFromHandheld;
static uint8_t handheldInPacketBuf[64];
static bool handheldInPacketBusy = false;
static uint8_t netLinkTold = 0;
static bool netLinkDue = false;
static uint32_t netLinkToldAtMs = 0;
constexpr uint32_t kNetLinkRepeatMs = 1000;

} // namespace

static void control_xfer_complete_cb(tuh_xfer_t* xfer);
static void config_descriptor_xfer_complete_cb(tuh_xfer_t* xfer);
static void bulk_out_xfer_complete_cb(tuh_xfer_t* xfer);
static void bulk_in_xfer_complete_cb(tuh_xfer_t* xfer);
static void pump_handheld_packet_queue(void);
static void pump_handheld_net(void);

void usb_host_task(void*) {
    // Initialize USB host stack
    pio_usb_configuration_t pio_cfg = PIO_USB_DEFAULT_CONFIG;
    pio_cfg.pin_dp = PIN_USB_DP;
    pio_cfg.pinout = PIO_USB_PINOUT_DPDM;
    tuh_configure(1, TUH_CFGID_RPI_PIO_USB_CONFIGURATION, &pio_cfg);
    // Leave boot-capable HID interfaces (mice, keyboards) in report protocol:
    // TinyUSB's default puts them into boot protocol, where a mouse reports
    // its movement in 8 bits and clips anything beyond 127 counts per report,
    // so fast movements lose distance. Mice are decoded from their report
    // descriptor instead (MouseHidDriver; one without a usable descriptor is
    // put back into boot protocol there).
    tuh_hid_set_default_protocol(HID_PROTOCOL_REPORT);
    tuh_init(BOARD_TUH_RHPORT);

    while (1) {
        tuh_task_ext(1, false);
        UsbHidPoll();
        pump_handheld_net();
        pump_handheld_packet_queue();
    }
}

void InitUsbHost() {
    // Output 12 MHz clock to USB IC
    gpio_set_function(PIN_USB_CLK_OUT, GPIO_FUNC_GPCK);
    gpio_set_dir(PIN_USB_CLK_OUT, true);
    // Crystal is 12 MHz, so divide by 1.
    clock_gpio_init(PIN_USB_CLK_OUT, CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_XOSC_CLKSRC, 1);

    // Take USB Hub chip out of reset
    gpio_init(PIN_USB_RESET_N);
    gpio_set_dir(PIN_USB_RESET_N, GPIO_OUT);
    gpio_put(PIN_USB_RESET_N, 1);

    // Enable VBUS
    gpio_init(PIN_USB_VBUS_EN);
    gpio_set_dir(PIN_USB_VBUS_EN, GPIO_OUT);
    gpio_put(PIN_USB_VBUS_EN, 1);

    // Create USB task, pin it to core 1.
    TaskHandle_t task_handle;
    xTaskCreate(
        usb_host_task,
        "usbh",
        kStackSize,
        NULL,
        static_cast<UBaseType_t>(TaskPriority::kUsbHost),
        &task_handle
    );
    vTaskCoreAffinitySet(task_handle, 1 << 1);
}

/// Return the port that the device is plugged into, or 0 if not plugged into the root hub.
static uint8_t GetDeviceHubPort(uint8_t device_address) {
    hcd_devtree_info_t devtree_info{};
    hcd_devtree_get_info(device_address, &devtree_info);
    uint8_t port = devtree_info.hub_port;

    // Now, see if the hub that the device is part of is itself part of the root hub.
    hcd_devtree_get_info(devtree_info.hub_addr, &devtree_info);
    if (devtree_info.hub_addr != 0) {
        return 0;
    }
    return port;
}

void UsbHandheldControlOut2(uint8_t request, uint16_t value, uintptr_t tag, const uint8_t* data, size_t data_len) {
    UsbHandheldControlOut(request, value, tag, std::span(data, data_len));
}

void UsbHandheldControlOut(uint8_t request, uint16_t value, uintptr_t tag, std::span<const uint8_t> data) {
    if (data.size() > kXferBufferLen) {
        log_error("Control Out too large");
        return;
    }

    // TODO: use a free-list instead of malloc?
    uint8_t* buffer = (uint8_t*)malloc(data.size());
    memcpy(buffer, data.data(), data.size());

    tusb_control_request_t setup = {
        .bmRequestType_bit = {
            .recipient = TUSB_REQ_RCPT_INTERFACE,
            .type = TUSB_REQ_TYPE_VENDOR,
            .direction = TUSB_DIR_OUT,
        },
        .bRequest = request,
        .wValue = value,
        .wIndex = handheld_device->vendor_itf_num,
        .wLength = (uint16_t)data.size(),
    };

    tuh_xfer_t xfer = {
        .daddr = handheld_device->address,
        .ep_addr = 0,
        .setup = &setup,
        .buffer = buffer,
        .complete_cb = control_xfer_complete_cb,
        .user_data = tag,
    };
    bool result = tuh_control_xfer(&xfer);
    if (!result) {
        free(buffer);
        rust_event_handheld_xfer_complete(request, false, tag, (const uint8_t*)4, 0);
    }
}

void UsbHandheldControlIn(uint8_t request, uint16_t value, uintptr_t tag, uint16_t length) {
    // TODO: use a free-list instead of malloc?
    uint8_t* buffer = (uint8_t*)malloc(length);

    tusb_control_request_t setup = {
        .bmRequestType_bit = {
            .recipient = TUSB_REQ_RCPT_INTERFACE,
            .type = TUSB_REQ_TYPE_VENDOR,
            .direction = TUSB_DIR_IN,
        },
        .bRequest = request,
        .wValue = value,
        .wIndex = 0,
        .wLength = length,
    };

    tuh_xfer_t xfer = {
        .daddr = handheld_device->address,
        .ep_addr = 0,
        .setup = &setup,
        .buffer = buffer,
        .complete_cb = control_xfer_complete_cb,
        .user_data = tag,
    };
    bool result = tuh_control_xfer(&xfer);
    if (!result) {
        free(buffer);
        log_error("Failed to start Control In");
    }
}

void tuh_mount_cb(uint8_t dev_addr) {
    uint16_t vid = 0;
    uint16_t pid = 0;
    tuh_vid_pid_get(dev_addr, &vid, &pid);
    uint8_t port = GetDeviceHubPort(dev_addr);
    printf("Mounted USB device: port=%d addr=%d [%04X:%04X]\n", port, dev_addr, vid, pid);

    // Determine whether this is a handheld.
    if (port != Handheld::kHubPort) {
        // Not plugged into the main port.
        return;
    }
    if (!Handheld::CheckUsbId(vid, pid)) {
        return;
    }

    // Prepare handheld state.
    handheld_device.emplace();
    handheld_device->address = dev_addr;

    // Load descriptors and find interfaces / endpoints.
    tuh_descriptor_get_configuration(
        dev_addr,
        /* index= */ 0,
        configDescriptorBuf,
        sizeof(configDescriptorBuf),
        config_descriptor_xfer_complete_cb,
        /* user_data= */ 0
    );
}

void tuh_umount_cb(uint8_t dev_addr) {
    printf("Unmounted USB device address=%d\n", dev_addr);
    if (handheld_device.has_value() && handheld_device->address == dev_addr) {
        handheld_device.reset();
        netQueue.Clear();
        rust_event_handheld_unmount();
    }
}

// A device whose first configuration is not the one to use (a Realtek
// Ethernet adapter: its second is CDC Ethernet): TinyUSB goes on to the next.
bool tuh_enum_descriptor_configuration_cb(uint8_t dev_addr, uint8_t cfg_index, const tusb_desc_configuration_t* desc_config)
{
    uint16_t vid = 0;
    uint16_t pid = 0;
    tusb_desc_device_t desc_device = { };
    const bool known = tuh_vid_pid_get(dev_addr, &vid, &pid);
    const bool skip = known && ecm::SkipConfiguration(vid, pid, cfg_index);
    tuh_descriptor_get_device_local(dev_addr, &desc_device);
    ecm::NoteDevice(vid, pid, desc_device.bNumConfigurations, reinterpret_cast<const uint8_t*>(desc_config), skip);
    if (skip) {
        printf("USB device %04X:%04X: configuration %u skipped for its CDC Ethernet one\n", vid, pid, cfg_index + 1);
        return false;
    }
    return true;
}

void HandheldQueueNetFrame(const uint8_t* frame, size_t len)
{
    if (!handheld_device.has_value()) {
        return;
    }
    netQueue.PushFrame(frame, len);
}

// The handheld's frames for the network, and what it is told of the adapter.
static void pump_handheld_net()
{
    if (!handheld_device.has_value()) {
        netLinkTold = 0;
        netLinkDue = false;
        handheldInPacketBusy = false;
        return;
    }
    ecm::Poll();
    const uint8_t up = ecm::LinkFlags();
    const uint32_t now = to_ms_since_boot(get_absolute_time());
    if (up != netLinkTold || now - netLinkToldAtMs >= kNetLinkRepeatMs) {
        netLinkTold = up;
        netLinkToldAtMs = now;
        netLinkDue = true;
        if (!up) {
            netQueue.Clear();
        }
    }
    if (up && !handheldInPacketBusy && handheld_device->vendor_ep_in != 0xFF) {
        tuh_xfer_t xfer = {
            .daddr = handheld_device->address,
            .ep_addr = handheld_device->vendor_ep_in,
            .buflen = sizeof(handheldInPacketBuf),
            .buffer = handheldInPacketBuf,
            .complete_cb = bulk_in_xfer_complete_cb,
            .user_data = 0,
        };
        handheldInPacketBusy = tuh_edpt_xfer(&xfer);
    }
}

static void bulk_in_xfer_complete_cb(tuh_xfer_t* xfer)
{
    handheldInPacketBusy = false;
    if (xfer->result != XFER_RESULT_SUCCESS) {
        return;
    }
    const size_t len = netFromHandheld.Push(handheldInPacketBuf, xfer->actual_len);
    if (len != 0) {
        // (dropped if the frame before is still going out)
        ecm::SendFrame(netFromHandheld.data(), len);
    }
}

void config_descriptor_xfer_complete_cb(tuh_xfer_t* xfer)
{
    if (xfer->result != XFER_RESULT_SUCCESS) {
        printf("Failed to retrieve config descriptor: %d\n", xfer->result);
        return;
    }
    if (!handheld_device.has_value()) {
        // This shouldn't happen.
        return;
    }

    const uint8_t* p_desc = xfer->buffer;
    const uint16_t total_len = xfer->actual_len;
    const uint8_t* p_end = p_desc + total_len;

    bool current_interface_is_vendor = false;

    // Iterate through all of the descriptors.
    while (p_desc < p_end) {
        uint8_t desc_type = tu_desc_type(p_desc);

        if (desc_type == TUSB_DESC_INTERFACE) {
            tusb_desc_interface_t* itf_desc = (tusb_desc_interface_t*)p_desc;

            // Check for the required vendor-specific interface.
            current_interface_is_vendor = false;
            if (itf_desc->bInterfaceClass == TUSB_CLASS_VENDOR_SPECIFIC && itf_desc->bInterfaceSubClass == 1
                && itf_desc->bInterfaceProtocol == 0) {
                current_interface_is_vendor = true;
                handheld_device->vendor_itf_num = itf_desc->bInterfaceNumber;
            }
        } else if (desc_type == TUSB_DESC_ENDPOINT && current_interface_is_vendor) {
            tusb_desc_endpoint_t* ep_desc = (tusb_desc_endpoint_t*)p_desc;
            uint8_t ep_addr = ep_desc->bEndpointAddress;

            // Check for the required endpoints.
            if (ep_desc->bmAttributes.xfer == TUSB_XFER_BULK && tu_edpt_dir(ep_addr) == TUSB_DIR_OUT) {
                handheld_device->vendor_ep_out = ep_addr;
                tuh_edpt_open(xfer->daddr, ep_desc);
            }
            if (ep_desc->bmAttributes.xfer == TUSB_XFER_BULK && tu_edpt_dir(ep_addr) == TUSB_DIR_IN) {
                handheld_device->vendor_ep_in = ep_addr;
                tuh_edpt_open(xfer->daddr, ep_desc);
            }
        }

        p_desc = tu_desc_next(p_desc);
    }

    // Complete the mount.
    printf(
        "Vendor interface: num=%d ep_out=%02x ep_in=%02x\n",
        handheld_device->vendor_itf_num,
        handheld_device->vendor_ep_out,
        handheld_device->vendor_ep_in
    );
    handheldOutPacketBusy = false;
    rust_event_handheld_mount();
}

void tuh_cdc_rx_cb(uint8_t idx) {
    tuh_itf_info_t info;
    if (!tuh_cdc_itf_get_info(idx, &info)) {
        return;
    }

    // Ignore non-handheld data.
    if (!handheld_device.has_value() || handheld_device->address != info.daddr) {
        return;
    }
    auto& state = *handheld_device;

    uint8_t buffer[64];
    uint32_t available = tuh_cdc_read(idx, &buffer, sizeof(buffer));

    for (uint32_t i = 0; i < available; i++) {
        uint8_t data = buffer[i];

        // End of line, print it.
        if (data == '\n' && state.rx_buffer_len > 0) {
            printf("| %.*s\n", state.rx_buffer_len, state.rx_buffer);
            state.rx_buffer_len = 0;
            continue;
        }

        if (state.rx_buffer_len < kRxBufferMaxLen) {
            state.rx_buffer[state.rx_buffer_len] = data;
            state.rx_buffer_len++;
        }
    }
}

usbh_class_driver_t const* usbh_app_driver_get_cb(uint8_t* driver_count) {
    static const usbh_class_driver_t drivers[] = {
        usbh_guncon3_driver,
        usbh_xinput_driver,
        usbh_ecm_driver,
    };
    *driver_count = sizeof(drivers) / sizeof(drivers[0]);
    return drivers;
}

static void control_xfer_complete_cb(tuh_xfer_t* xfer) {
    rust_event_handheld_xfer_complete(
        xfer->setup->bRequest,
        xfer->result == XFER_RESULT_SUCCESS,
        xfer->user_data,
        xfer->buffer,
        xfer->actual_len
    );
    free(xfer->buffer);
}

static void bulk_out_xfer_complete_cb(tuh_xfer_t* xfer) {
    handheldOutPacketBusy = false;
    if (!handheld_device.has_value()) {
        return;
    }

    if (xfer->result == XFER_RESULT_SUCCESS) {
        handheld_device->transfer_failures = 0;
        pump_handheld_packet_queue();
    } else if (++handheld_device->transfer_failures >= kMaxTransferFailures) {
        // Force unmount
        printf("Max transfer failures, unmounting handheld\n");
        handheld_device.reset();
        rust_event_handheld_unmount();
    }
}

void pump_handheld_packet_queue() {
    if (handheldOutPacketBusy || !handheld_device.has_value()) {
        return;
    }

    // The pads' reports first, then the network.
    size_t packet_len = sizeof(handheldOutPacketBuf);
    bool has_packet = rust_handheld_pop_next_packet(handheldOutPacketBuf, &packet_len);
    if (!has_packet && netLinkDue) {
        netLinkDue = false;
        uint8_t report[ecm::kReportSizeAll];
        ecm::GetReport(report);
        report[16] = static_cast<uint8_t>(netQueue.dropped());
        report[17] = static_cast<uint8_t>(netQueue.dropped() >> 8);
        report[18] = static_cast<uint8_t>(netFromHandheld.dropped());
        report[19] = static_cast<uint8_t>(netFromHandheld.dropped() >> 8);
        packet_len = net::MakeLinkReport(netLinkTold, report, sizeof(report), handheldOutPacketBuf);
        has_packet = true;
    }
    if (!has_packet) {
        packet_len = netQueue.Pop(handheldOutPacketBuf);
        has_packet = packet_len != 0;
    }
    if (!has_packet) {
        return;
    }

    handheldOutPacketBusy = true;
    tuh_xfer_t xfer = {
        .daddr = handheld_device->address,
        .ep_addr = handheld_device->vendor_ep_out,
        .buflen = packet_len,
        .buffer = handheldOutPacketBuf,
        .complete_cb = bulk_out_xfer_complete_cb,
        .user_data = 0,
    };
    tuh_edpt_xfer(&xfer);
}
