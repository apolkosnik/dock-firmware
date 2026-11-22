#pragma once

#include <cstddef>
#include <cstdint>

#include "host/usbh.h"
#include "host/usbh_pvt.h"

/// TinyUSB application class driver for a USB Ethernet adapter in its CDC
/// Ethernet (ECM) configuration: the handheld's network (see
/// include/net/net_relay.h). One adapter at a time.
extern const usbh_class_driver_t usbh_ecm_driver;

namespace ecm {

/// An adapter is mounted and taking frames.
bool LinkUp();

/// The link packet's flags (net::kLinkAdapter, net::kLinkNoCable): the
/// adapter, and whether it has said that its cable is out.
uint8_t LinkFlags();

/// A frame to the network. False (the frame is not sent) when there is no
/// adapter or the frame before is still on its way.
bool SendFrame(const uint8_t* frame, size_t len);

/// Called from the host task's loop: transfers that could not be queued.
void Poll();

/// Whether a device must be enumerated in another configuration than its
/// first to be a CDC Ethernet adapter (Realtek's RTL8152 / RTL8153: their
/// first configuration is vendor specific, the second CDC Ethernet).
bool SkipConfiguration(uint16_t vid, uint16_t pid, uint8_t config_index);

/// How far the adapter has come, for the handheld to show (the dock has no
/// display): the bytes after the link flag of the link packet.
///   [0] stage: 0 no adapter seen, 1 its first configuration skipped,
///       2 its CDC Ethernet interfaces opened, 3 the data interface's
///       alternate setting asked for, 4 the packet filter sent, 5 mounted
///   [1] fault: 0 none, 1 no usable bulk endpoints, 2 a second adapter,
///       3 the alternate setting refused, 4 the packet filter refused,
///       5 a transfer could not be queued, 6 the IN endpoint stalled
///   [2] devices that came to their configuration descriptor since power-on
///   [3..6] the last such device's vendor and product (little endian)
///   [7] its configurations, [8..9] class and subclass of the first
///       interface of the configuration last looked at
///   [10..11] frames received from the adapter, [12..13] frames sent to it,
///   [14..15] frames from the handheld dropped (six already waiting)
/// and after these the host task's own (usb_host.cpp): [16..17] frames from
/// the adapter dropped (the handheld's queue full), [18..19] frames from
/// the handheld whose pieces did not fit together
constexpr size_t kReportSize = 16;
constexpr size_t kReportSizeAll = 20;
void GetReport(uint8_t* report);
void NoteDevice(uint16_t vid, uint16_t pid, uint8_t configurations, const uint8_t* desc_config, bool skipped);

} // namespace ecm
