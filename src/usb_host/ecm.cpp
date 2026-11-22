// A USB Ethernet adapter in its CDC Ethernet (ECM) configuration, for the
// handheld's network (a core with a network board: the Minimig core's
// A2065). TinyUSB has no host driver for the class.
//
// The function is two interfaces: Communications (class 2, subclass 6: the
// control interface, with an interrupt endpoint for notifications: the one
// read here says whether the cable is in) and CDC Data (class 10), whose
// alternate setting 1 has
// the two bulk endpoints. The driver takes both, selects the alternate
// setting, sets the packet filter to everything (the Amiga has a station
// address of its own, not the adapter's) and reads frames: a frame is the
// bulk IN packets up to one shorter than the endpoint's size. Each goes to
// the handheld in pieces (HandheldQueueNetFrame); a frame from the handheld
// goes out on the bulk OUT endpoint (ecm::SendFrame), followed by an empty
// packet when its length is a multiple of the endpoint's size.

#include "usb_host/ecm.h"

#include <cstring>

#include "class/cdc/cdc.h"
#include "log/log.h"
#include "net/net_relay.h"
#include "tusb.h"
#include "usb_host/usb_host.h"

namespace {

// Packet filter bits (USB ECM 1.2, table 8): promiscuous, all multicast,
// directed, broadcast.
constexpr uint16_t kPacketFilter = 0x000F;

struct Adapter {
    bool used = false;
    bool mounted = false;
    uint8_t dev_addr = 0;
    uint8_t itf_comm = 0xFF;
    uint8_t itf_data = 0xFF;
    uint8_t alt_data = 0;
    uint8_t ep_in = 0;
    uint8_t ep_out = 0;
    uint16_t ep_in_size = 0;
    uint16_t ep_out_size = 0;
    bool in_busy = false;
    bool out_busy = false;
    bool out_zlp = false;      // an empty packet has to follow the frame
    uint8_t ep_notif = 0;      // the interrupt endpoint (0: none could be opened)
    uint16_t ep_notif_size = 0;
    bool notif_busy = false;
    bool no_cable = false;     // the adapter said the network is not connected
};

Adapter adapter;

// (see ecm::GetReport)
uint8_t stage = 0;
uint8_t fault = 0;
uint8_t seen = 0;
uint16_t seen_vid = 0;
uint16_t seen_pid = 0;
uint8_t seen_configs = 0;
uint8_t seen_class = 0;
uint8_t seen_subclass = 0;
uint16_t frames_in = 0;
uint16_t frames_out = 0;
net::BulkFrame rx_frame;
uint8_t in_buf[net::kPacket];
uint8_t notif_buf[net::kPacket];
uint8_t out_buf[net::kMaxFrame + 2];

// Frames from the handheld waiting for the bulk OUT endpoint (short frames
// come a millisecond apart, as fast as one goes out).
constexpr size_t kOutFrames = 6;
struct OutFrame {
    uint16_t len;
    uint8_t bytes[net::kMaxFrame];
};
OutFrame out_frames[kOutFrames];
size_t out_head = 0;
size_t out_count = 0;
uint16_t out_dropped = 0;

// The station on the handheld (the Amiga): its address, from the frames it
// sends, and the frames from the network that were not for it.
uint8_t station[6];
bool station_known = false;
uint16_t not_for_station = 0;

void StartOut()
{
    while (adapter.mounted && !adapter.out_busy && out_count != 0) {
        const OutFrame& f = out_frames[out_head];
        const uint16_t len = f.len;
        memcpy(out_buf, f.bytes, len);
        out_head = (out_head + 1) % kOutFrames;
        out_count--;
        if (usbh_edpt_xfer(adapter.dev_addr, adapter.ep_out, out_buf, len)) {
            adapter.out_busy = true;
            frames_out++;
            adapter.out_zlp = (len % adapter.ep_out_size) == 0;
        } else {
            fault = 5;
            out_dropped++;
        }
    }
}

void QueueIn()
{
    if (!adapter.mounted || adapter.in_busy) {
        return;
    }
    if (usbh_edpt_xfer(adapter.dev_addr, adapter.ep_in, in_buf, adapter.ep_in_size)) {
        adapter.in_busy = true;
    } else {
        fault = 5;
        log_warn("ECM: failed to queue the IN transfer");
    }
}

void QueueNotif()
{
    if (!adapter.mounted || adapter.ep_notif == 0 || adapter.notif_busy) {
        return;
    }
    if (usbh_edpt_xfer(adapter.dev_addr, adapter.ep_notif, notif_buf, adapter.ep_notif_size)) {
        adapter.notif_busy = true;
    }
}

void Mounted()
{
    adapter.mounted = true;
    stage = 5;
    rx_frame.Reset();
    rx_frame.set_max_packet(adapter.ep_in_size);
    log_info("ECM adapter mounted: dev_addr=%u ep_in=%02x(%u) ep_out=%02x(%u)", adapter.dev_addr, adapter.ep_in,
        adapter.ep_in_size, adapter.ep_out, adapter.ep_out_size);
    QueueIn();
    QueueNotif();
    usbh_driver_set_config_complete(adapter.dev_addr, adapter.itf_comm);
}

void FilterSetCb(tuh_xfer_t* xfer)
{
    if (!adapter.used || xfer->daddr != adapter.dev_addr) {
        return;
    }
    if (xfer->result != XFER_RESULT_SUCCESS) {
        fault = 4;
        log_warn("ECM: the packet filter was not taken (result=%d)", (int)xfer->result);
    }
    Mounted();
}

void InterfaceSetCb(tuh_xfer_t* xfer)
{
    if (!adapter.used || xfer->daddr != adapter.dev_addr) {
        return;
    }
    if (xfer->result != XFER_RESULT_SUCCESS) {
        fault = 3;
        log_warn("ECM: the data interface's alternate setting was not taken (result=%d)", (int)xfer->result);
    }
    tusb_control_request_t setup = {
        .bmRequestType_bit = {
            .recipient = TUSB_REQ_RCPT_INTERFACE,
            .type = TUSB_REQ_TYPE_CLASS,
            .direction = TUSB_DIR_OUT,
        },
        .bRequest = CDC_REQUEST_SET_ETHERNET_PACKET_FILTER,
        .wValue = kPacketFilter,
        .wIndex = adapter.itf_comm,
        .wLength = 0,
    };
    tuh_xfer_t filter = {
        .daddr = adapter.dev_addr,
        .ep_addr = 0,
        .setup = &setup,
        .buffer = nullptr,
        .complete_cb = FilterSetCb,
        .user_data = 0,
    };
    stage = 4;
    if (!tuh_control_xfer(&filter)) {
        fault = 5;
        log_warn("ECM: failed to send the packet filter");
        Mounted();
    }
}

bool EcmInit(void)
{
    adapter = Adapter { };
    return true;
}

bool EcmDeinit(void)
{
    return EcmInit();
}

uint16_t EcmOpen(uint8_t rhport, uint8_t dev_addr, const tusb_desc_interface_t* desc_itf, uint16_t max_len)
{
    static_cast<void>(rhport);

    if (desc_itf->bInterfaceClass != TUSB_CLASS_CDC || desc_itf->bInterfaceSubClass != CDC_COMM_SUBCLASS_ETHERNET_CONTROL_MODEL) {
        return 0;
    }
    if (adapter.used) {
        fault = 2;
        log_warn("ECM: a second adapter is not used");
        return 0;
    }

    Adapter found { };
    found.itf_comm = desc_itf->bInterfaceNumber;
    bool in_data = false;

    // The control interface's descriptors, then the data interface's in
    // each of its alternate settings.
    const uint8_t* p_desc = reinterpret_cast<const uint8_t*>(desc_itf);
    const uint8_t* p_end = p_desc + max_len;
    p_desc = tu_desc_next(p_desc);
    while (p_desc < p_end && tu_desc_len(p_desc) > 0) {
        if (tu_desc_type(p_desc) == TUSB_DESC_INTERFACE) {
            const auto* itf = reinterpret_cast<const tusb_desc_interface_t*>(p_desc);
            if (itf->bInterfaceClass != TUSB_CLASS_CDC_DATA) {
                break;
            }
            if (in_data && itf->bInterfaceNumber != found.itf_data) {
                break;
            }
            in_data = true;
            found.itf_data = itf->bInterfaceNumber;
            if (found.ep_in == 0 && found.ep_out == 0) {
                found.alt_data = itf->bAlternateSetting;
            }
        } else if (tu_desc_type(p_desc) == TUSB_DESC_ENDPOINT && !in_data) {
            // the control interface's interrupt endpoint (the adapter works
            // without it: the cable is then taken to be in)
            const auto* desc_ep = reinterpret_cast<const tusb_desc_endpoint_t*>(p_desc);
            const uint16_t size = tu_edpt_packet_size(desc_ep);
            if (desc_ep->bmAttributes.xfer == TUSB_XFER_INTERRUPT && tu_edpt_dir(desc_ep->bEndpointAddress) == TUSB_DIR_IN
                && found.ep_notif == 0 && size != 0 && size <= sizeof(notif_buf) && tuh_edpt_open(dev_addr, desc_ep)) {
                found.ep_notif = desc_ep->bEndpointAddress;
                found.ep_notif_size = size;
            }
        } else if (tu_desc_type(p_desc) == TUSB_DESC_ENDPOINT && in_data) {
            const auto* desc_ep = reinterpret_cast<const tusb_desc_endpoint_t*>(p_desc);
            if (desc_ep->bmAttributes.xfer == TUSB_XFER_BULK) {
                const uint8_t addr = desc_ep->bEndpointAddress;
                if (tu_edpt_dir(addr) == TUSB_DIR_IN && found.ep_in == 0) {
                    TU_ASSERT(tuh_edpt_open(dev_addr, desc_ep), 0);
                    found.ep_in = addr;
                    found.ep_in_size = tu_edpt_packet_size(desc_ep);
                } else if (tu_edpt_dir(addr) == TUSB_DIR_OUT && found.ep_out == 0) {
                    TU_ASSERT(tuh_edpt_open(dev_addr, desc_ep), 0);
                    found.ep_out = addr;
                    found.ep_out_size = tu_edpt_packet_size(desc_ep);
                }
            }
        }
        p_desc = tu_desc_next(p_desc);
    }

    if (found.ep_in == 0 || found.ep_out == 0 || found.ep_in_size == 0 || found.ep_in_size > sizeof(in_buf) || found.ep_out_size == 0) {
        fault = 1;
        log_warn("ECM: bulk endpoints not found or not full speed (dev_addr=%u)", dev_addr);
        return 0;
    }

    adapter = found;
    adapter.used = true;
    adapter.dev_addr = dev_addr;
    stage = 2;
    fault = 0;
    log_info("ECM opened: dev_addr=%u itf=%u data itf=%u alt=%u", dev_addr, adapter.itf_comm, adapter.itf_data, adapter.alt_data);
    return static_cast<uint16_t>(p_desc - reinterpret_cast<const uint8_t*>(desc_itf));
}

bool EcmSetConfig(uint8_t dev_addr, uint8_t itf_num)
{
    if (!adapter.used || adapter.dev_addr != dev_addr || itf_num != adapter.itf_comm) {
        // (the data interface: the control interface's turn did the work)
        usbh_driver_set_config_complete(dev_addr, itf_num);
        return true;
    }
    stage = 3;
    if (!tuh_interface_set(dev_addr, adapter.itf_data, adapter.alt_data, InterfaceSetCb, 0)) {
        fault = 5;
        log_warn("ECM: failed to select the data interface's alternate setting");
        Mounted();
    }
    return true;
}

bool EcmXferCb(uint8_t dev_addr, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes)
{
    if (!adapter.used || adapter.dev_addr != dev_addr) {
        return false;
    }

    if (ep_addr == adapter.ep_in) {
        adapter.in_busy = false;
        if (result == XFER_RESULT_SUCCESS) {
            const size_t len = rx_frame.Push(in_buf, xferred_bytes);
            if (len != 0) {
                if (net::ForStation(rx_frame.data(), len, station, station_known)) {
                    frames_in++;
                    HandheldQueueNetFrame(rx_frame.data(), len);
                } else {
                    not_for_station++;
                }
            }
        } else if (result == XFER_RESULT_STALLED) {
            fault = 6;
            log_warn("ECM: IN endpoint stalled, receiving stopped");
            return true;
        } else {
            rx_frame.Reset();
        }
        QueueIn();
        return true;
    }

    if (adapter.ep_notif != 0 && ep_addr == adapter.ep_notif) {
        adapter.notif_busy = false;
        if (result == XFER_RESULT_SUCCESS) {
            const int connected = net::ParseConnection(notif_buf, xferred_bytes);
            if (connected >= 0 && adapter.no_cable != (connected == 0)) {
                adapter.no_cable = connected == 0;
                log_info("ECM: the network is %s", adapter.no_cable ? "not connected" : "connected");
            }
        } else if (result == XFER_RESULT_STALLED) {
            return true;
        }
        QueueNotif();
        return true;
    }

    if (ep_addr == adapter.ep_out) {
        if (result == XFER_RESULT_SUCCESS && adapter.out_zlp) {
            adapter.out_zlp = false;
            if (usbh_edpt_xfer(adapter.dev_addr, adapter.ep_out, out_buf, 0)) {
                return true;
            }
        }
        adapter.out_zlp = false;
        adapter.out_busy = false;
        StartOut();
        return true;
    }

    return false;
}

void EcmClose(uint8_t dev_addr)
{
    if (!adapter.used || adapter.dev_addr != dev_addr) {
        return;
    }
    log_info("ECM adapter unmounted: dev_addr=%u", dev_addr);
    adapter = Adapter { };
    out_count = 0;
    stage = 0;
    station_known = false;
}

} // namespace

namespace ecm {

bool LinkUp()
{
    return adapter.mounted;
}

uint8_t LinkFlags()
{
    if (!adapter.mounted) {
        return 0;
    }
    return adapter.no_cable ? (net::kLinkAdapter | net::kLinkNoCable) : net::kLinkAdapter;
}

bool SendFrame(const uint8_t* frame, size_t len)
{
    if (!adapter.mounted || len < net::kMinFrame || len > net::kMaxFrame) {
        return false;
    }
    if (out_count == kOutFrames) {
        out_dropped++;
        return false;
    }
    // (the station's address: the source of what it sends)
    if ((frame[6] & 1) == 0) {
        memcpy(station, frame + 6, 6);
        station_known = true;
    }
    OutFrame& f = out_frames[(out_head + out_count) % kOutFrames];
    f.len = static_cast<uint16_t>(len);
    memcpy(f.bytes, frame, len);
    out_count++;
    StartOut();
    return true;
}

void Poll()
{
    // (a transfer that could not be queued is asked for again)
    QueueIn();
    QueueNotif();
    StartOut();
}

bool SkipConfiguration(uint16_t vid, uint16_t pid, uint8_t config_index)
{
    return vid == 0x0BDA && (pid == 0x8152 || pid == 0x8153) && config_index == 0;
}

void GetReport(uint8_t* report)
{
    report[0] = stage;
    report[1] = fault;
    report[2] = seen;
    report[3] = static_cast<uint8_t>(seen_vid);
    report[4] = static_cast<uint8_t>(seen_vid >> 8);
    report[5] = static_cast<uint8_t>(seen_pid);
    report[6] = static_cast<uint8_t>(seen_pid >> 8);
    report[7] = seen_configs;
    report[8] = seen_class;
    report[9] = seen_subclass;
    report[10] = static_cast<uint8_t>(frames_in);
    report[11] = static_cast<uint8_t>(frames_in >> 8);
    report[12] = static_cast<uint8_t>(frames_out);
    report[13] = static_cast<uint8_t>(frames_out >> 8);
    report[14] = static_cast<uint8_t>(out_dropped);
    report[15] = static_cast<uint8_t>(out_dropped >> 8);
}

void NoteDevice(uint16_t vid, uint16_t pid, uint8_t configurations, const uint8_t* desc_config, bool skipped)
{
    if (seen != 0xFF) {
        seen++;
    }
    seen_vid = vid;
    seen_pid = pid;
    seen_configs = configurations;
    // the first interface descriptor after the configuration's own
    const uint16_t total = static_cast<uint16_t>(desc_config[2] | (desc_config[3] << 8));
    const uint8_t* p = desc_config;
    const uint8_t* end = desc_config + total;
    seen_class = 0;
    seen_subclass = 0;
    while (p + 2 <= end && p[0] != 0) {
        if (p[1] == TUSB_DESC_INTERFACE && p + 7 <= end) {
            seen_class = p[5];
            seen_subclass = p[6];
            break;
        }
        p += p[0];
    }
    if (skipped && stage < 1) {
        stage = 1;
    }
}

} // namespace ecm

const usbh_class_driver_t usbh_ecm_driver = {
    .name = "ECM",
    .init = EcmInit,
    .deinit = EcmDeinit,
    .open = EcmOpen,
    .set_config = EcmSetConfig,
    .xfer_cb = EcmXferCb,
    .close = EcmClose,
};
