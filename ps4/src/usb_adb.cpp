#include "usb_adb.hpp"
#include "adb_key.hpp"
#include "status_log.hpp"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <orbis/libkernel.h>

namespace usb_adb {

// Minimal libusb-compatible structs matching PS4 libSceUsbd.sprx
struct usbd_device;
struct usbd_device_handle;

struct usbd_device_descriptor {
    uint8_t bLength, bDescriptorType;
    uint16_t bcdUSB;
    uint8_t bDeviceClass, bDeviceSubClass, bDeviceProtocol, bMaxPacketSize0;
    uint16_t idVendor, idProduct, bcdDevice;
    uint8_t iManufacturer, iProduct, iSerialNumber, bNumConfigurations;
};

struct usbd_endpoint_descriptor {
    uint8_t bLength, bDescriptorType, bEndpointAddress, bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t bInterval, bRefresh, bSynchAddress;
    const unsigned char* extra;
    int extra_length;
};

struct usbd_interface_descriptor {
    uint8_t bLength, bDescriptorType, bInterfaceNumber, bAlternateSetting, bNumEndpoints;
    uint8_t bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol, iInterface;
    const usbd_endpoint_descriptor* endpoint;
    const unsigned char* extra;
    int extra_length;
};

struct usbd_interface {
    const usbd_interface_descriptor* altsetting;
    int num_altsetting;
};

struct usbd_config_descriptor {
    uint8_t bLength, bDescriptorType;
    uint16_t wTotalLength;
    uint8_t bNumInterfaces, bConfigurationValue, iConfiguration, bmAttributes, MaxPower;
    const usbd_interface* interface;
    const unsigned char* extra;
    int extra_length;
};

static int32_t (*fn_Init)() = nullptr;
static int32_t (*fn_Exit)() = nullptr;
static int32_t (*fn_GetDeviceList)(usbd_device***) = nullptr;
static int32_t (*fn_FreeDeviceList)(usbd_device**) = nullptr;
static int32_t (*fn_GetDeviceDescriptor)(usbd_device*, usbd_device_descriptor*) = nullptr;
static int32_t (*fn_GetActiveConfigDescriptor)(usbd_device*, usbd_config_descriptor**) = nullptr;
static int32_t (*fn_FreeConfigDescriptor)(usbd_config_descriptor*) = nullptr;
static int32_t (*fn_Open)(usbd_device*, usbd_device_handle**) = nullptr;
static void (*fn_Close)(usbd_device_handle*) = nullptr;
static int32_t (*fn_ClaimInterface)(usbd_device_handle*, int32_t) = nullptr;
static int32_t (*fn_ReleaseInterface)(usbd_device_handle*, int32_t) = nullptr;
static int32_t (*fn_BulkTransfer)(usbd_device_handle*, uint8_t, uint8_t*, int32_t, int32_t*, uint32_t) = nullptr;

// ADB protocol constants
static constexpr uint32_t A_CNXN = 0x4e584e43u;
static constexpr uint32_t A_AUTH = 0x48545541u;
static constexpr uint32_t A_OPEN = 0x4e45504fu;
static constexpr uint32_t A_OKAY = 0x59414b4fu;
static constexpr uint32_t A_CLSE = 0x45534c43u;
static constexpr uint32_t A_WRTE = 0x45545257u;
static constexpr int32_t ADB_USB_ERROR_TIMEOUT = -2145124097;
static constexpr int32_t ADB_USB_ERROR_IO = -2145124346;
static constexpr int32_t ADB_USB_ERROR_NO_DEVICE = -2145124348;
static constexpr int32_t ADB_ERR_NO_DEVICE = -1000;
static constexpr int32_t ADB_ERR_TX_HEADER_SHORT = -1001;
static constexpr int32_t ADB_ERR_TX_PAYLOAD_SHORT = -1002;
static constexpr int32_t ADB_ERR_RX_HEADER_SHORT = -1003;
static constexpr int32_t ADB_ERR_BAD_MAGIC = -1004;
static constexpr int32_t ADB_ERR_RX_TOO_BIG = -1005;
static constexpr int32_t ADB_ERR_RX_PAYLOAD = -1006;

struct __attribute__((packed)) AdbMsg {
    uint32_t command, arg0, arg1, data_length, data_check, magic;
};

static uint32_t calc_sum(const void* data, uint32_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t s = 0;
    for (uint32_t i = 0; i < len; ++i) s += p[i];
    return s;
}

static int ge_n(const uint32_t a[64], const uint32_t n[64]) {
    for (int i = 63; i >= 0; --i) if (a[i] != n[i]) return a[i] > n[i];
    return 1;
}

static void sub_n(uint32_t a[64], const uint32_t n[64]) {
    uint64_t b = 0;
    for (int i = 0; i < 64; ++i) {
        uint64_t d = static_cast<uint64_t>(a[i]) - n[i] - b;
        a[i] = static_cast<uint32_t>(d);
        b = (d >> 63) & 1u;
    }
}

static void mont_mul(uint32_t out[64], const uint32_t a[64], const uint32_t b[64]) {
    uint32_t t[66] = {0};
    for (int i = 0; i < 64; ++i) {
        uint64_t c = 0;
        for (int j = 0; j < 64; ++j) {
            uint64_t p = static_cast<uint64_t>(a[i]) * b[j] + t[j] + c;
            t[j] = static_cast<uint32_t>(p); c = p >> 32;
        }
        uint64_t s = static_cast<uint64_t>(t[64]) + c;
        t[64] = static_cast<uint32_t>(s); t[65] = static_cast<uint32_t>(s >> 32);
        uint32_t m = t[0] * ADB_N0INV; c = 0;
        for (int j = 0; j < 64; ++j) {
            uint64_t p = static_cast<uint64_t>(m) * ADB_N[j] + t[j] + c;
            if (j > 0) t[j - 1] = static_cast<uint32_t>(p);
            c = p >> 32;
        }
        s = static_cast<uint64_t>(t[64]) + c;
        t[63] = static_cast<uint32_t>(s);
        t[64] = static_cast<uint32_t>(t[65] + (s >> 32));
        t[65] = 0;
    }
    std::memcpy(out, t, 64 * sizeof(uint32_t));
    if (t[64] != 0 || ge_n(out, ADB_N)) sub_n(out, ADB_N);
}

static void rsa_sign_sha1(uint8_t sig_out[256], const uint8_t token[20]) {
    static const uint8_t di[15] = {0x30,0x21,0x30,0x09,0x06,0x05,0x2b,0x0e,0x03,0x02,0x1a,0x05,0x00,0x04,0x14};
    uint8_t em[256];
    em[0] = 0x00; em[1] = 0x01;
    std::memset(em + 2, 0xFF, 256 - 3 - 15 - 20);
    em[256 - 1 - 15 - 20] = 0x00;
    std::memcpy(em + 256 - 15 - 20, di, 15);
    std::memcpy(em + 256 - 20, token, 20);

    uint32_t ml[64], one[64] = {1}, base[64], acc[64], tmp[64];
    for (int i = 0; i < 64; ++i) {
        int o = 256 - 4 * (i + 1);
        ml[i] = (uint32_t(em[o]) << 24) | (uint32_t(em[o+1]) << 16) | (uint32_t(em[o+2]) << 8) | em[o+3];
    }
    mont_mul(base, ml, ADB_RR);
    mont_mul(acc, one, ADB_RR);
    for (int bit = 2047; bit >= 0; --bit) {
        mont_mul(tmp, acc, acc); std::memcpy(acc, tmp, sizeof(acc));
        if ((ADB_D[bit >> 5] >> (bit & 31)) & 1u) {
            mont_mul(tmp, acc, base); std::memcpy(acc, tmp, sizeof(acc));
        }
    }
    mont_mul(tmp, acc, one);
    for (int i = 0; i < 64; ++i) {
        int o = 256 - 4 * (i + 1);
        sig_out[o] = tmp[i] >> 24; sig_out[o+1] = tmp[i] >> 16; sig_out[o+2] = tmp[i] >> 8; sig_out[o+3] = tmp[i];
    }
}

AdbUsb::AdbUsb() = default;
AdbUsb::~AdbUsb() { disconnect(); if (fn_Exit) fn_Exit(); }

bool AdbUsb::init() {
    int32_t mod = static_cast<int32_t>(sceKernelLoadStartModule("/system/common/lib/libSceUsbd.sprx", 0, nullptr, 0, nullptr, nullptr));
    if (mod < 0) mod = static_cast<int32_t>(sceKernelLoadStartModule("/system/priv/lib/libSceUsbd.sprx", 0, nullptr, 0, nullptr, nullptr));
    if (mod < 0) mod = static_cast<int32_t>(sceKernelLoadStartModule("libSceUsbd.sprx", 0, nullptr, 0, nullptr, nullptr));
    if (mod < 0) { app_log::log("[usb] libSceUsbd load failed: 0x%x\n", mod); return false; }

    sceKernelDlsym(mod, "sceUsbdInit", reinterpret_cast<void**>(&fn_Init));
    sceKernelDlsym(mod, "sceUsbdExit", reinterpret_cast<void**>(&fn_Exit));
    sceKernelDlsym(mod, "sceUsbdGetDeviceList", reinterpret_cast<void**>(&fn_GetDeviceList));
    sceKernelDlsym(mod, "sceUsbdFreeDeviceList", reinterpret_cast<void**>(&fn_FreeDeviceList));
    sceKernelDlsym(mod, "sceUsbdGetDeviceDescriptor", reinterpret_cast<void**>(&fn_GetDeviceDescriptor));
    sceKernelDlsym(mod, "sceUsbdGetActiveConfigDescriptor", reinterpret_cast<void**>(&fn_GetActiveConfigDescriptor));
    sceKernelDlsym(mod, "sceUsbdFreeConfigDescriptor", reinterpret_cast<void**>(&fn_FreeConfigDescriptor));
    sceKernelDlsym(mod, "sceUsbdOpen", reinterpret_cast<void**>(&fn_Open));
    sceKernelDlsym(mod, "sceUsbdClose", reinterpret_cast<void**>(&fn_Close));
    sceKernelDlsym(mod, "sceUsbdClaimInterface", reinterpret_cast<void**>(&fn_ClaimInterface));
    sceKernelDlsym(mod, "sceUsbdReleaseInterface", reinterpret_cast<void**>(&fn_ReleaseInterface));
    sceKernelDlsym(mod, "sceUsbdBulkTransfer", reinterpret_cast<void**>(&fn_BulkTransfer));

    if (!fn_Init || !fn_GetDeviceList || !fn_BulkTransfer) return false;
    int32_t rc = fn_Init();
    app_log::log("[usb] sceUsbdInit = %d\n", rc);
    return rc == 0;
}

void AdbUsb::disconnect() {
    tunnel_open_ = false;
    peer_ready_ = false;
    io_failed_ = false;
    rx_header_bytes_ = 0;
    tx_queue_.clear();
    if (dev_handle_) {
        auto* h = static_cast<usbd_device_handle*>(dev_handle_);
        if (iface_num_ >= 0 && fn_ReleaseInterface) fn_ReleaseInterface(h, iface_num_);
        if (fn_Close) fn_Close(h);
        dev_handle_ = nullptr;
    }
    iface_num_ = -1;
}

bool AdbUsb::needs_device_reconnect() const {
    return !dev_handle_ || last_error_code_ == ADB_USB_ERROR_IO ||
        last_error_code_ == ADB_USB_ERROR_NO_DEVICE || last_error_code_ == ADB_ERR_NO_DEVICE;
}

bool AdbUsb::send_packet(uint32_t cmd, uint32_t arg0, uint32_t arg1, const void* data, uint32_t len) {
    AdbMsg msg{cmd, arg0, arg1, len, len ? calc_sum(data, len) : 0, cmd ^ 0xFFFFFFFFu};
    int32_t xfer = 0;
    auto* h = static_cast<usbd_device_handle*>(dev_handle_);
    int32_t rc = fn_BulkTransfer(h, ep_out_, reinterpret_cast<uint8_t*>(&msg), sizeof(msg), &xfer, 2000);
    if (cmd == A_WRTE && rc == ADB_USB_ERROR_TIMEOUT && xfer == 0) {
        last_error_code_ = rc;
        app_log::log("[adb] tx WRTE header idle timeout; packet remains queued");
        return false;
    }
    if (rc == ADB_USB_ERROR_IO || rc == ADB_USB_ERROR_NO_DEVICE) { last_error_code_ = rc; app_log::log("[adb] tx device error rc=%d", rc); tunnel_open_ = false; peer_ready_ = false; io_failed_ = true; return false; }
    if (rc != 0 || xfer != sizeof(msg)) { last_error_code_ = rc != 0 ? rc : ADB_ERR_TX_HEADER_SHORT; app_log::log("[adb] tx hdr err rc=%d x=%d", rc, xfer); io_failed_ = true; tunnel_open_ = false; peer_ready_ = false; return false; }
    if (len > 0) {
        rc = fn_BulkTransfer(h, ep_out_, const_cast<uint8_t*>(static_cast<const uint8_t*>(data)), static_cast<int32_t>(len), &xfer, 2000);
        if (rc != 0 || xfer != static_cast<int32_t>(len)) { last_error_code_ = rc != 0 ? rc : ADB_ERR_TX_PAYLOAD_SHORT; app_log::log("[adb] tx pay err rc=%d x=%d/%u", rc, xfer, len); io_failed_ = true; tunnel_open_ = false; peer_ready_ = false; return false; }
    }
    return true;
}

bool AdbUsb::recv_packet(uint32_t* cmd, uint32_t* arg0, uint32_t* arg1, uint8_t* buf, uint32_t* len, uint32_t max_len, int timeout_ms, bool complete_header) {
    AdbMsg msg{};
    auto* h = static_cast<usbd_device_handle*>(dev_handle_);
    uint8_t handshake_header[sizeof(msg)] = {};
    uint8_t* header = complete_header ? handshake_header : rx_header_;
    uint32_t header_bytes = complete_header ? 0 : rx_header_bytes_;
    do {
        int32_t xfer = 0;
        uint32_t remaining = sizeof(msg) - header_bytes;
        int32_t rrc = fn_BulkTransfer(h, ep_in_, header + header_bytes, static_cast<int32_t>(remaining), &xfer, static_cast<uint32_t>(timeout_ms));
        last_rrc_ = rrc;
        if (xfer < 0 || static_cast<uint32_t>(xfer) > remaining) {
            last_error_code_ = ADB_ERR_RX_HEADER_SHORT;
            io_failed_ = true;
            return false;
        }
        header_bytes += static_cast<uint32_t>(xfer);
        if (!complete_header) rx_header_bytes_ = header_bytes;
        if (rrc == ADB_USB_ERROR_IO || rrc == ADB_USB_ERROR_NO_DEVICE) {
            last_error_code_ = rrc;
            rx_header_bytes_ = 0;
            app_log::log("[adb] rx device error rc=%d", rrc);
            tunnel_open_ = false;
            peer_ready_ = false;
            io_failed_ = true;
            return false;
        }
        bool idle_timeout = xfer == 0 &&
            (rrc == 0 || rrc == -7 || rrc == -110 || rrc == -2145124345 || rrc == ADB_USB_ERROR_TIMEOUT);
        if (idle_timeout) {
            if (complete_header && header_bytes > 0) {
                last_error_code_ = ADB_ERR_RX_HEADER_SHORT;
                io_failed_ = true;
                app_log::log("[adb] rx header timeout bytes=%u/%zu", header_bytes, sizeof(msg));
            }
            return false;
        }
        if (rrc != 0) {
            last_error_code_ = rrc;
            io_failed_ = true;
        }
        if (io_failed_) {
            app_log::log("[adb] rx rc=%d x=%d", rrc, xfer);
            return false;
        }
        if (header_bytes == sizeof(msg)) break;
        if (!complete_header) return false;
    } while (header_bytes < sizeof(msg));
    std::memcpy(&msg, header, sizeof(msg));
    if (!complete_header) rx_header_bytes_ = 0;
    if (msg.magic != (msg.command ^ 0xFFFFFFFFu)) { last_error_code_ = ADB_ERR_BAD_MAGIC; app_log::log("[adb] bad magic %08x", msg.command); io_failed_ = true; return false; }
    if (msg.data_length > max_len) { last_error_code_ = ADB_ERR_RX_TOO_BIG; app_log::log("[adb] too big %u", msg.data_length); io_failed_ = true; return false; }
    uint32_t got = 0;
    while (got < msg.data_length) {
        int32_t chunk = 0;
        int32_t rc = fn_BulkTransfer(h, ep_in_, buf + got, static_cast<int32_t>(msg.data_length - got), &chunk, 2000);
        if (rc != 0 || chunk <= 0) { last_error_code_ = rc != 0 ? rc : ADB_ERR_RX_PAYLOAD; app_log::log("[adb] rx payload err rc=%d x=%d/%u", rc, chunk, msg.data_length - got); io_failed_ = true; return false; }
        got += static_cast<uint32_t>(chunk);
    }
    *cmd = msg.command; *arg0 = msg.arg0; *arg1 = msg.arg1; *len = msg.data_length;
    return true;
}

bool AdbUsb::connect_device() {
    io_failed_ = false;
    app_log::log("[usb] 3B:enter connect");
    if (idle_) idle_();
    if (dev_handle_) disconnect();
    usbd_device** list = nullptr;
    app_log::log("[usb] 4:calling GetDeviceList...");
    if (idle_) idle_();
    int32_t cnt = fn_GetDeviceList(&list);
    app_log::log("[usb] 5:GetDeviceList cnt=%d", cnt);
    if (idle_) idle_();
    if (cnt <= 0 || !list) return false;

    for (int32_t i = 0; i < cnt && !dev_handle_; ++i) {
        usbd_device_descriptor ddesc{};
        if (fn_GetDeviceDescriptor && fn_GetDeviceDescriptor(list[i], &ddesc) == 0) app_log::log("[usb] dev[%d] %04x:%04x", i, ddesc.idVendor, ddesc.idProduct);
        usbd_config_descriptor* cfg = nullptr;
        int32_t crc = fn_GetActiveConfigDescriptor(list[i], &cfg);
        if (crc != 0 || !cfg) { app_log::log("[usb] dev[%d] cfg err=%d", i, crc); continue; }
        for (int a = 0; a < cfg->bNumInterfaces && !dev_handle_; ++a) {
            const auto& iface = cfg->interface[a];
            for (int b = 0; b < iface.num_altsetting; ++b) {
                const auto& desc = iface.altsetting[b];
                app_log::log("[usb]  if=%d cls=%02x sub=%02x pro=%02x eps=%d", desc.bInterfaceNumber, desc.bInterfaceClass, desc.bInterfaceSubClass, desc.bInterfaceProtocol, desc.bNumEndpoints);
                if (desc.bInterfaceClass == 0xFF && desc.bInterfaceSubClass == 0x42 && desc.bInterfaceProtocol == 0x01) {
                    uint8_t in_ep = 0, out_ep = 0;
                    for (int e = 0; e < desc.bNumEndpoints; ++e) {
                        const auto& ep = desc.endpoint[e];
                        if ((ep.bmAttributes & 0x03) == 0x02) {
                            if (ep.bEndpointAddress & 0x80) in_ep = ep.bEndpointAddress;
                            else out_ep = ep.bEndpointAddress;
                        }
                    }
                    usbd_device_handle* h = nullptr;
                    int32_t orc = (in_ep && out_ep) ? fn_Open(list[i], &h) : -99;
                    app_log::log("[usb]  ADB ep_in=%02x ep_out=%02x open=%d", in_ep, out_ep, orc);
                    if (orc == 0 && h) {
                        int32_t clrc = fn_ClaimInterface(h, desc.bInterfaceNumber);
                        app_log::log("[usb]  ClaimInterface=%d", clrc);
                        if (clrc == 0) {
                            dev_handle_ = h;
                            iface_num_ = desc.bInterfaceNumber;
                            ep_in_ = in_ep;
                            ep_out_ = out_ep;
                            break;
                        }
                        fn_Close(h);
                    }
                }
            }
        }
        fn_FreeConfigDescriptor(cfg);
    }
    fn_FreeDeviceList(list);
    if (!dev_handle_) return false;

    if (idle_) idle_();
    const char* banner = "host::";
    if (!send_packet(A_CNXN, 0x01000001u, 64 * 1024, banner, static_cast<uint32_t>(std::strlen(banner) + 1))) {
        disconnect(); return false;
    }

    bool sent_sig = false;
    static uint8_t buf[65536];
    for (int tries = 0; tries < 200; ++tries) {
        if (io_failed_) { disconnect(); return false; }
        if (idle_) idle_();
        uint32_t cmd = 0, a0 = 0, a1 = 0, len = 0;
        if (!recv_packet(&cmd, &a0, &a1, buf, &len, sizeof(buf), 300, true)) continue;
        if (cmd == A_CNXN) {
            app_log::log("[adb] Connected!\n");
            return true;
        }
        if (cmd == A_AUTH && a0 == 1 && len == 20) {
            if (!sent_sig) {
                uint8_t sig[256];
                rsa_sign_sha1(sig, buf);
                send_packet(A_AUTH, 2, 0, sig, sizeof(sig));
                sent_sig = true;
            } else {
                send_packet(A_AUTH, 3, 0, ADB_PUB_B64, static_cast<uint32_t>(std::strlen(ADB_PUB_B64) + 1));
            }
        }
    }
    disconnect();
    return false;
}

bool AdbUsb::open_tunnel(const char* service) {
    if (!dev_handle_) return false;
    local_id_++;
    tunnel_open_ = false;
    peer_ready_ = false;
    io_failed_ = false;
    last_error_code_ = 0;
    rx_header_bytes_ = 0;
    last_wrte_ms_ = 0;
    tx_queue_.clear();
    return send_packet(A_OPEN, local_id_, 0, service, static_cast<uint32_t>(std::strlen(service) + 1));
}

void AdbUsb::flush_tx() {
    if (io_failed_ || !tunnel_open_ || !peer_ready_ || tx_queue_.empty()) return;
    std::vector<uint8_t> batch;
    batch.reserve(16384);
    while (!tx_queue_.empty() && batch.size() + tx_queue_.front().size() <= 16384) {
        const auto& pkt = tx_queue_.front();
        batch.insert(batch.end(), pkt.begin(), pkt.end());
        tx_queue_.pop_front();
    }
    if (batch.empty()) { batch = std::move(tx_queue_.front()); tx_queue_.pop_front(); }
    if (send_packet(A_WRTE, local_id_, remote_id_, batch.data(), static_cast<uint32_t>(batch.size()))) {
        struct timespec ts{}; clock_gettime(CLOCK_MONOTONIC, &ts); last_wrte_ms_ = (uint64_t)ts.tv_sec*1000u + (uint64_t)ts.tv_nsec/1000000u;
        peer_ready_ = false;
        wrte_tx_++;
    } else { tx_queue_.push_front(std::move(batch)); app_log::log("[adb] wrte retry queued"); }
}

bool AdbUsb::send_tunnel_data(const uint8_t* data, size_t len) {
    if (!tunnel_open_) return false;
    tx_queue_.emplace_back(data, data + len);
    return true;
}

int AdbUsb::poll_usb(OnTunnelDataFn on_data, void* user, int timeout_ms) {
    if (!dev_handle_) { last_error_code_ = ADB_ERR_NO_DEVICE; return -1; }
    if (io_failed_) return -1;
    static uint8_t buf[65536];
    uint32_t cmd = 0, a0 = 0, a1 = 0, len = 0;
    bool got = recv_packet(&cmd, &a0, &a1, buf, &len, sizeof(buf), timeout_ms);
    if (io_failed_) return -1;
    if (tunnel_open_ && !peer_ready_) {
        struct timespec ts{}; clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now = (uint64_t)ts.tv_sec*1000u + (uint64_t)ts.tv_nsec/1000000u;
        bool matching_ack = got && cmd == A_OKAY && a1 == local_id_;
        if (!matching_ack && !tx_queue_.empty() && last_wrte_ms_ == 0) {
            app_log::log("[adb] ready=0 with q=%zu but no WRTE is awaiting ACK; restoring peer readiness", tx_queue_.size());
            peer_ready_ = true;
            flush_tx();
        } else if (!matching_ack && last_wrte_ms_ != 0 && now - last_wrte_ms_ >= 10000) {
            retries_++;
            app_log::log("[adb] ready=0 with q=%zu; WRTE ACK pending age=%llums last_cmd=%08x rrc=%d",
                         tx_queue_.size(), static_cast<unsigned long long>(now - last_wrte_ms_), got ? cmd : last_cmd_, last_rrc_);
            last_wrte_ms_ = now;
        }
    }
    if (!got) return 0;
    if (cmd == A_OKAY && a1 == local_id_) {
        okay_rx_++;
        if (!tunnel_open_) app_log::log("[adb] Tunnel OPEN (remote_id=%u)", a0);
        remote_id_ = a0;
        tunnel_open_ = true;
        peer_ready_ = true;
        last_wrte_ms_ = 0;
        flush_tx();
        return 1;
    } else if (cmd == A_WRTE && a1 == local_id_) {
        wrte_rx_++; if (wrte_rx_ == 1) app_log::log("[adb] FIRST WRTE len=%u", len);
        if (!send_packet(A_OKAY, local_id_, remote_id_, nullptr, 0)) return -1;
        flush_tx();
        if (io_failed_) return -1;
        if (on_data && len > 0) on_data(buf, len, user);
        flush_tx();
        return 1;
    } else if (cmd == A_CLSE && a1 == local_id_) {
        app_log::log("[adb] Tunnel CLSE");
        last_error_code_ = static_cast<int32_t>(A_CLSE);
        tunnel_open_ = false;
        peer_ready_ = false;
        tx_queue_.clear();
        return -1;
    }
    if (cmd == A_OKAY) {
        app_log::log("[adb] ignored A_OKAY arg0=%u arg1=%u expected_local=%u ready=%d q=%zu",
                     a0, a1, local_id_, peer_ready_ ? 1 : 0, tx_queue_.size());
    }
    last_cmd_ = cmd;
    return 1;
}

} // namespace usb_adb
